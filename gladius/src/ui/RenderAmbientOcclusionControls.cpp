#include "RenderAmbientOcclusionControls.h"

#include "compute/RenderContracts.h"
#include "imgui.h"

namespace gladius::ui
{
    using compute::MAX_AO_INTENSITY;
    using compute::MAX_AO_TAP_SPACING_MM;
    using compute::MAX_AO_TAPS;
    using compute::MIN_AO_INTENSITY;
    using compute::MIN_AO_TAP_SPACING_MM;
    using compute::MIN_AO_TAPS;

    bool renderAmbientOcclusionControls(compute::RenderSettingsSnapshot & settings,
                                        bool & enabled,
                                        float const itemWidth)
    {
        bool changed = false;

        if (ImGui::Checkbox("Ambient Occlusion", &enabled))
        {
            changed = true;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Screen-space darkening of concavities.\n"
                              "Disable it to compare the raw shading, or to isolate\n"
                              "banding artifacts from the rest of the render.");
        }
        if (!enabled)
        {
            // Sliders stay visible but frozen so the configured values remain readable.
            ImGui::BeginDisabled();
        }

        ImGui::SetNextItemWidth(itemWidth);
        if (ImGui::SliderInt("AO Taps",
                             reinterpret_cast<int *>(&settings.aoTapCount),
                             static_cast<int>(MIN_AO_TAPS),
                             static_cast<int>(MAX_AO_TAPS)))
        {
            changed = true;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Surface samples taken along the normal.\n"
                              "More taps resolve narrow cavities but cost more per pixel.\n"
                              "Fewer taps make the sample radii visible as contour bands.");
        }

        ImGui::SetNextItemWidth(itemWidth);
        if (ImGui::SliderFloat("AO Spacing",
                               &settings.aoTapSpacingMm,
                               MIN_AO_TAP_SPACING_MM,
                               MAX_AO_TAP_SPACING_MM,
                               "%.3f mm"))
        {
            settings.aoFastTapSpacingMm = settings.aoTapSpacingMm;
            changed = true;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Distance between consecutive AO samples.\n"
                              "Wider spacing reaches further into concavities,\n"
                              "narrower spacing keeps the shading smoother.");
        }

        ImGui::SetNextItemWidth(itemWidth);
        if (ImGui::SliderFloat("AO Intensity",
                               &settings.aoIntensity,
                               MIN_AO_INTENSITY,
                               MAX_AO_INTENSITY,
                               "%.1f"))
        {
            changed = true;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("How strongly accumulated occlusion darkens the surface.\n"
                              "Lower it to soften harsh contact shadows.");
        }

        if (!enabled)
        {
            ImGui::EndDisabled();
        }

        return changed;
    }
} // namespace gladius::ui