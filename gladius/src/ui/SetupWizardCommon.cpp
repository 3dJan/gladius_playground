#include "SetupWizardCommon.h"

#include <imgui.h>

namespace gladius::ui::setupWizard
{
    void renderStepHeader(int step, int totalSteps)
    {
        ImGui::Text("Step %d of %d", step + 1, totalSteps);
        ImGui::Separator();
    }

    void renderPresetList(std::vector<char const *> const & labels, int & selectedIndex)
    {
        for (int i = 0; i < static_cast<int>(labels.size()); ++i)
        {
            if (ImGui::RadioButton(labels[static_cast<std::size_t>(i)], selectedIndex == i))
            {
                selectedIndex = i;
            }
        }
    }

    NavAction renderNavigation(bool showBack, char const * forwardLabel, bool forwardEnabled)
    {
        NavAction action = NavAction::None;
        if (showBack)
        {
            if (ImGui::Button("< Back"))
            {
                action = NavAction::Back;
            }
            ImGui::SameLine();
        }
        ImGui::BeginDisabled(!forwardEnabled);
        if (ImGui::Button(forwardLabel))
        {
            action = NavAction::Forward;
        }
        ImGui::EndDisabled();
        return action;
    }

} // namespace gladius::ui::setupWizard
