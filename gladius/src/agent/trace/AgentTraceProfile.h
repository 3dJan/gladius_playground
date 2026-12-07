#pragma once

#include "AgentTrace.h"

#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace gladius::agent::trace
{
    /// @brief One tool's share of a run, ranked by total wall time
    struct ToolProfileEntry
    {
        std::string name;
        std::size_t calls = 0;
        std::size_t failures = 0;
        std::int64_t totalMs = 0;
        std::int64_t maxMs = 0;
        std::int64_t totalResultBytes = 0;

        [[nodiscard]] nlohmann::json toJson() const;
        static ToolProfileEntry fromJson(nlohmann::json const & j);
    };

    /// @brief Per-turn point for time, token, and cache-hit plotting
    struct TurnProfilePoint
    {
        std::size_t turnIndex = 0;
        std::int64_t durationMs = 0;
        std::int64_t ttftMs = 0;
        std::int64_t inputTokens = 0;
        std::int64_t cacheReadTokens = 0;
        std::int64_t cacheWriteTokens = 0;
        std::int64_t outputTokens = 0;
        std::int64_t totalPromptTokens = 0;
        double cacheHitRate = 0.0;
        std::string model;
        std::string provider;
        std::string taskId;
        std::string phase;
        std::string role;
        bool escalated = false;
        bool cacheRewind = false;

        [[nodiscard]] nlohmann::json toJson() const;
        static TurnProfilePoint fromJson(nlohmann::json const & j);
    };

    /// @brief Aggregated metrics grouped by task / design phase
    struct TaskProfileEntry
    {
        std::string taskId;
        std::string phase;
        std::string role;
        std::size_t turns = 0;
        std::size_t toolCalls = 0;
        std::size_t failedToolCalls = 0;
        std::int64_t totalMs = 0;
        std::int64_t modelMs = 0;
        std::int64_t toolMs = 0;
        std::int64_t inputTokens = 0;
        std::int64_t cacheReadTokens = 0;
        std::int64_t cacheWriteTokens = 0;
        std::int64_t outputTokens = 0;
        std::int64_t totalPromptTokens = 0;
        double cacheHitRate = 0.0;

        [[nodiscard]] nlohmann::json toJson() const;
        static TaskProfileEntry fromJson(nlohmann::json const & j);
    };

    /// @brief Aggregated metrics grouped by model/provider, focused on cache efficiency
    struct ModelCacheProfileEntry
    {
        std::string model;
        std::string provider;
        std::size_t turns = 0;
        std::size_t escalatedTurns = 0;
        std::int64_t totalMs = 0;
        std::int64_t prefillMs = 0;
        std::int64_t generateMs = 0;
        std::int64_t inputTokens = 0;
        std::int64_t cacheReadTokens = 0;
        std::int64_t cacheWriteTokens = 0;
        std::int64_t outputTokens = 0;
        std::int64_t totalPromptTokens = 0;
        double cacheHitRate = 0.0;
        std::size_t cacheMissTurns = 0;
        std::size_t cacheRewindTurns = 0;
        double meanDecodeTokensPerSec = 0.0;

        [[nodiscard]] nlohmann::json toJson() const;
        static ModelCacheProfileEntry fromJson(nlohmann::json const & j);
    };

    /**
     * @brief Aggregated view of one run's trace: where the time and the tokens went.
     * @details Built from the same records as the JSONL trace so the aggregate and the raw trace can
     *          never disagree.
     */
    struct AgentTraceProfile
    {
        std::int64_t wallMs = 0;
        std::size_t turns = 0;
        std::size_t toolCalls = 0;

        // Time split. `unaccountedMs` is explicit so a missing span is visible instead of silently
        // folded into model time.
        std::int64_t contextBuildMs = 0;
        std::int64_t modelMs = 0;
        /// @brief Part of `modelMs` spent prefilling the prompt, i.e. before the first output token
        std::int64_t modelPrefillMs = 0;
        /// @brief Part of `modelMs` spent on reasoning the caller never sees
        std::int64_t modelThinkingMs = 0;
        /// @brief Part of `modelMs` spent generating visible output
        std::int64_t modelGenerateMs = 0;
        std::int64_t toolMs = 0;
        std::int64_t harnessMs = 0;
        std::int64_t unaccountedMs = 0;

        // Model turn timings
        std::int64_t turnDurationP50Ms = 0;
        std::int64_t turnDurationP95Ms = 0;
        std::int64_t turnDurationMaxMs = 0;
        std::int64_t ttftP50Ms = 0;
        std::int64_t ttftP95Ms = 0;
        double meanDecodeTokensPerSec = 0.0;
        double meanPrefillTokensPerSec = 0.0;
        std::size_t thinkingChars = 0;
        std::size_t textChars = 0;
        std::size_t toolJsonChars = 0;

        // Context composition and growth
        std::int64_t firstTurnPromptTokens = 0;
        std::int64_t lastTurnPromptTokens = 0;
        std::int64_t peakTurnPromptTokens = 0;
        std::int64_t totalPromptTokens = 0;
        std::int64_t totalInputTokens = 0;
        std::int64_t totalOutputTokens = 0;
        std::int64_t totalCacheReadTokens = 0;
        std::int64_t totalCacheWriteTokens = 0;
        /// @brief Re-sent history: sum of per-turn prompt tokens divided by the final turn's prompt
        double contextTax = 0.0;
        /// @brief Share of prompt tokens the provider served from its prompt cache
        double promptCacheHitRate = 0.0;
        /// @brief Turns whose system prompt hash differs from the previous turn, i.e. turns that threw
        ///        away the cached prefix
        std::size_t systemPromptMutations = 0;
        /// @brief Turns the provider reported no cached prompt tokens for
        std::size_t cacheMissTurns = 0;
        /// @brief Turns whose cached prefix is shorter than the previous turn's
        /// @details The cached prefix can only shrink if bytes that were sent before changed, which
        ///          is how history rewriting shows up in the numbers: prompt grows, cache read does not.
        std::size_t cacheRewindTurns = 0;
        /// @brief Number of times the active model changed between consecutive turns
        std::size_t modelSwitches = 0;
        /// @brief Turns executed on the escalated problem-solver model
        std::size_t escalatedTurns = 0;
        /// @brief Viewport images actually sent in the last turn
        std::size_t imagesInHistoryLastTurn = 0;
        std::size_t imagesKept = 0;
        /// @brief Oldest conversation messages dropped to stay inside the history budget
        std::size_t prunedMessages = 0;
        /// @brief Turns that dropped messages, i.e. turns that invalidated the cached prefix
        std::size_t historyPrunes = 0;
        /// @brief Times a pruned history window was folded into the rolling LLM summary
        std::size_t compactions = 0;
        /// @brief Messages the compactions folded into summaries
        std::size_t compactionMessages = 0;
        /// @brief Token usage (prompt + output, as reported) spent on compactor calls
        std::int64_t compactionTokens = 0;
        /// @brief Compactions that failed and fell back to silent pruning
        std::size_t compactionFailures = 0;
        nlohmann::json promptBytesByComponent = nlohmann::json::object();
        std::int64_t largestToolResultBytes = 0;
        std::size_t largestToolResultTurn = 0;

        std::vector<ToolProfileEntry> tools;
        std::vector<TurnProfilePoint> turnTimeline;
        std::vector<TaskProfileEntry> tasks;
        std::vector<ModelCacheProfileEntry> models;

        // Waste attribution
        std::size_t truncatedTurns = 0;
        std::size_t failedToolCalls = 0;
        std::size_t deniedToolCalls = 0;
        std::size_t turnsAfterFailure = 0;
        std::int64_t turnsAfterFailureMs = 0;
        std::int64_t turnsAfterFailurePromptTokens = 0;
        /// @brief Cost of the turns that issued no tool call (only the closing turn is expected)
        std::int64_t readOnlyTurnsMs = 0;
        std::int64_t judgeMs = 0;
        /// @brief Turns that issued no tool call; exactly one is expected (the closing turn)
        std::size_t turnsWithoutToolCalls = 0;
        /// @brief Tool calls that changed the design graph or the model
        std::size_t mutatingToolCalls = 0;
        std::size_t autonomousNudges = 0;
        std::size_t truncationNudges = 0;

        [[nodiscard]] nlohmann::json toJson() const;
        static AgentTraceProfile fromJson(nlohmann::json const & j);
    };

    /// @brief One recorded run inside a session's statistics history
    struct SessionRunRecord
    {
        std::string runId;
        std::string label;
        std::int64_t timestampMs = 0;
        AgentTraceProfile profile;

        [[nodiscard]] nlohmann::json toJson() const;
        static SessionRunRecord fromJson(nlohmann::json const & j);
    };

    /// @brief Accumulates run profiles across a Design Agent session and persists with the session
    class SessionTraceHistory
    {
      public:
        void clear();
        void addRun(SessionRunRecord run);

        [[nodiscard]] std::vector<SessionRunRecord> const & runs() const noexcept
        {
            return m_runs;
        }

        /// @brief Merged profile across all recorded runs in this session
        [[nodiscard]] AgentTraceProfile aggregate() const;

        [[nodiscard]] nlohmann::json toJson() const;
        void fromJson(nlohmann::json const & j);

      private:
        std::vector<SessionRunRecord> m_runs;
    };

    /**
     * @brief Aggregates trace records into an `AgentTraceProfile`.
     * @param records the records held by an `AgentTraceRecorder`
     * @param wallMs total run wall time; when non-positive the trace extent is used instead
     */
    [[nodiscard]] AgentTraceProfile analyzeTrace(std::vector<nlohmann::json> const & records,
                                                 std::int64_t wallMs = 0);

    /// @brief Human-readable ranking of the biggest costs, for logs and stdout
    [[nodiscard]] std::string formatProfileSummary(AgentTraceProfile const & profile);
} // namespace gladius::agent::trace
