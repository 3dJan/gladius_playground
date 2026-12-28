#include "ThicknessEvaluator.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <stdexcept>

namespace gladius::nodes
{
    namespace
    {
        bool isFinite(float3 const value)
        {
            return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
        }

        float3 getPoint(float3 const origin, float3 const direction, float const distance)
        {
            return {origin.x + direction.x * distance,
                    origin.y + direction.y * distance,
                    origin.z + direction.z * distance};
        }

        std::optional<float3> normalize(float3 const direction)
        {
            float const length = std::hypot(direction.x, direction.y, direction.z);
            if (!std::isfinite(length) || length <= 0.f)
            {
                return std::nullopt;
            }
            return float3{direction.x / length, direction.y / length, direction.z / length};
        }

        void validateSearch(ShapeField const & field,
                            float3 const origin,
                            float const limitMm,
                            SurfaceSearchOptions const & options)
        {
            if (!field || !isFinite(origin) || !std::isfinite(limitMm) || limitMm <= 0.f ||
                !std::isfinite(options.toleranceMm) || options.toleranceMm <= 0.f ||
                !std::isfinite(options.maxStepMm) || options.maxStepMm < options.toleranceMm ||
                options.maxSamples < 2)
            {
                throw std::invalid_argument(
                  "Invalid field, origin, travel limit, or search options");
            }
        }

        SurfaceSearchResult search(ShapeField const & field,
                                   SurfaceRay const & ray,
                                   SurfaceSearchOptions const & options,
                                   float const startMm,
                                   float value)
        {
            if (!std::isfinite(value))
            {
                return {SurfaceSearchStatus::NonFiniteField, std::nullopt};
            }

            auto const pointAt = [&ray](float const distance)
            { return getPoint(ray.origin, ray.direction, distance); };
            auto const hitAt = [&pointAt](float const distance) -> SurfaceSearchResult
            { return {SurfaceSearchStatus::Hit, SurfaceCrossing{pointAt(distance), distance}}; };

            if (value == 0.f)
            {
                return hitAt(startMm);
            }

            auto const startedInside = value < 0.f;
            auto remaining = options.maxSamples - 1;
            auto low = startMm;
            while (low < ray.limitMm && remaining > 0)
            {
                float const step =
                  std::clamp(std::abs(value), options.toleranceMm, options.maxStepMm);
                float high = std::min(low + step, ray.limitMm);
                if (high == low)
                {
                    return {SurfaceSearchStatus::SampleBudgetExhausted, std::nullopt};
                }
                value = field(pointAt(high));
                --remaining;
                if (!std::isfinite(value))
                {
                    return {SurfaceSearchStatus::NonFiniteField, std::nullopt};
                }
                if (value == 0.f)
                {
                    return hitAt(high);
                }
                if ((value < 0.f) == startedInside)
                {
                    low = high;
                    continue;
                }

                while (high - low > options.toleranceMm && remaining > 0)
                {
                    float const middle = std::midpoint(low, high);
                    if (middle == low || middle == high)
                    {
                        break;
                    }
                    value = field(pointAt(middle));
                    --remaining;
                    if (!std::isfinite(value))
                    {
                        return {SurfaceSearchStatus::NonFiniteField, std::nullopt};
                    }
                    if (value == 0.f)
                    {
                        return hitAt(middle);
                    }
                    if ((value < 0.f) == startedInside)
                    {
                        low = middle;
                    }
                    else
                    {
                        high = middle;
                    }
                }
                return high - low <= options.toleranceMm
                         ? hitAt(std::midpoint(low, high))
                         : SurfaceSearchResult{SurfaceSearchStatus::SampleBudgetExhausted,
                                               std::nullopt};
            }
            return {low >= ray.limitMm ? SurfaceSearchStatus::NoCrossing
                                       : SurfaceSearchStatus::SampleBudgetExhausted,
                    std::nullopt};
        }
    }

    SurfaceSearchResult findSurfaceCrossing(ShapeField const & field,
                                            SurfaceRay const & ray,
                                            SurfaceSearchOptions const & options)
    {
        validateSearch(field, ray.origin, ray.limitMm, options);
        auto const direction = normalize(ray.direction);
        if (!direction)
        {
            throw std::invalid_argument("Surface search requires a finite, nonzero direction");
        }
        return search(
          field, {ray.origin, *direction, ray.limitMm}, options, 0.f, field(ray.origin));
    }

    ThicknessResult measureWallThickness(ShapeField const & field,
                                         float3 const point,
                                         float3 const outwardNormal,
                                         float const thresholdMm,
                                         float const maxTravelMm,
                                         SurfaceSearchOptions const & options)
    {
        validateSearch(field, point, maxTravelMm, options);
        if (!std::isfinite(thresholdMm) || thresholdMm <= 0.f ||
            maxTravelMm <= options.toleranceMm || options.maxSamples < 3)
        {
            throw std::invalid_argument(
              "Invalid wall-thickness threshold, travel limit, or sample budget");
        }
        auto const normal = normalize(outwardNormal);
        if (!normal)
        {
            return {ThicknessStatus::UnusableNormal, std::nullopt};
        }
        float const frontValue = field(point);
        if (!std::isfinite(frontValue))
        {
            return {ThicknessStatus::NonFiniteField, std::nullopt};
        }
        if (std::abs(frontValue) > options.toleranceMm)
        {
            return {ThicknessStatus::OffSurface, std::nullopt};
        }

        float3 const inward{-normal->x, -normal->y, -normal->z};
        float const inset = std::min(2.f * options.toleranceMm, maxTravelMm);
        float const inside = field(getPoint(point, inward, inset));
        if (!std::isfinite(inside))
        {
            return {ThicknessStatus::NonFiniteField, std::nullopt};
        }
        if (inside >= 0.f)
        {
            return {ThicknessStatus::NoInteriorStart, std::nullopt};
        }

        auto searchOptions = options;
        --searchOptions.maxSamples;
        auto const result =
          search(field, {point, inward, maxTravelMm}, searchOptions, inset, inside);
        switch (result.status)
        {
        case SurfaceSearchStatus::Hit:
        {
            auto const & exit = result.crossing.value();
            return {ThicknessStatus::Measured,
                    ThicknessMeasurement{
                      point, exit.point, exit.distanceMm, exit.distanceMm < thresholdMm}};
        }
        case SurfaceSearchStatus::NoCrossing:
            return {ThicknessStatus::NoExit, std::nullopt};
        case SurfaceSearchStatus::SampleBudgetExhausted:
            return {ThicknessStatus::SampleBudgetExhausted, std::nullopt};
        case SurfaceSearchStatus::NonFiniteField:
            return {ThicknessStatus::NonFiniteField, std::nullopt};
        }
        throw std::logic_error("Unknown surface search status");
    }

    ThicknessScan scanWallThickness(ShapeField const & field,
                                    std::function<std::optional<float3>(float3)> const & normalAt,
                                    float3 const boundsMin,
                                    float3 const boundsMax,
                                    float const thresholdMm,
                                    unsigned const gridSize,
                                    std::function<bool()> const & isCancelled,
                                    SurfaceSearchOptions const & options)
    {
        std::array<float, 3> const low{boundsMin.x, boundsMin.y, boundsMin.z};
        std::array<float, 3> const high{boundsMax.x, boundsMax.y, boundsMax.z};
        float const travel = std::hypot(high[0] - low[0], high[1] - low[1], high[2] - low[2]);
        validateSearch(field, boundsMin, travel, options);
        if (!normalAt || !isFinite(boundsMax) || low[0] >= high[0] || low[1] >= high[1] ||
            low[2] >= high[2] || gridSize < 2 || gridSize > 8 || !std::isfinite(thresholdMm) ||
            thresholdMm <= 0.f)
        {
            throw std::invalid_argument(
              "Invalid wall-thickness scan bounds, grid size, or threshold");
        }

        ThicknessScan result;
        auto const padding = options.toleranceMm * 4.f;
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            auto const u = (axis + 1) % 3;
            auto const v = (axis + 2) % 3;
            auto const limit = high[axis] - low[axis] + 2.f * padding;
            for (float const side : {-1.f, 1.f})
            {
                std::array<float, 3> direction{};
                direction[axis] = -side;
                for (unsigned y = 0; y < gridSize; ++y)
                {
                    for (unsigned x = 0; x < gridSize; ++x)
                    {
                        if (isCancelled && isCancelled())
                        {
                            result.cancelled = true;
                            return result;
                        }
                        std::array<float, 3> origin{};
                        origin[axis] = (side < 0.f ? low[axis] : high[axis]) + side * padding;
                        origin[u] =
                          std::lerp(low[u], high[u], (static_cast<float>(x) + 0.5f) / gridSize);
                        origin[v] =
                          std::lerp(low[v], high[v], (static_cast<float>(y) + 0.5f) / gridSize);
                        ++result.attemptedRays;
                        auto const crossing =
                          findSurfaceCrossing(field,
                                              {{origin[0], origin[1], origin[2]},
                                               {direction[0], direction[1], direction[2]},
                                               limit},
                                              options);
                        if (!crossing.crossing)
                        {
                            result.failedQueries +=
                              crossing.status != SurfaceSearchStatus::NoCrossing;
                            continue;
                        }
                        ++result.surfaceHits;
                        auto const point = crossing.crossing->point;
                        auto const normal = normalAt(point);
                        if (!normal)
                        {
                            ++result.failedQueries;
                            continue;
                        }
                        auto const measurement =
                          measureWallThickness(field, point, *normal, thresholdMm, travel, options);
                        if (!measurement.measurement)
                        {
                            ++result.failedQueries;
                            continue;
                        }
                        ++result.measuredPoints;
                        auto const & sample = *measurement.measurement;
                        auto const near = [&options](float3 const a, float3 const b)
                        {
                            return std::hypot(a.x - b.x, a.y - b.y, a.z - b.z) <=
                                   2.f * options.toleranceMm;
                        };
                        if (!std::ranges::any_of(result.thinnest,
                                                 [&](ThicknessMeasurement const & other)
                                                 {
                                                     return (near(sample.front, other.front) &&
                                                             near(sample.back, other.back)) ||
                                                            (near(sample.front, other.back) &&
                                                             near(sample.back, other.front));
                                                 }))
                        {
                            auto const position =
                              std::ranges::upper_bound(result.thinnest,
                                                       sample.thicknessMm,
                                                       {},
                                                       &ThicknessMeasurement::thicknessMm);
                            result.thinnest.insert(position, sample);
                            if (result.thinnest.size() > 16)
                            {
                                result.thinnest.pop_back();
                            }
                        }
                    }
                }
            }
        }
        return result;
    }
}
