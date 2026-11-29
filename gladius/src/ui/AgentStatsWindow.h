#pragma once

#include "../agent/trace/AgentTrace.h"
#include "../agent/trace/AgentTraceProfile.h"
#include "../agent/providers/ProviderProfile.h"

#include <vector>

namespace gladius::ui
{
    /**
     * @brief Dockable/floating window visualizing Design Agent time, token, cache, and task statistics.
     * @details Reads live trace snapshots during an active run and persisted session history when idle.
     */
    class AgentStatsWindow
    {
      public:
        /**
         * @brief Renders the statistics window when `open` is true.
         * @param open Visibility flag toggled by the user or window close button
         * @param liveTrace Active or most recent run trace recorder (nullable)
         * @param isRunning True while an agent run is currently active
         * @param sessionHistory Persisted run profiles for the current session
         * @param profiles Provider profiles used for optional cost estimation
         */
        void render(bool & open,
                    agent::trace::AgentTraceRecorder const * liveTrace,
                    bool isRunning,
                    agent::trace::SessionTraceHistory const & sessionHistory,
                    std::vector<agent::ProviderProfile> const & profiles);

      private:
        enum class ScopeMode
        {
            CurrentOrLastRun = 0,
            SessionTotal = 1,
            SpecificRun = 2
        };

        ScopeMode m_scope = ScopeMode::CurrentOrLastRun;
        int m_selectedRunIndex = 0;
    };
} // namespace gladius::ui
