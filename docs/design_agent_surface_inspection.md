# Design Agent surface inspection and CPU evaluator contract

This document records the accepted evaluator signatures, intentional backend
differences, and verification entry points for the Design Agent viewport
comments and read-only surface inspection tools.

## Scope

- Desktop target: ImGui **Preview** **Pick / Comment**, **Model Editor**
  hover previews and **Coordinate Probe**, and the native tools
  `inspect_surface_point`, `measure_wall_thickness` and `scan_wall_thickness`.
- CPU reference: `gladius::nodes::InstrumentedCpuVisitor` with detached resource
  snapshots. Evaluation after preparation is allocation-free.
- GPU comparison targets:
  - OpenCL: the emitter used by the compute renderer (`ToOCLVisitor` and
    `ToCommandStreamVisitor`).
  - WebGPU: the WGSL emitter (`ToWgslVisitor`).

Browser build paths must keep compiling. Browser feature parity is not a
release requirement.

## Value and error contract

- Coordinates, distances, thickness and tool outputs are in millimetres.
- A missing resource, cyclic graph, invalid port dimension, unsupported node
  or unsupported backend signature throws `std::invalid_argument` while the
  evaluator is prepared. It is not deferred to a silent zero value.
- A non-finite point or non-finite shape output produces a non-finite field.
  The tool result reports `non_finite_field` and the evaluator gradient is
  unavailable.
- A geometric gradient is reported only where the field is differentiable by the
  documented branch. Undefined normals (degenerate triangles, mesh seams,
  voxel boundaries, singular matrices, zero-length directions, nearest-neighbour
  cell boundaries and sign ambiguities) return no gradient rather than an
  invented one.
- `evaluateTrace` keeps the forward field and the diagnostic attribution
  separate. Changing the attribution seam band does not change the geometric
  normal.
- Cross-section PNGs are local preview data. Picking, hovering, staging and
  previewing never submit an agent message; only the explicit Send button does.
- Privacy settings can make a submission text-only. The context and PNG status
  remain visible in the composer.

## Accepted node and port signatures

The concrete OpenCL visitor defines the accepted graph/port signatures. The CPU
evaluator preserves the same types. The table groups nodes by their accepted
port types; `f32`, `vec3`, `mat4` and resource handles are the only evaluator
value types.

| Node / family | Accepted signature | OpenCL behavior | WebGPU behavior | CPU reference behavior |
| --- | --- | --- | --- | --- |
| Begin / End / `FunctionCall` / `FunctionGradient` | typed function arguments and outputs; shape `f32`, color `vec3`, optional translucency `f32` | Calls are lowered recursively. `FunctionGradient` samples its selected function. | Same, with its own WGSL call lowering. | Resolves the call graph once, preserves per-call instances, and computes shape-rooted adjoints. |
| ConstantScalar / ConstantVector / ConstantMatrix | `f32`, `vec3`, `mat4` | Emits constants in flat column-major layout. | Emits WGSL constants; matrices are column-major `mat4x4<f32>`. | Stores typed slots; matrices expand to 16 components. |
| ComposeVector / DecomposeVector | `vec3 -> (f32, f32, f32)` and inverse | Emits vector construction/extraction. | Emits `.x`, `.y`, `.z`. | Component mapping is identical. |
| ComposeMatrix / ComposeMatrixFromColumns / ComposeMatrixFromRows / DecomposeMatrix / Transpose | `mat4` | Uses `float16` column-major layout. | Uses `mat4x4<f32>` and swaps rows/columns as required by WGSL's constructor layout. | Mirrors the backend-specific row/column mapping. |
| VectorFromScalar | `f32 -> vec3` | Repeats the scalar three times. | Repeats the scalar three times. | Repeats the scalar three times. |
| Addition / Subtraction / Division | `f32`, `vec3`, `mat4` | Component-wise for all three types. | Component-wise; matrix arithmetic is algebraic where the operator is matrix multiplication only. | Element-wise component operations. |
| Multiplication | `f32`, `vec3`, `mat4` | `f32` and `vec3` multiply normally; matrix multiplication is component-wise `float16`. | `f32` and `vec3` multiply normally; matrix multiplication is algebraic `mat4x4` multiplication. | Uses OpenCL component-wise semantics for the OpenCL backend and WGSL algebraic semantics for the WebGPU backend. |
| Min / Max / Abs / Sqrt / Sine / Cosine / Tangent / ArcSin / ArcCos / ArcTan / SinH / CosH / TanH / Exp / Log / Log2 / Log10 / Round / Ceil / Floor / Sign / Fract | `f32`, `vec3`, `mat4` where the backend defines the type | Calls the OpenCL built-in on `float`, `float3` or `float16`. `Round` is ties-away-from-zero; `Fract` is clamped below one. | Lowers component-wise to WGSL built-ins for matrices; `Round` is ties-to-even; `Fract` is `x - floor(x)`. `ArcSin` uses `atan2(x, sqrt(1 - x*x))` and `ArcCos` uses `atan2(sqrt(1 - x*x), x)` so results do not depend on a driver's lower-accuracy built-in. | Mirrors the selected backend, including the OpenCL/WGSL differences in `Round`, `Fract`, `Fmod` and matrix multiplication. |
| Pow | scalar `f32` only | `pow(base, exponent)`. | `pow(base, exponent)`. | `std::pow`; the node has a scalar output even though dead vector command definitions exist. |
| Fmod / Mod | `f32`, `vec3`, `mat4` | `fmod(a, b)` / `glsl_modNf(a, b)`; `Fmod` truncates toward zero and `Mod` floors. | Component-wise `a - b * trunc(a / b)` / `a - b * floor(a / b)`. | Same respective formulas. Streamed OpenCL `GETPARAM` expansions must be parenthesized to preserve operand precedence. |
| Mix | `f32`, `vec3`, `mat4` | `mix(a, b, ratio)`. | Component-wise `mix(a, b, ratio)`. | `a + (b - a) * ratio`. |
| Clamp | `f32`, `vec3`, `mat4` | `clamp(a, min, max)`. | Component-wise `clamp`. | `fmin(fmax(a, min), max)`. |
| Select | `f32`, `vec3`, `mat4` | `a < b ? c : d`. | Component-wise `select(d, c, a < b)`. | `a < b ? c : d`. |
| DotProduct | `vec3 -> f32` | Dot product. | Dot product. | Sum of component products. |
| CrossProduct | `vec3 -> vec3` | Cross product. | Cross product. | Cross product. |
| Length | `vec3 -> f32` | `length(a)`. | `length(a)`. | Square root of the squared norm. |
| BoxMinMax | `vec3` position, `vec3` min, `vec3` max -> `f32` | Box SDF. | Box SDF. | Same interior/exterior construction. |
| Transformation / MatrixVectorMultiplication | `mat4` and `vec3 -> vec3` | Affine transform using the OpenCL matrix layout. | Affine transform using the WGSL matrix layout. | Uses backend-specific matrix indexing. |
| Inverse | `mat4 -> mat4` (OpenCL only) | 4x4 adjugate/determinant; singular inputs produce non-finite results and unavailable gradients. | Not supported; graph compilation raises an explicit error. | OpenCL adjugate/determinant; rejects the WebGPU backend explicitly. |
| ImageSampler | resource handle, `vec3` UVW -> `vec3` color and `f32` alpha | Filter `SF_NEAREST`/`SF_LINEAR`; tile `TTS_REPEAT`/`TTS_MIRROR`/`TTS_CLAMP`; OpenCL VDB images interpolate a scalar and broadcast it to RGBA. | Uses a dense image stack; rejects a VDB-only image unless a dense stack exists. | Mirrors both resource forms and the OpenCL VDB broadcast. |
| SignedDistanceToMesh / UnsignedDistanceToMesh | resource handle, `vec3` position -> `f32` | PureBVH, VoxelAccelerated, FastWindingNumber, or NanoVDB. Inflation is applied after the mesh field. | BVH mesh path; no mesh inflation. | Mirrors the active OpenCL mode or the WebGPU BVH mode. |
| SignedDistanceToBeamLattice | resource handle, `vec3` position -> `f32` | Beam BVH or voxel-accelerated beam lattice. | Beam BVH. | Mirrors both acceleration modes; OpenCL applies its voxel inflation/unsigned rules. |
| NormalizeDistanceField | sampled function gradient output `vec3`/`f32` | Evaluates the selected function through the sampled-gradient lowering. | Same lowering in WGSL. | Evaluates the same central-difference stencil with a minimum step of `1e-8`. |

### Backend-specific notes

- OpenCL `Round` is ties away from zero. WGSL `round` is ties to even. The
  CPU evaluator uses `std::round` for OpenCL and the equivalent ties-to-even
  result for WebGPU.
- OpenCL matrix multiplication is component-wise; WGSL matrix multiplication
  is the algebraic product. The CPU reference uses the selected backend's
  semantics.
- `Pow` is scalar-only in accepted graph and command-stream signatures.
- OpenCL `Inverse` is accepted; WebGPU `Inverse` is rejected.
- OpenCL VDB image sampling is trilinear scalar broadcast to RGBA. WebGPU
  requires dense image-stack data.
- OpenCL mesh inflation is part of the OpenCL mesh field. WebGPU mesh
  evaluation does not apply that inflation.
- WGSL `ArcSin`/`ArcCos` use the `atan2`/`sqrt` forms described above because
  some WGSL drivers (notably RADV/llvmpipe in the test environment) return
  `acos` results with errors above `1e-5`.
- WebGPU mesh evaluation is BVH-only. OpenCL FWN and NanoVDB are not WebGPU
  renderer modes.

## Mesh evaluation modes

| Mode | Snapshot / readiness | CPU mirror | Degraded or unsupported state |
| --- | --- | --- | --- |
| OpenCL PureBVH | BVH is always present. | Exact closest-triangle traversal and pseudo-normal sign. | Nobody; BVH validation throws on malformed data. |
| OpenCL VoxelAccelerated | Prepared voxel grid read back into `MeshVoxelGridSnapshot`. | Uses the cached triangle and cell sign while `abs(cellDistance) > threshold`, then exact BVH fallback. | Throws when the voxel grid has not been prepared. |
| OpenCL FastWindingNumber | GPU-built 8-float-per-node aggregates plus the ready sign-cache bitmap, resolution and beta. | Mirrors `spatialMeshSDF_FastWindingNumber`: far-field pseudo-normal shortcut, sign-cache lookup, Barnes-Hut hierarchical winding, near-field exact band, leaf solid-angle integration, then inflation/unsigned conversion. | Throws when aggregates are missing. Before sign-cache readiness, uses the same no-cache winding path as the kernel, never PureBVH. |
| OpenCL NanoVDB | Immutable host copy of the near SDF, far face-index and near face-index NanoVDB grids. | Mirrors the companion dispatch: trilinear/nearest near sample, sign from near sample, 27-point far/near face-index stencils, `distFar > 20`, `abs(distFar) > 0.5`, and near-grid fallback. | If NanoVDB was preflight-rejected or build-failed, mirrors the renderer's BVH fallback and reports `DegradedNanoVdbBvh`. It never claims NanoVDB parity in that state. Throws if configured active without either a built grid or a documented build issue. |
| WebGPU mesh | WebGPU BVH payload. | WebGPU BVH semantics with zero inflation. | FWN/NanoVDB are not WebGPU renderer modes. |

## Verification entry points

Run the configured tasks in VS Code:

- **Build ALL (linux-releaseWithDebug)**
- **Run Gladius Tests (ReleaseWithDebug)**
- **Run Surface Inspection GPU Parity**
- **Run Surface Inspection Allocation Check**

The GPU parity task requires OpenCL and WebGPU and uses
`GLADIUS_RUN_GPU_TESTS=1`, `GLADIUS_RUN_WEBGPU_TESTS=1` and
`GLIBC_TUNABLES=glibc.rtld.optional_static_tls=32768`. Its XML output is
`gladius/out/surface-inspection-gpu-parity.xml` in the repository workspace.

Named evidence:

- `SdfBackendTest.SurfaceInspector_ScalarAndVectorMath_MatchesEachBackend`:
  scalar/vector trig, inverse trig, hyperbolic, exponential/logarithmic,
  square root, absolute value, `dot`, `cross`, `length` and vector `sin`/`cos`.
- `SdfBackendTest.SurfaceInspector_FractionalMath_MatchesEachBackend`:
  `fract`, `select`, `pow`, `round`, `sign`, `fmod`, `log10` and `mix`.
- `SdfBackendTest.SurfaceInspector_MatrixArithmetic_MatchesEachBackend`:
  matrix arithmetic, min/max/clamp, `fmod`/`mod`, `select`, matrix-vector
  multiplication, decomposition and OpenCL command-stream output.
- `SdfBackendTest.SurfaceInspector_InverseTransform_MatchesOpenCl`:
  OpenCL `Inverse`.
- `SdfBackendTest.SurfaceInspector_DenseImageStack_MatchesOpenClFieldAndNormal`
  and `..._VdbImage_MatchesOpenClAndUsesDenseDataForWebGpu`: image resources.
- `BeamLatticeSdfBackendParityTest.SurfaceInspector_*`: beam BVH and VDB
  voxel beam lattices.
- `MeshSdfBackendParityTest.SurfaceInspector_PureBvhMatchesBackendFieldAndNormal`,
  `..._VoxelMeshMatchesPreparedOpenClCache`,
  `..._FastWindingNumberMatchesOpenCl`,
  `..._FastWindingNumberWithoutSignCacheMatchesOpenCl`,
  `..._FastWindingNumberWithoutAggregatesThrows`,
  `..._NanoVdbMatchesOpenCl`,
  `..._NanoVdbPreflightRejectedMatchesOpenClBvh`: mesh modes, readiness and
  genuine degraded fallback.
- `InstrumentedCpuVisitor.EvaluateAcceptedSignatureMatrix_MatchesExpectedValues`:
  CPU coverage of the accepted scalar/vector math, discrete and modular
  operations, comparison selection and `Mix`, including the OpenCL/WGSL
  `Round`/`Fract`/`Fmod` contract.
- `InstrumentedCpuVisitor.EvaluateTrace_MeshFastWindingNumberUsesPreparedSnapshot`,
  `..._MeshNanoVdbUsesPreparedSnapshot`,
  `..._VdbImageUsesDetachedGridAndTrilinearPartials`,
  `..._MeshSnapshotPreservesSignedAndUnsignedDistance`: CPU resource snapshots
  used by the allocation check.

## Allocation check

From the built unit-test directory:

```sh
GLIBC_TUNABLES=glibc.rtld.optional_static_tls=32768 \
  gdb --batch -nx -x "$(git rev-parse --show-toplevel)/gladius/tests/check_surface_allocations.gdb" \
  --args ./gladius_test \
  '--gtest_filter=InstrumentedCpuVisitor.EvaluateInstrumented_RepeatedFunction_SeparatesInstances:InstrumentedCpuVisitor.EvaluateTrace_DenseImageStack_UsesDetachedRGBAAndAlphaGradient:InstrumentedCpuVisitor.EvaluateAcceptedSignatureMatrix_MatchesExpectedValues:InstrumentedCpuVisitor.EvaluateTrace_MeshSnapshotPreservesSignedAndUnsignedDistance:InstrumentedCpuVisitor.EvaluateTrace_MeshFastWindingNumberUsesPreparedSnapshot:InstrumentedCpuVisitor.EvaluateTrace_MeshNanoVdbUsesPreparedSnapshot:InstrumentedCpuVisitor.EvaluateTrace_VdbImageUsesDetachedGridAndTrilinearPartials:InstrumentedCpuVisitor.EvaluateTrace_BeamLatticeUsesDetachedCapsTaperAndBalls'
```

The script fails if any allocation is observed while inside
`InstrumentedCpuVisitor::evaluate` or `evaluateTrace`, or if an evaluation runs
concurrently outside the tracked thread.
