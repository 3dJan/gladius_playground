#pragma once

#include "compute/RenderContracts.h"
#include "kernel/types.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace gladius::compute
{
    /**
     * @brief Soft-shadow parameters a caller may tune.
     *
     * The marcher implements the adaptive penumbra estimate from
     * https://iquilezles.org/articles/rmshadows/ : the step is driven by the SDF reading itself and
     * the penumbra softness `k` scales it, so there are no fixed min/max step knobs to tune.
     * Every default here reproduces the previous hardcoded behaviour where a fixed value existed.
     */
    struct ShadowConfig
    {
        /// Tap count for a full-quality frame; RENDER_FLAG_FAST_SHADOW selects @ref fastTapCount.
        std::uint32_t tapCount{DEFAULT_SHADOW_TAPS};
        /// Tap count used while RENDER_FLAG_FAST_SHADOW is set.
        std::uint32_t fastTapCount{DEFAULT_SHADOW_FAST_TAPS};
        /// Penumbra softness w (mm): the width of the shadow transition. Larger values give
        /// softer shadows, matching iq's k in https://iquilezles.org/articles/rmshadows/.
        float softnessMm{DEFAULT_SHADOW_SOFTNESS_MM};
        /// Penumbra softness (mm) while RENDER_FLAG_FAST_SHADOW is set.
        float fastSoftnessMm{DEFAULT_SHADOW_FAST_SOFTNESS_MM};
        /// March result below which the marcher stops early because the point is fully shadowed.
        float exitThreshold{DEFAULT_SHADOW_EXIT_THRESHOLD};
        /// March result below which the marcher stops while RENDER_FLAG_FAST_SHADOW is set.
        float fastExitThreshold{DEFAULT_SHADOW_FAST_EXIT_THRESHOLD};
    };

    /// @brief Clamp every knob into the range the shaders tolerate.
    [[nodiscard]] inline ShadowConfig clampShadow(ShadowConfig const & config)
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
        return {.tapCount = clampU32(config.tapCount, MIN_SHADOW_TAPS, MAX_SHADOW_TAPS),
                .fastTapCount = clampU32(config.fastTapCount, MIN_SHADOW_TAPS, MAX_SHADOW_TAPS),
                .softnessMm = clampF32(config.softnessMm, MIN_SHADOW_SOFTNESS_MM, MAX_SHADOW_SOFTNESS_MM),
                .fastSoftnessMm =
                  clampF32(config.fastSoftnessMm, MIN_SHADOW_SOFTNESS_MM, MAX_SHADOW_SOFTNESS_MM),
                .exitThreshold =
                  clampF32(config.exitThreshold, MIN_SHADOW_EXIT_THRESHOLD, MAX_SHADOW_EXIT_THRESHOLD),
                .fastExitThreshold = clampF32(
                  config.fastExitThreshold, MIN_SHADOW_EXIT_THRESHOLD, MAX_SHADOW_EXIT_THRESHOLD)};
    }

    /**
     * @brief Interprets a persisted or MCP-supplied shadow tap count.
     * @param value Raw value read from the settings file or tool input.
     * @param minValue Smallest accepted tap count.
     * @param fallback Value to keep when the raw one is unusable.
     * @return The clamped tap count, or @p fallback when out of range.
     */
    [[nodiscard]] inline std::uint32_t
    readShadowTaps(std::int64_t value, std::uint32_t const minValue, std::uint32_t fallback)
    {
        if (value < static_cast<std::int64_t>(MIN_SHADOW_TAPS) ||
            value > static_cast<std::int64_t>(MAX_SHADOW_TAPS))
        {
            return fallback;
        }
        if (static_cast<std::uint32_t>(value) < minValue)
        {
            return fallback;
        }
        return static_cast<std::uint32_t>(value);
    }

    /// @brief Mirror the soft-shadow part of the OpenCL rendering settings.
    [[nodiscard]] inline ShadowConfig readShadow(RenderingSettings const & settings)
    {
        auto const taps = static_cast<std::uint32_t>(std::max(settings.shadowTapCount, 0.f));
        return {.tapCount = taps,
                .fastTapCount = taps,
                .softnessMm = settings.shadowSoftness,
                .fastSoftnessMm = settings.shadowSoftness,
                .exitThreshold = settings.shadowExitThreshold,
                .fastExitThreshold = settings.shadowExitThreshold};
    }

    /**
     * @brief Apply the configuration to the OpenCL rendering settings.
     * @return true when anything changed, i.e. the view has to be invalidated
     */
    inline bool applyShadow(RenderingSettings & settings, ShadowConfig const & config)
    {
        auto const clamped = clampShadow(config);
        auto const tapCount = static_cast<float>(clamped.tapCount);
        auto const changed = settings.shadowSoftness != clamped.softnessMm ||
                             settings.shadowExitThreshold != clamped.exitThreshold ||
                             settings.shadowTapCount != tapCount;
        settings.shadowSoftness = clamped.softnessMm;
        settings.shadowExitThreshold = clamped.exitThreshold;
        settings.shadowTapCount = tapCount;
        return changed;
    }

    /// @brief Mirror the soft-shadow part of a backend-neutral snapshot.
    [[nodiscard]] inline ShadowConfig readShadow(RenderSettingsSnapshot const & settings)
    {
        return {.tapCount = settings.shadowTapCount,
                .fastTapCount = settings.shadowFastTapCount,
                .softnessMm = settings.shadowSoftnessMm,
                .fastSoftnessMm = settings.shadowFastSoftnessMm,
                .exitThreshold = settings.shadowExitThreshold,
                .fastExitThreshold = settings.shadowFastExitThreshold};
    }

    /// @brief True while the snapshot requests the soft-shadow term.
    [[nodiscard]] inline bool isShadowEnabled(RenderSettingsSnapshot const & settings) noexcept
    {
        return (settings.flags & RENDER_FLAG_DISABLE_SHADOWS) == 0u;
    }

    /// @brief Set or clear the soft-shadow flag on a backend-neutral snapshot.
    inline void setShadowEnabled(RenderSettingsSnapshot & settings, bool const enabled) noexcept
    {
        if (enabled)
        {
            settings.flags &= ~RENDER_FLAG_DISABLE_SHADOWS;
        }
        else
        {
            settings.flags |= RENDER_FLAG_DISABLE_SHADOWS;
        }
        settings.shadowsEnabled = enabled;
    }

    /**
     * @brief Apply the configuration to a backend-neutral snapshot.
     * @return true when anything changed, i.e. the view has to be invalidated
     */
    inline bool applyShadow(RenderSettingsSnapshot & settings, ShadowConfig const & config)
    {
        auto const clamped = clampShadow(config);
        auto const changed =
          settings.shadowSoftnessMm != clamped.softnessMm ||
          settings.shadowFastSoftnessMm != clamped.fastSoftnessMm ||
          settings.shadowExitThreshold != clamped.exitThreshold ||
          settings.shadowFastExitThreshold != clamped.fastExitThreshold ||
          settings.shadowTapCount != clamped.tapCount ||
          settings.shadowFastTapCount != clamped.fastTapCount;
        settings.shadowSoftnessMm = clamped.softnessMm;
        settings.shadowFastSoftnessMm = clamped.fastSoftnessMm;
        settings.shadowExitThreshold = clamped.exitThreshold;
        settings.shadowFastExitThreshold = clamped.fastExitThreshold;
        settings.shadowTapCount = clamped.tapCount;
        settings.shadowFastTapCount = clamped.fastTapCount;
        return changed;
    }

    /**
     * @brief Pack a configuration into the soft-shadow slot of the frame uniforms.
     * @param fast true when the caller selected the RENDER_FLAG_FAST_SHADOW preview path.
     *
     * Layout: x penumbra softness k (mm), y exit threshold, z tap count. As for ambient occlusion
     * the two quality tiers share one slot, so the caller picks the tier and the shader only ever
     * marches the values it is handed.
     */
    [[nodiscard]] inline std::array<float, 3> packShadow(ShadowConfig const & config, bool const fast)
    {
        auto const clamped = clampShadow(config);
        auto const tapCount = fast ? clamped.fastTapCount : clamped.tapCount;
        auto const softness = fast ? clamped.fastSoftnessMm : clamped.softnessMm;
        auto const exitThreshold = fast ? clamped.fastExitThreshold : clamped.exitThreshold;
        return {softness, exitThreshold, static_cast<float>(tapCount)};
    }
} // namespace gladius::compute