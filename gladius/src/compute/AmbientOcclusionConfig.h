#pragma once

#include "compute/RenderContracts.h"
#include "kernel/types.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace gladius::compute
{
    /**
     * @brief Backend-neutral ambient-occlusion parameters a caller may tune.
     *
     * The AO term used to be a handful of hardcoded constants inside each marcher, which left no
     * way to switch the effect off for a comparison render or to trade sample count against the
     * concentric banding the discrete tap radii produce. Every default here reproduces the
     * previously hardcoded behaviour.
     */
    struct AmbientOcclusionConfig
    {
        /// Tap count for a full-quality frame; RENDER_FLAG_FAST_AO selects @ref fastTapCount.
        std::uint32_t tapCount{DEFAULT_AO_TAPS};
        /// Tap count used while RENDER_FLAG_FAST_AO is set.
        std::uint32_t fastTapCount{DEFAULT_AO_FAST_TAPS};
        /// Offset of the innermost tap from the surface (mm).
        float startDistanceMm{DEFAULT_AO_START_DISTANCE_MM};
        /// Distance between consecutive taps (mm).
        float tapSpacingMm{DEFAULT_AO_TAP_SPACING_MM};
        /// Tap spacing used while RENDER_FLAG_FAST_AO is set (mm).
        float fastTapSpacingMm{DEFAULT_AO_FAST_TAP_SPACING_MM};
        /// Occlusion-to-darkening multiplier. 0 removes the effect entirely.
        float intensity{DEFAULT_AO_INTENSITY};
    };

    /// @brief Clamp every knob into the range the shaders tolerate.
    [[nodiscard]] inline AmbientOcclusionConfig
    clampAmbientOcclusion(AmbientOcclusionConfig const & config)
    {
        auto const clampU32 = [](std::uint32_t const value,
                                 std::uint32_t const minValue,
                                 std::uint32_t const maxValue)
        {
            return std::clamp(value, minValue, maxValue);
        };
        auto const clampF32 = [](float const value, float const minValue, float const maxValue)
        {
            return std::isfinite(value) ? std::clamp(value, minValue, maxValue) : minValue;
        };
        return {.tapCount = clampU32(config.tapCount, MIN_AO_TAPS, MAX_AO_TAPS),
                .fastTapCount = clampU32(config.fastTapCount, MIN_AO_TAPS, MAX_AO_TAPS),
                .startDistanceMm =
                  clampF32(config.startDistanceMm, MIN_AO_START_DISTANCE_MM, MAX_AO_START_DISTANCE_MM),
                .tapSpacingMm = clampF32(config.tapSpacingMm, MIN_AO_TAP_SPACING_MM, MAX_AO_TAP_SPACING_MM),
                .fastTapSpacingMm =
                  clampF32(config.fastTapSpacingMm, MIN_AO_TAP_SPACING_MM, MAX_AO_TAP_SPACING_MM),
                .intensity = clampF32(config.intensity, MIN_AO_INTENSITY, MAX_AO_INTENSITY)};
    }

    /**
     * @brief Interprets a persisted ambient-occlusion tap count.
     * @param value Raw value read from the settings file.
     * @param fallback Value to keep when the raw one is unusable.
     * @return The clamped tap count, or @p fallback when out of range.
     */
    [[nodiscard]] inline std::uint32_t
    readAmbientOcclusionTaps(std::int64_t value, std::uint32_t fallback)
    {
        if (value < static_cast<std::int64_t>(MIN_AO_TAPS) ||
            value > static_cast<std::int64_t>(MAX_AO_TAPS))
        {
            return fallback;
        }
        return static_cast<std::uint32_t>(value);
    }

    /// @brief Mirror the ambient-occlusion part of the OpenCL rendering settings.
    [[nodiscard]] inline AmbientOcclusionConfig readAmbientOcclusion(RenderingSettings const & settings)
    {
        auto const taps = static_cast<std::uint32_t>(std::max(settings.aoTapCount, 0.0f));
        return {.tapCount = taps,
                .fastTapCount = taps,
                .startDistanceMm = settings.aoStartDistance,
                .tapSpacingMm = settings.aoTapSpacing,
                .fastTapSpacingMm = settings.aoTapSpacing,
                .intensity = settings.aoIntensity};
    }

    /**
     * @brief Apply the configuration to the OpenCL rendering settings.
     * @return true when anything changed, i.e. the view has to be invalidated
     */
    inline bool applyAmbientOcclusion(RenderingSettings & settings, AmbientOcclusionConfig const & config)
    {
        auto const clamped = clampAmbientOcclusion(config);
        auto const tapCount = static_cast<float>(clamped.tapCount);
        auto const changed = settings.aoStartDistance != clamped.startDistanceMm ||
                             settings.aoTapSpacing != clamped.tapSpacingMm ||
                             settings.aoIntensity != clamped.intensity ||
                             settings.aoTapCount != tapCount;
        settings.aoStartDistance = clamped.startDistanceMm;
        settings.aoTapSpacing = clamped.tapSpacingMm;
        settings.aoIntensity = clamped.intensity;
        settings.aoTapCount = tapCount;
        return changed;
    }

    /// @brief Mirror the ambient-occlusion part of a backend-neutral snapshot.
    [[nodiscard]] inline AmbientOcclusionConfig
    readAmbientOcclusion(RenderSettingsSnapshot const & settings)
    {
        return {.tapCount = settings.aoTapCount,
                .fastTapCount = settings.aoFastTapCount,
                .startDistanceMm = settings.aoStartDistanceMm,
                .tapSpacingMm = settings.aoTapSpacingMm,
                .fastTapSpacingMm = settings.aoFastTapSpacingMm,
                .intensity = settings.aoIntensity};
    }

    /// @brief True while the snapshot requests the ambient-occlusion term.
    [[nodiscard]] inline bool isAmbientOcclusionEnabled(RenderSettingsSnapshot const & settings) noexcept
    {
        return (settings.flags & RENDER_FLAG_DISABLE_AO) == 0u;
    }

    /// @brief Set or clear the ambient-occlusion flag on a backend-neutral snapshot.
    inline void setAmbientOcclusionEnabled(RenderSettingsSnapshot & settings, bool const enabled) noexcept
    {
        if (enabled)
        {
            settings.flags &= ~RENDER_FLAG_DISABLE_AO;
        }
        else
        {
            settings.flags |= RENDER_FLAG_DISABLE_AO;
        }
        settings.ambientOcclusionEnabled = enabled;
    }

    /**
     * @brief Apply the configuration to a backend-neutral snapshot.
     * @return true when anything changed, i.e. the view has to be invalidated
     */
    inline bool applyAmbientOcclusion(RenderSettingsSnapshot & settings,
                                      AmbientOcclusionConfig const & config)
    {
        auto const clamped = clampAmbientOcclusion(config);
        auto const changed =
          settings.aoStartDistanceMm != clamped.startDistanceMm ||
          settings.aoTapSpacingMm != clamped.tapSpacingMm ||
          settings.aoFastTapSpacingMm != clamped.fastTapSpacingMm ||
          settings.aoIntensity != clamped.intensity || settings.aoTapCount != clamped.tapCount ||
          settings.aoFastTapCount != clamped.fastTapCount;
        settings.aoStartDistanceMm = clamped.startDistanceMm;
        settings.aoTapSpacingMm = clamped.tapSpacingMm;
        settings.aoFastTapSpacingMm = clamped.fastTapSpacingMm;
        settings.aoIntensity = clamped.intensity;
        settings.aoTapCount = clamped.tapCount;
        settings.aoFastTapCount = clamped.fastTapCount;
        return changed;
    }

    /**
     * @brief Pack a configuration into the ambient-occlusion slot of the frame uniforms.
     * @param fast true when the caller selected the RENDER_FLAG_FAST_AO preview path.
     *
     * Layout: x start distance, y tap spacing, z intensity, w tap count. The two quality tiers
     * share one slot, so the caller picks the tier instead of shipping both: the shader then
     * marches the packed values without knowing which tier they came from.
     */
    [[nodiscard]] inline std::array<float, 4>
    packAmbientOcclusion(AmbientOcclusionConfig const & config, bool const fast)
    {
        auto const clamped = clampAmbientOcclusion(config);
        auto const tapCount = fast ? clamped.fastTapCount : clamped.tapCount;
        auto const tapSpacing = fast ? clamped.fastTapSpacingMm : clamped.tapSpacingMm;
        return {clamped.startDistanceMm,
                tapSpacing,
                clamped.intensity,
                static_cast<float>(tapCount)};
    }
} // namespace gladius::compute