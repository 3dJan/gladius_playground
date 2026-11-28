#include "compute/RayMarchConfig.h"

#include <algorithm>
#include <cmath>

namespace gladius::compute
{
    namespace
    {
        /// Marching cost of a preview frame relative to the high-quality frame when no explicit
        /// preview budget has been configured.
        constexpr float PREVIEW_MARCH_BUDGET_FRACTION = 0.35f;

        /// @brief Clamp a step count into [minSteps, MAX_RAY_STEPS].
        std::uint32_t clampSteps(std::uint32_t const value, std::uint32_t const minSteps)
        {
            return std::clamp(value, minSteps, MAX_RAY_STEPS);
        }

        /// @brief Clamp a travel distance, treating an unset value as the default.
        float clampDistance(float const value)
        {
            if (!std::isfinite(value) || value <= 0.0f)
            {
                return DEFAULT_TRAVEL_DISTANCE_MM;
            }
            return value;
        }

        /// @brief Preview budget for a full-quality budget that has no explicit preview value.
        std::uint32_t derivedPreviewSteps(std::uint32_t const maxRaySteps)
        {
            auto const wanted = static_cast<std::uint32_t>(static_cast<float>(maxRaySteps) *
                                                           PREVIEW_MARCH_BUDGET_FRACTION);
            return std::clamp(
              wanted, static_cast<std::uint32_t>(MIN_PREVIEW_RAY_STEPS), maxRaySteps);
        }

        /// @brief Kernel-side step count as an integer, 0 when unset.
        std::uint32_t kernelSteps(float const value)
        {
            if (!std::isfinite(value) || value <= 0.0f)
            {
                return 0u;
            }
            return static_cast<std::uint32_t>(value);
        }
    } // namespace

    RayMarchConfig clampRayMarch(RayMarchConfig const & config)
    {
        RayMarchConfig clamped;
        clamped.maxRaySteps = clampSteps(config.maxRaySteps, MIN_RAY_STEPS);
        clamped.previewMaxRaySteps = clampSteps(config.previewMaxRaySteps, MIN_PREVIEW_RAY_STEPS);
        clamped.previewMaxRaySteps = std::min(clamped.previewMaxRaySteps, clamped.maxRaySteps);
        clamped.maxTravelDistanceMm = clampDistance(config.maxTravelDistanceMm);
        return clamped;
    }

    RayMarchConfig readRayMarch(RenderingSettings const & settings)
    {
        RayMarchConfig config;
        auto const maxSteps = kernelSteps(settings.rayMarchMaxSteps);
        config.maxRaySteps =
          maxSteps > 0u ? clampSteps(maxSteps, MIN_RAY_STEPS) : DEFAULT_RAY_STEPS;
        auto const previewSteps = kernelSteps(settings.rayMarchPreviewMaxSteps);
        config.previewMaxRaySteps =
          previewSteps > 0u
            ? std::min(clampSteps(previewSteps, MIN_PREVIEW_RAY_STEPS), config.maxRaySteps)
            : derivedPreviewSteps(config.maxRaySteps);
        config.maxTravelDistanceMm = clampDistance(settings.rayMarchMaxTravelDistance);
        return config;
    }

    bool applyRayMarch(RenderingSettings & settings, RayMarchConfig const & config)
    {
        auto const clamped = clampRayMarch(config);
        bool const changed =
          kernelSteps(settings.rayMarchMaxSteps) != clamped.maxRaySteps ||
          kernelSteps(settings.rayMarchPreviewMaxSteps) != clamped.previewMaxRaySteps ||
          clampDistance(settings.rayMarchMaxTravelDistance) != clamped.maxTravelDistanceMm;
        settings.rayMarchMaxSteps = static_cast<float>(clamped.maxRaySteps);
        settings.rayMarchPreviewMaxSteps = static_cast<float>(clamped.previewMaxRaySteps);
        settings.rayMarchMaxTravelDistance = clamped.maxTravelDistanceMm;
        return changed;
    }

    RayMarchConfig readRayMarch(RenderSettingsSnapshot const & settings)
    {
        RayMarchConfig config;
        config.maxRaySteps = settings.maxRaySteps > 0u
                               ? clampSteps(settings.maxRaySteps, MIN_RAY_STEPS)
                               : DEFAULT_RAY_STEPS;
        config.previewMaxRaySteps =
          settings.previewMaxRaySteps > 0u
            ? clampSteps(settings.previewMaxRaySteps, MIN_PREVIEW_RAY_STEPS)
            : derivedPreviewSteps(config.maxRaySteps);
        config.previewMaxRaySteps = std::min(config.previewMaxRaySteps, config.maxRaySteps);
        config.maxTravelDistanceMm = clampDistance(settings.maxTravelDistance);
        return config;
    }

    bool applyRayMarch(RenderSettingsSnapshot & settings, RayMarchConfig const & config)
    {
        auto const clamped = clampRayMarch(config);
        bool const changed = settings.maxRaySteps != clamped.maxRaySteps ||
                             settings.previewMaxRaySteps != clamped.previewMaxRaySteps ||
                             settings.maxTravelDistance != clamped.maxTravelDistanceMm;
        settings.maxRaySteps = clamped.maxRaySteps;
        settings.previewMaxRaySteps = clamped.previewMaxRaySteps;
        settings.maxTravelDistance = clamped.maxTravelDistanceMm;
        return changed;
    }

    void selectPreviewRayMarchBudget(RenderSettingsSnapshot & settings)
    {
        auto const preview = readRayMarch(settings).previewMaxRaySteps;
        settings.maxRaySteps = preview;
        // Keep the preview budget within the dispatch budget so the snapshot stays valid.
        settings.previewMaxRaySteps = preview;
    }

    void selectPreviewRayMarchBudget(RenderingSettings & settings)
    {
        auto const preview = readRayMarch(settings).previewMaxRaySteps;
        settings.rayMarchMaxSteps = static_cast<float>(preview);
        settings.rayMarchPreviewMaxSteps = static_cast<float>(preview);
    }
} // namespace gladius::compute
