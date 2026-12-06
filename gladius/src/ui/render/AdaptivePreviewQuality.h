#pragma once

#include <algorithm>
#include <cmath>

namespace gladius::ui::async_rendering
{
    /// @brief One step of the discrete preview-quality grid (a halving sequence, e.g.
    ///        ..., 0.177, 0.25, 0.354, 0.5, 0.707, 1.0).
    inline constexpr float PREVIEW_QUALITY_STEP = 1.41421356f; // sqrt(2)

    /// @brief Rounds a linear quality value to the nearest step of the preview-quality grid.
    [[nodiscard]] inline float snapToPreviewQualityStep(float quality) noexcept
    {
        if (!std::isfinite(quality) || quality <= 0.0f)
        {
            return quality;
        }
        // log(quality)/log(step) instead of log2: log2(0.5) is not exactly -1 in floating point,
        // which would round onto the wrong grid step.
        auto const stepLog = std::log(PREVIEW_QUALITY_STEP);
        return std::pow(PREVIEW_QUALITY_STEP, std::round(std::log(quality) / stepLog));
    }

    /// @brief Adjusts interactive preview quality based on render time, in discrete steps.
    ///
    /// Render cost approximately follows pixel area, so one grid step up or down halves or
    /// doubles the rendered pixel count. The controller snaps the current quality onto the
    /// grid and moves exactly one step toward the measured demand, so the preview resolution
    /// never changes in small steps that only cause flicker and wasted frames.
    [[nodiscard]] inline float adaptInteractivePreviewQuality(float currentQuality,
                                                              float targetFrameTimeMs,
                                                              float observedFrameTimeMs,
                                                              float minQuality,
                                                              float maxQuality) noexcept
    {
        if (!std::isfinite(currentQuality) || !std::isfinite(targetFrameTimeMs) ||
            !std::isfinite(observedFrameTimeMs) || targetFrameTimeMs <= 0.0f ||
            observedFrameTimeMs <= 0.0f)
        {
            return std::clamp(currentQuality, minQuality, maxQuality);
        }

        // Snap onto the grid first; a slow render drops one step, a fast render may recover
        // at most one step, and near-target renders stay on the current step.
        // The thresholds are half a grid step of *frame time*, i.e. a factor of sqrt(2) in
        // observed duration, matching the factor of sqrt(2) in pixel count per grid step.
        float const snapped = snapToPreviewQualityStep(currentQuality);
        float const ratio = std::log2(targetFrameTimeMs / observedFrameTimeMs);
        float const adjusted = ratio < -0.5f ? snapped / PREVIEW_QUALITY_STEP
                                             : (ratio > 0.5f ? snapped * PREVIEW_QUALITY_STEP
                                                             : snapped);
        return std::clamp(adjusted, minQuality, maxQuality);
    }
} // namespace gladius::ui::async_rendering
