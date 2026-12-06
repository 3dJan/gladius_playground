#include "RenderFieldControls.h"

#include "compute/FieldConfig.h"
#include "compute/RenderContracts.h"
#include "imgui.h"

namespace gladius::ui
{
    using compute::MAX_FIELD_SLICE_THICKNESS_MM;
    using compute::MAX_FIELD_STACK_HEIGHT_MM;
    using compute::MAX_FIELD_STACK_THICKNESS_MM;
    using compute::MIN_FIELD_SLICE_THICKNESS_MM;
    using compute::MIN_FIELD_STACK_HEIGHT_MM;
    using compute::MIN_FIELD_STACK_THICKNESS_MM;

    bool renderFieldControls(compute::RenderSettingsSnapshot & settings, float const itemWidth)
    {
        bool changed = false;

        if (ImGui::Checkbox("Show Distance Field", &settings.fieldOverlayEnabled))
        {
            compute::setFieldOverlayEnabled(settings, settings.fieldOverlayEnabled);
            changed = true;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Colours a slab at the slice height by signed distance.\n"
                              "The slab has to contain the surface you are inspecting,\n"
                              "otherwise the overlay disappears into the model.");
        }

        ImGui::Checkbox("Show Print Stack", &settings.stackOverlayEnabled);
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Repeats a thin slice at a fixed vertical interval to preview\n"
                              "how the part looks when printed as a stack of layers.");
        }

        // Sliders stay visible but frozen so the configured values remain readable.
        if (!settings.fieldOverlayEnabled && !settings.stackOverlayEnabled)
        {
            ImGui::BeginDisabled();
        }

        ImGui::SetNextItemWidth(itemWidth);
        if (ImGui::SliderFloat("Field Thickness",
                               &settings.fieldSliceThicknessMm,
                               MIN_FIELD_SLICE_THICKNESS_MM,
                               MAX_FIELD_SLICE_THICKNESS_MM,
                               "%.2f mm"))
        {
            changed = true;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Thickness of the distance-field slab.\n"
                              "Raise it until the coloured band covers the whole slice.");
        }

        ImGui::SetNextItemWidth(itemWidth);
        if (ImGui::SliderFloat("Stack Spacing",
                               &settings.fieldStackHeightMm,
                               MIN_FIELD_STACK_HEIGHT_MM,
                               MAX_FIELD_STACK_HEIGHT_MM,
                               "%.2f mm"))
        {
            changed = true;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Vertical distance between repeated stack slices.\n"
                              "Match it to the layer height to preview a real print.");
        }

        ImGui::SetNextItemWidth(itemWidth);
        if (ImGui::SliderFloat("Stack Thickness",
                               &settings.fieldStackThicknessMm,
                               MIN_FIELD_STACK_THICKNESS_MM,
                               MAX_FIELD_STACK_THICKNESS_MM,
                               "%.2f mm"))
        {
            changed = true;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Thickness of one repeated stack slice.\n"
                              "Keep it below the spacing so the ghosts stay separate.");
        }

        if (!settings.fieldOverlayEnabled && !settings.stackOverlayEnabled)
        {
            ImGui::EndDisabled();
        }

        return changed;
    }
} // namespace gladius::ui