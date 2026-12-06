#include "compute/OpenCLRenderRequestFactory.h"

#include "ResourceContext.h"
#include "compute/FieldConfig.h"
#include "compute/RayMarchConfig.h"

#include <algorithm>
#include <stdexcept>

namespace gladius::compute
{
    namespace
    {
        RenderMode toRenderMode(ApproximationMode const approximation)
        {
            auto const flags = static_cast<unsigned int>(approximation);
            if ((flags & static_cast<unsigned int>(AM_USE_DISTANCE_INIT)) != 0u)
            {
                return RenderMode::DistanceInitialized;
            }
            if ((flags & static_cast<unsigned int>(AM_ONLY_PRECOMPSDF)) != 0u)
            {
                return RenderMode::PrecomputedSdf;
            }
            if ((flags & static_cast<unsigned int>(AM_HYBRID)) != 0u)
            {
                return RenderMode::Hybrid;
            }
            return RenderMode::FullModel;
        }
    }

    RenderRequest OpenCLRenderRequestFactory::create(ResourceContext & resources,
                                                      RenderViewport const viewport,
                                                      RenderFreshnessStamp const freshness)
    {
        if (!viewport.isValid())
        {
            throw std::invalid_argument("OpenCL render request requires a valid viewport");
        }

        auto const eye = resources.getEyePosition();
        auto const & matrix = resources.getModelViewPerspectiveMat();
        auto sourceSettings = resources.getRenderingSettings();
        // A precomputed-SDF dispatch is an interactive preview, so it marches with the smaller
        // preview budget instead of the full-quality one.
        if ((static_cast<unsigned int>(sourceSettings.approximation) &
             static_cast<unsigned int>(AM_ONLY_PRECOMPSDF)) != 0u)
        {
            selectPreviewRayMarchBudget(sourceSettings);
        }
        auto const aspectRatio = static_cast<float>(viewport.width) / static_cast<float>(viewport.height);
        auto const projection = resources.getCameraProjection();
        auto const horizontalScale = projection == ProjectionMode::Perspective
                                        ? 0.5f
                                        : resources.getOrthographicScale();

        // A scene without a translucency entry point must stay opaque even when the user switched
        // the feature on - its generated channel is a zero stub, which would attenuate nothing and
        // instead make the model read as fully transparent.
        auto flags = static_cast<std::uint32_t>(sourceSettings.flags);
        if (!resources.isTranslucencyEntryPointActive())
        {
            flags &= ~static_cast<std::uint32_t>(RF_ENABLE_TRANSLUCENCY);
        }

        auto const rayMarch = readRayMarch(sourceSettings);

        return RenderRequest{
          .camera = {.eyePosition = {eye.x, eye.y, eye.z},
                     .forwardDirection = {matrix.s8, matrix.s9, matrix.sa},
                     .rightDirection = {matrix.s0, matrix.s1, matrix.s2},
                     .upDirection = {matrix.s4, matrix.s5, matrix.s6},
                     .projection = projection},
          .frustum = {.horizontalScale = horizontalScale,
                      .verticalScale = horizontalScale / aspectRatio},
          .settings = {.timeSeconds = resources.getTime_s(),
                       .sliceHeight = sourceSettings.z_mm,
                       .flags = flags,
                       .mode = toRenderMode(sourceSettings.approximation),
                       .quality = sourceSettings.quality,
                       .normalOffset = sourceSettings.normalOffset,
                       .meshEarlyExitDistanceSquared = sourceSettings.earlyExitDistanceSq,
                       .meshInflationDistance = sourceSettings.meshInflationDistance,
                       .meshFwnBeta = sourceSettings.meshFwnBeta,
                       .meshFwnFarFieldFactor = sourceSettings.meshFwnFarFieldFactor,
                       .weightDistanceToNeighbor = sourceSettings.weightDistToNb,
                       .weightMidpoint = sourceSettings.weightMidPoint,
                       .maxRaySteps = rayMarch.maxRaySteps,
                       .previewMaxRaySteps = rayMarch.previewMaxRaySteps,
                       .maxTravelDistance = rayMarch.maxTravelDistanceMm,
                       .translucencyReferenceThicknessMm = sourceSettings.translucencyReferenceThicknessMm,
                       .translucencyInteriorStepSize = sourceSettings.translucencyInteriorStepSize,
                       .translucencyMaxInteriorSteps =
                         static_cast<std::uint32_t>(std::max(sourceSettings.translucencyMaxInteriorSteps, 1.f)),
                       .translucencyFloor = sourceSettings.translucencyFloor,
                       .translucencyMaxSurfaces =
                         static_cast<std::uint32_t>(std::max(sourceSettings.translucencyMaxSurfaces, 1.f)),
                       .aoStartDistanceMm = sourceSettings.aoStartDistance,
                       .aoTapSpacingMm = sourceSettings.aoTapSpacing,
                       .aoFastTapSpacingMm = sourceSettings.aoTapSpacing,
                       .aoIntensity = sourceSettings.aoIntensity,
                       .aoTapCount = static_cast<std::uint32_t>(std::max(sourceSettings.aoTapCount, 1.f)),
                       .aoFastTapCount = static_cast<std::uint32_t>(std::max(sourceSettings.aoTapCount, 1.f)),
                       .shadowSoftnessMm = sourceSettings.shadowSoftness,
                       .shadowFastSoftnessMm = sourceSettings.shadowSoftness,
                       .shadowExitThreshold = sourceSettings.shadowExitThreshold,
                       .shadowFastExitThreshold = sourceSettings.shadowExitThreshold,
                       .shadowTapCount = static_cast<std::uint32_t>(std::max(sourceSettings.shadowTapCount, 1.f)),
                       .shadowFastTapCount =
                         static_cast<std::uint32_t>(std::max(sourceSettings.shadowTapCount, 1.f)),
                       .fieldSliceThicknessMm = sourceSettings.fieldSliceThickness,
                       .fieldStackHeightMm = sourceSettings.fieldStackHeight,
                       .fieldStackThicknessMm = sourceSettings.fieldStackThickness},
          .viewport = viewport,
          .freshness = freshness};
    }
}