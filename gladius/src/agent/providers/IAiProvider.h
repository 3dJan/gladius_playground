#pragma once

#include "../Conversation.h"
#include "ProviderError.h"
#include "ProviderProfile.h"
#include "ReasoningEffort.h"
#include "../../io/CancellationToken.h"
#include "../../tools/ToolDefinition.h"

#include <coro/coro.hpp>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace gladius::agent
{
    /// @brief Where the explicit prompt-cache breakpoints are placed in a request
    /// @details A provider only reads back the prompt up to a breakpoint, so the placement decides
    ///          how much of a growing conversation is reused between turns.
    enum class CacheBreakpointPlacement
    {
        /// @brief Send no breakpoint and let the server cache the prefix on its own
        None,
        /// @brief Breakpoint after the tool schemas only: caches system prompt and tools
        Tools,
        /// @brief Breakpoint after the tool schemas and after the newest message: caches everything
        CacheAll,
        /**
         * @brief Breakpoint after the tool schemas and after the last conversation message.
         * @details The request tail is a regenerated live-context block, so a breakpoint on the
         *          very last block is a cache write on every turn and is never read back. Marking
         *          the last conversation message instead caches the growing, append-only history.
         */
        ConversationEnd,
    };

    /**
     * @brief Maps the persisted cache-mode word onto a breakpoint placement
     * @param mode "none", "tools", "all", "conversation" or "auto"
     * @param apiType Wire protocol the placement is meant for
     * @details The agent and the benchmark must send the same request shape, so both resolve the
     *          configured word through here instead of keeping their own tables. "auto" marks the
     *          append-only history, which is the only placement that is ever read back: the request
     *          tail is regenerated live context, so marking it is a cache write per turn for nothing.
     */
    [[nodiscard]] inline CacheBreakpointPlacement
        cacheBreakpointPlacementForMode(std::string const & mode, ApiType apiType) noexcept
    {
        if (mode == "none")
        {
            return CacheBreakpointPlacement::None;
        }
        if (mode == "all")
        {
            return CacheBreakpointPlacement::CacheAll;
        }
        if (mode == "tools")
        {
            return CacheBreakpointPlacement::Tools;
        }
        if (mode == "conversation")
        {
            return CacheBreakpointPlacement::ConversationEnd;
        }
        return apiType == ApiType::Anthropic ? CacheBreakpointPlacement::ConversationEnd
                                            : CacheBreakpointPlacement::None;
    }

    /// @brief Configuration for an AI reasoning or image provider
    struct ProviderConfig
    {
        std::string endpoint;
        std::string apiKey;
        std::string model;
        int maxTokens = 4096;
        /// @brief Token cap for the model's hidden reasoning; `<= 0` leaves it to the provider
        /// @details Reasoning costs the same per token as visible output but is never reused, so an
        ///          unbounded budget on a reasoning model dominates the wall time of every turn.
        int thinkingBudgetTokens = 0;
        /// @brief Requested reasoning effort; `Auto` sends nothing and inherits the server default
        /// @details Two roles can share one model and differ only here, which is how the agent gets
        ///          a cheap leaf pass and a hard-thinking orchestrator pass from one endpoint.
        ReasoningEffort reasoningEffort = ReasoningEffort::Auto;
        double temperature = 0.2;
        /// @brief Explicit prompt-cache breakpoints; local servers usually cache the prefix on their
        ///          own and charge an extra cache write per turn for an explicit breakpoint
        CacheBreakpointPlacement cacheBreakpoints = CacheBreakpointPlacement::Tools;
        bool stream = true;
        std::vector<std::string> extraHeaders;
        /// @brief Per-request HTTP timeout; local models need far more than cloud endpoints
        int timeoutSeconds = 120;
        /// @brief Stable key for provider-side sticky routing and prompt-cache reuse
        /// @details Sent by providers that support it (OpenRouter's `session_id`); empty disables it
        std::string sessionId;
    };

    /// @brief Provider-neutral completion request
    struct CompletionRequest
    {
        std::string systemPrompt;
        std::vector<Message> messages;
        std::vector<tools::ToolDefinition> tools;
        /**
         * @brief How many leading entries of `messages` came from the conversation.
         * @details Anything after that is per-turn generated state, which the provider must not
         *          place a cache breakpoint on. Providers must not infer it from the message count.
         */
        std::size_t conversationMessages = 0;
    };

    /// @brief Token accounting of a single completion, as reported by the provider
    struct TokenUsage
    {
        /// @brief Tokens billed for the prompt, excluding cached reads and cache writes
        std::int64_t inputTokens = 0;
        std::int64_t outputTokens = 0;
        /// @brief Prompt tokens served from the provider prompt cache
        std::int64_t cacheReadTokens = 0;
        /// @brief Prompt tokens written into the provider prompt cache
        std::int64_t cacheWriteTokens = 0;

        /// @brief Prompt tokens of the request independent of how they were billed
        [[nodiscard]] std::int64_t totalPromptTokens() const noexcept
        {
            return inputTokens + cacheReadTokens + cacheWriteTokens;
        }

        [[nodiscard]] bool isReported() const noexcept
        {
            return totalPromptTokens() > 0 || outputTokens > 0;
        }

        /// @brief Add the tokens of another completion to this total
        void accumulate(TokenUsage const & other) noexcept
        {
            inputTokens += other.inputTokens;
            outputTokens += other.outputTokens;
            cacheReadTokens += other.cacheReadTokens;
            cacheWriteTokens += other.cacheWriteTokens;
        }
    };

    /**
     * @brief Wall-clock and output-shape timing of one completion, measured by the provider.
     * @details Token counts alone cannot tell a slow endpoint from an oversized prompt: `ttftMs`
     *          covers queueing and prefill while the remainder of `totalMs` is generation, and the
     *          character counters say what that generation actually was.
     */
    struct CompletionTiming
    {
        /// @brief Milliseconds from request start to the first streamed event (0 when unmeasured)
        std::int64_t ttftMs = 0;
        /// @brief Milliseconds from request start to the first generated token, reasoning included
        /// @details Prefill really ends here: a reasoning model starts producing output long before
        ///          any of it becomes visible, so `firstContentMs` alone measures reasoning time too.
        std::int64_t firstTokenMs = 0;
        /// @brief Milliseconds from request start to the first visible content (text or tool args)
        std::int64_t firstContentMs = 0;
        /// @brief Milliseconds from request start to the final event
        std::int64_t totalMs = 0;
        /// @brief Streamed SSE events seen; a low count with a long total means the server stalled
        std::size_t streamEvents = 0;
        /// @brief Characters the model spent on reasoning it will not reuse
        std::size_t thinkingChars = 0;
        /// @brief Characters of assistant text
        std::size_t textChars = 0;
        /// @brief Characters of tool-call argument JSON
        std::size_t toolJsonChars = 0;
    };

    /// @brief Provider-neutral completion response
    struct CompletionResponse
    {
        std::string text;
        std::vector<ToolCall> toolCalls;
        std::string stopReason;
        bool success = true;
        std::string error;
        /// @brief Classified `error`; empty when the provider could not classify it
        ProviderError errorInfo;
        /// @brief Empty (`isReported() == false`) when the endpoint reports no usage
        TokenUsage usage;
        /// @brief Provider that produced the response; set by FallbackProvider routing
        std::string providerName;
        /// @brief Measured by the provider; zero when the endpoint path does not instrument it
        CompletionTiming timing;
        /// @brief Hidden reasoning the model emitted before its answer
        /// @details Diagnostics only: it is never fed back into the conversation sent to the model.
        std::string reasoning;
    };

    /// @brief Streaming text delta callback
    using TextDeltaCallback = std::function<void(std::string const & delta)>;

    /// @brief Abstract interface for LLM providers (OpenAI-compatible, Anthropic, etc.)
    class IAiProvider
    {
      public:
        virtual ~IAiProvider() = default;

        [[nodiscard]] virtual std::string name() const = 0;

        [[nodiscard]] virtual coro::task<CompletionResponse>
        complete(CompletionRequest const & request,
                 TextDeltaCallback onDelta,
                 io::CancellationToken const & cancellation) = 0;
    };
} // namespace gladius::agent
