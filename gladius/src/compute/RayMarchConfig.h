#pragma once

#include "compute/RenderContracts.h"
#include "kernel/types.h"

#include <cstdint>

namespace gladius::compute
{
    /**
     * @brief Backend-neutral ray-march budget requested by a caller.
     *
     * Both marchers stop after a fixed number of steps and once a ray has travelled a maximum
     * distance. That budget was hardcoded per backend before it became a setting, which clipped
     * deep or grazing rays; UI widgets and MCP input are written once against this plain value
     * instead of against the OpenCL settings or the backend-neutral snapshot.
     */
    struct RayMarchConfig
    {
        /// Step budget for a high-quality (full-frame) march.
        std::uint32_t maxRaySteps{DEFAULT_RAY_STEPS};
        /// Step budget for an interactive preview march, never above @ref maxRaySteps.
        std::uint32_t previewMaxRaySteps{DEFAULT_PREVIEW_RAY_STEPS};
        /// Distance a primary ray may travel before it is given up on (mm).
        float maxTravelDistanceMm{DEFAULT_TRAVEL_DISTANCE_MM};
    };

    /// @brief Clamp every knob into the range the shaders tolerate.
    [[nodiscard]] RayMarchConfig clampRayMarch(RayMarchConfig const & config);

    /// @brief Mirror the ray-march part of the OpenCL rendering settings.
    [[nodiscard]] RayMarchConfig readRayMarch(RenderingSettings const & settings);

    /**
     * @brief Apply the configuration to the OpenCL rendering settings.
     * @return true when anything changed, i.e. the view has to be invalidated
     */
    bool applyRayMarch(RenderingSettings & settings, RayMarchConfig const & config);
    /// @brief Mirror the ray-march part of a backend-neutral snapshot.
    [[nodiscard]] RayMarchConfig readRayMarch(RenderSettingsSnapshot const & settings);

    /**
     * @brief Apply the configuration to a backend-neutral snapshot.
     * @return true when anything changed, i.e. the view has to be invalidated
     */
    bool applyRayMarch(RenderSettingsSnapshot & settings, RayMarchConfig const & config);

    /**
     * @brief Reduce a dispatch budget to the configured interactive-preview budget.
     *
     * Preview paths call this before dispatching so an approximate frame keeps its own, smaller
     * budget while the full-quality budget stays untouched. A preview whose budget was never
     * configured falls back to @ref PREVIEW_MARCH_BUDGET_FRACTION of the full budget.
     */
    void selectPreviewRayMarchBudget(RenderSettingsSnapshot & settings);

    /// @brief OpenCL counterpart of @ref selectPreviewRayMarchBudget.
    void selectPreviewRayMarchBudget(RenderingSettings & settings);

    /**
     * @brief Interprets a persisted or MCP-supplied step count.
     * @param value Raw value read from settings or tool input.
     * @param minValue Smallest accepted step count for this budget.
     * @param fallback Value to keep when the raw one is unusable.
     * @return The clamped step count, or @p fallback when out of range.
     */
    [[nodiscard]] inline std::uint32_t
    readRayMarchSteps(std::int64_t value, std::uint32_t minValue, std::uint32_t fallback)
    {
        if (value < static_cast<std::int64_t>(minValue) ||
            value > static_cast<std::int64_t>(MAX_RAY_STEPS))
        {
            return fallback;
        }
        return static_cast<std::uint32_t>(value);
    }
} // namespace gladius::compute
