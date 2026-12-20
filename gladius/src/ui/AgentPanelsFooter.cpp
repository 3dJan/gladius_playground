// Footer half of the Design Agent panel: the pinned status line, run controls and the composer
// card layout. The card's attachments live in AgentPanelsAttachments.cpp and its model pickers in
// AgentPanelsModelCombos.cpp; panel layout and the workflow tree stay in AgentPanelsUi.cpp, state
// and run control in AgentPanels.cpp.

#include "AgentPanelMetrics.h"
#include "AgentPanelText.h"
#include "AgentPanelWidgets.h"
#include "AgentPanels.h"
#include "SignalColors.h"

#include <IconsFontAwesome5.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace gladius::ui
{
    namespace
    {
        /// @brief Width a normal button occupies in a SameLine row, including its frame padding.
        float buttonWidth(char const * label)
        {
            return ImGui::CalcTextSize(label).x + ImGui::GetStyle().FramePadding.x * 2.f;
        }

        /// @brief Removes leading and trailing whitespace
        std::string trimmed(std::string const & text)
        {
            auto const first = text.find_first_not_of(" \t\r\n");
            if (first == std::string::npos)
            {
                return {};
            }
            auto const last = text.find_last_not_of(" \t\r\n");
            return text.substr(first, last - first + 1);
        }

        /// @brief Banner continue button with its explanation tooltip
        bool limitContinueButton(char const * label, char const * tooltip)
        {
            if (!ImGui::Button(label))
            {
                return false;
            }
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("%s", tooltip);
            }
            return true;
        }

        /// @brief Leading glyph of a single-choice row
        char const * radioGlyph(bool selected)
        {
            return selected ? ICON_FA_DOT_CIRCLE : ICON_FA_CIRCLE;
        }

        /// @brief Leading glyph of a toggle row
        char const * toggleGlyph(bool selected)
        {
            return selected ? ICON_FA_TOGGLE_ON : ICON_FA_TOGGLE_OFF;
        }

        /**
         * @brief One row of the mode popup: state glyph, label and hover help.
         * @details The theme's selected background is quiet, so the glyph carries the state and
         *          the row tint only reinforces it.
         * @return True when the row was activated
         */
        bool modeEntry(char const * glyph,
                       char const * label,
                       bool selected,
                       char const * tooltip,
                       bool keepOpen = false)
        {
            std::string const text = std::string(glyph) + "  " + label;
            ImGui::PushID(label);
            bool const activated = ImGui::Selectable(
              text.c_str(), selected, keepOpen ? ImGuiSelectableFlags_DontClosePopups : 0);
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("%s", tooltip);
            }
            ImGui::PopID();
            return activated;
        }
    } // namespace

    float AgentPanels::measureControlRowHeight() const
    {
        // Compact tool buttons are square and font-derived, so the row keeps its proportions at
        // any UI scale and matches the composer's icon buttons. On touch surfaces the shared
        // minimum target applies, exactly as iconButton() sizes them when drawn.
        return std::max({ImGui::GetFrameHeight(),
                         agentMetrics::compactButtonHeight * ImGui::GetFontSize(),
                         minTouchTargetHeight()});
    }

    std::vector<float> AgentPanels::measureIdleButtonWidths() const
    {
        float const size = measureControlRowHeight();
        // Attach-image, image-URL and paste-image come from renderImageControls; the rest of the
        // idle tool row lives in renderControlRow (clear, history, stats, settings).
        return {size, size, size, size, size, size, size};
    }

    std::size_t AgentPanels::measureControlRows()
    {
        if (m_running.load())
        {
            // The idle tool row is not drawn while a run is active.
            return 0u;
        }
        // SameLine wrapping decides how many rows the tool row needs; measure it the same way the
        // buttons are drawn so the pinned footer can never be clipped.
        return PromptInput::countWrappedRows(measureIdleButtonWidths(),
                                             m_prompt.cardOuterWidth(),
                                             ImGui::GetStyle().ItemSpacing.x);
    }

    float AgentPanels::measureStatusLineHeight()
    {
        // The status line carries the run controls inline, so it is as tall as those buttons.
        float height = std::max(ImGui::GetTextLineHeightWithSpacing(),
                                measureControlRowHeight() + ImGui::GetStyle().FramePadding.y);
        if (m_running.load())
        {
            // renderStatusLine() breaks to a second line when the status text, with its queued
            // count, no longer leaves room for the pause/stop buttons. Charge that line here too.
            float const buttonsWidth
              = measureControlRowHeight() * 2.f + ImGui::GetStyle().ItemSpacing.x;
            float const textWidth
              = std::max({ImGui::CalcTextSize(ICON_FA_CIRCLE_NOTCH " Waiting for the model").x,
                          ImGui::CalcTextSize("Limit reached").x,
                          ImGui::CalcTextSize("Paused").x,
                          agentText::humaniseName(m_activeToolName).empty()
                            ? 0.f
                            : ImGui::CalcTextSize(ICON_FA_CIRCLE_NOTCH " ").x
                                + ImGui::CalcTextSize(
                                    agentText::humaniseName(m_activeToolName).c_str())
                                        .x})
              + (m_steering.empty()
                   ? 0.f
                   : ImGui::GetStyle().ItemSpacing.x
                       + ImGui::CalcTextSize(ICON_FA_COMMENT_DOTS " Queued: 99").x);
            if (textWidth > ImGui::GetContentRegionAvail().x - buttonsWidth)
            {
                height += ImGui::GetTextLineHeightWithSpacing();
            }
        }
        return height;
    }

    void AgentPanels::applyComposerMetrics()
    {
        using namespace agentMetrics;
        float const fontSize = ImGui::GetFontSize();
        PromptInput::Config config = m_prompt.config();
        // One line by default: the draft's composer is a chat field, not a large text block. The
        // field still grows to maxLines when the draft needs it.
        config.minLines = 1;
        config.maxLines = 6;
        config.minHeight = fontSize * composerMinHeight;
        config.maxHeight = fontSize * 8.f;
        config.iconButtonSize = fontSize * sendButtonSize;
        config.trailingMargin = fontSize * 0.60f;
        config.attachmentThumbSize = fontSize * 2.1f;
        config.placeholder = "Ask for a change...";
        config.cardPadding = std::max(4.f, fontSize * 0.30f);
        config.cardRounding = fontSize * cardRounding;
        config.minComboWidth = fontSize * 6.f;
        m_prompt.setConfig(config);
        // The picker swaps its combos for a hint line plus a full width setup action while nothing
        // is selectable, so it needs one toolbar row more than the combos would.
        m_prompt.setExtraToolbarRows(countSelectableModels() == 0u ? 1 : 0);
    }

    AgentPanels::FooterMetrics AgentPanels::measureFooter()
    {
        ImGuiStyle const & style = ImGui::GetStyle();
        FooterMetrics metrics;
        applyComposerMetrics();
        metrics.statusLineHeight = measureStatusLineHeight();
        metrics.controlRows = measureControlRows();
        metrics.controlRowsHeight
          = static_cast<float>(metrics.controlRows)
            * (measureControlRowHeight() + style.ItemSpacing.y);

        bool awaiting = false;
        {
            std::lock_guard<std::mutex> lock(m_confirmMutex);
            awaiting = m_awaitingConfirmation && !m_confirmationResolved;
        }
        if (awaiting)
        {
            float const lines = std::max(
              1.f, std::ceil(ImGui::CalcTextSize(m_pendingConfirmPrompt.c_str(), nullptr, true).x
                             / std::max(1.f,
                                        m_prompt.cardOuterWidth())));
            metrics.confirmationHeight = lines * ImGui::GetTextLineHeightWithSpacing()
                                       + ImGui::GetFrameHeight() + style.ItemSpacing.y * 2.f;
        }
        // renderErrorLine() wraps the message before the action buttons, so the last text line
        // always leaves room for them.
        std::string const activeError = !m_lastError.empty() ? errorSummary() : m_lastToolError;
        metrics.errorLineHeight = 0.f;
        if (!activeError.empty())
        {
            float const textWidth = std::max(1.f, ImGui::GetContentRegionAvail().x
                                                    - style.ItemSpacing.x
                                                    - measureErrorActionsWidth());
            float const lines = static_cast<float>(
              std::max<std::size_t>(1u, agentWidgets::measureWrappedLines(activeError.c_str(), textWidth).size()));
            metrics.errorLineHeight = lines * ImGui::GetTextLineHeightWithSpacing();
        }
        metrics.replyCardHeight = measureReplyCard();
        metrics.userDecisionHeight = m_userDecisions.peek() ? userDecisionHeight() : 0.f;
        metrics.limitBannerHeight = measureLimitBanner();
        metrics.imageUrlRowHeight = measureImageUrlRow();

        // The workflow keeps a preferred minimum height; whatever is left belongs to the composer.
        // When even that minimum would push the card past its floor, the scroll area shrinks: a
        // clipped composer hides an action, a short workflow list only hides scrollable content.
        constexpr float workflowPreferredFloor = 120.f;
        float const overhead = metrics.statusLineHeight + metrics.controlRowsHeight
                             + metrics.confirmationHeight + metrics.userDecisionHeight
                             + metrics.errorLineHeight + metrics.replyCardHeight
                             + metrics.limitBannerHeight + metrics.imageUrlRowHeight;
        float const contentHeight = std::max(0.f, ImGui::GetContentRegionAvail().y);
        float const workflowFloor
          = std::clamp(contentHeight - overhead - m_prompt.minimumCardHeight(),
                       0.f,
                       workflowPreferredFloor);
        metrics.composer
          = m_prompt.measureCard(std::max(0.f, contentHeight - overhead - workflowFloor),
                                 m_pendingImages.size());
        metrics.totalHeight = overhead + metrics.composer.cardHeight;
        return metrics;
    }

    bool AgentPanels::iconButton(char const * icon, char const * tooltip)
    {
        float const size = std::max(measureControlRowHeight(), minTouchTargetHeight());
        // A square icon button cannot afford the theme's horizontal frame padding: the padded text
        // rect becomes narrower than the glyph and ImGui left-aligns it instead of centering it.
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                            ImVec2(0.f, ImGui::GetStyle().FramePadding.y));
        bool const clicked = ImGui::Button(icon, ImVec2(size, size));
        ImGui::PopStyleVar();
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("%s", tooltip);
        }
        return clicked;
    }

    void AgentPanels::renderStatusLine()
    {
        bool const running = m_running.load();
        bool const paused = m_runControl.isPaused();
        bool awaiting = false;
        {
            std::lock_guard<std::mutex> lock(m_confirmMutex);
            awaiting = m_awaitingConfirmation && !m_confirmationResolved;
        }

        // Status line: meaningful operation names, never a bare elapsed-time spinner. The run
        // controls sit inline on the right so the line is the single place to steer a running job.
        char const * statusText = nullptr;
        ImVec4 statusColor = ImGui::GetStyleColorVec4(ImGuiCol_Text);
        if (running && m_pendingLimitKind.has_value())
        {
            statusText = "Limit reached";
            statusColor = colorWarn();
        }
        else if (running && paused)
        {
            statusText = "Paused";
            statusColor = colorWarn();
        }
        else if (running)
        {
            // A retry is the most useful thing the status line can report: without it a stalled
            // endpoint looks like one endless model turn.
            if (!m_retryNotice.empty())
            {
                ImGui::TextColored(colorWarn(), "%s %s", ICON_FA_SYNC, m_retryNotice.c_str());
            }
            // The notch glyph is the activity mark; it is static, the text names the operation.
            else if (!m_activeToolName.empty())
            {
                ImGui::TextColored(colorInfo(),
                                   "%s %s",
                                   ICON_FA_CIRCLE_NOTCH,
                                   agentText::humaniseName(m_activeToolName).c_str());
            }
            else
            {
                ImGui::TextColored(colorInfo(), "%s Waiting for the model", ICON_FA_CIRCLE_NOTCH);
            }
        }
        else if (awaiting)
        {
            statusText = "Action required: approve or decline below";
            statusColor = colorWarn();
        }
        else if (m_awaitingUserReply)
        {
            statusText = "Agent is waiting for your reply";
            statusColor = colorWarn();
        }
        else if (isDesignComplete(uiGraph()))
        {
            statusText = "Design complete";
            statusColor = colorOk();
        }
        else if (!m_conversation.empty())
        {
            statusText = "Ready";
            statusColor = colorInfo();
        }
        if (statusText != nullptr)
        {
            ImGui::TextColored(statusColor, "%s", statusText);
            // The tooltip belongs to the status text itself: checking IsItemHovered() later would
            // latch onto whatever item happened to be submitted last and override its tooltip.
            if (ImGui::IsItemHovered())
            {
                auto const & goal = uiGraph().goal();
                if (!goal.empty())
                {
                    ImGui::SetTooltip("%s", goal.c_str());
                }
            }
        }
        if (!running && !primaryModelSupportsVision())
        {
            ImGui::SameLine();
            ImGui::TextColored(colorWarn(), "%s No vision: viewport images are not sent", ICON_FA_EYE_SLASH);
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip(
                  "The selected model cannot see images. Visual checklist entries are rejected: "
                  "use measurable criteria (plane_intersection with thresholds, dimensions, "
                  "geometry, domain_bounds, interface, manufacturing) or ask the user to sign off.");
            }
        }

        if (std::size_t const queued = m_steering.size(); queued > 0)
        {
            ImGui::SameLine();
            ImGui::TextColored(colorWarn(), "%s Queued: %zu", ICON_FA_COMMENT_DOTS, queued);
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip(
                  "%zu message%s will reach the agent at the next model turn.\n"
                  "Attached images stay in the conversation from then on.",
                  queued, queued == 1 ? "" : "s");
            }
        }

        if (running)
        {
            // The tool row is empty while a run is active: the controls belong here instead.
            // Right-align them against the content edge, the way the composer aligns its buttons.
            float const buttonsWidth
              = measureControlRowHeight() * 2.f + ImGui::GetStyle().ItemSpacing.x;
            float const textMaxX = ImGui::GetCursorPosX()
                                 + std::max(0.f, ImGui::GetContentRegionAvail().x - buttonsWidth);
            if (ImGui::GetCursorPosX() > textMaxX)
            {
                ImGui::NewLine();
            }
            ImGui::SameLine(textMaxX);
            if (m_pendingLimitKind.has_value())
            {
                // Parked on a limit: the banner carries the two continue choices, so this
                // button is the plain one ("same limits for the next segment").
                if (iconButton(ICON_FA_PLAY, "Continue with a fresh budget for this segment"))
                {
                    continueAfterLimit(false);
                }
            }
            else if (paused)
            {
                if (iconButton(ICON_FA_PLAY, "Resume the current run"))
                {
                    m_runControl.resume();
                }
            }
            else if (iconButton(ICON_FA_PAUSE, "Pause the current run"))
            {
                m_runControl.requestPause();
            }
            ImGui::SameLine();
            if (iconButton(ICON_FA_STOP, "Stop the current run"))
            {
                stopRun();
            }
        }
        else
        {
            // The mode chip lives in the panel header; the status line keeps only run state.
        }
    }

    std::string AgentPanels::modeChipText() const
    {
        switch (m_policy.autonomy())
        {
        case agent::AutonomyLevel::AskFrequently:
            return std::string("Mode: ") + ICON_FA_QUESTION_CIRCLE + " Ask often " + ICON_FA_CARET_DOWN;
        case agent::AutonomyLevel::AskAtMajorDecisions:
            return std::string("Mode: ") + ICON_FA_USER_CIRCLE + " Ask at major decisions "
                 + ICON_FA_CARET_DOWN;
        case agent::AutonomyLevel::WorkAutonomously:
            return std::string("Mode: ") + ICON_FA_BOLT + " Autonomous " + ICON_FA_CARET_DOWN;
        }
        return std::string("Mode: ") + ICON_FA_USER + " Ask at major decisions "
             + ICON_FA_CARET_DOWN;
    }

    float AgentPanels::modeChipWidth() const
    {
        using namespace agentMetrics;
        std::string const text = modeChipText();
        return ImGui::CalcTextSize(text.c_str()).x + ImGui::GetFontSize() * chipPaddingX * 2.f;
    }

    void AgentPanels::drawHeaderModeChip(AgentPanelHeader::Commands const & commands)
    {
        // The mode chip lives in the panel header so it is visible in every run state. The header
        // draws with raw draw-list commands, so the chip is drawn the same way: an InvisibleButton
        // carries the hit test, the draw list paints the pill. The header rect comes from its
        // Commands, because the layout cursor was already moved past the header divider.
        using namespace agentMetrics;
        ImDrawList & drawList = *ImGui::GetWindowDrawList();
        float const fontSize = ImGui::GetFontSize();
        float const pad = AgentPanelHeader::padding();
        float const menuSize = AgentPanelHeader::menuWidth();
        ImVec2 const headerOrigin = commands.origin;
        float const headerRight = commands.right;
        std::string const text = modeChipText();
        ImVec2 const chipSize(modeChipWidth(),
                              ImGui::GetTextLineHeight() + fontSize * chipPaddingY * 2.f);
        // Right edge of the title row, opposite the kebab menu.
        float const chipX = headerRight - menuSize - pad * 0.5f - chipSize.x;
        float const chipY = headerOrigin.y + pad;
        ImGui::SetCursorScreenPos(ImVec2(chipX, chipY));
        ImGui::InvisibleButton("##agentModeChipHeader", chipSize);
        bool const chipClicked = ImGui::IsItemClicked();
        bool const chipHovered = ImGui::IsItemHovered();
        ImVec2 const chipMin = ImGui::GetItemRectMin();
        ImVec2 const chipMax = ImGui::GetItemRectMax();
        ImVec4 const chipColor = ImGui::GetStyleColorVec4(ImGuiCol_Text);
        agentWidgets::drawChip(drawList, chipMin, chipMax, chipColor, chipHovered);
        ImVec4 const labelText = chipColor;
        drawList.AddText(ImVec2(chipMin.x + fontSize * chipPaddingX,
                                chipMin.y + fontSize * chipPaddingY),
                         ImGui::GetColorU32(labelText),
                         text.c_str());
        if (chipClicked)
        {
            ImGui::OpenPopup("agentModePopup");
        }
        renderModePopup();
        if (chipHovered)
        {
#ifdef __EMSCRIPTEN__
            ImGui::SetTooltip("Agent mode - click to change.\n%s\n"
                              "The browser build always runs the single agent loop; the "
                              "hierarchical modes are desktop-only.",
#else
            ImGui::SetTooltip("Agent mode - click to change.\n%s",
#endif
                              m_policy.autonomy() == agent::AutonomyLevel::WorkAutonomously
                                ? "The agent decides on its own and never waits for you."
                                : (m_policy.autonomy() == agent::AutonomyLevel::AskFrequently
                                     ? "The agent asks before changing the model."
                                     : "The agent asks before big changes: commits, saves, exports."));
        }
    }

    std::string AgentPanels::effectiveModeText() const
    {
#ifdef __EMSCRIPTEN__
        return "Runs: single agent loop.";
#else
        // Mirrors the dispatch in AgentPanelsRun.cpp: the design session runs when either
        // topology flag is on, continuous develop wins inside it, and the fast path can still
        // short-circuit a simple request into the single agent.
        if (!m_useHierarchicalSession && !m_useContinuousDevelop)
        {
            std::string text = "Runs: single agent loop.";
            if (m_useDesignPlan)
            {
                text += " Concept plan is ignored without a session.";
            }
            return text;
        }
        std::string text = m_useContinuousDevelop
                             ? "Runs: design session - continuous checklist develop."
                             : "Runs: hierarchical design session.";
        if (m_simpleRequestFastPath)
        {
            text += " Simple requests may still take the fast path.";
        }
        return text;
#endif
    }

    void AgentPanels::renderModePopup()
    {
        if (!ImGui::BeginPopup("agentModePopup"))
        {
            return;
        }
        // The theme's selected row is nearly invisible; a text-tinted header keeps the state
        // readable without introducing a second accent colour into the agent panel.
        ImVec4 const textColor = ImGui::GetStyleColorVec4(ImGuiCol_Text);
        ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(textColor.x, textColor.y, textColor.z, 0.16f));
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered,
                              ImVec4(textColor.x, textColor.y, textColor.z, 0.10f));
        ImGui::PushStyleColor(ImGuiCol_HeaderActive,
                              ImVec4(textColor.x, textColor.y, textColor.z, 0.22f));

        ImGui::TextDisabled("Autonomy");
        auto const selectAutonomy = [this](agent::AutonomyLevel level)
        {
            m_policy.setAutonomy(level);
            saveSettings();
            ImGui::CloseCurrentPopup();
        };
        bool const asksOften = m_policy.autonomy() == agent::AutonomyLevel::AskFrequently;
        bool const asksAtDecisions =
          m_policy.autonomy() == agent::AutonomyLevel::AskAtMajorDecisions;
        bool const worksAlone = m_policy.autonomy() == agent::AutonomyLevel::WorkAutonomously;
        if (modeEntry(radioGlyph(asksOften),
                      "Ask often",
                      asksOften,
                      "The agent asks before changing the model."))
        {
            selectAutonomy(agent::AutonomyLevel::AskFrequently);
        }
        if (modeEntry(radioGlyph(asksAtDecisions),
                      "Ask at major decisions",
                      asksAtDecisions,
                      "The agent asks before big changes: commits, saves, exports."))
        {
            selectAutonomy(agent::AutonomyLevel::AskAtMajorDecisions);
        }
        if (modeEntry(radioGlyph(worksAlone),
                      "Work autonomously",
                      worksAlone,
                      "The agent decides on its own and never waits for you."))
        {
            selectAutonomy(agent::AutonomyLevel::WorkAutonomously);
        }

        ImGui::Separator();
        ImGui::TextDisabled("Topology");
#ifdef __EMSCRIPTEN__
        // The web run path always executes the single-agent AgentLoop, so the topology is
        // reported as fixed information instead of being changeable.
        ImGui::TextDisabled("%s  single agent loop", ICON_FA_INFO_CIRCLE);
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("In the browser the agent runs as one continuous loop on the\n"
                              "model. Requirements, decomposition and per-component reviews\n"
                              "need the desktop build.");
        }
#else
        if (modeEntry(toggleGlyph(m_useHierarchicalSession),
                      "Hierarchical design session",
                      m_useHierarchicalSession,
                      "Requirements, decomposition, one scoped agent per component, review "
                      "gate and library export.\nThe design session runs while this or "
                      "continuous develop is on.",
                      true))
        {
            m_useHierarchicalSession = !m_useHierarchicalSession;
            saveSettings();
        }
        if (modeEntry(toggleGlyph(m_useContinuousDevelop),
                      "Continuous checklist develop",
                      m_useContinuousDevelop,
                      "Requirements + deterministic checklist first, then one continuous "
                      "Develop & Validate loop on the live main assembly (cache-friendly, no "
                      "leaf isolation).\nTakes over the develop phase when the design session "
                      "runs.",
                      true))
        {
            m_useContinuousDevelop = !m_useContinuousDevelop;
            saveSettings();
        }
        if (modeEntry(toggleGlyph(m_useDesignPlan),
                      "Concept plan (recall + re-anchor)",
                      m_useDesignPlan,
                      "A bounded concept loop writes a design plan first; the plan card is "
                      "re-surfaced every turn, geometry edits wait for it, and a repetition "
                      "stall re-anchors on the active milestone.\nOnly used by the design "
                      "session.",
                      true))
        {
            m_useDesignPlan = !m_useDesignPlan;
            saveSettings();
        }
        if (modeEntry(toggleGlyph(m_simpleRequestFastPath),
                      "Fast path for simple requests",
                      m_simpleRequestFastPath,
                      "A request that is one obvious primitive runs in the single agent "
                      "instead of the three-phase session.\nComplex requests always use the "
                      "hierarchical session.",
                      true))
        {
            m_simpleRequestFastPath = !m_simpleRequestFastPath;
            saveSettings();
        }
#endif
        ImGui::Separator();
        ImGui::PushTextWrapPos(0.f);
        ImGui::TextDisabled("%s", effectiveModeText().c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor(3);
        ImGui::EndPopup();
    }

    std::string AgentPanels::errorSummary() const
    {
        // Show what the user can act on; the raw provider text stays in Developer diagnostics.
        return m_lastProviderError.isSet() ? m_lastProviderError.summarised()
                                           : ("Last error: " + m_lastError);
    }

    float AgentPanels::measureErrorActionsWidth() const
    {
        float const buttonGap = ImGui::GetStyle().ItemSpacing.x;
        float width = buttonWidth("Dismiss");
        if (!m_lastError.empty() && m_lastProviderError.isSettingsFixable())
        {
            width += buttonGap + buttonWidth("Configure providers");
        }
        if (!m_lastError.empty() && isRetryAvailable())
        {
            width += buttonGap + buttonWidth(ICON_FA_SYNC " Retry");
        }
        return width;
    }

    void AgentPanels::renderErrorLine()
    {
        if (m_lastError.empty() && m_lastToolError.empty())
        {
            return;
        }
        bool const isFatal = !m_lastError.empty();
        // Show what the user can act on; the raw provider text stays in Developer diagnostics.
        std::string const text = isFatal ? errorSummary() : m_lastToolError;
        // TextWrapPos is window-local. Wrapping before the action buttons keeps the last text
        // line short enough for them to stay on screen instead of being pushed past the edge.
        float const wrapWidth = std::max(ImGui::GetFontSize() * 3.f,
                                         ImGui::GetContentRegionAvail().x
                                           - ImGui::GetStyle().ItemSpacing.x
                                           - measureErrorActionsWidth());
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrapWidth);
        ImGui::TextColored(isFatal ? colorError() : colorWarn(), "%s", text.c_str());
        ImGui::PopTextWrapPos();
        if (ImGui::IsItemHovered())
        {
            if (isFatal)
            {
                ImGui::SetTooltip("%s", m_lastError.c_str());
            }
            else if (!m_lastToolErrorHint.empty())
            {
                ImGui::SetTooltip("%s", m_lastToolErrorHint.c_str());
            }
        }
        if (isFatal && m_lastProviderError.isSettingsFixable())
        {
            ImGui::SameLine();
            if (ImGui::SmallButton("Configure providers"))
            {
                m_showSettings = true;
            }
        }
        ImGui::SameLine();
        if (isFatal && isRetryAvailable())
        {
            // Resume the failed run rather than resend the prompt: the prompt is already the last
            // user message, so the user only has to say "try again" to the provider.
            if (ImGui::SmallButton(ICON_FA_SYNC " Retry##run"))
            {
                retryFailedRun();
            }
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("Runs the last prompt again on the same conversation.\n%s",
                                  errorSummary().c_str());
            }
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Dismiss##err"))
        {
            m_lastError.clear();
            m_lastToolError.clear();
            m_lastToolErrorHint.clear();
            m_lastProviderError = {};
            m_retryNotice.clear();
            m_autonomousRetries = 0;
            m_autoRetryPending = false;
        }
    }

    void AgentPanels::clearSession()
    {
        m_conversation.clear();
        m_providerSessionId.clear();
        m_activityLog.clear();
        m_lastError.clear();
        m_lastToolError.clear();
        m_lastToolErrorHint.clear();
        m_lastProviderError = {};
        m_retryNotice.clear();
        // Nothing is left to resume once the conversation is gone.
        m_lastRunPrompt.clear();
        m_lastRunAppended = false;
        m_pendingLimitKind.reset();
        m_pendingLimitError.clear();
        m_pendingLimitUsed = 0;
        m_lastAgentMessage.clear();
        m_awaitingUserReply = false;
        m_replyExpanded = false;
        m_streamingBuffer.clear();
        m_workflowAnimation.reset();
        if (!m_running.load())
        {
            m_liveTraceRecorder.reset();
        }
        {
            std::lock_guard<std::mutex> lock(m_traceHistoryMutex);
            m_sessionTraceHistory.clear();
        }
    }

    void AgentPanels::renderControlRow()
    {
        if (m_running.load())
        {
            // Pause/stop live on the status line while a run is active.
            return;
        }

        // Compact idle tool row: square icon buttons keep the footer short and match the composer.
        if (iconButton(ICON_FA_BROOM, "Clear the conversation and activity log"))
        {
            clearSession();
        }
        ImGui::SameLine();
        renderPromptHistoryButton();
        ImGui::SameLine();
        // Reference images attach to the next prompt. They live on this row so the composer card
        // stays a single chat field, the way the draft has it.
        renderImageControls();
        ImGui::SameLine();
        if (iconButton(ICON_FA_CHART_BAR, "Design Agent statistics (time, tokens, cache)"))
        {
            m_showStatsWindow = !m_showStatsWindow;
        }
        ImGui::SameLine();
        if (iconButton(ICON_FA_COG, "Provider settings"))
        {
            m_showSettings = !m_showSettings;
        }
    }

    void AgentPanels::recordPromptHistory(std::string const & prompt)
    {
        std::string const entry = trimmed(prompt);
        if (entry.empty())
        {
            return;
        }
        // Re-sending an older prompt moves it to the front instead of duplicating it.
        auto const existing = std::find(m_promptHistory.begin(), m_promptHistory.end(), entry);
        if (existing != m_promptHistory.end())
        {
            m_promptHistory.erase(existing);
        }
        m_promptHistory.insert(m_promptHistory.begin(), entry);
        if (m_promptHistory.size() > PROMPT_HISTORY_LIMIT)
        {
            m_promptHistory.resize(PROMPT_HISTORY_LIMIT);
        }
        savePromptHistory();
    }

    void AgentPanels::renderPromptHistoryButton()
    {
        if (iconButton(ICON_FA_HISTORY, "Previous prompts"))
        {
            ImGui::OpenPopup("##promptHistory");
        }
        if (!ImGui::BeginPopup("##promptHistory"))
        {
            return;
        }
        if (m_promptHistory.empty())
        {
            ImGui::TextDisabled("No prompts sent yet");
        }
        constexpr std::size_t labelChars = 60;
        for (std::size_t i = 0; i < m_promptHistory.size(); ++i)
        {
            auto const & prompt = m_promptHistory[i];
            std::string const label = agentText::historyLabel(prompt, labelChars);
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::Selectable(label.c_str()))
            {
                m_prompt.replaceDraft(prompt);
                ImGui::CloseCurrentPopup();
            }
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("%s", agentText::historyLabel(prompt, 400).c_str());
            }
            ImGui::PopID();
        }
        ImGui::EndPopup();
    }

    void AgentPanels::renderConfirmation()
    {
        std::lock_guard<std::mutex> lock(m_confirmMutex);
        if (!m_awaitingConfirmation || m_confirmationResolved)
        {
            return;
        }
        ImGui::TextWrapped("%s", m_pendingConfirmPrompt.c_str());
        if (ImGui::Button("Approve"))
        {
            m_confirmationApproved = true;
            m_confirmationResolved = true;
            m_confirmCv.notify_all();
        }
        ImGui::SameLine();
        if (ImGui::Button("Decline"))
        {
            m_confirmationApproved = false;
            m_confirmationResolved = true;
            m_confirmCv.notify_all();
        }
    }

    float AgentPanels::userDecisionHeight() const
    {
        auto const pending = m_userDecisions.peek();
        if (!pending.has_value())
        {
            return 0.f;
        }
        ImGuiStyle const & style = ImGui::GetStyle();
        float const lineHeight = ImGui::GetTextLineHeightWithSpacing();
        float const width = std::max(1.f, m_prompt.cardOuterWidth());
        // Question, optional reason and the option buttons stacked on their own lines.
        float lines = std::max(
          1.f,
          std::ceil(ImGui::CalcTextSize(pending->question.c_str(), nullptr, true).x / width));
        if (!pending->reason.empty())
        {
            lines += std::max(
              1.f,
              std::ceil(ImGui::CalcTextSize(pending->reason.c_str(), nullptr, true).x / width));
        }
        lines += static_cast<float>(pending->options.size());
        // Custom answer field plus the "decide yourself" escape hatch.
        lines += 2.f;
        return lines * lineHeight + ImGui::GetFrameHeight() + style.ItemSpacing.y * 3.f;
    }

    void AgentPanels::renderUserDecision()
    {
        auto const pending = m_userDecisions.peek();
        if (!pending.has_value())
        {
            return;
        }
        ImGui::PushStyleColor(ImGuiCol_Text, colorInfo());
        ImGui::TextWrapped("%s", pending->question.c_str());
        ImGui::PopStyleColor();
        if (!pending->reason.empty())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::TextWrapped("%s", pending->reason.c_str());
            ImGui::PopStyleColor();
        }

        auto const & options = pending->options;
        for (std::size_t i = 0; i < options.size(); ++i)
        {
            std::string label = options[i];
            if (static_cast<int>(i) == pending->recommended)
            {
                label += " (recommended)";
            }
            if (ImGui::Button(label.c_str()))
            {
                m_userDecisions.answerOption(options[i]);
                return;
            }
        }

        ImGui::InputText("##decisionText", &m_userDecisionText);
        if (!m_userDecisionText.empty() && ImGui::Button("Send answer"))
        {
            m_userDecisions.answerText(m_userDecisionText);
            m_userDecisionText.clear();
            return;
        }
        // Never let a run park on a question the user does not want to answer.
        if (ImGui::Button("Let the agent decide"))
        {
            std::string recommendedChoice;
            if (pending->recommended >= 0
                && static_cast<std::size_t>(pending->recommended) < options.size())
            {
                recommendedChoice = options[static_cast<std::size_t>(pending->recommended)];
            }
            m_userDecisions.answerAssumed(std::move(recommendedChoice));
            m_userDecisionText.clear();
        }
    }

    float AgentPanels::leadingControlsWidth()
    {
        // The card's toolbar carries only the model pickers and the trailing expand/submit pair;
        // the image controls live on the flat tool row above the card.
        return 0.f;
    }

    void AgentPanels::renderComposerToolbar(PromptInput::ToolbarLayout const & layout, int row)
    {
        // Only the model pickers live inside the card; the leading controls of the tool row above
        // are measured through leadingControlsWidth(). PromptInput breaks a wrapped second row onto
        // its own line, so the combos never need an explicit SameLine. The picker decides itself
        // which row it draws on, so its empty state can use the extra declared row.
        renderModelCombos(layout, row);
    }

    void AgentPanels::renderComposer(PromptInput::CardMetrics const & metrics)
    {
        PromptInput::SlotRenderer const attachments
          = [this](float) { renderPendingAttachments(); };
        PromptInput::ToolbarRenderer const toolbar
          = [this](PromptInput::ToolbarLayout const & layout, int row) {
                renderComposerToolbar(layout, row);
            };

        // The composer never goes dead: while a run is active a submit steers it instead of
        // starting a second one.
        PromptInput::RenderResult const promptResult
          = m_prompt.renderCard(metrics, attachments, toolbar, true);
        if (m_prompt.isFocused())
        {
            ImGuiIO const & io = ImGui::GetIO();
            if ((io.KeyCtrl || io.KeySuper) && ImGui::IsKeyPressed(ImGuiKey_V, false))
            {
                attachClipboardImage();
            }
        }
        if (promptResult.sendRequested)
        {
            submitComposer();
        }
        if (auto const expanded = m_prompt.renderExpandedWindow(true); expanded)
        {
            if (expanded->sendRequested)
            {
                submitComposer();
            }
        }
    }

    void AgentPanels::renderFooter()
    {
        // Autonomous mode does not wait for a human to press Retry on a failed run.
        maybeAutoRetryFailedRun();
        m_prompt.setLeadingToolbarWidth(leadingControlsWidth());
        FooterMetrics const metrics = measureFooter();
        renderStatusLine();
        renderErrorLine();
        renderControlRow();
        renderImageUrlRow();
        renderConfirmation();
        renderUserDecision();
        renderReplyCard();
        renderLimitBanner();
        renderComposer(metrics.composer);
    }

    float AgentPanels::measureLimitBanner() const
    {
        if (!m_pendingLimitKind.has_value())
        {
            return 0.f;
        }
        // Same text as renderLimitBanner(), so the wrap is measured at the real width.
        char text[128];
        std::snprintf(text,
                      sizeof(text),
                      "%s limit reached (%zu used)",
                      agent::agentLimitLabel(*m_pendingLimitKind),
                      m_pendingLimitUsed);
        float const lines = static_cast<float>(std::max<std::size_t>(
          1u,
          agentWidgets::measureWrappedLines(text, ImGui::GetContentRegionAvail().x).size()));
        // The buttons start on their own line; a second one can only be reached via SameLine.
        float const spacingX = ImGui::GetStyle().ItemSpacing.x;
        std::size_t const buttonRows
          = PromptInput::countWrappedRows({buttonWidth("Continue"), buttonWidth("Continue unlimited")},
                                          ImGui::GetContentRegionAvail().x,
                                          spacingX);
        return lines * ImGui::GetTextLineHeightWithSpacing()
             + static_cast<float>(buttonRows) * ImGui::GetFrameHeightWithSpacing();
    }

    void AgentPanels::renderLimitBanner()
    {
        if (!m_pendingLimitKind.has_value())
        {
            return;
        }
        // A limit is not a provider failure: say exactly which budget ran out and offer the two
        // ways to go on. The run is parked in the loop, waiting on the run control.
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x);
        ImGui::TextColored(colorWarn(), "%s limit reached (%zu used)",
                           agent::agentLimitLabel(*m_pendingLimitKind), m_pendingLimitUsed);
        ImGui::PopTextWrapPos();
        if (!m_pendingLimitError.empty() && ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("%s", m_pendingLimitError.c_str());
        }

        if (limitContinueButton("Continue", "Finish this segment with a fresh budget"))
        {
            continueAfterLimit(false);
        }
        ImGui::SameLine();
        if (limitContinueButton("Continue unlimited",
                                "Drop every limit for the rest of this run"))
        {
            continueAfterLimit(true);
        }
    }

    void AgentPanels::continueAfterLimit(bool unlimitedFromNow)
    {
        // Viewport reviews are counted in the tool context, which the loop cannot reset: give the
        // new segment a fresh budget, or lift the cap entirely when continuing unlimited.
        if (m_toolCtx != nullptr)
        {
            m_toolCtx->viewportReviewsUsed = 0;
            if (unlimitedFromNow)
            {
                m_toolCtx->maxViewportReviews = 0;
            }
        }
        if (unlimitedFromNow)
        {
            m_limits.maxModelTurns = 0;
            m_limits.maxToolCalls = 0;
            m_limits.maxViewportReviews = 0;
            m_limits.maxWallTime = std::chrono::milliseconds(0);
        }
        m_pendingLimitKind.reset();
        m_pendingLimitError.clear();
        m_pendingLimitUsed = 0;
        m_runControl.resume(unlimitedFromNow);
    }

} // namespace gladius::ui

