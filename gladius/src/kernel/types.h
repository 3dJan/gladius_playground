#ifndef __OPENCL_VERSION__
#define COMPILING_FOR_HOST
#include <float.h>
#include <iterator>
#include <algorithm>
#endif

#ifdef COMPILING_FOR_HOST
#include "../ComputeTypes.h"
typedef cl_float8 float8;
typedef cl_float4 float4;
typedef cl_float2 float2;
#endif

#ifndef _TYPES_H
#define _TYPES_H

/// Edge length of the default build plate. Every scale-derived effect in the kernels is anchored
/// to this value instead of an absolute millimetre count, so the look survives a scene rescale.
/// Mirrored by BUILD_PLATE_SPAN_MM in src/webgpu/shaders/frame_compute.wgsl.
#define BUILD_PLATE_SPAN_MM 400.0f

enum PrimitiveType
{
    SDF_OUTER_POLYGON,
    SDF_INNER_POLYGON,
    SDF_BEAMS,
    SDF_MESH_TRIANGLES,
    SDF_MESH_KD_ROOT_NODE,
    SDF_MESH_KD_NODE,
    SDF_LINES,
    SDF_VDB,
    SDF_VDB_BINARY,
    SDF_VDB_FACE_INDICES,
    SDF_VDB_GRAYSCALE_8BIT,
    SDF_IMAGESTACK,
    SDF_BEAM_LATTICE,             // Beam lattice root node (BVH acceleration)
    SDF_BEAM,                     // Individual beam primitive
    SDF_BALL,                     // Ball at beam vertex
    SDF_BEAM_BVH_NODE,            // BVH internal node for beams
    SDF_PRIMITIVE_INDICES,        // Primitive indices mapping for BVH traversal
    SDF_BEAM_LATTICE_VOXEL_INDEX, // Voxel grid with primitive indices
    SDF_BEAM_LATTICE_VOXEL_TYPE,  // Voxel grid with primitive types (optional)

    // Spatial mesh SDF (BVH-accelerated mesh with pseudo-normal sign)
    SDF_SPATIAL_MESH_ROOT,        // Root node with bounding box and buffer offsets
    SDF_SPATIAL_MESH_NODES,       // BVH node buffer (MeshBVHNode array)
    SDF_SPATIAL_MESH_TRIS,        // Triangle buffer (MeshTriangle array)
    SDF_SPATIAL_MESH_NORMALS,     // Vertex normal buffer (MeshVertexNormal array)
};

enum ApproximationMode
{
    AM_FULL_MODEL = (1u << 0),
    AM_HYBRID = (1u << 1),
    AM_ONLY_PRECOMPSDF = (1u << 2),
    AM_DISABLE_INTERPOLATION = (1u << 3),
    AM_USE_DISTANCE_INIT = (1u << 4)  // Use low-res distance buffer to initialize HQ ray start
};

enum RenderingFlags
{
    RF_SHOW_BUILDPLATE = (1u << 0),
    RF_CUT_OFF_OBJECT = (1u << 1),
    RF_SHOW_FIELD = (1u << 2),
    RF_SHOW_STACK = (1u << 3),
    RF_SHOW_COORDINATE_SYSTEM = (1u << 4),
    RF_SHOW_FINE_GRID = (1u << 11), // Overlay the fine grid on rendered surfaces
    RF_SKIP_BACKGROUND_RAYS = (1u << 5),  // Skip marching for rays provably missing scene bounds
    RF_FAST_SHADOW = (1u << 6),  // Coarse soft-shadow march (fewer taps) for low-quality paths
    RF_FAST_AO = (1u << 7),  // 4-tap ambient occlusion instead of 8-tap for low-quality paths
    RF_TILE_CULLING = (1u << 8),  // Skip whole workgroup tiles whose frustum box provably misses scene bounds
    RF_COARSE_REFINEMENT = (1u << 9),  // 4-tap surface hit refinement ending at the bracket midpoint, for low-quality paths
    RF_USE_PRECOMPUTED_SDF = (1u << 10),  // Use prebaked 3D SDF empty-space skipping when available (WebGPU AM_HYBRID)
    RF_DISABLE_ADAPTIVE_OMEGA = (1u << 14),  // Disable adaptive ω for A/B testing (SC-002)
    RF_DEBUG_METRICS = (1u << 15),  // Enable debug metrics collection (dev builds)
    RF_DISABLE_SHADOWS = (1u << 16),  // Skip soft-shadow computation (low-res preview)
    RF_DISABLE_AO = (1u << 17),  // Skip ambient occlusion computation (low-res preview)
    RF_DISABLE_MESH_EARLY_EXIT = (1u << 18)  // Force exact mesh SDF (ignore raymarcher hint)
    ,
    RF_USE_MESH_FWN = (1u << 19)  // Evaluate mesh SDF via Fast Winding Number (Barill et al. 2018)
    ,
    /// March through the solid and accumulate Beer-Lambert attenuation from the graph's
    /// translucency channel. Only the high-quality paths honour it; preview stays opaque.
    RF_ENABLE_TRANSLUCENCY = (1u << 20)
};

enum SamplingFilter
{
    SF_NEAREST = 0,
    SF_LINEAR = 1
};

enum TextureTileStyle
{
    TTS_REPEAT = 0,
    TTS_MIRROR = 1,
    TTS_CLAMP = 2,
    TTS_NONE = 3
};

#ifndef COMPILING_FOR_HOST
struct BoundingBox
{
    float4 min;
    float4 max;
};
#endif

#ifdef COMPILING_FOR_HOST
struct BoundingBox
{
    BoundingBox()
        : min{{FLT_MAX, FLT_MAX, FLT_MAX, FLT_MAX}}
        , max{{-FLT_MAX, -FLT_MAX, -FLT_MAX, -FLT_MAX}} {};

    BoundingBox(float4 min, float4 max)
        : min{min}
        , max{max} {};

    float4 min;
    float4 max;
};
#endif

struct PrimitiveMeta
{
    float4 center;
    int start; // left for kd-Node
    int end;   // right for kde-Node
    float scaling;
    enum PrimitiveType primitiveType;
    struct BoundingBox boundingBox;
    float4 approximationTop;
    float4 approximationBottom;
};

typedef float PrimitiveData;

// Beam data structure for lattice beams (shared between host and OpenCL)
struct BeamData
{
    float4 startPos;   // Start position (w component unused)
    float4 endPos;     // End position (w component unused)
    float startRadius; // Radius at start
    float endRadius;   // Radius at end
    int startCapStyle; // Cap style: 0=hemisphere, 1=sphere, 2=butt
    int endCapStyle;   // Cap style for end
    int materialId;    // Material/property ID
    int padding;       // Alignment padding
};

// Ball data structure for beam lattice nodes (shared between host and OpenCL)
struct BallData
{
    float4 positionRadius; // xyz = position, w = radius
};

// BVH node structure for beam lattice spatial acceleration (shared between host and OpenCL)
struct BeamBVHNode
{
    float4 boundingBoxMin;
    float4 boundingBoxMax;
    int leftChild;      // Index to left child (-1 if leaf)
    int rightChild;     // Index to right child (-1 if leaf)
    int primitiveStart; // First primitive index (for leaves)
    int primitiveCount; // Number of primitives (for leaves)
    int depth;          // Node depth for debugging
    int padding[3];     // Alignment
};

struct RenderingSettings // Note that the alignment has to be considered
{
    float time_s;
    float z_mm;

    int flags; // see enum RenderingFlags
    enum ApproximationMode approximation;

    float quality;
    float weightDistToNb;
    float weightMidPoint;
    float normalOffset;

    /// Squared early-exit distance hint for mesh SDF queries.
    /// When > 0, BVH traversal in spatialMeshSDFWithEarlyExit() can terminate as soon as
    /// it has found a triangle within sqrt(earlyExitDistanceSq) of the query point.
    /// The returned distance is then a safe lower bound (sphere-trace safe). Set to 0
    /// to find the exact minimum distance. The raymarcher updates this each step from
    /// the previous SDF reading, allowing far queries to skip most of the BVH.
    float earlyExitDistanceSq;

    /// Morphological inflation (in mm) subtracted from every mesh SDF reading before it
    /// participates in CSG. Closes pinholes/cracks up to ~2× this value at the cost of
    /// rounding sharp features. 0 disables inflation. Configured via MeshSdfSettings.
    float meshInflationDistance;

    /// Barnes-Hut acceptance threshold for the Fast-Winding-Number method.
    /// A BVH subtree is approximated by its dipole when the query distance to the
    /// area-weighted centroid exceeds @c meshFwnBeta times the subtree's bounding
    /// radius. Higher values are more accurate, lower values are faster. Typical
    /// range: 1.5 – 4.0. Default 2.0 (Barill et al. 2018, §4.1).
    float meshFwnBeta;

    /// Far-field skip factor for the Fast-Winding-Number method. Multiplied
    /// with the mesh's bbox half-diagonal to obtain the unsigned-distance
    /// threshold beyond which the cheap closest-point sign is trusted and the
    /// expensive winding traversal is skipped. 0 disables the skip (always
    /// run winding — exact). 0.5 is a safe default.
    float meshFwnFarFieldFactor;

    /// Beer-Lambert reference thickness (mm) the authored translucency alpha refers to.
    /// Turns the ISO 19307 alpha into a volumetric coefficient:
    /// sigma = -ln(1 - alpha) / translucencyReferenceThicknessMm.
    /// Must be > 0 for RF_ENABLE_TRANSLUCENCY to have any effect.
    float translucencyReferenceThicknessMm;

    /// Step size (mm) used while a ray travels through the solid. Fixed stepping is
    /// required because sphere tracing with |SDF| degenerates inside a solid.
    float translucencyInteriorStepSize;

    /// Upper bound on interior steps per shell, guarding against unbounded solids.
    float translucencyMaxInteriorSteps;

    /// Front-to-back accumulation stops once the remaining transmittance drops below this.
    float translucencyFloor;

    /// Upper bound on shaded surfaces per ray while translucency is active.
    float translucencyMaxSurfaces;

    /// Upper bound on primary-ray march steps. Guards against unbounded solids and grazing
    /// rays, but must stay high enough that deep or near-tangent rays still converge.
    float rayMarchMaxSteps;

    /// Step budget for interactive preview dispatches. Preview paths copy the settings and
    /// replace @c rayMarchMaxSteps with this value before dispatching, so it never reaches the
    /// marcher as-is. <= 0 selects a derived fraction of @c rayMarchMaxSteps.
    float rayMarchPreviewMaxSteps;

    /// Distance (mm) a primary ray may travel before it is given up on. Rays leaving the
    /// build volume without hitting anything stop here instead of marching to infinity.
    float rayMarchMaxTravelDistance;

    /// Offset (mm) of the innermost ambient-occlusion tap from the surface. 0 disables nothing;
    /// it merely lets a caller sample right at the surface.
    float aoStartDistance;

    /// Distance (mm) between consecutive ambient-occlusion taps. Wider spacing reaches further
    /// into concavities but makes the discrete tap radii more visible as contour bands.
    float aoTapSpacing;

    /// Occlusion-to-darkening multiplier for the ambient-occlusion term. 0 removes the effect.
    float aoIntensity;

    /// Number of ambient-occlusion taps. Baked into the kernel as a fixed loop bound, so the
    /// host clamps this to the supported ladder before dispatching.
    float aoTapCount;

    /// Penumbra softness w (mm) of the adaptive soft-shadow marcher (iq/rmshadows): divides the
    /// closest-approach ratio so larger values widen the shadow transition.
    float shadowSoftness;

    /// Soft-shadow march result below which the marcher stops early: the point is fully shadowed,
    /// so further taps cannot change the outcome.
    float shadowExitThreshold;

    /// Number of soft-shadow taps. Baked into the kernel as a fixed loop bound, so the host
    /// clamps this to the supported ladder before dispatching.
    float shadowTapCount;

    /// Thickness (mm) of the slab that carries the distance-field colouring.
    float fieldSliceThickness;

    /// Vertical repeat distance (mm) of the repeated print-stack ghosts.
    float fieldStackHeight;

    /// Thickness (mm) of one print-stack ghost slab.
    float fieldStackThickness;
};

#ifdef COMPILING_FOR_HOST
// Lock down the host/device layout: every member is 4 bytes and tightly packed,
// so any future field additions in this struct must be mirrored in every OpenCL
// translation unit that declares the same struct (see kernel/sdf.cl and friends).
static_assert(sizeof(RenderingSettings) == 30 * sizeof(float),
              "RenderingSettings layout drift: update kernel-side declarations and bump this assert.");
#endif

struct DistanceColor
{
    float signedDistance;
    float type;
    float4 color;
};

struct LineDistance
{
    float distance;
    float2 normal;
};

struct RayCastResult
{
    float traveledDistance;
    float hit;
    float edge;
    float type;
    float4 color;
    int stepCount;  ///< Number of ray march steps (for debug metrics)
};

/// Per-frame rendering metrics for debug instrumentation (FR-014)
/// Storage: GPU buffer for atomic updates; read back to host after frame completion
struct RayMarchMetrics
{
    unsigned int totalRays;      ///< Total rays cast this frame
    unsigned int totalSteps;     ///< Sum of steps across all rays
    unsigned int cacheHits;      ///< Number of times cachedSdf() returned early
    unsigned int nonConverged;   ///< Rays that hit maxRaySteps without hitting surface
};

struct Command
{
#ifdef COMPILING_FOR_HOST
    Command()
        : type(0)
        , id(0)
        , placeholder0(0)
        , placeholder1(0)
    {
        std::fill(std::begin(args), std::begin(args) + 16, 0);
        std::fill(std::begin(output), std::begin(output) + 16, 0);
    }
#endif
    int type;
    int id;
    int placeholder0;
    int placeholder1;

    int args[32];
    int output[32];
};

enum CommandType
{
    CT_END = 0,
    CT_CONSTANT_SCALAR,
    CT_CONSTANT_VECTOR,
    CT_CONSTANT_MATRIX,
    CT_COMPOSE_VECTOR,
    CT_COMPOSE_VECTOR_FROM_SCALAR,
    CT_COMPOSE_MATRIX,
    CT_COMPOSE_MATRIX_FROM_COLUMNS,
    CT_COMPOSE_MATRIX_FROM_ROWS,
    CT_DECOMPOSE_MATRIX,
    CT_DECOMPOSE_VECTOR,
    CT_ADDITION_SCALAR,
    CT_ADDITION_VECTOR,
    CT_ADDITION_MATRIX,
    CT_MULTIPLICATION_SCALAR,
    CT_MULTIPLICATION_VECTOR,
    CT_MULTIPLICATION_MATRIX,
    CT_SUBTRACTION_SCALAR,
    CT_SUBTRACTION_VECTOR,
    CT_SUBTRACTION_MATRIX,
    CT_DIVISION_SCALAR,
    CT_DIVISION_VECTOR,
    CT_DIVISION_MATRIX,
    CT_DOT_PRODUCT,
    CT_CROSS_PRODUCT,
    CT_MATRIX_VECTOR_MULTIPLICATION,
    CT_TRANSPOSE,
    CT_INVERSE,
    CT_SINE_SCALAR,
    CT_SINE_VECTOR,
    CT_SINE_MATRIX,
    CT_COSINE_SCALAR,
    CT_COSINE_VECTOR,
    CT_COSINE_MATRIX,
    CT_SINH_SCALAR,
    CT_SINH_VECTOR,
    CT_SINH_MATRIX,
    CT_COSH_SCALAR,
    CT_COSH_VECTOR,
    CT_COSH_MATRIX,
    CT_TANH_SCALAR,
    CT_TANH_VECTOR,
    CT_TANH_MATRIX,
    CT_TANGENT_SCALAR,
    CT_TANGENT_VECTOR,
    CT_TANGENT_MATRIX,
    CT_ARC_SIN_SCALAR,
    CT_ARC_SIN_VECTOR,
    CT_ARC_SIN_MATRIX,
    CT_ARC_COS_SCALAR,
    CT_ARC_COS_VECTOR,
    CT_ARC_COS_MATRIX,
    CT_ARC_TAN_SCALAR,
    CT_ARC_TAN_VECTOR,
    CT_ARC_TAN_MATRIX,
    CT_ARC_TAN2_SCALAR,
    CT_ARC_TAN2_VECTOR,
    CT_ARC_TAN2_MATRIX,
    CT_MIN_SCALAR,
    CT_MIN_VECTOR,
    CT_MIN_MATRIX,
    CT_MAX_SCALAR,
    CT_MAX_VECTOR,
    CT_MAX_MATRIX,
    CT_ABS_SCALAR,
    CT_ABS_VECTOR,
    CT_ABS_MATRIX,
    CT_SQRT_SCALAR,
    CT_SQRT_VECTOR,
    CT_SQRT_MATRIX,
    CT_FMOD_SCALAR,
    CT_FMOD_VECTOR,
    CT_FMOD_MATRIX,
    CT_MOD_SCALAR,
    CT_MOD_VECTOR,
    CT_MOD_MATRIX,
    CT_POW_SCALAR,
    CT_POW_VECTOR,
    CT_POW_MATRIX,
    CT_EXP_SCALAR,
    CT_EXP_VECTOR,
    CT_EXP_MATRIX,
    CT_LOG_SCALAR,
    CT_LOG_VECTOR,
    CT_LOG_MATRIX,
    CT_LOG2_SCALAR,
    CT_LOG2_VECTOR,
    CT_LOG2_MATRIX,
    CT_LOG10_SCALAR,
    CT_LOG10_VECTOR,
    CT_LOG10_MATRIX,
    CT_SELECT_SCALAR,
    CT_SELECT_VECTOR,
    CT_SELECT_MATRIX,
    CT_CLAMP_SCALAR,
    CT_CLAMP_VECTOR,
    CT_CLAMP_MATRIX,
    CT_ROUND_SCALAR,
    CT_ROUND_VECTOR,
    CT_ROUND_MATRIX,
    CT_CEIL_SCALAR,
    CT_CEIL_VECTOR,
    CT_CEIL_MATRIX,
    CT_FLOOR_SCALAR,
    CT_FLOOR_VECTOR,
    CT_FLOOR_MATRIX,
    CT_SIGN_SCALAR,
    CT_SIGN_VECTOR,
    CT_SIGN_MATRIX,
    CT_FRACT_SCALAR,
    CT_FRACT_VECTOR,
    CT_FRACT_MATRIX,
    CT_SIGNED_DISTANCE_TO_MESH,
    CT_UNSIGNED_DISTANCE_TO_MESH,
    CT_LENGTH,
    CT_RESOURCE,
    CT_TRANSFORMATION,
    CT_LABEL,
    CT_MIX_SCALAR,
    CT_MIX_VECTOR,
    CT_MIX_MATRIX,
    CT_VECTOR_FROM_SCALAR,
    CT_IMAGE_SAMPLER,
    CT_BOX_MIN_MAX
};

#endif
