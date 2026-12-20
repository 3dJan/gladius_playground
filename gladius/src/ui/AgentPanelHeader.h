#pragma once

#include <array>
#include <imgui.h>
#include <string>

namespace gladius::ui
{
    /**
     * @brief Draws the Design Agent panel header: title, the design goal and the kebab menu.
     * @details The panel is created with ImGuiWindowFlags_NoTitleBar, so this header also restores
     *          the affordances the native title bar provided: dragging the window and hiding it.
     */
    class AgentPanelHeader
    {
      public:
        /// @brief User intents collected during one header frame; the host owns the behaviour
        struct Commands
        {
            /// @brief Top-left corner the header drew at; the title row is at origin + padding
            ImVec2 origin{0.f, 0.f};
            /// @brief X coordinate of the header's right edge
            float right = 0.f;
            bool hideRequested = false;
            bool settingsRequested = false;
            bool statsRequested = false;
            bool rulesRequested = false;
            bool clearSessionRequested = false;
            /// @brief True when goalDraft must be written back as the design goal
            bool goalCommitRequested = false;
            std::string goalDraft;
        };

        /**
         * @brief Renders the header into the current window and advances the layout cursor.
         * @param goal Current one-line design goal; empty while nothing was described yet
         * @param trailingWidth Width reserved at the right end of the title row for controls the
         *        caller draws after the header; the drag handle never covers it
         */
        Commands render(std::string const & goal, float trailingWidth = 0.f);

        /// @brief Header height for the current font, matching what render() consumes
        [[nodiscard]] static float height();

        /// @brief Left inset of header contents (title text, kebab menu)
        [[nodiscard]] static float padding();
        /// @brief Width reserved by the kebab menu on the right edge of the title row
        [[nodiscard]] static float menuWidth();

      private:
        static constexpr std::size_t kGoalCapacity = 192;

        bool m_goalEditing = false;
        bool m_focusGoalInput = false;
        /// @brief Mouse went down on the title row; the move starts once it actually travels
        bool m_dragArmed = false;
        std::array<char, kGoalCapacity> m_goalBuf{};
    };
} // namespace gladius::ui
