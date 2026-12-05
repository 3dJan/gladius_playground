#include "PromptInput.h"
#include "PromptInputShared.h"

#include <IconsFontAwesome5.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace gladius::ui
{
    namespace
    {
        ImVec4 transparent(ImVec4 color)
        {
            color.w = 0.f;
            return color;
        }

        /// @brief Primary-action blue of the submit button
        ImVec4 submitBlue()
        {
            return {0.16f, 0.42f, 0.82f, 1.f};
        }

        ImVec4 submitBlueHovered()
        {
            return {0.22f, 0.50f, 0.92f, 1.f};
        }

        ImVec4 submitBlueActive()
        {
            return {0.10f, 0.32f, 0.66f, 1.f};
        }
    } // namespace

    PromptInput::PromptInput(Config config)
      : m_config(config)
    {
    }

    std::string PromptInput::takeDraft()
    {
        return std::exchange(m_draft, std::string{});
    }

    void PromptInput::setDraft(std::string draft)
    {
        m_draft = std::move(draft);
    }

    bool PromptInput::appendTextFile(std::filesystem::path const & path, std::string & outError)
    {
        outError.clear();
        if (!isSupportedTextFile(path))
        {
            outError = "Unsupported file type: " + path.filename().string();
            return false;
        }

        std::string content;
        if (readTextFile(path, m_config.maxImportBytes, content, outError) == 0u)
        {
            if (outError.empty())
            {
                outError = "File is empty: " + path.filename().string();
            }
            return false;
        }
        if (!isTextContent(content))
        {
            outError = "File is not plain text: " + path.filename().string();
            return false;
        }

        appendToDraft(m_draft, content);
        return true;
    }








    PromptInput::RenderResult PromptInput::renderCard(CardMetrics const & metrics,
                                                      SlotRenderer const & attachments,
                                                      ToolbarRenderer const & toolbar,
                                                      bool sendEnabled)
    {
        RenderResult result;
        ImGuiStyle const & style = ImGui::GetStyle();
        float const rowHeight = toolbarHeight();
        float const cardHeight = metrics.cardHeight > 0.f
                                   ? metrics.cardHeight
                                   : measureCard(0.f).cardHeight;

        ImGui::PushID("promptComposer");
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, m_config.cardRounding);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, kCardBorderThickness);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                            ImVec2(m_config.cardPadding, m_config.cardPadding));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, style.Colors[ImGuiCol_FrameBg]);
        // The focused card reads as an active field: the accent border replaces the plain one.
        ImGui::PushStyleColor(ImGuiCol_Border,
                              m_lastInlineFocused ? style.Colors[ImGuiCol_SliderGrab]
                                                  : style.Colors[ImGuiCol_Border]);

        if (ImGui::BeginChild("##card",
                              ImVec2(cardOuterWidth(), cardHeight),
                              ImGuiChildFlags_Borders))
        {
            float const innerWidth = std::max(40.f, ImGui::GetContentRegionAvail().x);

            // --- field: borderless on the card surface, placeholder behind the caret ---
            ImGui::PushStyleColor(ImGuiCol_FrameBg, transparent(style.Colors[ImGuiCol_FrameBg]));
            ImGui::PushStyleColor(ImGuiCol_FrameBgHovered,
                                  transparent(style.Colors[ImGuiCol_FrameBg]));
            ImGui::PushStyleColor(ImGuiCol_FrameBgActive,
                                  transparent(style.Colors[ImGuiCol_FrameBg]));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.f);

            if (shouldShowPlaceholder(m_draft, m_config.placeholder))
            {
                ImVec2 const frameOrigin = ImGui::GetCursorScreenPos();
                ImVec2 const textPos(frameOrigin.x + style.FramePadding.x,
                                     frameOrigin.y + style.FramePadding.y);
                ImGui::GetWindowDrawList()->AddText(textPos,
                                                    ImGui::GetColorU32(
                                                      style.Colors[ImGuiCol_TextDisabled]),
                                                    m_config.placeholder);
            }

            PromptSubmitState submitState{sendEnabled, false};
            ImGui::InputTextMultiline("##field",
                                      &m_draft,
                                      ImVec2(innerWidth, metrics.fieldHeight),
                                      ImGuiInputTextFlags_CallbackAlways,
                                      promptEnterCallback,
                                      &submitState);
            result.focused = ImGui::IsItemFocused();
            if (result.focused)
            {
                m_activeFieldId = ImGui::GetItemID();
            }

            ImGui::PopStyleVar();
            ImGui::PopStyleColor(3);

            // --- attachment strip ---
            if (attachments)
            {
                attachments(innerWidth);
            }

            ImGui::Separator();

            // --- toolbar: host controls left, expand and submit right ---
            ToolbarLayout layout = computeToolbarLayout(innerWidth,
                                                        m_config.iconButtonSize,
                                                        m_config.leadingToolbarWidth,
                                                        m_config.minComboWidth,
                                                        style.ItemSpacing.x,
                                                        m_extraToolbarRows,
                                                        m_config.trailingMargin);

            for (int row = 0; row < layout.rowCount; ++row)
            {
                bool const lastRow = row + 1 == layout.rowCount;
                // Every row starts on a new line implicitly: ImGui advances the cursor by one
                // ItemSpacing.y after each item, which is exactly what computeCardHeight()
                // charges per break. An explicit NewLine/Dummy would add height and clip the
                // last row against the card's fixed bottom edge.

                ToolbarLayout rowLayout = layout;
                rowLayout.leadingWidth = row == 0 ? m_config.leadingToolbarWidth : 0.f;
                rowLayout.drawLeading = row == 0;
                rowLayout.drawCombos = lastRow;
                rowLayout.rowHeight = rowHeight;
                rowLayout.comboWidth = computeComboWidth(rowLayout.hostWidth,
                                                         rowLayout.leadingWidth,
                                                         style.ItemSpacing.x);

                if (toolbar)
                {
                    toolbar(rowLayout, row);
                }

                if (!lastRow)
                {
                    continue;
                }

                // Right-align the two icon buttons against the card's inner edge.
                float const contentMaxX = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
                ImGui::SameLine();
                ImGui::SetCursorPosX(contentMaxX - trailingToolbarWidth());

                // Square icon buttons: the theme's horizontal frame padding would leave the glyph
                // no room, and ImGui then left-aligns it inside the padded text rect.
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.f, style.FramePadding.y));

                if (ImGui::Button(m_expandedOpen ? ICON_FA_WINDOW_MINIMIZE
                                                 : ICON_FA_WINDOW_MAXIMIZE,
                                  ImVec2(m_config.iconButtonSize, rowHeight)))
                {
                    m_expandedOpen = !m_expandedOpen;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Large prompt editor\n"
                                      "Drop .txt/.md files for long instructions");
                }

                ImGui::SameLine();
                ImGui::BeginDisabled(!sendEnabled);
                // The submit button is the one accent-coloured control of the footer: it marks the
                // primary action without needing a text label.
                ImGui::PushStyleColor(ImGuiCol_Button, submitBlue());
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, submitBlueHovered());
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, submitBlueActive());
                bool const sendClicked
                  = ImGui::Button(ICON_FA_PAPER_PLANE, ImVec2(m_config.iconButtonSize, rowHeight));
                ImGui::PopStyleColor(3);
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("%s", sendKeyHelp());
                }
                ImGui::EndDisabled();
                ImGui::PopStyleVar();

                result.sendRequested = sendClicked || submitState.submitRequested;
            }
        }

        ImGui::EndChild();
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(3);
        ImGui::PopID();

        m_lastInlineFocused = result.focused;
        return result;
    }

    std::string PromptInput::consumeDraft()
    {
        clearActiveFieldState();
        return takeDraft();
    }

    void PromptInput::replaceDraft(std::string draft)
    {
        clearActiveFieldState();
        m_draft = std::move(draft);
    }

    void PromptInput::clearActiveFieldState()
    {
        // While focused, InputText owns a private copy of the text and re-applies it to
        // our buffer, so the submitted prompt must be dropped from there as well.
        if (ImGuiInputTextState * state = ImGui::GetInputTextState(m_activeFieldId))
        {
            state->ClearText();
        }
        ImGui::ClearActiveID();

        // Discard the snapshot InputText stores on deactivation, otherwise the cleared
        // prompt is written back into the draft on the next frame.
        ImGuiContext & g = *GImGui;
        if (g.InputTextDeactivatedState.ID == m_activeFieldId)
        {
            g.InputTextDeactivatedState.ID = 0;
        }
    }

} // namespace gladius::ui
