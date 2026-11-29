#include "AgentPanels.h"

#include "../ConfigManager.h"

#include <algorithm>
#include <imgui.h>

namespace gladius::ui
{
    namespace
    {
        /// @brief Saves an effort under its own key and drops it when the model cannot accept it
        void persistEffort(ConfigManager * configManager, char const * key, agent::ReasoningEffort effort)
        {
            if (configManager == nullptr)
            {
                return;
            }
            configManager->setValue<std::string>("Agent", key, agent::toString(effort));
            configManager->save();
        }

        /**
         * @brief Combo of the selectable efforts for one role
         * @details Levels the model does not advertise are disabled rather than hidden, so the list
         *          stays stable and still explains what the endpoint reported.
         */
        bool renderEffortCombo(char const * label,
                               agent::ReasoningEffort & effort,
                               std::vector<agent::ReasoningEffort> const & advertised,
                               char const * tooltip)
        {
            int index = 0;
            for (int i = 0; i < static_cast<int>(agent::kReasoningEfforts.size()); ++i)
            {
                if (effort == agent::kReasoningEfforts[i])
                {
                    index = i;
                }
            }
            bool changed = false;
            if (ImGui::BeginCombo(label, agent::toDisplayString(effort)))
            {
                for (int i = 0; i < static_cast<int>(agent::kReasoningEfforts.size()); ++i)
                {
                    auto const candidate = agent::kReasoningEfforts[i];
                    bool const selectable = advertised.empty()
                                            || candidate == agent::ReasoningEffort::Auto
                                            || std::find(advertised.begin(), advertised.end(), candidate)
                                                 != advertised.end();
                    if (!selectable)
                    {
                        ImGui::BeginDisabled();
                    }
                    if (ImGui::Selectable(agent::toDisplayString(candidate), effort == candidate))
                    {
                        effort = candidate;
                        changed = true;
                    }
                    if (!selectable)
                    {
                        ImGui::EndDisabled();
                    }
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("%s", tooltip);
            }
            return changed;
        }
    } // namespace

    void AgentPanels::renderReasoningEffortTunables()
    {
        auto const primaryAdvertised = advertisedReasoningEfforts(m_primarySelection);
        if (renderEffortCombo("Primary effort",
                              m_primaryReasoningEffort,
                              primaryAdvertised,
                              "Hidden-reasoning effort the primary model is asked for on every turn.\n"
                              "Auto sends nothing and inherits the server default."))
        {
            persistEffort(m_configManager, "primaryReasoningEffort", m_primaryReasoningEffort);
        }

        auto const orchestratorAdvertised = advertisedReasoningEfforts(orchestratorModel());
        if (renderEffortCombo("Orchestrator effort",
                              m_orchestratorReasoningEffort,
                              orchestratorAdvertised,
                              "Effort for the Orchestrator/problem-solver pass, which can be the same\n"
                              "model as the primary and differ only here."))
        {
            persistEffort(m_configManager, "orchestratorReasoningEffort", m_orchestratorReasoningEffort);
        }
    }

    agent::ModelSelection AgentPanels::orchestratorModel() const
    {
        return orchestratorEscalationEnabled() ? m_orchestratorSelection : m_primarySelection;
    }

    bool AgentPanels::orchestratorEscalationEnabled() const
    {
        return !m_orchestratorSelection.profileId.empty() && !m_orchestratorSelection.model.empty();
    }
} // namespace gladius::ui
