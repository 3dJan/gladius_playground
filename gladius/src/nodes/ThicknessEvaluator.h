#pragma once

#include "types.h"

#include <cstddef>
#include <functional>
#include <optional>
#include <vector>

namespace gladius::nodes
{
    using ShapeField = std::function<float(float3)>;

    struct SurfaceRay
    {
        float3 origin;
        float3 direction;
        float limitMm{};
    };

    struct SurfaceSearchOptions
    {
        float toleranceMm{0.001f};
        float maxStepMm{0.25f};
        std::size_t maxSamples{4096};
    };

    enum class SurfaceSearchStatus
    {
        Hit,
        NoCrossing,
        SampleBudgetExhausted,
        NonFiniteField
    };

    struct SurfaceCrossing
    {
        float3 point;
        float distanceMm{};
    };

    struct SurfaceSearchResult
    {
        SurfaceSearchStatus status{SurfaceSearchStatus::NoCrossing};
        std::optional<SurfaceCrossing> crossing;
    };

    /// Find a sampled sign crossing, then refine its bracket. Narrow features can be missed.
    /// Throws std::invalid_argument for unusable rays, options, or an empty field.
    [[nodiscard]] SurfaceSearchResult
    findSurfaceCrossing(ShapeField const & field,
                        SurfaceRay const & ray,
                        SurfaceSearchOptions const & options = {});

    enum class ThicknessStatus
    {
        Measured,
        OffSurface,
        UnusableNormal,
        NoInteriorStart,
        NoExit,
        SampleBudgetExhausted,
        NonFiniteField
    };

    struct ThicknessMeasurement
    {
        float3 front;
        float3 back;
        float thicknessMm{};
        bool isBelowThreshold{};
    };

    struct ThicknessResult
    {
        ThicknessStatus status{ThicknessStatus::NoExit};
        std::optional<ThicknessMeasurement> measurement;
    };

    /// Measure from a surface point along the supplied outward normal's opposite direction.
    /// This is a directional estimate for a negative-inside field, not a global minimum.
    [[nodiscard]] ThicknessResult measureWallThickness(ShapeField const & field,
                                                       float3 point,
                                                       float3 outwardNormal,
                                                       float thresholdMm,
                                                       float maxTravelMm,
                                                       SurfaceSearchOptions const & options = {});

    struct ThicknessScan
    {
        std::size_t attemptedRays{};
        std::size_t surfaceHits{};
        std::size_t measuredPoints{};
        std::size_t failedQueries{};
        bool cancelled{};
        std::vector<ThicknessMeasurement> thinnest;
    };

    /// Sample first crossings on a regular grid from all six sides of a bounding box.
    /// The report describes sampled coverage, not certification of the entire model.
    [[nodiscard]] ThicknessScan
    scanWallThickness(ShapeField const & field,
                      std::function<std::optional<float3>(float3)> const & normalAt,
                      float3 boundsMin,
                      float3 boundsMax,
                      float thresholdMm,
                      unsigned gridSize,
                      std::function<bool()> const & isCancelled,
                      SurfaceSearchOptions const & options = {});
}
