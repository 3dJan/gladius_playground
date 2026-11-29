#pragma once

#include "../agent/providers/IAiProvider.h"
#include "../agent/providers/ProviderProfile.h"

#include <string>

namespace gladius::ui
{
    /// @brief Copies the panel's per-request tunables onto a provider config
    void applyRequestTuning(agent::ProviderConfig & config,
                            agent::ApiType apiType,
                            int maxOutputTokens,
                            int thinkingTokens,
                            agent::ReasoningEffort reasoningEffort,
                            int timeoutSeconds,
                            std::string const & cacheBreakpointMode);
} // namespace gladius::ui
