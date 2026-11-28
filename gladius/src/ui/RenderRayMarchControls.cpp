#include "RenderRayMarchControls.h"

#include "imgui.h"

#include <algorithm>
#include <cstdint>

namespace gladius::ui
{
    using compute::DEFAULT_PREVIEW_RAY_STEPS;
    using compute::DEFAULT_RAY_STEPS;
    using compute::DEFAULT_TRAVEL_DISTANCE_MM;
    using compute::MAX_RAY_STEPS;
    using compute::MIN_PREVIEW_RAY_STEPS;
    using compute::MIN_RAY_STEPS;
    using compute::RayMarchConfig;

    namespace
    {
        /// Highest travel distance offered by the slider, far beyond any build volume.
        constexpr float MAX_TRAVEL_DISTANCE_MM = 1000000.0f;

        /// Smallest travel distance offered, useful for very small models.
        constexpr float MIN_TRAVEL_DISTANCE_MM = 1.0f;

        /// @brief Draw one integer budget slider, clamped into [minValue, maxValue].
        bool stepSlider(char const * label,
                        std::uint32_t & value,
                        std::uint32_t const minValue,
                        std::uint32_t const maxValue,
                        float const itemWidth,
                        char const * tooltip)
        {
            auto editable = static_cast<int>(value);
            ImGui::SetNextItemWidth(itemWidth);
            bool const changed = ImGui::SliderInt(
              label, &editable, static_cast<int>(minValue), static_cast<int>(maxValue));
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("%s", tooltip);
            }
            if (changed)
            {
                value =
                  std::clamp(static_cast<std::uint32_t>(std::max(editable, 0)), minValue, maxValue);
            }
            return changed;
        }
    } // namespace

    bool renderRayMarchControls(RayMarchConfig & config, float const itemWidth)
    {
        bool changed = false;

        changed |= stepSlider("Max Ray Steps",
                              config.maxRaySteps,
                              MIN_RAY_STEPS,
                              MAX_RAY_STEPS,
                              itemWidth,
                              "Highest number of steps a full-quality ray may take.\n"
                              "Raise it when deep or near-tangent rays stay unfinished,\n"
                              "lower it to save time on simple models.");

        changed |= stepSlider("Preview Ray Steps",
                              config.previewMaxRaySteps,
                              MIN_PREVIEW_RAY_STEPS,
                              MAX_RAY_STEPS,
                              itemWidth,
                              "Step budget while the camera or parameters are being edited.\n"
                              "Always clamped to the full-quality budget above.");

        ImGui::SetNextItemWidth(itemWidth);
        changed |= ImGui::SliderFloat("Max Travel Distance",
                                      &config.maxTravelDistanceMm,
                                      MIN_TRAVEL_DISTANCE_MM,
                                      MAX_TRAVEL_DISTANCE_MM,
                                      "%.0f mm");
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip(
              "How far a ray may travel before it is given up on.\n"
              "Rays leaving the build volume stop here instead of marching forever.");
        }

        // A reset has to be reachable even for an already-clamped configuration.
        if (ImGui::Button("Reset ray-march budgets"))
        {
            config = RayMarchConfig{};
            changed = true;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Restore %d / %d steps and %.0f mm.",
                              static_cast<int>(DEFAULT_RAY_STEPS),
                              static_cast<int>(DEFAULT_PREVIEW_RAY_STEPS),
                              DEFAULT_TRAVEL_DISTANCE_MM);
        }

        return changed;
    }
} // namespace gladius::ui
