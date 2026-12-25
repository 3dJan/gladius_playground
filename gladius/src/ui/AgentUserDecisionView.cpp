#include "AgentUserDecisionView.h"

#include "AgentPanelMetrics.h"
#include "AgentPanelWidgets.h"
#include "SignalColors.h"

#include <IconsFontAwesome5.h>
#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <string>
#include <utility>

namespace gladius::ui
{
    namespace
    {
        bool hasText(std::string const & text)
        {
            return text.find_first_not_of(" \t\r\n") != std::string::npos;
        }

        float wrappedLines(char const * text, float width)
        {
            auto const lines = agentWidgets::measureWrappedLines(text, width);
            return static_cast<float>(std::max<std::size_t>(1u, lines.size()));
        }

        float controlHeight()
        {
            return std::max(ImGui::GetFrameHeight(), minTouchTargetHeight());
        }

        float freeTextHeight(agent::UserQuestionInput input)
        {
            return input == agent::UserQuestionInput::Text
                     ? ImGui::GetFontSize() * 3.2f
                     : ImGui::GetFrameHeight();
        }

        bool validChoice(agent::UserQuestion const & question, int choice)
        {
            return choice >= 0 && static_cast<std::size_t>(choice) < question.options.size();
        }

        std::string decisionContext(agent::UserQuestion const & question)
        {
            std::string context;
            if (question.questionNumber > 0 && question.questionLimit > 0)
            {
                context = "Question " + std::to_string(question.questionNumber) + " of "
                          + std::to_string(question.questionLimit);
            }
            if (question.input != agent::UserQuestionInput::Buttons
                && validChoice(question, question.recommended))
            {
                if (!context.empty())
                {
                    context += "  ·  ";
                }
                context += "Recommended: "
                           + question.options[static_cast<std::size_t>(question.recommended)];
            }
            return context;
        }
    } // namespace

    void AgentUserDecisionView::reset() noexcept
    {
        m_draft = Draft{};
    }

    void AgentUserDecisionView::syncDraft(agent::UserQuestion const & question)
    {
        if (m_draft.questionId == question.id && m_draft.input == question.input)
        {
            if (!validChoice(question, m_draft.choice) && m_draft.choice != -1)
            {
                m_draft.choice = -1;
            }
            return;
        }

        m_draft = Draft{};
        m_draft.questionId = question.id;
        m_draft.input = question.input;
        if (question.input == agent::UserQuestionInput::Checkbox)
        {
            m_draft.choiceMade = question.defaultChoice == 0 || question.defaultChoice == 1;
            m_draft.checked = question.defaultChoice == 1;
        }
        else if (question.input == agent::UserQuestionInput::Dropdown
                 && validChoice(question, question.defaultChoice))
        {
            m_draft.choice = question.defaultChoice;
        }
    }

    float AgentUserDecisionView::measure(agent::UserQuestion const & question, float width) const
    {
        ImGuiStyle const & style = ImGui::GetStyle();
        float const fontSize = ImGui::GetFontSize();
        float const lineHeight = ImGui::GetTextLineHeightWithSpacing();
        float const padding = fontSize * agentMetrics::cardPadding;
        float const innerWidth = std::max(1.f, width - padding * 2.f - 2.f);
        float height = padding * 2.f;
        auto addRow = [&](float rowHeight) { height += rowHeight + style.ItemSpacing.y; };

        addRow(lineHeight);
        addRow(wrappedLines(question.question.c_str(), innerWidth) * lineHeight);
        if (!question.reason.empty())
        {
            addRow(wrappedLines(question.reason.c_str(), innerWidth) * lineHeight);
        }
        std::string const context = decisionContext(question);
        if (!context.empty())
        {
            addRow(wrappedLines(context.c_str(), innerWidth) * lineHeight);
        }
        if (!question.nodeId.empty())
        {
            addRow(lineHeight);
        }

        switch (question.input)
        {
        case agent::UserQuestionInput::Buttons:
            for (std::size_t i = 0; i < question.options.size(); ++i)
            {
                (void) i;
                addRow(controlHeight());
            }
            break;
        case agent::UserQuestionInput::Checkbox:
        case agent::UserQuestionInput::Dropdown:
            addRow(controlHeight());
            addRow(controlHeight());
            break;
        case agent::UserQuestionInput::Text:
            break;
        }

        addRow(lineHeight);
        addRow(freeTextHeight(question.input));
        addRow(controlHeight());
        addRow(controlHeight());
        return height;
    }

    std::optional<agent::UserAnswer>
    AgentUserDecisionView::renderStructuredAnswer(agent::UserQuestion const & question)
    {
        std::optional<agent::UserAnswer> answer;
        switch (question.input)
        {
        case agent::UserQuestionInput::Buttons:
            for (std::size_t i = 0; i < question.options.size(); ++i)
            {
                ImGui::PushID(static_cast<int>(i));
                std::string label = question.options[i];
                if (label.empty())
                {
                    label = "Option " + std::to_string(i + 1u);
                }
                if (static_cast<int>(i) == question.recommended)
                {
                    label += "  (recommended)";
                }
                if (ImGui::Button(label.c_str(), ImVec2(-1.f, 0.f)))
                {
                    agent::UserAnswer selected;
                    selected.choice = question.options[i];
                    answer = std::move(selected);
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("%s", question.options[i].c_str());
                }
                ImGui::PopID();
                if (answer.has_value())
                {
                    break;
                }
            }
            break;
        case agent::UserQuestionInput::Dropdown:
        {
            std::string preview = "Select an option";
            if (validChoice(question, m_draft.choice))
            {
                preview = question.options[static_cast<std::size_t>(m_draft.choice)];
            }
            ImGui::SetNextItemWidth(-1.f);
            if (ImGui::BeginCombo("##decisionDropdown", preview.c_str()))
            {
                for (std::size_t i = 0; i < question.options.size(); ++i)
                {
                    ImGui::PushID(static_cast<int>(i));
                    if (ImGui::Selectable(question.options[i].c_str(),
                                          static_cast<int>(i) == m_draft.choice))
                    {
                        m_draft.choice = static_cast<int>(i);
                    }
                    ImGui::PopID();
                }
                ImGui::EndCombo();
            }
            bool const valid = validChoice(question, m_draft.choice);
            ImGui::BeginDisabled(!valid);
            if (ImGui::Button("Use selection", ImVec2(-1.f, 0.f)) && valid)
            {
                agent::UserAnswer selected;
                selected.choice = question.options[static_cast<std::size_t>(m_draft.choice)];
                answer = std::move(selected);
            }
            ImGui::EndDisabled();
            break;
        }
        case agent::UserQuestionInput::Checkbox:
            if (question.options.size() == 2u)
            {
                std::string label = question.options[1] + "##decisionCheckbox";
                if (ImGui::Checkbox(label.c_str(), &m_draft.checked))
                {
                    m_draft.choiceMade = true;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Unchecked: %s", question.options[0].c_str());
                }
                ImGui::BeginDisabled(!m_draft.choiceMade);
                if (ImGui::Button("Use selection", ImVec2(-1.f, 0.f)) && m_draft.choiceMade)
                {
                    agent::UserAnswer selected;
                    selected.choice = question.options[m_draft.checked ? 1u : 0u];
                    answer = std::move(selected);
                }
                ImGui::EndDisabled();
            }
            break;
        case agent::UserQuestionInput::Text:
            break;
        }
        return answer;
    }

    std::optional<agent::UserAnswer>
    AgentUserDecisionView::renderFreeTextAnswer(agent::UserQuestion const & question)
    {
        ImGui::TextDisabled("%s",
                            question.input == agent::UserQuestionInput::Text
                              ? "Your answer"
                              : "Or write your own answer");
        bool submitRequested = false;
        ImGui::SetNextItemWidth(-1.f);
        if (question.input == agent::UserQuestionInput::Text)
        {
            ImGui::InputTextMultiline("##decisionText",
                                      &m_draft.text,
                                      ImVec2(-1.f, ImGui::GetFontSize() * 3.2f));
        }
        else
        {
            submitRequested = ImGui::InputTextWithHint(
              "##decisionText",
              "Describe what you want instead...",
              &m_draft.text,
              ImGuiInputTextFlags_EnterReturnsTrue);
        }

        bool const valid = hasText(m_draft.text);
        ImGui::BeginDisabled(!valid);
        bool const clicked = ImGui::Button("Send answer", ImVec2(-1.f, 0.f));
        ImGui::EndDisabled();
        if (!valid || (!submitRequested && !clicked))
        {
            return std::nullopt;
        }

        agent::UserAnswer answer;
        answer.customText = m_draft.text;
        return answer;
    }

    std::optional<agent::UserAnswer>
    AgentUserDecisionView::renderAssumedAnswer(agent::UserQuestion const & question)
    {
        if (!ImGui::SmallButton("Let the agent decide"))
        {
            return std::nullopt;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Continue with the agent's recommendation as an assumption");
        }

        agent::UserAnswer answer;
        answer.assumed = true;
        int selected = question.defaultChoice;
        if (!validChoice(question, selected))
        {
            selected = question.recommended;
        }
        if (validChoice(question, selected))
        {
            answer.choice = question.options[static_cast<std::size_t>(selected)];
        }
        else if (!question.options.empty())
        {
            answer.choice = question.options.front();
        }
        else
        {
            answer.customText = "Proceed with best engineering judgment";
        }
        return answer;
    }

    void AgentUserDecisionView::render(agent::UserQuestion const & question,
                                       agent::UserDecisionHandoff & handoff)
    {
        syncDraft(question);
        float const width = std::max(1.f, ImGui::GetContentRegionAvail().x);
        float const height = measure(question, width);
        float const fontSize = ImGui::GetFontSize();
        float const padding = fontSize * agentMetrics::cardPadding;

        ImVec4 cardBackground = ImGui::GetStyleColorVec4(ImGuiCol_ChildBg);
        cardBackground.w = 1.f;
        ImVec4 cardBorder = colorInfo();
        cardBorder.w = 0.38f;
        ImGui::PushStyleColor(ImGuiCol_ChildBg, cardBackground);
        ImGui::PushStyleColor(ImGuiCol_Border, cardBorder);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, fontSize * agentMetrics::cardRounding);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padding, padding));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, fontSize * 0.25f);

        std::optional<agent::UserAnswer> answer;
        if (ImGui::BeginChild("##userDecisionCard",
                              ImVec2(width, height),
                              true,
                              ImGuiWindowFlags_NoScrollbar))
        {
            ImGui::PushID(question.id.c_str());
            ImGui::TextColored(colorWarn(), "%s  Your input is needed", ICON_FA_QUESTION_CIRCLE);
            ImGui::TextWrapped("%s", question.question.c_str());
            if (!question.reason.empty())
            {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                ImGui::TextWrapped("%s", question.reason.c_str());
                ImGui::PopStyleColor();
            }
            std::string const context = decisionContext(question);
            if (!context.empty())
            {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                ImGui::TextWrapped("%s", context.c_str());
                ImGui::PopStyleColor();
            }
            if (!question.nodeId.empty())
            {
                ImGui::TextDisabled("Context: %s", question.nodeId.c_str());
            }

            answer = renderStructuredAnswer(question);
            if (!answer.has_value())
            {
                answer = renderFreeTextAnswer(question);
            }
            if (!answer.has_value())
            {
                answer = renderAssumedAnswer(question);
            }
            ImGui::PopID();
        }
        ImGui::EndChild();

        ImGui::PopStyleVar(4);
        ImGui::PopStyleColor(2);
        if (!answer.has_value())
        {
            return;
        }
        if (answer->assumed)
        {
            handoff.answerAssumed(std::move(*answer));
        }
        else if (!answer->customText.empty())
        {
            handoff.answerText(answer->customText);
        }
        else
        {
            handoff.answerOption(answer->choice);
        }
        reset();
    }
} // namespace gladius::ui
