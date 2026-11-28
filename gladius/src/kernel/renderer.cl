
void kernel resample(__write_only image2d_t result,
                     __read_only image2d_t source,
                     int activeSourceWidth,
                     int activeSourceHeight)
{
    const int2 coords = {get_global_id(0), get_global_id(1)};
    int2 const targetSize = (int2)(get_image_width(result), get_image_height(result));
    int2 const sourceCapacity = (int2)(get_image_width(source), get_image_height(source));

    float2 const targetPos =
      (float2)((float) coords.x / max(targetSize.x - 1, 1),
               (float) coords.y / max(targetSize.y - 1, 1));
    int2 const activeSourceSize = (int2)(activeSourceWidth, activeSourceHeight);
    float2 const activeLastPixel = convert_float2(max(activeSourceSize - 1, (int2)(0)));
    float2 const sourcePos =
      (targetPos * activeLastPixel + 0.5f) / convert_float2(sourceCapacity);

    float4 const srcValue = read_imagef(source, samplerLinearPos, sourcePos);
    write_imagef(result, coords, srcValue);
};

struct CameraRay
{
    float3 origin;
    float3 direction;
};

inline struct CameraRay createCameraRay(float3 eyePosition,
                                        float16 modelViewPerspectiveMat,
                                        float2 screenPosition,
                                        float aspectRatio,
                                        int isPerspective,
                                        float orthographicScale)
{
    struct CameraRay ray;
    if (isPerspective != 0)
    {
        float2 const perspectiveScreenPosition =
          (float2)(screenPosition.x, screenPosition.y / aspectRatio);
        ray.origin = eyePosition;
        ray.direction = normalize(matrixVectorMul3f(
          modelViewPerspectiveMat, (float3)(perspectiveScreenPosition, 1.0f)));
    }
    else
    {
        float2 const orthographicScreenPosition =
          (float2)(screenPosition.x, screenPosition.y / aspectRatio);
        ray.origin = eyePosition + matrixVectorMul3f(
          modelViewPerspectiveMat,
          (float3)(orthographicScreenPosition.x * orthographicScale,
                   orthographicScreenPosition.y * orthographicScale,
                   0.0f));
        ray.direction = normalize(
          matrixVectorMul3f(modelViewPerspectiveMat, (float3)(0.0f, 0.0f, 1.0f)));
    }
    return ray;
}

void kernel renderScene(__write_only image2d_t result,
                        PAYLOAD_ARGS,
                        float3 eyePosition,
                        float16 modelViewPerspectiveMat,
                        int isPerspective,
                        float orthographicScale,
                        int activeWidth,
                        int activeHeight)
{
    int2 const coord = {get_global_id(0), get_global_id(1)};

    int2 const imageSize = (int2)(activeWidth, activeHeight);
    float const aspectRatio = (float) activeWidth / (float) activeHeight;
    // Normalized position
    float2 screenPos =
      (float2)((float) coord.x / (imageSize.x - 1), 1.f - (float) coord.y / (imageSize.y - 1)) +
      (float2)(-0.5f, -0.5f);
    struct CameraRay const ray = createCameraRay(eyePosition,
                                                 modelViewPerspectiveMat,
                                                 screenPos,
                                                 aspectRatio,
                                                 isPerspective,
                                                 orthographicScale);
    float const startDistance = 0.f;
    float const minDistanceForCmpStart = 1.0E-3f;
    float const sizeDecreasePerTd = 1.0E-3f;
    
    // Use legacy rayCast without distance init
    struct RayCastResult const raycastingResult =
      rayCastLegacy(ray.origin, ray.direction, startDistance, PASS_PAYLOAD_ARGS);

    float4 const color =
      shadeRayResult(raycastingResult, ray.origin, ray.direction, PASS_PAYLOAD_ARGS);
    write_imagef(result, coord, (float4)(color));
};

/**
 * @brief Low-res preview kernel that writes traveled distance to buffer (T017)
 *
 * This kernel variant writes the traveledDistance from rayCast to a float image
 * for use as initialization in subsequent HQ rendering passes.
 */
void kernel renderSceneWithDistanceOutput(__write_only image2d_t result,
                                          __write_only image2d_t distanceOutput,
                                          PAYLOAD_ARGS,
                                          float3 eyePosition,
                                          float16 modelViewPerspectiveMat,
                                          int isPerspective,
                                          float orthographicScale,
                                          int activeWidth,
                                          int activeHeight)
{
    int2 const coord = {get_global_id(0), get_global_id(1)};

    int2 const imageSize = (int2)(activeWidth, activeHeight);
    float const aspectRatio = (float) activeWidth / (float) activeHeight;
    // Normalized position
    float2 screenPos =
      (float2)((float) coord.x / (imageSize.x - 1), 1.f - (float) coord.y / (imageSize.y - 1)) +
      (float2)(-0.5f, -0.5f);
    struct CameraRay const ray = createCameraRay(eyePosition,
                                                 modelViewPerspectiveMat,
                                                 screenPos,
                                                 aspectRatio,
                                                 isPerspective,
                                                 orthographicScale);
    float const startDistance = 0.f;
    
    // Use legacy rayCast (no distance init for preview pass)
    struct RayCastResult const raycastingResult =
      rayCastLegacy(ray.origin, ray.direction, startDistance, PASS_PAYLOAD_ARGS);

    float4 const color =
      determineColor(raycastingResult, ray.origin, ray.direction, PASS_PAYLOAD_ARGS);
    write_imagef(result, coord, (float4)(color));
    
    // Write traveled distance to buffer for HQ init (FR-005, FR-006)
    // Store as single-channel float; only meaningful when hit occurred
    float distanceValue = (raycastingResult.hit > 0.f) ? raycastingResult.traveledDistance : 0.f;
    write_imagef(distanceOutput, coord, (float4)(distanceValue, 0.f, 0.f, 0.f));
};

/**
 * @brief HQ rendering kernel with distance initialization from low-res preview (T016)
 *
 * Uses the distanceInit buffer to skip empty space at the start of each ray,
 * significantly reducing ray march steps for HQ rendering.
 */
void kernel renderSceneWithDistanceInit(__write_only image2d_t result,
                                        __read_only image2d_t distanceInit,
                                        PAYLOAD_ARGS,
                                        float3 eyePosition,
                                        float16 modelViewPerspectiveMat,
                                        int isPerspective,
                                        float orthographicScale)
{
    int2 const coord = {get_global_id(0), get_global_id(1)};

    int2 const imageSize = (int2)(get_image_width(result), get_image_height(result));
    float const aspectRatio =
      (float) (get_image_width(result)) / (float) (get_image_height(result));
    // Normalized position
    float2 screenPos =
      (float2)((float) coord.x / (imageSize.x - 1), 1.f - (float) coord.y / (imageSize.y - 1)) +
      (float2)(-0.5f, -0.5f);
    struct CameraRay const ray = createCameraRay(eyePosition,
                                                 modelViewPerspectiveMat,
                                                 screenPos,
                                                 aspectRatio,
                                                 isPerspective,
                                                 orthographicScale);
    float const startDistance = 0.f;
    
    // Sample distance init buffer with bilinear interpolation (FR-005, FR-006)
    // Normalized position in distanceInit texture
    float2 normPos = (float2)((float)coord.x / (float)(imageSize.x - 1),
                              (float)coord.y / (float)(imageSize.y - 1));
    float4 distInitSample = read_imagef(distanceInit, samplerLinearPosClamp, normPos);
    float distanceInitValue = distInitSample.x;
    
    // Use enhanced rayCast with distance initialization
    bool useDistanceInit = (renderingSettings.approximation & AM_USE_DISTANCE_INIT) && (distanceInitValue > 0.f);
    struct RayCastResult const raycastingResult =
      rayCast(ray.origin, ray.direction, startDistance, useDistanceInit, distanceInitValue, PASS_PAYLOAD_ARGS);

    float4 const color =
      shadeRayResult(raycastingResult, ray.origin, ray.direction, PASS_PAYLOAD_ARGS);
    write_imagef(result, coord, (float4)(color));
};

/**
 * @brief Rendering kernel with debug metrics collection (T030-T032)
 *
 * This variant collects per-ray metrics using atomic operations for debugging
 * and performance analysis. Only use when RF_DEBUG_METRICS is set.
 *
 * Metrics collected:
 * - totalRays: Number of rays cast
 * - totalSteps: Sum of ray march steps across all rays
 * - cacheHits: (reserved for cachedSdf early-out counting)
 * - nonConverged: Rays that hit max steps without surface hit
 */
void kernel renderSceneWithMetrics(__write_only image2d_t result,
                                   __global unsigned int* metrics, // [totalRays, totalSteps, cacheHits, nonConverged]
                                   PAYLOAD_ARGS,
                                   float3 eyePosition,
                                   float16 modelViewPerspectiveMat,
                                   int isPerspective,
                                   float orthographicScale)
{
    int2 const coord = {get_global_id(0), get_global_id(1)};

    int2 const imageSize = (int2)(get_image_width(result), get_image_height(result));
    float const aspectRatio =
      (float) (get_image_width(result)) / (float) (get_image_height(result));
    // Normalized position
    float2 screenPos =
      (float2)((float) coord.x / (imageSize.x - 1), 1.f - (float) coord.y / (imageSize.y - 1)) +
      (float2)(-0.5f, -0.5f);
    struct CameraRay const ray = createCameraRay(eyePosition,
                                                 modelViewPerspectiveMat,
                                                 screenPos,
                                                 aspectRatio,
                                                 isPerspective,
                                                 orthographicScale);
    float const startDistance = 0.f;
    
    // Use legacy rayCast without distance init
    struct RayCastResult const raycastingResult =
      rayCastLegacy(ray.origin, ray.direction, startDistance, PASS_PAYLOAD_ARGS);

    float4 const color =
      shadeRayResult(raycastingResult, ray.origin, ray.direction, PASS_PAYLOAD_ARGS);
    write_imagef(result, coord, (float4)(color));
    
    // Collect metrics using atomic operations (T030)
    atomic_inc(&metrics[0]);  // totalRays
    atomic_add(&metrics[1], (unsigned int)raycastingResult.stepCount);  // totalSteps
    // metrics[2] = cacheHits (reserved for T031)
    if (raycastingResult.hit < 0.f)
    {
        atomic_inc(&metrics[3]);  // nonConverged
    }
};
