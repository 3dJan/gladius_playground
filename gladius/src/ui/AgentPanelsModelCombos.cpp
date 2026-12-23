// Model picker for the Design Agent composer card: the primary model combo and the
// fallback selection combo, both sized by the card toolbar layout.

#include "AgentPanels.h"

#include <IconsFontAwesome5.h>
#include <imgui.h>

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

namespace gladius::ui
{
    std::size_t AgentPanels::countSelectableModels() const
    {
        // Exactly what the composer picker can offer, so the footer can reserve the rows the
        // picker ends up drawing without guessing.
        std::size_t count = 0u;
        for (auto const & prof : m_providerProfiles)
        {
            for (auto const & mdl : prof.models)
            {
                if (isModelUsable(prof, mdl))
                {
                    ++count;
                }
            }
        }
        return count;
    }

    void AgentPanels::renderModelCombos(PromptInput::ToolbarLayout const & layout, int row)
    {
        std::vector<agent::ModelSelection> allChoices;
        std::vector<std::string> allLabels;
        for (auto const & prof : m_providerProfiles)
        {
            for (auto const & mdl : prof.models)
            {
                if (!isModelUsable(prof, mdl))
                {
                    continue;
                }
                allChoices.push_back(agent::ModelSelection{prof.id, mdl});
                allLabels.push_back(prof.name + " / " + mdl);
            }
        }
        if (allChoices.empty())
        {
            // Nothing is seeded any more, so the empty state has to say what to do about it. The
            // hint lives on the row above, the action keeps a row of its own, which is the split
            // measureFooter reserves height for.
            bool const anyProfile = !m_providerProfiles.empty();
            if (row + 1 == layout.rowCount)
            {
                // The action owns the row that also carries expand and send, so it gets the host
                // width left of those buttons.
                if (ImGui::Button(reinterpret_cast<char const *>(ICON_FA_EXCLAMATION_TRIANGLE
                                                                " Setup Provider Wizard"),
                                  ImVec2(layout.hostWidth, layout.rowHeight)))
                {
                    openProviderSetupWizard();
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("%s",
                                      anyProfile
                                        ? "Fetch the model list in Settings and add a model, with the "
                                          "API key if the provider needs one"
                                        : "Add a provider and its API key in Settings, then pick a "
                                          "model here");
                }
                return;
            }

            // The hint sits directly above the action; any further reserved row stays empty so the
            // message is never printed twice.
            if (row + 2 == layout.rowCount)
            {
                ImGui::TextDisabled("%s %s",
                                    ICON_FA_INFO_CIRCLE,
                                    anyProfile ? "No model added to the configured providers"
                                               : "No provider configured yet");
            }
            return;
        }

        // The combos always live on the last toolbar row; a declared extra row belongs to the empty
        // state only, so it must not draw them a second time.
        if (row + 1 != layout.rowCount || !layout.drawCombos)
        {
            return;
        }

        // A chip glyph marks the combo as the model picker without spending width on a label.
        // The preview keeps the full "provider / model" text only while it fits; otherwise it
        // falls back to the model name so nothing in the composer is ever elided mid-word.
        // ImGui draws the combo arrow as its own box at the right edge and lets the preview text
        // run under it, so the label has to stop in front of that box instead of relying on clipping.
        auto fitLabel = [&](std::string const & icon, std::vector<std::string> const & candidates)
        {
            ImGuiStyle const & style = ImGui::GetStyle();
            float const arrowBoxWidth =
              ImGui::CalcTextSize(ICON_FA_CARET_DOWN).x + style.FramePadding.x * 2.f;
            float const textBudget = layout.comboWidth - arrowBoxWidth - style.ItemInnerSpacing.x;
            float const prefixWidth = ImGui::CalcTextSize((icon + " ").c_str()).x;
            for (auto const & candidate : candidates)
            {
                if (!candidate.empty()
                    && prefixWidth + ImGui::CalcTextSize(candidate.c_str()).x <= textBudget)
                {
                    return candidate;
                }
            }
            return candidates.back();
        };

        std::string selectedFull;
        std::string selectedModel;
        for (std::size_t i = 0; i < allChoices.size(); ++i)
        {
            if (allChoices[i] != m_primarySelection)
            {
                continue;
            }
            selectedFull = allLabels[i];
            selectedModel = allChoices[i].model;
            break;
        }

        std::string const primaryLabel = std::string(ICON_FA_MICROCHIP) + " "
                                         + fitLabel(ICON_FA_MICROCHIP,
                                                    {selectedFull, selectedModel, "Model"});

        auto showModelTooltip = [&](agent::ModelSelection const & sel) {
            if (!ImGui::IsItemHovered())
            {
                return;
            }
            for (auto const & prof : m_providerProfiles)
            {
                if (prof.id != sel.profileId)
                {
                    continue;
                }
                std::string text = std::string("Model: ") + prof.name + " / " + sel.model;
                auto mit = prof.modelMetadata.find(sel.model);
                if (mit != prof.modelMetadata.end())
                {
                    auto const & meta = mit->second;
                    std::string const ctxStr = meta.contextLength > 0
                                                 ? (std::to_string(meta.contextLength / 1000) + "k")
                                                 : "unknown";
                    text += "\nPrice: " + meta.formatPriceSummary();
                    text += "\nContext: " + ctxStr;
                    if (meta.maxOutputTokens > 0)
                    {
                        text +=
                          "\nMax output: " + std::to_string(meta.maxOutputTokens / 1000) + "k";
                    }
                }
                else if (agent::isLocalEndpoint(prof.endpoint))
                {
                    text += "\nLocal model (free / no API cost)";
                }
                else
                {
                    text += "\nPrice info not queried";
                }
                text += "\nVision: ";
                text += agent::modelSupportsVision(prof, sel.model) ? "Yes" : "No";
                if (!m_orchestratorSelection.model.empty() && sel == m_primarySelection)
                {
                    text += "\nOrchestrator/Solver: " + m_orchestratorSelection.model;
                }
                else if (sel == m_primarySelection)
                {
                    text += std::string("\nOrchestrator/Solver: same model, effort ")
                            + agent::toString(m_orchestratorReasoningEffort);
                }
                ImGui::SetTooltip("%s", text.c_str());
                break;
            }
        };

        ImGui::SetNextItemWidth(layout.comboWidth);
        if (ImGui::BeginCombo("##PrimaryModel", primaryLabel.c_str()))
        {
            for (auto const & prof : m_providerProfiles)
            {
                std::vector<std::string> availModels;
                for (auto const & mdl : prof.models)
                {
                    if (isModelUsable(prof, mdl))
                    {
                        availModels.push_back(mdl);
                    }
                }
                if (availModels.empty())
                {
                    continue;
                }
                ImGui::PushID(prof.id.c_str());
                ImGui::SeparatorText(prof.name.c_str());
                for (auto const & mdl : availModels)
                {
                    agent::ModelSelection const sel{prof.id, mdl};
                    bool const selected = sel == m_primarySelection;
                    if (ImGui::Selectable(mdl.c_str(), selected))
                    {
                        m_primarySelection = sel;
                        applyModelContextLimit();
                        saveSettings();
                    }
                    showModelTooltip(sel);
                    if (selected)
                    {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        showModelTooltip(m_primarySelection);
        ImGui::SameLine();
        std::string const fbPreview
          = m_fallbackSelections.empty()
              ? std::string(ICON_FA_LAYER_GROUP) + " Fallbacks"
              : (std::string(ICON_FA_LAYER_GROUP) + " Fallbacks ("
                 + std::to_string(m_fallbackSelections.size()) + ")");
        ImGui::SetNextItemWidth(layout.comboWidth);
        if (ImGui::BeginCombo("##FallbackModels", fbPreview.c_str()))
        {
            for (auto const & prof : m_providerProfiles)
            {
                std::vector<std::string> availModels;
                for (auto const & mdl : prof.models)
                {
                    if (isModelUsable(prof, mdl))
                    {
                        availModels.push_back(mdl);
                    }
                }
                if (availModels.empty())
                {
                    continue;
                }
                ImGui::PushID(prof.id.c_str());
                ImGui::SeparatorText(prof.name.c_str());
                for (auto const & mdl : availModels)
                {
                    agent::ModelSelection const sel{prof.id, mdl};
                    auto it = std::find(
                      m_fallbackSelections.begin(), m_fallbackSelections.end(), sel);
                    bool checked = it != m_fallbackSelections.end();
                    if (ImGui::Checkbox(mdl.c_str(), &checked))
                    {
                        if (checked && it == m_fallbackSelections.end())
                        {
                            m_fallbackSelections.push_back(sel);
                        }
                        else if (!checked && it != m_fallbackSelections.end())
                        {
                            m_fallbackSelections.erase(it);
                        }
                        saveSettings();
                    }
                    showModelTooltip(sel);
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
    }
} // namespace gladius::ui
