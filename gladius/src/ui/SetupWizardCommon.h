#pragma once

#include <vector>

namespace gladius::ui
{
    /**
     * @brief Shared scaffolding for the provider setup wizards.
     * @details Both the LLM provider wizard and the image generation wizard follow the same
     *          step flow; this keeps the header, preset picker and navigation buttons in one
     *          place so new wizards stay consistent without copying UI code.
     */
    namespace setupWizard
    {
        /// @brief Which navigation button the user pressed this frame
        enum class NavAction
        {
            None,
            Back,
            Forward
        };

        /// @brief Prints "Step N of M" and a separator below it
        void renderStepHeader(int step, int totalSteps);

        /// @brief Radio-button list of presets; @p selectedIndex is the in/out selection
        void renderPresetList(std::vector<char const *> const & labels, int & selectedIndex);

        /**
         * @brief Back/Forward button row shared by all wizard steps.
         * @param showBack Draw the "< Back" button (hidden on the first step)
         * @param forwardLabel Label of the forward button ("Next >", "Finish", ...)
         * @param forwardEnabled Disable the forward button while its action is unavailable
         */
        NavAction renderNavigation(bool showBack, char const * forwardLabel, bool forwardEnabled = true);
    } // namespace setupWizard
} // namespace gladius::ui
