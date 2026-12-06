#include "RenderShadowControls.h"

#include "compute/RenderContracts.h"
#include "imgui.h"

#include <algorithm>

namespace gladius::ui
{
    using compute::MAX_SHADOW_EXIT_THRESHOLD;
    using compute::MAX_SHADOW_SOFTNESS_MM;
    using compute::MAX_SHADOW_TAPS;
    using compute::MIN_SHADOW_EXIT_THRESHOLD;
    using compute::MIN_SHADOW_SOFTNESS_MM;
    using compute::MIN_SHADOW_TAPS;

    bool renderShadowControls(compute::RenderSettingsSnapshot & settings, float const itemWidth)
    {
        bool changed = false;

        if (ImGui::Checkbox("Shadows", &settings.shadowsEnabled))
        {
            changed = true;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Soft penumbra from marching toward the light.\n"
                              "Disable it for flat, fully lit shading, or to isolate\n"
                              "shadow noise from the rest of the render.");
        }
        if (!settings.shadowsEnabled)
        {
            // Sliders stay visible but frozen so the configured values remain readable.
            ImGui::BeginDisabled();
        }

        ImGui::SetNextItemWidth(itemWidth);
        if (ImGui::SliderInt("Shadow Taps",
                             reinterpret_cast<int *>(&settings.shadowTapCount),
                             static_cast<int>(MIN_SHADOW_TAPS),
                             static_cast<int>(MAX_SHADOW_TAPS)))
        {
            // The coarse tier is a strictly cheaper version of the same knob, so a lower
            // full-quality budget also lowers the preview budget.
            settings.shadowFastTapCount = std::min(settings.shadowFastTapCount,
                                                   settings.shadowTapCount);
            changed = true;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Distance samples taken toward the light.\n"
                              "More taps give a smoother penumbra but cost more per pixel.\n"
                              "Preview and low-quality tiers use a lower count.");
        }

        ImGui::SetNextItemWidth(itemWidth);
        if (ImGui::SliderFloat("Shadow Softness",
                               &settings.shadowSoftnessMm,
                               MIN_SHADOW_SOFTNESS_MM,
                               MAX_SHADOW_SOFTNESS_MM,
                               "%.2f mm"))
        {
            settings.shadowFastSoftnessMm = settings.shadowSoftnessMm;
            changed = true;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Penumbra width of the adaptive shadow march (iq's k).\n"
                              "Larger values soften the shadows and widen the\n"
                              "shadow transition; smaller values sharpen them.");
        }

        ImGui::SetNextItemWidth(itemWidth);
        if (ImGui::SliderFloat("Shadow Threshold",
                               &settings.shadowExitThreshold,
                               MIN_SHADOW_EXIT_THRESHOLD,
                               MAX_SHADOW_EXIT_THRESHOLD,
                               "%.4f"))
        {
            settings.shadowFastExitThreshold = settings.shadowExitThreshold;
            changed = true;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Result below which the march stops because the point\n"
                              "is fully shadowed. Raising it censors noise early\n"
                              "and speeds the march up.");
        }

        if (!settings.shadowsEnabled)
        {
            ImGui::EndDisabled();
        }

        return changed;
    }
} // namespace gladius::ui