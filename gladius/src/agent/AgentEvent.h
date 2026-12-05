#pragma once

#include "AgentLimitKind.h"
#include "Conversation.h"
#include "providers/ProviderError.h"
#include "../tools/ToolDefinition.h"

#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <variant>
#include <vector>

namespace gladius::agent
{
    struct TextDeltaEvent
    {
        std::string text;
    };

    /// @brief Hidden model reasoning emitted before an answer; developer diagnostics only
    struct ReasoningEvent
    {
        std::string text;
    };

    struct ToolCallStartedEvent
    {
        std::string callId;
        std::string name;
        nlohmann::json arguments;
    };

    struct ToolCallCompletedEvent
    {
        std::string callId;
        std::string name;
        nlohmann::json result;
        bool success = true;
    };

    struct ImageGeneratedEvent
    {
        ImageContent image;
        std::string caption;
    };

    struct VariantCreatedEvent
    {
        std::string variantId;
        std::string name;
    };

    struct ValidationCompletedEvent
    {
        bool valid = false;
        nlohmann::json summary;
    };

    struct UserDecisionRequiredEvent
    {
        std::string requestId;
        std::string prompt;
        tools::ToolDefinition tool;
        nlohmann::json arguments;
    };

    struct AgentCompletedEvent
    {
        std::string summary;
        /**
         * @brief True when the run ended on a question rather than on finished work.
         * @details A model answer with no tool call is just text: at non-autonomous autonomy that
         *          is the agent waiting for the user, which the panel has to make visible.
         */
        bool awaitingUserReply = false;
    };

    struct AgentFailedEvent
    {
        std::string error;
        /// @brief The failure in terms the user can act on; raw text stays in `error`
        ProviderError errorInfo;
    };

    struct AgentLimitReachedEvent
    {
        /// @brief Which execution limit stopped the run
        AgentLimitKind kind;
        /// @brief Raw limit text, kept for diagnostics and old error-string checks
        std::string error;
        /// @brief How much of the budget was used when it fired
        std::size_t used = 0;
    };

    /**
     * @brief A provider that did not answer is about to be asked again.
     * @details Retrying is invisible work unless it is reported: without it a transient endpoint
     *          failure looks like one extremely slow model turn, which is when users stop a run
     *          that would have recovered on its own.
     */
    struct ProviderRetryEvent
    {
        std::string providerLabel;
        /// @brief Attempt that is about to run, the first retry being 2
        std::size_t attempt = 0;
        std::size_t maxAttempts = 0;
        /// @brief Classified reason the previous attempt failed
        ProviderError error;
    };

    using AgentEvent = std::variant<TextDeltaEvent,
                                    ReasoningEvent,
                                    ToolCallStartedEvent,
                                    ToolCallCompletedEvent,
                                    ImageGeneratedEvent,
                                    VariantCreatedEvent,
                                    ValidationCompletedEvent,
                                    UserDecisionRequiredEvent,
                                    AgentCompletedEvent,
                                    AgentFailedEvent,
                                    AgentLimitReachedEvent,
                                    ProviderRetryEvent>;

    /// @brief Thread-safe queue passing agent worker events to the UI/render thread
    class AgentEventQueue
    {
      public:
        void push(AgentEvent event)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_events.push_back(std::move(event));
        }

        [[nodiscard]] std::vector<AgentEvent> drain()
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            std::vector<AgentEvent> out;
            out.swap(m_events);
            return out;
        }

        [[nodiscard]] bool empty() const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_events.empty();
        }

      private:
        mutable std::mutex m_mutex;
        std::vector<AgentEvent> m_events;
    };
} // namespace gladius::agent
