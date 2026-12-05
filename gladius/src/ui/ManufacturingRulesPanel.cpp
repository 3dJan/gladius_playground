#include "ManufacturingRulesPanel.h"

#include "../design/DesignGraph.h"

#include <IconsFontAwesome5.h>
#include <imgui.h>

#include <string>

namespace gladius::ui
{
    namespace
    {
        void drawLimitFloat(char const * label, double & value)
        {
            ImGui::InputDouble(label, &value, 0.0, 0.0, "%.3f");
        }
    } // namespace

    void ManufacturingRulesPanel::render(bool & open,
                                         design::DesignGraph * graph,
                                         design::ManufacturingRuleCatalog & catalogue,
                                         std::filesystem::path const & userFile)
    {
        if (!open)
        {
            m_syncedFromGraph = false;
            return;
        }

        // Re-seed the working copy from the graph whenever the window is freshly opened.
        auto const * overrideSet =
          (graph != nullptr && graph->ruleSetOverride().has_value()) ? &*graph->ruleSetOverride() : nullptr;
        std::string const activeId = overrideSet != nullptr
                                       ? overrideSet->id
                                       : (graph != nullptr ? graph->ruleSetId()
                                                           : (!catalogue.ruleSets().empty()
                                                                ? catalogue.ruleSets().front().id
                                                                : std::string{}));
        if (!m_syncedFromGraph || m_syncedActiveId != activeId)
        {
            if (overrideSet != nullptr)
            {
                m_working = *overrideSet;
            }
            else if (auto const * found = catalogue.find(activeId))
            {
                m_working = *found;
            }
            else if (!catalogue.ruleSets().empty())
            {
                m_working = catalogue.ruleSets().front();
            }
            m_selectedId = m_working.id;
            m_syncedActiveId = activeId;
            m_statusMessage.clear();
            m_syncedFromGraph = true;
        }

        ImGui::SetNextWindowSize(ImVec2(560.0f, 620.0f), ImGuiCond_FirstUseEver);
        if (!ImGui::Begin(ICON_FA_WRENCH " Manufacturing Rules", &open))
        {
            ImGui::End();
            return;
        }

        // --- Rule set selection ------------------------------------------------------------
        std::string comboItems;
        int current = 0;
        int index = 0;
        for (auto const & set : catalogue.ruleSets())
        {
            comboItems += (set.displayName.empty() ? set.id : set.id + " - " + set.displayName);
            comboItems += '\0';
            if (set.id == m_selectedId)
            {
                current = index;
            }
            ++index;
        }
        if (!comboItems.empty() && ImGui::Combo("Rule set", &current, comboItems.c_str(), index))
        {
            m_selectedId = catalogue.ruleSets()[static_cast<std::size_t>(current)].id;
            if (auto const * found = catalogue.find(m_selectedId))
            {
                m_working = *found;
            }
        }
        ImGui::Text("Family: %s   Active in design: %s", m_working.family.c_str(), activeId.c_str());
        if (m_working.isUnconstrained())
        {
            ImGui::TextWrapped(
              "No constraints: no DfAM rule is checked and printability metrics are not measured. "
              "Enable a rule below to start validating against it.");
        }

        // --- Rules -------------------------------------------------------------------------
        if (ImGui::BeginTable("rules", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg))
        {
            ImGui::TableSetupColumn("Rule");
            ImGui::TableSetupColumn("Enabled");
            ImGui::TableSetupColumn("Severity");
            ImGui::TableHeadersRow();
            for (auto & rule : m_working.rules)
            {
                // Table cells push only the column index, so each row needs its own ID source.
                ImGui::PushID(rule.id.c_str());
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(rule.id.c_str());
                ImGui::TableNextColumn();
                ImGui::Checkbox("##enabled", &rule.enabled);
                ImGui::TableNextColumn();
                int severityInt = static_cast<int>(rule.severity);
                if (ImGui::Combo("##severity", &severityInt, "Error\0Warning\0Info\0", 3))
                {
                    rule.severity = static_cast<design::RuleSeverity>(severityInt);
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }

        // --- Limits ------------------------------------------------------------------------
        auto & limits = m_working.limits;
        if (ImGui::CollapsingHeader("Limits", ImGuiTreeNodeFlags_DefaultOpen))
        {
            drawLimitFloat("Min wall thickness (mm)", limits.minWallThicknessMm);
            drawLimitFloat("Max overhang angle (deg)", limits.maxOverhangAngleDeg);
            drawLimitFloat("Max unsupported overhang ratio", limits.maxUnsupportedOverhangRatio);
            drawLimitFloat("Max bridge length (mm)", limits.maxBridgeLengthMm);
            drawLimitFloat("Min clearance (mm)", limits.minClearanceMm);
            drawLimitFloat("Max trapped powder volume (mm3)", limits.maxTrappedPowderVolumeMm3);
            drawLimitFloat("Min evacuation opening area (mm2)", limits.minEvacuationOpeningAreaMm2);
            for (int axis = 0; axis < 3; ++axis)
            {
                std::string const label = std::string("Build volume ") + char('x' + axis) + " (mm)";
                ImGui::InputDouble(label.c_str(), &limits.maxBuildVolumeMm[axis], 0.0, 0.0, "%.1f");
            }
        }

        // --- Actions -----------------------------------------------------------------------
        ImGui::Separator();
        bool const canApply = graph != nullptr;
        if (!canApply)
        {
            ImGui::TextDisabled("Editing is disabled while a design run is in progress.");
        }
        ImGui::BeginDisabled(!canApply);
        if (ImGui::Button(ICON_FA_CHECK " Apply to design"))
        {
            graph->setRuleSetOverride(m_working);
            m_statusMessage = "Applied rule set \"" + m_working.id + "\" to the current design.";
        }
        ImGui::SameLine();
        if (ImGui::Button(ICON_FA_SYNC_ALT " Reset to preset"))
        {
            if (auto const * found = catalogue.find(m_selectedId))
            {
                m_working = *found;
                m_statusMessage = "Reset to the shipped preset.";
            }
        }
        ImGui::SameLine();
        if (ImGui::Button(ICON_FA_SAVE " Save as user default"))
        {
            if (userFile.empty())
            {
                m_statusMessage = "No user config file available.";
            }
            else if (catalogue.saveUserOverride(userFile, m_working))
            {
                catalogue.upsert(m_working);
                m_statusMessage = "Saved to " + userFile.string();
            }
            else
            {
                m_statusMessage = "Writing the user default file failed.";
            }
        }
        ImGui::EndDisabled();
        if (!m_statusMessage.empty())
        {
            ImGui::TextColored(ImVec4(0.6f, 0.9f, 0.6f, 1.0f), "%s", m_statusMessage.c_str());
        }
        ImGui::End();
    }
} // namespace gladius::ui
