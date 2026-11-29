#pragma once

#include "../design/ManufacturingRules.h"

#include <filesystem>
#include <string>

namespace gladius::design
{
    class DesignGraph;
}

namespace gladius::ui
{
    /**
     * @brief Standalone ImGui window for editing DfAM rule sets.
     * @details Lets the user pick a shipped or custom rule set, toggle rules, change severities and
     *          limits, apply the result to the current design graph, and persist it as the user
     *          default override file. The panel keeps its own working copy so edits stay local
     *          until "Apply to design" is pressed.
     */
    class ManufacturingRulesPanel
    {
      public:
        /**
         * @brief Renders the window when `open` is true.
         * @param open Visibility flag toggled by the user or window close button
         * @param graph Design graph whose active rule set is shown and edited (nullptr while a run
         *        owns the graph; editing actions are disabled then)
         * @param catalogue Shipped + user rule sets offered in the combo
         * @param userFile User override file written by "Save as default" (empty ⇒ unavailable)
         */
        void render(bool & open,
                    design::DesignGraph * graph,
                    design::ManufacturingRuleCatalog & catalogue,
                    std::filesystem::path const & userFile);

      private:
        /// @brief Working copy edited in the UI; applied to the graph on demand
        design::ManufacturingRuleSet m_working;
        std::string m_selectedId;
        std::string m_statusMessage;
        bool m_syncedFromGraph = false;
        /// @brief Graph-active rule set id the working copy was last seeded from
        std::string m_syncedActiveId;
    };
} // namespace gladius::ui
