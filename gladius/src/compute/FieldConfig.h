#pragma once

#include "compute/RenderContracts.h"
#include "kernel/types.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace gladius::compute
{
    /**
     * @brief Backend-neutral SDF-field and print-stack overlay parameters.
     *
     * The slice overlay and the repeated stack ghosts used to be fixed-size boxes baked into
     * each marcher, so a tall model produced a slice too thin to read and a stack too dense to
     * tell apart. Every default here reproduces the previously hardcoded behaviour.
     */
    struct FieldConfig
    {
        /// Thickness of the slab that carries the distance-field colouring (mm).
        float sliceThicknessMm{DEFAULT_FIELD_SLICE_THICKNESS_MM};
        /// Vertical repeat distance of the stack ghosts (mm).
        float stackHeightMm{DEFAULT_FIELD_STACK_HEIGHT_MM};
        /// Thickness of one stack ghost slab (mm).
        float stackThicknessMm{DEFAULT_FIELD_STACK_THICKNESS_MM};
    };

    /// @brief Clamp every knob into the range the shaders tolerate.
    [[nodiscard]] inline FieldConfig clampField(FieldConfig const & config)
    {
        auto const clamp = [](float const value, float const minValue, float const maxValue)
        {
            return std::isfinite(value) ? std::clamp(value, minValue, maxValue) : minValue;
        };
        return {.sliceThicknessMm = clamp(config.sliceThicknessMm,
                                          MIN_FIELD_SLICE_THICKNESS_MM,
                                          MAX_FIELD_SLICE_THICKNESS_MM),
                .stackHeightMm =
                  clamp(config.stackHeightMm, MIN_FIELD_STACK_HEIGHT_MM, MAX_FIELD_STACK_HEIGHT_MM),
                .stackThicknessMm = clamp(config.stackThicknessMm,
                                          MIN_FIELD_STACK_THICKNESS_MM,
                                          MAX_FIELD_STACK_THICKNESS_MM)};
    }

    /// @brief Mirror the field-overlay part of the OpenCL rendering settings.
    [[nodiscard]] inline FieldConfig readField(RenderingSettings const & settings)
    {
        return clampField(
          {.sliceThicknessMm = settings.fieldSliceThickness,
           .stackHeightMm = settings.fieldStackHeight,
           .stackThicknessMm = settings.fieldStackThickness});
    }

    /**
     * @brief Apply the configuration to the OpenCL rendering settings.
     * @return true when anything changed, i.e. the view has to be invalidated
     */
    inline bool applyField(RenderingSettings & settings, FieldConfig const & config)
    {
        auto const clamped = clampField(config);
        auto const changed = settings.fieldSliceThickness != clamped.sliceThicknessMm ||
                             settings.fieldStackHeight != clamped.stackHeightMm ||
                             settings.fieldStackThickness != clamped.stackThicknessMm;
        settings.fieldSliceThickness = clamped.sliceThicknessMm;
        settings.fieldStackHeight = clamped.stackHeightMm;
        settings.fieldStackThickness = clamped.stackThicknessMm;
        return changed;
    }

    /// @brief Mirror the field-overlay part of a backend-neutral snapshot.
    [[nodiscard]] inline FieldConfig readField(RenderSettingsSnapshot const & settings)
    {
        return {.sliceThicknessMm = settings.fieldSliceThicknessMm,
                .stackHeightMm = settings.fieldStackHeightMm,
                .stackThicknessMm = settings.fieldStackThicknessMm};
    }

    /// @brief True while the snapshot requests the distance-field overlay.
    [[nodiscard]] inline bool
    isFieldOverlayEnabled(RenderSettingsSnapshot const & settings) noexcept
    {
        return (settings.flags & RENDER_FLAG_SHOW_FIELD) != 0u;
    }

    /// @brief Set or clear the distance-field overlay flag on a backend-neutral snapshot.
    inline void
    setFieldOverlayEnabled(RenderSettingsSnapshot & settings, bool const enabled) noexcept
    {
        if (enabled)
        {
            settings.flags |= RENDER_FLAG_SHOW_FIELD;
        }
        else
        {
            settings.flags &= ~RENDER_FLAG_SHOW_FIELD;
        }
        settings.fieldOverlayEnabled = enabled;
    }

    /// @brief True while the snapshot requests the repeated print-stack overlay.
    [[nodiscard]] inline bool
    isStackOverlayEnabled(RenderSettingsSnapshot const & settings) noexcept
    {
        return (settings.flags & RENDER_FLAG_SHOW_STACK) != 0u;
    }

    /// @brief Set or clear the print-stack overlay flag on a backend-neutral snapshot.
    inline void
    setStackOverlayEnabled(RenderSettingsSnapshot & settings, bool const enabled) noexcept
    {
        if (enabled)
        {
            settings.flags |= RENDER_FLAG_SHOW_STACK;
        }
        else
        {
            settings.flags &= ~RENDER_FLAG_SHOW_STACK;
        }
        settings.stackOverlayEnabled = enabled;
    }

    /**
     * @brief Apply the configuration to a backend-neutral snapshot.
     * @return true when anything changed, i.e. the view has to be invalidated
     */
    inline bool applyField(RenderSettingsSnapshot & settings, FieldConfig const & config)
    {
        auto const clamped = clampField(config);
        auto const changed = settings.fieldSliceThicknessMm != clamped.sliceThicknessMm ||
                             settings.fieldStackHeightMm != clamped.stackHeightMm ||
                             settings.fieldStackThicknessMm != clamped.stackThicknessMm;
        settings.fieldSliceThicknessMm = clamped.sliceThicknessMm;
        settings.fieldStackHeightMm = clamped.stackHeightMm;
        settings.fieldStackThicknessMm = clamped.stackThicknessMm;
        return changed;
    }

    /**
     * @brief Pack a configuration into the field slot of the frame uniforms.
     *
     * Layout: x slice thickness, y stack repeat height, z stack slab thickness. The marcher
     * divides by the stack height to place the ghosts, so a zero there would produce NaNs;
     * clamping the packed value keeps that from ever reaching the shader.
     */
    [[nodiscard]] inline std::array<float, 4> packField(FieldConfig const & config)
    {
        auto const clamped = clampField(config);
        return {clamped.sliceThicknessMm, clamped.stackHeightMm, clamped.stackThicknessMm, 0.0f};
    }
} // namespace gladius::compute