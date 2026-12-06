#include "AgentRequestTuning.h"

#include "../agent/providers/ProviderProfile.h"

#include <algorithm>

namespace gladius::ui
{
    void applyRequestTuning(agent::ProviderConfig & config,
                            agent::ApiType apiType,
                            int maxOutputTokens,
                            int thinkingTokens,
                            agent::ReasoningEffort reasoningEffort,
                            int timeoutSeconds,
                            std::string const & cacheBreakpointMode)
    {
        config.maxTokens = maxOutputTokens;
        // Anthropic only emits `thinking` while the budget is below the completion limit, so a
        // higher cap would silently switch reasoning off instead of widening it. A positive slider
        // value also overrides the effort, which has no numeric vocabulary on that API.
        config.thinkingBudgetTokens = std::min(thinkingTokens, maxOutputTokens - 1);
        config.reasoningEffort = reasoningEffort;
        config.timeoutSeconds = timeoutSeconds;
        config.cacheBreakpoints = cacheBreakpointPlacementForMode(cacheBreakpointMode, apiType);
    }
} // namespace gladius::ui
