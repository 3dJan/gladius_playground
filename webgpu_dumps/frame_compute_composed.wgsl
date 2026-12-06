struct FrameUniforms {
    eye_and_max_distance: vec4<f32>,
    forward_and_horizontal_scale: vec4<f32>,
    right_and_width: vec4<f32>,
    up_and_height: vec4<f32>,
    vertical_scale_and_max_steps: vec4<f32>,
    first_row_and_count: vec4<f32>,
    time_slice_quality_normal: vec4<f32>,
    flags_mode_reserved: vec4<u32>,
    clipping_box_min: vec4<f32>,
    clipping_box_max: vec4<f32>,
    translucency_params: vec4<f32>,
    camera_projection_and_reserved: vec4<u32>,
    plane_origin_and_grid_spacing: vec4<f32>,
    plane_normal_and_reserved: vec4<f32>,
};

@group(0) @binding(0)
var<uniform> frame: FrameUniforms;

@group(0) @binding(1)
var<storage, read_write> output_pixels: array<u32>;

struct Parameters {
    values: array<f32>,
};

@group(0) @binding(2)
var<storage, read> parameters: Parameters;


//
// WebGPU (WGSL) port of src/kernel/mesh_sdf.cl — pure-BVH signed distance to
// triangle meshes with pseudo-normal sign determination (Bærentzen & Aanæs 2005).
//
// Data layout matches SpatialMeshResource / MeshPayloadSerializer:
//   Header (34 floats):
//     [0-7]   bbox min.xyzw, max.xyzw
//     [8-11]  nodeCount, triCount, vertexNormalCount, reserved
//     [12-15] nodesOffset, trianglesOffset, normalsOffset, indicesOffset
//     [16-25] voxel grid header (unused in pure-BVH mode)
//     [26-27] voxelDataOffset, voxelCount (0 = pure BVH)
//     [28]    edgeNeighborsOffset
//     [29-33] FWN/sign-cache/NanoVDB slots (0 = not available)
//   BVH node: 12 floats — bboxMin(4), bboxMax(4), leftChild, rightChild,
//             primStart, primCount (ints stored as float bit patterns)
//   Triangle: 16 floats — v0(4), v1(4), v2(4), faceNormal(4)
//   Vertex normal: 4 floats
//   Triangle indices: 4 floats per triangle (i0, i1, i2, padding)
//   Edge neighbors: 3 x 4 floats per triangle

const MESH_PAYLOAD_HEADER_FLOATS: u32 = 34u;
const MESH_INVALID_DISTANCE: f32 = 3.402823466e+38f;

// Flat payload storage: all mesh payloads concatenated. Per-resource start
// offsets (in floats) and total float counts live in the offset table below.
// WGSL forbids runtime-sized arrays nested inside array elements, so a flat
// buffer plus an offset table is used instead of an array of structs.
@group(0) @binding(4)
var<storage, read> mesh_payload_data: array<f32>;

@group(0) @binding(5)
var<storage, read> mesh_offset_table: array<vec2<u32>>;

fn mesh_resource_start(resource_id: u32) -> u32 {
    if (resource_id >= arrayLength(&mesh_offset_table)) {
        return 0u;
    }
    return mesh_offset_table[resource_id].x;
}

fn mesh_resource_count(resource_id: u32) -> u32 {
    if (resource_id >= arrayLength(&mesh_offset_table)) {
        return 0u;
    }
    return mesh_offset_table[resource_id].y;
}

fn mesh_load_f32(payload_base: u32, index: u32) -> f32 {
    return mesh_payload_data[payload_base + index];
}

fn mesh_load_vec3(payload_base: u32, index: u32) -> vec3<f32> {
    return vec3<f32>(mesh_load_f32(payload_base, index),
                     mesh_load_f32(payload_base, index + 1u),
                     mesh_load_f32(payload_base, index + 2u));
}

fn mesh_load_int(payload_base: u32, index: u32) -> i32 {
    return bitcast<i32>(mesh_load_f32(payload_base, index));
}

/// Read a header slot that stores a non-negative integer as a plain float
/// value (serializer writes static_cast<float>(value), not a bit pattern).
fn mesh_load_header_uint(payload_base: u32, index: u32) -> u32 {
    return u32(mesh_load_f32(payload_base, index));
}

struct MeshBvhNode {
    bbox_min: vec3<f32>,
    bbox_max: vec3<f32>,
    left_child: i32,
    right_child: i32,
    prim_start: i32,
    prim_count: i32,
};

fn mesh_load_node(payload_base: u32, base: u32, node_index: u32) -> MeshBvhNode {
    let offset = base + node_index * 12u;
    var node: MeshBvhNode;
    node.bbox_min = mesh_load_vec3(payload_base, offset);
    node.bbox_max = mesh_load_vec3(payload_base, offset + 4u);
    node.left_child = mesh_load_int(payload_base, offset + 8u);
    node.right_child = mesh_load_int(payload_base, offset + 9u);
    node.prim_start = mesh_load_int(payload_base, offset + 10u);
    node.prim_count = mesh_load_int(payload_base, offset + 11u);
    return node;
}

struct MeshTriangle {
    v0: vec3<f32>,
    v1: vec3<f32>,
    v2: vec3<f32>,
    face_normal: vec3<f32>,
};

fn mesh_load_triangle(payload_base: u32, base: u32, tri_index: u32) -> MeshTriangle {
    let offset = base + tri_index * 16u;
    var tri: MeshTriangle;
    tri.v0 = mesh_load_vec3(payload_base, offset);
    tri.v1 = mesh_load_vec3(payload_base, offset + 4u);
    tri.v2 = mesh_load_vec3(payload_base, offset + 8u);
    tri.face_normal = mesh_load_vec3(payload_base, offset + 12u);
    return tri;
}

fn mesh_sq_distance_to_aabb(position: vec3<f32>, minimum: vec3<f32>, maximum: vec3<f32>) -> f32 {
    let d = max(minimum - position, max(position - maximum, vec3<f32>(0.0)));
    return dot(d, d);
}

/// Squared distance from point to triangle (Ericson, Real-Time Collision Detection).
fn mesh_sq_triangle_fast(position: vec3<f32>, v0: vec3<f32>, v1: vec3<f32>, v2: vec3<f32>) -> f32 {
    let ab = v1 - v0;
    let ac = v2 - v0;
    let ap = position - v0;

    let d1 = dot(ab, ap);
    let d2 = dot(ac, ap);
    if (d1 <= 0.0 && d2 <= 0.0) {
        return dot(position - v0, position - v0);
    }

    let bp = position - v1;
    let d3 = dot(ab, bp);
    let d4 = dot(ac, bp);
    if (d3 >= 0.0 && d4 <= d3) {
        return dot(bp, bp);
    }

    let vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0 && d1 >= 0.0 && d3 <= 0.0) {
        let v = d1 / (d1 - d3);
        return dot(position - (v0 + v * ab), position - (v0 + v * ab));
    }

    let cp = position - v2;
    let d5 = dot(ab, cp);
    let d6 = dot(ac, cp);
    if (d6 >= 0.0 && d5 <= d6) {
        return dot(cp, cp);
    }

    let vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0 && d2 >= 0.0 && d6 <= 0.0) {
        let w = d2 / (d2 - d6);
        return dot(position - (v0 + w * ac), position - (v0 + w * ac));
    }

    let va = d3 * d6 - d5 * d4;
    if (va <= 0.0 && (d4 - d3) >= 0.0 && (d5 - d6) >= 0.0) {
        let w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
        return dot(position - (v1 + w * (v2 - v1)), position - (v1 + w * (v2 - v1)));
    }

    // Inside the triangle: distance to the plane.
    let denom = 1.0 / (va + vb + vc);
    let v = vb * denom;
    let w = vc * denom;
    let nearest = v0 + ab * v + ac * w;
    return dot(position - nearest, position - nearest);
}

/// Closest point on triangle with feature classification (for sign computation).
/// Returns squared distance; outputs closest point and feature info via inout struct.
struct MeshClosestPointResult {
    sq_distance: f32,
    closest_point: vec3<f32>,
    feature_type: i32,   // 0 = face, 1 = edge, 2 = vertex
    bary_u: f32,
    bary_v: f32,
    edge_index: i32,
    vertex_index: i32,
};

fn mesh_sq_triangle_with_closest_point(position: vec3<f32>,
                                       v0: vec3<f32>,
                                       v1: vec3<f32>,
                                       v2: vec3<f32>,
                                       result: ptr<function, MeshClosestPointResult>) -> f32 {
    let epsilon = 1.0e-10;

    let e0 = v1 - v0;
    let e1 = v2 - v0;
    let v = v0 - position;

    let a = dot(e0, e0);
    let b = dot(e0, e1);
    let c = dot(e1, e1);
    let d = dot(e0, v);
    let e = dot(e1, v);

    let det = a * c - b * b;
    var s = b * e - c * d;
    var t = b * d - a * e;

    if (det < epsilon && a < epsilon && c < epsilon) {
        (*result).sq_distance = dot(v, v);
        (*result).closest_point = v0;
        (*result).feature_type = 2;
        (*result).bary_u = 0.0;
        (*result).bary_v = 0.0;
        (*result).edge_index = -1;
        (*result).vertex_index = 0;
        return (*result).sq_distance;
    }

    var feature_type = 0i;
    var edge_index = -1i;
    var vertex_index = -1i;

    if (s + t <= det) {
        if (s < 0.0) {
            if (t < 0.0) {
                // Region 4: closest to v0.
                if (d < 0.0) {
                    t = 0.0;
                    s = clamp(-d / a, 0.0, 1.0);
                    feature_type = select(1i, 2i, s == 0.0 || s == 1.0);
                    edge_index = 0i;
                    vertex_index = select(1i, 0i, s == 0.0);
                } else {
                    s = 0.0;
                    t = clamp(-e / c, 0.0, 1.0);
                    feature_type = select(1i, 2i, t == 0.0 || t == 1.0);
                    edge_index = 2i;
                    vertex_index = select(2i, 0i, t == 0.0);
                }
            } else {
                // Region 3: edge v0-v2.
                s = 0.0;
                t = clamp(-e / c, 0.0, 1.0);
                feature_type = select(1i, 2i, t == 0.0 || t == 1.0);
                edge_index = 2i;
                vertex_index = select(2i, 0i, t == 0.0);
            }
        } else if (t < 0.0) {
            // Region 5: edge v0-v1.
            t = 0.0;
            s = clamp(-d / a, 0.0, 1.0);
            feature_type = select(1i, 2i, s == 0.0 || s == 1.0);
            edge_index = 0i;
            vertex_index = select(1i, 0i, s == 0.0);
        } else {
            // Region 0: face interior.
            let inv_det = select(0.0, 1.0 / det, det > epsilon);
            s = s * inv_det;
            t = t * inv_det;
            feature_type = 0i;
        }
    } else {
        if (s < 0.0) {
            // Region 2.
            let tmp0 = b + d;
            let tmp1 = c + e;
            if (tmp1 > tmp0) {
                let numer = tmp1 - tmp0;
                let denom = a - 2.0 * b + c;
                s = clamp(numer / denom, 0.0, 1.0);
                t = 1.0 - s;
                feature_type = select(1i, 2i, s == 0.0 || s == 1.0);
                edge_index = 1i;
                vertex_index = select(1i, 2i, s == 0.0);
            } else {
                s = 0.0;
                t = clamp(-e / c, 0.0, 1.0);
                feature_type = select(1i, 2i, t == 0.0 || t == 1.0);
                edge_index = 2i;
                vertex_index = select(2i, 0i, t == 0.0);
            }
        } else if (t < 0.0) {
            // Region 6.
            let tmp0 = b + e;
            let tmp1 = a + d;
            if (tmp1 > tmp0) {
                let numer = tmp1 - tmp0;
                let denom = a - 2.0 * b + c;
                t = clamp(numer / denom, 0.0, 1.0);
                s = 1.0 - t;
                feature_type = select(1i, 2i, t == 0.0 || t == 1.0);
                edge_index = 1i;
                vertex_index = select(2i, 1i, t == 0.0);
            } else {
                t = 0.0;
                s = clamp(-d / a, 0.0, 1.0);
                feature_type = select(1i, 2i, s == 0.0 || s == 1.0);
                edge_index = 0i;
                vertex_index = select(1i, 0i, s == 0.0);
            }
        } else {
            // Region 1: edge v1-v2.
            let numer = (c + e) - (b + d);
            if (numer <= 0.0) {
                s = 0.0;
                t = 1.0;
                feature_type = 2i;
                vertex_index = 2i;
            } else {
                let denom = a - 2.0 * b + c;
                s = clamp(numer / denom, 0.0, 1.0);
                t = 1.0 - s;
                feature_type = select(1i, 2i, s == 0.0 || s == 1.0);
                edge_index = 1i;
                vertex_index = select(1i, 2i, s == 0.0);
            }
        }
    }

    let closest_point = v0 + s * e0 + t * e1;
    let diff = position - closest_point;
    let sq_dist = dot(diff, diff);

    (*result).sq_distance = sq_dist;
    (*result).closest_point = closest_point;
    (*result).feature_type = feature_type;
    (*result).bary_u = s;
    (*result).bary_v = t;
    (*result).edge_index = edge_index;
    (*result).vertex_index = vertex_index;
    return sq_dist;
}

/// Pseudo-normal sign determination at the closest point.
fn mesh_pseudo_normal(payload_base: u32,
                      result: MeshClosestPointResult,
                      face_normal: vec3<f32>,
                      idx0: u32,
                      idx1: u32,
                      idx2: u32,
                      tri_index: u32) -> vec3<f32> {
    var pseudo_normal: vec3<f32>;

    if (result.feature_type == 0i) {
        pseudo_normal = face_normal;
    } else if (result.feature_type == 2i) {
        // Vertex: angle-weighted normal of the winning vertex.
        let vertex_normals_offset = mesh_load_header_uint(payload_base, 14u);
        let vertex_normal_count = u32(mesh_load_f32(payload_base, 10u));
        var v_idx = idx0;
        if (result.vertex_index == 1i) {
            v_idx = idx1;
        } else if (result.vertex_index == 2i) {
            v_idx = idx2;
        }
        if (v_idx < vertex_normal_count) {
            pseudo_normal = mesh_load_vec3(payload_base, vertex_normals_offset + v_idx * 4u);
        } else {
            pseudo_normal = face_normal;
        }
    } else {
        // Edge: sum of the two adjacent face normals (Bærentzen & Aanæs).
        let edge_neighbors_offset = mesh_load_header_uint(payload_base, 28u);
        let neighbor_slot = edge_neighbors_offset + (tri_index * 3u + u32(result.edge_index)) * 4u;
        let neighbor = vec4<f32>(mesh_load_f32(payload_base, neighbor_slot),
                                 mesh_load_f32(payload_base, neighbor_slot + 1u),
                                 mesh_load_f32(payload_base, neighbor_slot + 2u),
                                 mesh_load_f32(payload_base, neighbor_slot + 3u));
        if (neighbor.w > 0.5) {
            pseudo_normal = face_normal + neighbor.xyz;
        } else {
            pseudo_normal = face_normal;
        }
    }

    if (dot(pseudo_normal, pseudo_normal) < 1.0e-10) {
        pseudo_normal = face_normal;
    }
    return pseudo_normal;
}

const MESH_BVH_STACK_SIZE: u32 = 64u;

/// Core BVH traversal: returns signed distance (negative inside).
fn gladius_mesh_sdf_core(payload_base: u32,
                         position: vec3<f32>) -> f32 {
    let node_count = u32(mesh_load_f32(payload_base, 8u));
    let tri_count = u32(mesh_load_f32(payload_base, 9u));
    if (node_count == 0u || tri_count == 0u) {
        return -2.0e9;
    }

    let nodes_offset = mesh_load_header_uint(payload_base, 12u);
    let triangles_offset = mesh_load_header_uint(payload_base, 13u);
    let indices_offset = mesh_load_header_uint(payload_base, 15u);

    var stack: array<u32, MESH_BVH_STACK_SIZE>;
    var stack_ptr = 0u;
    stack[stack_ptr] = 0u;
    stack_ptr = stack_ptr + 1u;

    var min_sq_dist = MESH_INVALID_DISTANCE;
    var best_tri: i32 = -1i;

    let max_iterations = node_count * 2u + 100u;
    var iterations = 0u;

    loop {
        if (stack_ptr == 0u || iterations >= max_iterations) {
            break;
        }
        iterations = iterations + 1u;
        stack_ptr = stack_ptr - 1u;
        let node_index = stack[stack_ptr];

        if (node_index >= node_count) {
            continue;
        }

        let node = mesh_load_node(payload_base, nodes_offset, node_index);
        let box_sq_dist = mesh_sq_distance_to_aabb(position, node.bbox_min, node.bbox_max);
        if (box_sq_dist >= min_sq_dist) {
            continue;
        }

        if (node.left_child == -1i) {
            // Leaf: test all triangles with the fast distance-only variant.
            let prim_end = node.prim_start + node.prim_count;
            if (node.prim_start < 0i || u32(prim_end) > tri_count) {
                continue;
            }
            var i = 0u;
            loop {
                if (i >= u32(node.prim_count)) {
                    break;
                }
                let tri_index = u32(node.prim_start) + i;
                let tri = mesh_load_triangle(payload_base, triangles_offset, tri_index);
                let sq_dist = mesh_sq_triangle_fast(position, tri.v0, tri.v1, tri.v2);
                if (sq_dist < min_sq_dist) {
                    min_sq_dist = sq_dist;
                    best_tri = i32(tri_index);
                }
                i = i + 1u;
            }
        } else {
            // Internal node: ordered traversal (near child processed first).
            let left_valid = node.left_child >= 0i && u32(node.left_child) < node_count;
            let right_valid = node.right_child >= 0i && u32(node.right_child) < node_count;
            if (left_valid && right_valid && stack_ptr < MESH_BVH_STACK_SIZE - 2u) {
                let left_node = mesh_load_node(payload_base, nodes_offset, u32(node.left_child));
                let right_node = mesh_load_node(payload_base, nodes_offset, u32(node.right_child));
                let left_dist = mesh_sq_distance_to_aabb(position, left_node.bbox_min, left_node.bbox_max);
                let right_dist = mesh_sq_distance_to_aabb(position, right_node.bbox_min, right_node.bbox_max);
                if (left_dist < right_dist) {
                    stack[stack_ptr] = u32(node.right_child);
                    stack_ptr = stack_ptr + 1u;
                    stack[stack_ptr] = u32(node.left_child);
                    stack_ptr = stack_ptr + 1u;
                } else {
                    stack[stack_ptr] = u32(node.left_child);
                    stack_ptr = stack_ptr + 1u;
                    stack[stack_ptr] = u32(node.right_child);
                    stack_ptr = stack_ptr + 1u;
                }
            } else {
                if (right_valid && stack_ptr < MESH_BVH_STACK_SIZE - 1u) {
                    stack[stack_ptr] = u32(node.right_child);
                    stack_ptr = stack_ptr + 1u;
                }
                if (left_valid && stack_ptr < MESH_BVH_STACK_SIZE) {
                    stack[stack_ptr] = u32(node.left_child);
                    stack_ptr = stack_ptr + 1u;
                }
            }
        }
    }

    if (best_tri < 0i) {
        return -3.0e9;
    }

    // Deferred sign computation for the winning triangle only.
    let best_index = u32(best_tri);
    let tri = mesh_load_triangle(payload_base, triangles_offset, best_index);

    var best_result: MeshClosestPointResult;
    _ = mesh_sq_triangle_with_closest_point(position, tri.v0, tri.v1, tri.v2, &best_result);

    let indices_base = indices_offset + best_index * 4u;
    let idx0 = u32(mesh_load_int(payload_base, indices_base));
    let idx1 = u32(mesh_load_int(payload_base, indices_base + 1u));
    let idx2 = u32(mesh_load_int(payload_base, indices_base + 2u));

    let pseudo_normal = mesh_pseudo_normal(payload_base,
                                           best_result,
                                           tri.face_normal,
                                           idx0,
                                           idx1,
                                           idx2,
                                           best_index);

    let to_query = position - best_result.closest_point;
    let sign_value = select(1.0, -1.0, dot(to_query, pseudo_normal) < 0.0);
    return sign_value * sqrt(min_sq_dist);
}

/// Signed distance to the mesh resource with the given resource id.
/// Returns a large positive value when the mesh is unavailable or empty.
fn gladiusSignedDistanceToMesh(position: vec3<f32>, resource_id: u32) -> f32 {
    let start = mesh_resource_start(resource_id);
    let count = mesh_resource_count(resource_id);
    if (count < MESH_PAYLOAD_HEADER_FLOATS) {
        return MESH_INVALID_DISTANCE;
    }
    return gladius_mesh_sdf_core(start, position);
}

/// Unsigned distance to the mesh resource with the given resource id.
fn gladiusUnsignedDistanceToMesh(position: vec3<f32>, resource_id: u32) -> f32 {
    return abs(gladiusSignedDistanceToMesh(position, resource_id));
}

fn evaluateModel(position: vec3<f32>) -> vec4<f32> {
let Input_1_pos: vec3<f32> = position;
let gladius_param_0: f32 = parameters.values[0u];
let gladius_param_1: vec3<f32> = vec3<f32>(parameters.values[1u], parameters.values[2u], parameters.values[3u]);
return vec4<f32>(gladius_param_1, gladius_param_0);
}

fn evaluateTranslucency(position: vec3<f32>) -> f32 {
    return 0.0f;
}


fn pack_rgba8(color: vec4<f32>) -> u32 {
    let rgba = vec4<u32>(round(clamp(color, vec4<f32>(0.0), vec4<f32>(1.0)) * 255.0));
    return rgba.x | (rgba.y << 8u) | (rgba.z << 16u) | (rgba.w << 24u);
}

const RF_SHOW_BUILDPLATE: u32 = 1u;
const RF_CUT_OFF_OBJECT: u32 = 2u;
const RF_SHOW_FIELD: u32 = 4u;
const RF_SHOW_STACK: u32 = 8u;
const RF_SHOW_COORDINATE_SYSTEM: u32 = 16u;
const RF_SKIP_BACKGROUND_RAYS: u32 = 32u;
const RF_FAST_SHADOW: u32 = 64u;
const RF_FAST_AO: u32 = 128u;
const RF_TILE_CULLING: u32 = 256u;
const RF_COARSE_REFINEMENT: u32 = 512u;
const RF_USE_PRECOMPUTED_SDF: u32 = 1024u;
const RF_DISABLE_ADAPTIVE_OMEGA: u32 = 16384u;
const RF_DEBUG_METRICS: u32 = 32768u;
const RF_DISABLE_SHADOWS: u32 = 65536u;
const RF_DISABLE_AO: u32 = 131072u;
const RF_ENABLE_TRANSLUCENCY: u32 = 1048576u;

/// Ray-march metric counters (see compute::FrameMetrics); written only while the
/// RF_DEBUG_METRICS rendering flag is set. Indices 0..8 mirror the struct fields.
@group(0) @binding(10)
var<storage, read_write> metrics: array<atomic<u32>>;

struct PrecomputedSdfUniforms {
    bbox_min_and_tolerance: vec4<f32>,
    bbox_max_and_valid: vec4<f32>,
    grid_dims: vec4<u32>,
};

@group(0) @binding(11)
var<uniform> precomputed_sdf_info: PrecomputedSdfUniforms;

@group(0) @binding(12)
var precomputed_sdf: texture_3d<f32>;

fn recordMetric(index: u32, value: u32) {
    if ((frame.flags_mode_reserved.x & RF_DEBUG_METRICS) == 0u || value == 0u) {
        return;
    }
    atomicAdd(&metrics[index], value);
}

struct SceneSample {
    distance: f32,
    color: vec3<f32>,
    object_type: f32,
};

fn signed_box(position: vec3<f32>, half_size: vec3<f32>) -> f32 {
    let distance = abs(position) - half_size;
    return length(max(distance, vec3<f32>(0.0))) + min(max(distance.x, max(distance.y, distance.z)), 0.0);
}

fn bounding_box_distance(position: vec3<f32>, minimum: vec3<f32>, maximum: vec3<f32>) -> f32 {
    return signed_box(position - 0.5f * (minimum + maximum), 0.5f * (maximum - minimum));
}

fn has_model_bounds() -> bool {
    return frame.flags_mode_reserved.z != 0u;
}

fn clipping_box_distance(position: vec3<f32>, slice_height: f32) -> f32 {
    let maximum_z = max(slice_height - 0.1f, frame.clipping_box_min.z);
    let maximum = vec3<f32>(frame.clipping_box_max.x,
                            frame.clipping_box_max.y,
                            maximum_z);
    return bounding_box_distance(position, frame.clipping_box_min.xyz, maximum);
}

fn signed_cylinder(position: vec3<f32>, radius: f32, height: f32) -> f32 {
    let distance = abs(vec2<f32>(length(position.xz), position.y)) - vec2<f32>(radius, height * 0.5f);
    return min(max(distance.x, distance.y), 0.0f) + length(max(distance, vec2<f32>(0.0f)));
}

fn signed_cylinder_from_to(position: vec3<f32>, start: vec3<f32>, end: vec3<f32>, radius: f32) -> f32 {
    let axis = end - start;
    let local_position = position - start;
    let axis_squared_length = dot(axis, axis);
    let projected_position = dot(local_position, axis);
    let radial_distance = length(local_position * axis_squared_length - axis * projected_position) -
                          radius * axis_squared_length;
    let axial_distance = abs(projected_position - axis_squared_length * 0.5f) - axis_squared_length * 0.5f;
    let radial_squared = radial_distance * radial_distance;
    let axial_squared = axial_distance * axial_distance * axis_squared_length;
    let distance = select(max(radial_squared, axial_squared),
                          -min(radial_squared, axial_squared),
                          max(radial_distance, axial_distance) < 0.0f);
    return sign(distance) * sqrt(abs(distance)) / axis_squared_length;
}

fn build_platform(position: vec3<f32>) -> f32 {
    let width = 400.0f;
    let depth = 400.0f;
    let height = 20.0f;
    var local_position = position - vec3<f32>(0.5f * width, 0.5f * depth, 0.0f);
    local_position.x = abs(local_position.x);
    local_position.y = abs(local_position.y);

    let position_below_build_plane = local_position - vec3<f32>(0.25f * width,
                                                                  0.25f * depth,
                                                                  -0.5f * height);
    var platform = signed_box(position_below_build_plane, vec3<f32>(0.25f * width,
                                                                      0.25f * depth,
                                                                      0.5f * height));

    let mounting_position = local_position.xzy - vec3<f32>(0.5f * width - 6.0f,
                                                            0.0f,
                                                            0.5f * depth - 18.0f);
    let mounting_hole = length(mounting_position.xz) - 4.2f;
    let lowering = signed_cylinder(mounting_position, 7.0f, 0.5f * height);
    let lowering_box = signed_box(mounting_position - vec3<f32>(7.0f, 0.0f, 0.0f),
                                  vec3<f32>(7.0f, 0.5f * height, 7.0f));
    platform = max(platform, -mounting_hole);
    platform = max(platform, -lowering);
    platform = max(platform, -lowering_box);
    return platform;
}

fn field_overlay(position: vec3<f32>, slice_height: f32) -> f32 {
    let minimum = vec3<f32>(frame.clipping_box_min.x,
                            frame.clipping_box_min.y,
                            slice_height - 1.0f);
    let maximum = vec3<f32>(frame.clipping_box_max.x,
                            frame.clipping_box_max.y,
                            slice_height);
    return bounding_box_distance(position, minimum, maximum);
}

fn stack_overlay(position: vec3<f32>, slice_height: f32) -> f32 {
    let stack_height = 2.5f;
    let stack_position = position.z - round(position.z / stack_height) * stack_height;
    let minimum = vec3<f32>(frame.clipping_box_min.x, frame.clipping_box_min.y, 0.0f);
    let maximum = vec3<f32>(frame.clipping_box_max.x, frame.clipping_box_max.y, 0.5f);
    let stack_distance = bounding_box_distance(
      vec3<f32>(position.x, position.y, stack_position), minimum, maximum);
    return max(clipping_box_distance(position, slice_height), stack_distance);
}

struct SkipBounds {
    min: vec3<f32>,
    max: vec3<f32>,
};

/// Range of a value that varies linearly between two endpoints.
fn value_range(p0: f32, p1: f32) -> vec2<f32> {
    return vec2<f32>(min(p0, p1), max(p0, p1));
}

/// Smallest absolute value inside the interval `lo..hi`.
fn interval_abs_minimum(lo: f32, hi: f32) -> f32 {
    if (lo > 0.0) {
        return lo;
    }
    if (hi < 0.0) {
        return -hi;
    }
    return 0.0;
}

/// AABB containing every surface evaluate_surface() can report: the model bounds
/// (expanded, since numerical probe bounds are not conservative), the time-slice
/// field and stack overlays, and the build plate plus coordinate axes, which exist
/// independently of the model bounds.
fn background_skip_bounds() -> SkipBounds {
    let slice_height = frame.time_slice_quality_normal.y;
    var minimum = vec3<f32>(frame.clipping_box_min.x,
                            frame.clipping_box_min.y,
                            min(frame.clipping_box_min.z, slice_height - 1.0));
    var maximum = vec3<f32>(frame.clipping_box_max.x,
                            frame.clipping_box_max.y,
                            max(frame.clipping_box_max.z, slice_height));

    // Helper geometry exists independently of the model, but only when the flags that draw it
    // are set. Keeping the build volume out of the bound otherwise lets tiles outside the
    // model skip the march. Generous compared to the analytic extents of build_platform() so
    // the mounting hardware stays covered.
    let flags = frame.flags_mode_reserved.x;
    if ((flags & (RF_SHOW_BUILDPLATE | RF_SHOW_COORDINATE_SYSTEM)) != 0u) {
        let helper_min = vec3<f32>(-2.0, -2.0, -22.0);
        let helper_max = vec3<f32>(402.0, 402.0, 402.0);
        minimum = min(minimum, helper_min);
        maximum = max(maximum, helper_max);
    }

    let margin = max(vec3<f32>(frame.vertical_scale_and_max_steps.z), vec3<f32>(1.0));
    return SkipBounds(minimum - margin, maximum + margin);
}

/// Returns the (t_min, t_max) overlap interval of the segment origin..origin + direction * max_distance
/// with background_skip_bounds(). When t_min > t_max, the ray provably misses all scene surfaces.
fn ray_bounds_interval(origin: vec3<f32>, direction: vec3<f32>, max_distance: f32) -> vec2<f32> {
    let bounds = background_skip_bounds();
    var t_min = 0.0;
    var t_max = max_distance;

    if (direction.x == 0.0) {
        if (origin.x < bounds.min.x || origin.x > bounds.max.x) {
            return vec2<f32>(1.0, 0.0);
        }
    } else {
        let inv = 1.0 / direction.x;
        let t0 = (bounds.min.x - origin.x) * inv;
        let t1 = (bounds.max.x - origin.x) * inv;
        t_min = max(t_min, min(t0, t1));
        t_max = min(t_max, max(t0, t1));
    }

    if (direction.y == 0.0) {
        if (origin.y < bounds.min.y || origin.y > bounds.max.y) {
            return vec2<f32>(1.0, 0.0);
        }
    } else {
        let inv = 1.0 / direction.y;
        let t0 = (bounds.min.y - origin.y) * inv;
        let t1 = (bounds.max.y - origin.y) * inv;
        t_min = max(t_min, min(t0, t1));
        t_max = min(t_max, max(t0, t1));
    }

    if (direction.z == 0.0) {
        if (origin.z < bounds.min.z || origin.z > bounds.max.z) {
            return vec2<f32>(1.0, 0.0);
        }
    } else {
        let inv = 1.0 / direction.z;
        let t0 = (bounds.min.z - origin.z) * inv;
        let t1 = (bounds.max.z - origin.z) * inv;
        t_min = max(t_min, min(t0, t1));
        t_max = min(t_max, max(t0, t1));
    }

    return vec2<f32>(t_min, t_max);
}

/// True when two boxes do not overlap.
fn boxes_disjoint(a: SkipBounds, b: SkipBounds) -> bool {
    return a.min.x > b.max.x || a.max.x < b.min.x ||
        a.min.y > b.max.y || a.max.y < b.min.y ||
        a.min.z > b.max.z || a.max.z < b.min.z;
}

/// Invocations per workgroup tile along x/y. Kept in sync with the
/// `@workgroup_size` declaration by `WebGPUFrameShaderComposer::applyWorkgroupShape`.
const tile_columns: u32 = 16u;
const tile_rows: u32 = 16u;

/**
 * @brief Conservative box covering every point reachable by the rays of the current tile.
 *
 * Perspective tiles share the eye and vary their direction. Orthographic tiles share a direction
 * and vary their origin. Bounding the corresponding axis intervals gives a conservative reach box.
 * Tiles may overshoot the frame edge, so the tile extent is clamped to the rendered rows.
 */
fn tile_reach_bounds(global_id: vec3<u32>, width: u32, row_count: u32) -> SkipBounds {
    let first_row = u32(frame.first_row_and_count.x);
    let height = u32(frame.up_and_height.w);

    let tile_origin_x = global_id.x - (global_id.x % tile_columns);
    let tile_origin_y = global_id.y - (global_id.y % tile_rows);
    let tile_max_x = min(tile_origin_x + tile_columns - 1u, width - 1u);
    let tile_max_y = min(tile_origin_y + tile_rows - 1u, row_count - 1u);

    let column_span = value_range(
        f32(tile_origin_x) / f32(max(width - 1u, 1u)) - 0.5f,
        f32(tile_max_x) / f32(max(width - 1u, 1u)) - 0.5f);
    let row_span = value_range(
        0.5f - f32(tile_origin_y + first_row) / f32(max(height - 1u, 1u)),
        0.5f - f32(tile_max_y + first_row) / f32(max(height - 1u, 1u)));

    let horizontal_start =
        frame.right_and_width.xyz * (column_span.x * frame.forward_and_horizontal_scale.w);
    let horizontal_end =
        frame.right_and_width.xyz * (column_span.y * frame.forward_and_horizontal_scale.w);
    let vertical_start =
        frame.up_and_height.xyz * (row_span.x * frame.vertical_scale_and_max_steps.x);
    let vertical_end =
        frame.up_and_height.xyz * (row_span.y * frame.vertical_scale_and_max_steps.x);

    let offset_min = min(horizontal_start, horizontal_end) + min(vertical_start, vertical_end);
    let offset_max = max(horizontal_start, horizontal_end) + max(vertical_start, vertical_end);
    let eye = frame.eye_and_max_distance.xyz;
    let margin = max(vec3<f32>(frame.vertical_scale_and_max_steps.z), vec3<f32>(1.0));

    if (frame.camera_projection_and_reserved.x == 1u) {
        let travel = normalize(frame.forward_and_horizontal_scale.xyz) *
            frame.eye_and_max_distance.w;
        return SkipBounds(
            eye + offset_min + min(travel, vec3<f32>(0.0)) - margin,
            eye + offset_max + max(travel, vec3<f32>(0.0)) + margin);
    }

    let direction_min = frame.forward_and_horizontal_scale.xyz + offset_min;
    let direction_max = frame.forward_and_horizontal_scale.xyz + offset_max;
    let length_min = sqrt(
        interval_abs_minimum(direction_min.x, direction_max.x) *
            interval_abs_minimum(direction_min.x, direction_max.x) +
        interval_abs_minimum(direction_min.y, direction_max.y) *
            interval_abs_minimum(direction_min.y, direction_max.y) +
        interval_abs_minimum(direction_min.z, direction_max.z) *
            interval_abs_minimum(direction_min.z, direction_max.z));

    // Points along a ray are eye + normalize(direction) * traveled with traveled <= max_distance.
    // Dividing the direction interval by the smallest possible length and multiplying by the
    // largest travel keeps the bound conservative even when the camera basis is not orthonormal.
    let scale = frame.eye_and_max_distance.w / max(length_min, 1.0e-6f);
    return SkipBounds(eye + min(direction_min * scale, vec3<f32>(0.0)) - margin,
                     eye + max(direction_max * scale, vec3<f32>(0.0)) + margin);
}

/// True when no ray of the current tile can reach any surface.
fn tile_misses_bounds(global_id: vec3<u32>, width: u32, row_count: u32) -> bool {
    return boxes_disjoint(tile_reach_bounds(global_id, width, row_count), background_skip_bounds());
}

/// Per-workgroup tile-cull decision. Every tile is bounded once by its origin invocation and
/// read back by the whole workgroup, so a surviving tile costs one interval computation
/// instead of one per ray.
var<workgroup> tile_cull_decision: u32;

/// Workgroup-uniform tile cull, decided at the tile origin and published to the tile.
/// All invocations of the workgroup must reach the store/barrier pair, so callers pass a
/// clamped position rather than returning early on out-of-frame invocations.
fn publish_tile_cull(global_id: vec3<u32>, width: u32, row_count: u32) {
    let enabled = (frame.flags_mode_reserved.x & RF_TILE_CULLING) != 0u && has_model_bounds();
    if (global_id.x % tile_columns == 0u && global_id.y % tile_rows == 0u) {
        tile_cull_decision = select(0u, 1u, enabled && tile_misses_bounds(global_id, width, row_count));
    }
    workgroupBarrier();
}

// GLADIUS_PRECOMPUTED_SDF_SAMPLE_BEGIN
fn sample_precomputed_sdf(position: vec3<f32>) -> f32 {
    let bbox_min = precomputed_sdf_info.bbox_min_and_tolerance.xyz;
    let bbox_max = precomputed_sdf_info.bbox_max_and_valid.xyz;
    let dims = precomputed_sdf_info.grid_dims.xyz;
    let span = max(bbox_max - bbox_min, vec3<f32>(1.0e-5f));
    let uvw = clamp((position - bbox_min) / span, vec3<f32>(0.0f), vec3<f32>(1.0f));
    let max_coord = vec3<i32>(dims) - vec3<i32>(1);
    let coord = uvw * vec3<f32>(max_coord);
    let i0 = clamp(vec3<i32>(floor(coord)), vec3<i32>(0), max_coord);
    let i1 = min(i0 + vec3<i32>(1), max_coord);
    let f = coord - vec3<f32>(i0);

    let c000 = textureLoad(precomputed_sdf, vec3<i32>(i0.x, i0.y, i0.z), 0).r;
    let c100 = textureLoad(precomputed_sdf, vec3<i32>(i1.x, i0.y, i0.z), 0).r;
    let c010 = textureLoad(precomputed_sdf, vec3<i32>(i0.x, i1.y, i0.z), 0).r;
    let c110 = textureLoad(precomputed_sdf, vec3<i32>(i1.x, i1.y, i0.z), 0).r;
    let c001 = textureLoad(precomputed_sdf, vec3<i32>(i0.x, i0.y, i1.z), 0).r;
    let c101 = textureLoad(precomputed_sdf, vec3<i32>(i1.x, i0.y, i1.z), 0).r;
    let c011 = textureLoad(precomputed_sdf, vec3<i32>(i0.x, i1.y, i1.z), 0).r;
    let c111 = textureLoad(precomputed_sdf, vec3<i32>(i1.x, i1.y, i1.z), 0).r;

    let c00 = mix(c000, c100, f.x);
    let c10 = mix(c010, c110, f.x);
    let c01 = mix(c001, c101, f.x);
    let c11 = mix(c011, c111, f.x);
    let c0 = mix(c00, c10, f.y);
    let c1 = mix(c01, c11, f.y);
    return mix(c0, c1, f.z);
}
// GLADIUS_PRECOMPUTED_SDF_SAMPLE_END

fn evaluate_model_cached(position: vec3<f32>) -> vec4<f32> {
    let flags = frame.flags_mode_reserved.x;
    if ((flags & RF_USE_PRECOMPUTED_SDF) != 0u &&
        (flags & (RF_SHOW_FIELD | RF_SHOW_STACK)) == 0u &&
        precomputed_sdf_info.bbox_max_and_valid.w > 0.5f) {
        let bbox_min = precomputed_sdf_info.bbox_min_and_tolerance.xyz;
        let bbox_max = precomputed_sdf_info.bbox_max_and_valid.xyz;
        let tolerance = precomputed_sdf_info.bbox_min_and_tolerance.w;
        let outside_dist = bounding_box_distance(position, bbox_min, bbox_max);
        if (outside_dist > tolerance) {
            return vec4<f32>(0.5f, 0.5f, 0.5f, outside_dist);
        }
        let cached_distance = sample_precomputed_sdf(position);
        if (abs(cached_distance) > tolerance) {
            return vec4<f32>(0.5f, 0.5f, 0.5f, cached_distance);
        }
    }
    return evaluateModel(position);
}

fn plane_grid_factor(position: vec3<f32>, spacing: f32, line_width: f32) -> f32 {
    if (spacing <= 0.0f) {
        return 0.0f;
    }
    let u = abs(fract(position / spacing + 0.5f) - 0.5f) * spacing;
    let d = min(u.x, min(u.y, u.z));
    return 1.0f - smoothstep(line_width * 0.5f, line_width * 1.5f, d);
}

fn evaluate_surface_from_model(position: vec3<f32>, model: vec4<f32>) -> SceneSample {
    var sample = SceneSample(model.w, model.xyz, 1.0f);
    let flags = frame.flags_mode_reserved.x;
    let slice_height = frame.time_slice_quality_normal.y;
    if ((flags & RF_CUT_OFF_OBJECT) != 0u && has_model_bounds()) {
        let clipping_distance = clipping_box_distance(position, slice_height);
        sample.distance = max(sample.distance, clipping_distance);
    }

    if (frame.camera_projection_and_reserved.y == 1u) {
        let plane_dist = dot(position - frame.plane_origin_and_grid_spacing.xyz,
                             frame.plane_normal_and_reserved.xyz);
        if (plane_dist > sample.distance) {
            sample.distance = plane_dist;
            if (model.w <= 0.0f) {
                let grid_spacing = frame.plane_origin_and_grid_spacing.w;
                let g = plane_grid_factor(position, max(grid_spacing, 1.0f), 0.15f);
                sample.color = mix(sample.color * 0.92f + vec3<f32>(0.08f), vec3<f32>(0.95f, 0.85f, 0.45f), g * 0.35f);
            }
        }
    }

    if ((flags & RF_SHOW_BUILDPLATE) != 0u) {
        let platform_distance = build_platform(position);
        if (platform_distance < sample.distance) {
            sample.distance = platform_distance;
            sample.color = vec3<f32>(0.1f);
            sample.object_type = 0.0f;
        }
    }

    if ((flags & RF_SHOW_FIELD) != 0u && slice_height > 0.0001f && has_model_bounds()) {
        let field_distance = field_overlay(position, slice_height);
        if (field_distance < sample.distance) {
            sample.distance = field_distance;
            sample.color = vec3<f32>(
                select(0.0f, 0.5f + 0.5f * fract(abs(model.w)), model.w < 0.0f),
                fract(abs(model.w) * 0.01f),
                fract(abs(model.w) * 0.1f));
            if (abs(model.w) < 0.05f) {
                sample.color = sample.color + vec3<f32>(abs(0.05f - model.w) * 10.0f);
            }
            sample.object_type = 3.0f;
        }
    }

    if ((flags & RF_SHOW_STACK) != 0u && slice_height > 0.0001f && has_model_bounds()) {
        let stack_distance = stack_overlay(position, slice_height);
        if (stack_distance < sample.distance) {
            sample.distance = stack_distance;
            sample.color = vec3<f32>(0.5f + model.w * 0.05f);
            sample.object_type = 3.0f;
        }
    }

    if ((flags & RF_SHOW_COORDINATE_SYSTEM) != 0u) {
        let axis_radius = 0.1f;
        let x_axis = signed_cylinder_from_to(position, vec3<f32>(0.0), vec3<f32>(400.0f, 0.0, 0.0), axis_radius);
        let y_axis = signed_cylinder_from_to(position, vec3<f32>(0.0), vec3<f32>(0.0, 400.0f, 0.0), axis_radius);
        let z_axis = signed_cylinder_from_to(position, vec3<f32>(0.0), vec3<f32>(0.0, 0.0, 400.0f), axis_radius);
        if (x_axis < sample.distance) {
            sample.distance = x_axis;
            sample.color = vec3<f32>(1.0, 0.0, 0.0);
            sample.object_type = 0.0f;
        }
        if (y_axis < sample.distance) {
            sample.distance = y_axis;
            sample.color = vec3<f32>(0.0, 1.0, 0.0);
            sample.object_type = 0.0f;
        }
        if (z_axis < sample.distance) {
            sample.distance = z_axis;
            sample.color = vec3<f32>(0.0, 0.0, 1.0);
            sample.object_type = 0.0f;
        }
    }

    return sample;
}

fn evaluate_surface(position: vec3<f32>) -> SceneSample {
    return evaluate_surface_from_model(position, evaluate_model_cached(position));
}

/// Evaluates the exact scene surface without querying the precomputed 3D SDF cache.
/// Used on surface hits and normal estimation where the sample is known to lie inside
/// the precomputed SDF tolerance band and would always fall back to evaluateModel().
fn evaluate_surface_exact(position: vec3<f32>) -> SceneSample {
    return evaluate_surface_from_model(position, evaluateModel(position));
}

/// True when the frame requests the low-quality surface-hit refinement path.
fn is_coarse_path() -> bool {
    return (frame.flags_mode_reserved.x & RF_COARSE_REFINEMENT) != 0u;
}

/// Bisect taps used to localize a surface crossing.
fn surface_refinement_taps() -> u32 {
    return select(6u, 4u, is_coarse_path());
}

fn estimate_normal(position: vec3<f32>) -> vec3<f32> {
    let epsilon = 0.0001f;
    var normal = vec3<f32>(0.0);
    for (var sample = 0u; sample < 4u; sample++) {
        let bits = vec3<u32>((sample + 3u) >> 1u, sample >> 1u, sample);
        let offset = 0.5773f * (2.0f * vec3<f32>(vec3<u32>(bits & vec3<u32>(1u))) - vec3<f32>(1.0));
        normal = normal + offset * evaluate_surface_exact(position + offset * epsilon).distance;
    }
    return normalize(normal);
}

fn calc_soft_shadow(position: vec3<f32>, direction: vec3<f32>) -> f32 {
    var maximum_distance = 25.0f;
    if (abs(direction.y) > 0.000001f) {
        let plane_distance = (300.0f - position.y) / direction.y;
        if (plane_distance > 0.0f) {
            maximum_distance = min(maximum_distance, plane_distance);
        }
    }

    let fast = (frame.flags_mode_reserved.x & RF_FAST_SHADOW) != 0u;
    let max_taps = select(32u, 10u, fast);
    let minimum_step = select(0.5f, 1.5f, fast);
    let maximum_step = select(1.0f, 3.0f, fast);
    let exit_threshold = select(0.005f, 0.02f, fast);

    var result = 20.0f;
    var distance = 0.002f;
    var taps = 0u;
    for (var step = 0u; step < max_taps; step++) {
        taps = taps + 1u;
        let sample_position = position + direction * distance;
        let sample_distance = evaluate_surface(sample_position).distance;
        result = min(result, 8.0f * sample_distance / distance);
        distance = distance + clamp(sample_distance, minimum_step, maximum_step);
        if (result < exit_threshold || distance > maximum_distance) {
            break;
        }
    }
    recordMetric(5u, taps);
    return clamp(result, 0.0f, 1.0f);
}

/// Blue noise dithering using a hash function to break up banding artifacts
fn blue_noise_dither(position: vec3<f32>) -> f32 {
    // Hash function for pseudo-random dithering
    let hash = dot(position, vec3<f32>(12.9898, 78.233, 37.719));
    let noise = fract(sin(hash) * 43758.5453);
    
    // Interleaved gradient noise for better distribution
    let screen_pos = vec2<f32>(position.x + position.z * 0.1, position.y + position.z * 0.1);
    let ig_noise = fract(52.9829189 * fract(dot(screen_pos, vec2<f32>(0.06711056, 0.00583715))));
    
    // Combine for better quality
    return mix(noise, ig_noise, 0.5) * 2.0 - 1.0; // Range [-1, 1]
}

fn calc_ambient_occlusion(position: vec3<f32>, normal: vec3<f32>) -> f32 {
    let fast = (frame.flags_mode_reserved.x & RF_FAST_AO) != 0u;
    
    // Quality settings: more taps and better distribution for high quality
    let tap_count = select(12u, 6u, fast);
    let radius = 0.15f;  // Slightly larger radius for better detail capture
    
    // Build a local coordinate system for hemisphere sampling
    var tangent = vec3<f32>(1.0f, 0.0f, 0.0f);
    if (abs(normal.x) > 0.9f) {
        tangent = vec3<f32>(0.0f, 1.0f, 0.0f);
    }
    let bitangent = normalize(cross(normal, tangent));
    let corrected_tangent = cross(bitangent, normal);
    
    // Add dithering offset to break up banding
    let dither = blue_noise_dither(position) * 0.02f;
    let dithered_position = position + normal * dither;
    
    var occlusion = 0.0f;
    var total_weight = 0.0f;
    
    // Sample along hemisphere using cosine-weighted distribution
    for (var i = 0u; i < tap_count; i++) {
        let fi = f32(i);
        let fraction = fi / f32(tap_count - 1u);
        
        // Golden angle spiral for better distribution
        let golden_angle = 2.39996f; // 137.5 degrees in radians
        let theta = fi * golden_angle;
        let phi = fraction * 0.5f; // Limit to upper hemisphere
        
        // Sample direction in local coordinates
        let sin_phi = sin(phi);
        let cos_phi = cos(phi);
        let sin_theta = sin(theta);
        let cos_theta = cos(theta);
        
        let sample_dir = normalize(
            corrected_tangent * (sin_phi * cos_theta) +
            bitangent * (sin_phi * sin_theta) +
            normal * cos_phi
        );
        
        // Multi-distance sampling for better accuracy
        let sample_distances = array<f32, 3>(0.01f, 0.05f, radius);
        var sample_occlusion = 0.0f;
        var sample_weight = 0.0f;
        
        for (var d = 0u; d < 3u; d++) {
            let distance = sample_distances[d];
            let sample_pos = dithered_position + sample_dir * distance;
            let surface_dist = evaluate_surface(sample_pos).distance;
            
            // Occlusion contribution based on how much closer the surface is
            let contribution = max(0.0f, distance - surface_dist) / distance;
            let weight = 1.0f - f32(d) / 3.0f; // Weight closer samples more
            
            sample_occlusion += contribution * weight;
            sample_weight += weight;
        }
        
        sample_occlusion /= sample_weight;
        
        // Cosine-weighted importance
        let cos_weight = max(0.0f, dot(sample_dir, normal));
        occlusion += sample_occlusion * cos_weight;
        total_weight += cos_weight;
    }
    
    occlusion /= max(total_weight, 0.001f);
    
    // Smooth falloff curve for better visual quality
    let ao_factor = 1.0f - clamp(occlusion * 2.5f, 0.0f, 1.0f);
    let smoothed = ao_factor * ao_factor * (3.0f - 2.0f * ao_factor); // Smoothstep
    
    // Add subtle temporal variation to further reduce banding
    let temporal_dither = blue_noise_dither(position + vec3<f32>(frame.time_slice_quality_normal.w * 0.001)) * 0.015f;
    let final_ao = smoothed + temporal_dither;
    
    recordMetric(6u, tap_count);
    return clamp(final_ao, 0.0f, 1.0f) * (0.5f + 0.5f * normal.y);
}

fn reflect_vector(in_vector: vec3<f32>, normal: vec3<f32>) -> vec3<f32> {
    return in_vector - 2.0f * dot(normal, in_vector) * normal;
}

fn shade_surface(position: vec3<f32>, ray_direction: vec3<f32>, base_color: vec3<f32>) -> vec3<f32> {
    let flags = frame.flags_mode_reserved.x;
    let normal = estimate_normal(position);
    let grid_distance = 5.0f;
    let grid_line_width = vec2<f32>(0.2f);
    let grid_remainder = position.xy - grid_distance * trunc(position.xy / grid_distance);
    let grid = grid_line_width - clamp(grid_remainder - grid_line_width, vec2<f32>(0.0), vec2<f32>(1.0));
    let grid_highlight = smoothstep(0.1f, 1.0f, max(grid.x, grid.y));
    var color = base_color + vec3<f32>(grid_highlight);

    let reflected = reflect_vector(ray_direction, normal);
    let occlusion = select(0.5f + 0.5f * normal.y,
                           calc_ambient_occlusion(position, normal),
                           (flags & RF_DISABLE_AO) == 0u);
    let light_direction = normalize(vec3<f32>(-0.4f, -0.7f, 1.0f));
    let half_direction = normalize(light_direction - ray_direction);
    let ambient = clamp(0.7f - 0.3f * normal.y, 0.0f, 1.0f);
    var diffuse = clamp(dot(normal, light_direction), 0.0f, 1.0f);
    let back = clamp(dot(normal, normalize(vec3<f32>(-light_direction.x, 0.0f, -light_direction.z))), 0.0f, 1.0f) *
               clamp(1.0f - position.y, 0.0f, 1.0f);
    var dominant = smoothstep(-0.2f, 0.2f, reflected.y);
    let fresnel = pow(clamp(1.0f + dot(normal, ray_direction), 0.0f, 1.0f), 2.0f);

    let shadows_enabled = (flags & RF_DISABLE_SHADOWS) == 0u &&
                          frame.flags_mode_reserved.y != 2u;
    if (shadows_enabled) {
        if (diffuse > 0.0f) {
            diffuse = diffuse * calc_soft_shadow(position, light_direction);
        }
        if (dominant > 0.0f) {
            dominant = dominant * calc_soft_shadow(position, reflected);
        }
    }

    let specular = pow(clamp(dot(normal, half_direction), 0.0f, 1.0f), 16.0f) * diffuse *
                   (0.08f + 0.92f * pow(clamp(1.0f + dot(half_direction, ray_direction), 0.0f, 1.0f), 5.0f));
    var light = vec3<f32>(0.0);
    light = light + 1.30f * diffuse * vec3<f32>(1.0);
    light = light + 0.80f * ambient * vec3<f32>(0.40f, 0.60f, 1.00f) * occlusion;
    light = light + 0.40f * dominant * vec3<f32>(0.40f, 0.60f, 1.00f) * occlusion;
    light = light + 0.50f * back * vec3<f32>(0.25f) * occlusion;
    light = light + 1.25f * fresnel * vec3<f32>(1.0) * occlusion;
    color = color * light;
    color = color + 9.0f * specular * vec3<f32>(1.0, 0.90f, 0.70f);
    return color;
}

// Translucency: the graph's scalar channel is an ISO 19307 "translucency alpha" for a
// reference thickness. Converting it to a Beer-Lambert coefficient keeps the authored
// quantity intact while letting the marcher integrate along the actual path length:
//   sigma = -ln(1 - alpha) / d0    =>    T(t) = exp(-sigma * t)
// so a slab of thickness d0 absorbs exactly the authored alpha.
fn attenuation_coefficient(position: vec3<f32>, reference_thickness: f32) -> f32 {
    let alpha = clamp(evaluateTranslucency(position), 0.0f, 0.9999f);
    return -log(1.0f - alpha) / reference_thickness;
}

fn translucency_enabled() -> bool {
    return (frame.flags_mode_reserved.x & RF_ENABLE_TRANSLUCENCY) != 0u &&
           frame.translucency_params.x > 0.0f;
}

// Optical depth accumulated while the ray travels through the solid, from the entry
// crossing at entry_distance to the far boundary. Fixed steps are used on purpose:
// sphere tracing with |distance| degenerates inside a solid because every step lands
// back on the boundary.
struct InteriorResult {
    transmittance: f32,
    exit_distance: f32,
    exited: bool,
};

fn interior_transmittance(eye: vec3<f32>,
                          ray_direction: vec3<f32>,
                          entry_distance: f32,
                          max_distance: f32) -> InteriorResult {
    let reference_thickness = max(frame.translucency_params.x, 0.001f);
    let step_size = max(frame.translucency_params.y, 0.001f);
    let max_steps = max(u32(frame.translucency_params.z), 1u);
    let transmittance_floor = clamp(frame.translucency_params.w, 0.0f, 1.0f);

    var distance = entry_distance;
    var sigma = attenuation_coefficient(eye + ray_direction * distance, reference_thickness);
    var optical_depth = 0.0f;
    var steps = 0u;
    var refinement_taps = 0u;

    for (var step = 0u; step < max_steps; step++) {
        steps = steps + 1u;
        var next_distance = distance + step_size;
        var exit_distance = next_distance;
        var exited = false;
        if (evaluateModel(eye + ray_direction * next_distance).w > 0.0f) {
            // Refine the far crossing so the final partial segment is not over-counted.
            var low = distance;
            var high = next_distance;
            for (var refinement = 0u; refinement < 5u; refinement++) {
                refinement_taps = refinement_taps + 1u;
                let middle = (low + high) * 0.5f;
                if (evaluateModel(eye + ray_direction * middle).w > 0.0f) {
                    high = middle;
                } else {
                    low = middle;
                }
            }
            next_distance = low;
            exit_distance = high;
            exited = true;
        }
        let next_sigma = attenuation_coefficient(eye + ray_direction * next_distance,
                                                 reference_thickness);
        optical_depth = optical_depth + (sigma + next_sigma) * 0.5f * (next_distance - distance);
        if (exited) {
            recordMetric(4u, refinement_taps);
            recordMetric(8u, steps);
            return InteriorResult(exp(-optical_depth), exit_distance, true);
        }
        distance = next_distance;
        sigma = next_sigma;
        if (distance > max_distance || exp(-optical_depth) < transmittance_floor) {
            break;
        }
    }
    recordMetric(4u, refinement_taps);
    recordMetric(8u, steps);
    return InteriorResult(exp(-optical_depth), distance, false);
}

struct MarchResult
{
    hit: bool,
    distance: f32,
};

/// Sphere-traces the level set from start_distance to the next surface crossing.
/// Restartable so that a translucent ray can walk through several shells.
fn march_surface(eye: vec3<f32>, ray_direction: vec3<f32>, start_distance: f32, max_distance: f32) -> MarchResult
{
    let initial_close_enough = select(0.001f, 0.01f, frame.flags_mode_reserved.y == 2u);
    let min_step_size = initial_close_enough * 0.01f;
    var traveled = max(start_distance, initial_close_enough);
    var previous_signed_distance = 3.402823466e+38f;
    var previous_absolute_distance = 3.402823466e+38f;
    var previous_delta_distance = 0.0f;
    var previous_step_size = 0.0f;
    var next_step = min_step_size;
    var near_range_factor = 1.0f;
    var omega = 1.6f;
    var consecutive_small_steps = 0u;
    var did_backtrack = false;
    var hit = false;
    var stepsTaken = 0u;
    var backtracks = 0u;
    var refinementTaps = 0u;
    var model = SceneSample(0.0f, vec3<f32>(0.0f), 1.0f);
    let max_ray_steps = u32(frame.vertical_scale_and_max_steps.y);
    for (var step = 0u; step < max_ray_steps; step++) {
        stepsTaken = stepsTaken + 1u;
        var position = eye + ray_direction * traveled;
        model = evaluate_surface(position);

        var signed_distance = model.distance;
        var absolute_distance = abs(signed_distance);
        let close_enough = initial_close_enough + traveled * 1.0e-6f;
        let adaptive_enabled = (frame.flags_mode_reserved.x & RF_DISABLE_ADAPTIVE_OMEGA) == 0u;

        let should_backtrack = adaptive_enabled && step > 0u && !did_backtrack &&
                               previous_absolute_distance + absolute_distance < previous_step_size;
        if (should_backtrack) {
            backtracks = backtracks + 1u;
            traveled = traveled - previous_step_size;
            let conservative_step = max(previous_absolute_distance, min_step_size);
            traveled = traveled + conservative_step;
            previous_step_size = conservative_step;
            did_backtrack = true;
            position = eye + ray_direction * traveled;
            model = evaluate_surface(position);
            signed_distance = model.distance;
            absolute_distance = abs(signed_distance);
            omega = 1.0f;
        } else {
            did_backtrack = false;
            if (!adaptive_enabled) {
                omega = 1.0f;
            } else if (absolute_distance > close_enough * 10.0f) {
                omega = 1.6f;
            } else {
                omega = 1.0f;
            }
        }

        if (adaptive_enabled && absolute_distance < close_enough * 10.0f) {
            consecutive_small_steps = consecutive_small_steps + 1u;
            if (consecutive_small_steps >= 5u) {
                omega = 1.0f;
            }
        } else {
            consecutive_small_steps = 0u;
        }

        let distance_sign_changed = step > 0u &&
                                    ((previous_signed_distance < 0.0f) != (signed_distance < 0.0f));
        let delta_distance = select(0.0f, signed_distance - previous_signed_distance, step > 0u);
        let slope_sign_changed = step > 1u && previous_delta_distance != 0.0f &&
                                 ((delta_distance < 0.0f) != (previous_delta_distance < 0.0f));
        let close_to_surface = absolute_distance < next_step;

        if (distance_sign_changed || slope_sign_changed || close_to_surface) {
            var last_good_distance = traveled - abs(previous_signed_distance);
            var bad_distance = traveled;
            for (var refinement = 0u; refinement < surface_refinement_taps(); refinement++) {
                refinementTaps = refinementTaps + 1u;
                let middle_distance = (last_good_distance + bad_distance) * 0.5f;
                let middle_sample = evaluate_surface(eye + ray_direction * middle_distance);
                if ((previous_signed_distance < 0.0f) != (middle_sample.distance < 0.0f))
                {
                    bad_distance = middle_distance;
                }
                else
                {
                    last_good_distance = middle_distance;
                }
            }
            // Coarse path stops bisecting after 4 taps and takes the unbiased
            // bracket midpoint instead of converging to the HQ tolerance.
            traveled = select(last_good_distance,
                              (last_good_distance + bad_distance) * 0.5f,
                              is_coarse_path());
            position = eye + ray_direction * traveled;
            model = evaluate_surface(position);
            signed_distance = model.distance;
            absolute_distance = abs(signed_distance);
            near_range_factor = 0.1f;
            omega = 1.0f;
            next_step = max(absolute_distance * near_range_factor * omega, min_step_size);
        }
        else
        {
            near_range_factor = min(near_range_factor * 1.05f, 1.0f);
            next_step = max(absolute_distance * near_range_factor * omega, min_step_size);
        }

        previous_signed_distance = signed_distance;
        previous_absolute_distance = absolute_distance;
        previous_delta_distance = delta_distance;
        previous_step_size = next_step;
        traveled = traveled + next_step;

        if (absolute_distance < close_enough) {
            traveled = traveled - signed_distance;
            hit = true;
            break;
        }
        if (traveled > max_distance) {
            break;
        }
    }
    recordMetric(1u, stepsTaken);
    recordMetric(4u, refinementTaps);
    recordMetric(7u, backtracks);
    if (!hit && stepsTaken >= max_ray_steps) {
        recordMetric(3u, 1u);
    }
    return MarchResult(hit, traveled);
}

fn shade_for_hit(eye: vec3<f32>,
                 ray_direction: vec3<f32>,
                 distance: f32,
                 hit_sample: SceneSample) -> vec3<f32>
{
    let hit_position = eye + ray_direction * distance;
    return shade_surface(hit_position, ray_direction, hit_sample.color);
}

fn evaluate_plane_distance_field(position: vec3<f32>) -> vec3<f32> {
    let sdf = evaluateModel(position).w;
    let abs_sdf = abs(sdf);
    let iso_1mm = 1.0f - smoothstep(0.03f, 0.08f, abs(fract(abs_sdf + 0.5f) - 0.5f));
    let iso_5mm = 1.0f - smoothstep(0.10f, 0.25f, abs(fract(abs_sdf * 0.2f + 0.5f) - 0.5f) * 5.0f);

    var color = vec3<f32>(0.15f, 0.17f, 0.22f);
    if (sdf < 0.0f) {
        let depth = clamp(abs_sdf * 0.08f, 0.0f, 1.0f);
        color = mix(vec3<f32>(0.15f, 0.58f, 0.88f), vec3<f32>(0.05f, 0.22f, 0.48f), depth);
    } else {
        let dist = clamp(abs_sdf * 0.04f, 0.0f, 1.0f);
        color = mix(vec3<f32>(0.42f, 0.26f, 0.16f), vec3<f32>(0.11f, 0.12f, 0.15f), dist);
    }

    color = mix(color, color * 1.35f + vec3<f32>(0.08f), iso_1mm * 0.35f);
    color = mix(color, vec3<f32>(0.90f, 0.92f, 0.96f), iso_5mm * 0.45f);

    let grid_spacing = frame.plane_origin_and_grid_spacing.w;
    if (grid_spacing > 0.0f) {
        let pixel_span = max(frame.forward_and_horizontal_scale.w / max(frame.right_and_width.w, 1.0f), 0.05f);
        let major_grid = plane_grid_factor(position, grid_spacing, pixel_span * 1.4f);
        let minor_grid = plane_grid_factor(position, max(grid_spacing * 0.2f, 1.0f), pixel_span * 0.9f);
        color = mix(color, vec3<f32>(0.65f, 0.70f, 0.78f), minor_grid * 0.18f);
        color = mix(color, vec3<f32>(0.85f, 0.90f, 0.98f), major_grid * 0.40f);
    }

    let zero_line = 1.0f - smoothstep(0.05f, 0.18f, abs_sdf);
    color = mix(color, vec3<f32>(1.0f, 0.95f, 0.35f), zero_line);
    return color;
}

@compute @workgroup_size(16, 16, 1)
fn main(@builtin(global_invocation_id) global_id: vec3<u32>) {
    let width = u32(frame.right_and_width.w);
    let height = u32(frame.up_and_height.w);
    let first_row = u32(frame.first_row_and_count.x);
    let row_count = u32(frame.first_row_and_count.y);
    // Out-of-frame invocations still take part in the workgroup tile decision below, so they
    // are filtered after it instead of returning early. Dispatch dimensions always round up
    // to the workgroup size, so a tile's origin invocation is inside the frame.
    let withinFrame = global_id.x < width && global_id.y < row_count;
    let clamped_id = vec3<u32>(min(global_id.x, max(width, 1u) - 1u),
                               min(global_id.y, max(row_count, 1u) - 1u),
                               0u);
    let source_row = global_id.y + first_row;

    let screen = vec2<f32>(
        f32(global_id.x) / f32(max(width - 1u, 1u)) - 0.5,
        0.5 - f32(source_row) / f32(max(height - 1u, 1u)));
    let eye = frame.eye_and_max_distance.xyz;
    let right_offset =
        frame.right_and_width.xyz * (screen.x * frame.forward_and_horizontal_scale.w);
    let up_offset = frame.up_and_height.xyz * (screen.y * frame.vertical_scale_and_max_steps.x);
    let is_orthographic = frame.camera_projection_and_reserved.x == 1u;
    let ray_origin = select(eye, eye + right_offset + up_offset, is_orthographic);
    let ray_direction = normalize(select(frame.forward_and_horizontal_scale.xyz,
        frame.forward_and_horizontal_scale.xyz + right_offset + up_offset,
        !is_orthographic));
    let max_distance = frame.eye_and_max_distance.w;

    let row_stride = select(width, u32(frame.first_row_and_count.z), frame.first_row_and_count.z > 0.0f);
    let output_row_offset = u32(frame.first_row_and_count.w);
    let pixel_index = (global_id.y + output_row_offset) * row_stride + global_id.x;
    let background = vec3<f32>(0.1f);

    // Whole-tile variant first: one conservative box test rejects every ray of the workgroup
    // tile before any per-ray work happens. It has to precede the per-ray test below, whose
    // reach box is a subset of the tile box, otherwise it can never fire.
    publish_tile_cull(clamped_id, width, row_count);
    // Read under uniform control flow: the out-of-frame filter below is not uniform.
    let tileCulled = workgroupUniformLoad(&tile_cull_decision) != 0u;
    if (!withinFrame) {
        return;
    }
    recordMetric(0u, 1u);

    if (frame.camera_projection_and_reserved.y == 2u) {
        let plane_pos = frame.plane_origin_and_grid_spacing.xyz + right_offset + up_offset;
        output_pixels[pixel_index] = pack_rgba8(vec4<f32>(evaluate_plane_distance_field(plane_pos), 1.0));
        return;
    }

    if (tileCulled) {
        output_pixels[pixel_index] = pack_rgba8(vec4<f32>(background, 1.0));
        recordMetric(9u, 1u);
        if (clamped_id.x % tile_columns == 0u && clamped_id.y % tile_rows == 0u) {
            recordMetric(10u, 1u);
        }
        return;
    }

    // Rays that provably stay outside the scene AABB cannot hit anything: both the
    // plain and the translucent miss path end on the plain background colour.
    // For rays that intersect the AABB, clamp the march start/end to the conservative
    // entry/exit interval so empty space before the scene is skipped in zero steps.
    var march_start = 0.0f;
    var march_end = max_distance;
    if ((frame.flags_mode_reserved.x & RF_SKIP_BACKGROUND_RAYS) != 0u && has_model_bounds()) {
        let bounds_interval = ray_bounds_interval(ray_origin, ray_direction, max_distance);
        if (bounds_interval.x > bounds_interval.y) {
            output_pixels[pixel_index] = pack_rgba8(vec4<f32>(background, 1.0));
            recordMetric(9u, 1u);
            return;
        }
        march_start = max(bounds_interval.x - 0.5f, 0.0f);
        march_end = min(max_distance, bounds_interval.y + 0.5f);
    }

    if (!translucency_enabled()) {
        let march = march_surface(ray_origin, ray_direction, march_start, march_end);
        if (!march.hit) {
            output_pixels[pixel_index] = pack_rgba8(vec4<f32>(background, 1.0));
            return;
        }
        recordMetric(2u, 1u);
        let hit_sample = evaluate_surface_exact(ray_origin + ray_direction * march.distance);
        let shaded = shade_for_hit(ray_origin, ray_direction, march.distance, hit_sample);
        let fog = 1.0f - exp(-1.0e-10f * march.distance * march.distance * march.distance);
        output_pixels[pixel_index] = pack_rgba8(vec4<f32>(mix(shaded, background, fog), 1.0));
        return;
    }

    // Front-to-back accumulation: every surface is shaded and attenuated by the
    // optical depth travelled inside the solid before reaching it.
    let max_surfaces = select(3u, frame.flags_mode_reserved.w, frame.flags_mode_reserved.w > 0u);
    let transmittance_floor = clamp(frame.translucency_params.w, 0.0f, 1.0f);
    var transmittance = 1.0f;
    var accumulated = vec3<f32>(0.0f);
    var distance = march_start;
    for (var surface = 0u; surface < max_surfaces; surface++) {
        let march = march_surface(ray_origin, ray_direction, distance, march_end);
        if (!march.hit) {
            accumulated = accumulated + transmittance * background;
            break;
        }
        recordMetric(2u, 1u);
        let hit_sample = evaluate_surface_exact(ray_origin + ray_direction * march.distance);
        let shaded = shade_for_hit(ray_origin, ray_direction, march.distance, hit_sample);
        let fog = 1.0f - exp(-1.0e-10f * march.distance * march.distance * march.distance);
        accumulated = accumulated + transmittance * mix(shaded, background, fog);
        // The build plate and helper geometry are solid terminal surfaces, not model volume.
        if (hit_sample.object_type != 1.0f) {
            break;
        }
        let interior = interior_transmittance(ray_origin, ray_direction, march.distance, max_distance);
        transmittance = transmittance * interior.transmittance;
        if (!interior.exited || transmittance < transmittance_floor) {
            break;
        }
        distance = interior.exit_distance;
    }
    output_pixels[pixel_index] = pack_rgba8(vec4<f32>(accumulated, 1.0));
}