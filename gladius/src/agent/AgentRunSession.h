#pragma once

#include "AgentLoop.h"

#include "HistoryCompactor.h"
#include "ObservationStallDetector.h"

#include <chrono>
#include <coro/coro.hpp>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gladius::agent::detail
{
    /// @brief What the turn loop should do after a handled phase
    enum class TurnOutcome
    {
        Proceed, ///< The turn continues with its next phase
        Retry,   ///< The turn is abandoned and a new model turn starts
        End      ///< The run is over; the caller returns the result
    };

    /// @brief Values of one model turn shared by its phases and trace records
    struct TurnContext
    {
        std::size_t turnIndex = 0;
        std::string roleName;
        std::string taskId;
        std::string phase;
        bool truncated = false;
    };

    /// @brief One executed tool call, before its result is written back into the conversation
    struct ToolCallOutcome
    {
        nlohmann::json result;
        std::optional<ImageContent> image;
        std::string imageLabel;
        char const * policyName = "unknown";
        bool success = true;
        bool denied = false;
    };

    /**
     * @brief Mutable state of one AgentLoop run
     * @details Owns the run result, the segment budgets and the retry/escalation bookkeeping, and
     *          splits the turn loop into phases that can be read one at a time. The session lives
     *          in the frame of AgentLoop::run, so its member coroutines are only ever awaited
     *          inline and never stored or detached.
     */
    class RunSession
    {
      public:
        RunSession(Conversation & conversation,
                   IAiProvider & provider,
                   tools::ToolRegistry const & registry,
                   tools::ToolExecutor const & executor,
                   ContextBuilder const & contextBuilder,
                   PermissionPolicy const & policy,
                   AgentEventQueue & eventQueue,
                   AgentLimits const & limits,
                   io::CancellationToken const & cancellation,
                   AgentRunOptions options);

        /// @brief Drives the run to completion, cancellation or failure
        [[nodiscard]] coro::task<AgentRunResult> execute();

      private:
        // --- run bookkeeping -------------------------------------------------
        void pushFailure(std::string const & error, bool cancelled = false);
        void drainLeftoverSteers();
        [[nodiscard]] AgentRunResult finishRun();
        void recordNote(std::string const & kind, nlohmann::json fields = {}) const;
        void rememberAssistantText(std::string const & text);

        // --- segment limits --------------------------------------------------
        [[nodiscard]] bool turnBudgetAvailable() const noexcept;
        [[nodiscard]] std::chrono::steady_clock::duration segmentElapsed() const noexcept;
        [[nodiscard]] std::string buildBudgetWarning() const;
        void applyContinue() noexcept;
        void injectPendingLimitWarning();
        [[nodiscard]] coro::task<bool> hitLimit(AgentLimitKind kind,
                                               std::string error,
                                               std::size_t used);
        [[nodiscard]] coro::task<bool> enterTurn();
        [[nodiscard]] coro::task<void> pauseIfRequested();

        // --- conversation ----------------------------------------------------
        void injectSteering();
        void syncProviderConversation();
        [[nodiscard]] DesignContextSnapshot latchedSnapshot(DesignContextSnapshot snapshot);
        [[nodiscard]] bool becameDesignComplete() const;
        [[nodiscard]] bool planEscalation(bool stallRequested);
        /**
         * @brief Feeds one assistant turn into the stall detector and reacts to a streak
         * @details Returns true when the detector demands escalation this turn; a streak that
         *          survives escalation additionally fires `onStallBlocked` once.
         */
        [[nodiscard]] bool handleStallDetection(CompletionResponse const & response);

        // --- turn phases -----------------------------------------------------
        [[nodiscard]] coro::task<TurnOutcome>
        handleProviderFailure(CompletionResponse const & response,
                              ContextBuildStats const & stats,
                              DesignContextSnapshot const & snapshot);
        /**
         * @brief Folds a freshly pruned history window into the rolling summary
         * @details Triggered when at least one summarizeChunkMessages-sized window of silent drops
         *          has piled up since the last compaction; a failed summary is retried only after
         *          another full window piles up, never every turn. A failure must not fail the run:
         *          the request keeps being pruned silently exactly as before.
         * @param force Summarize the whole dropped window now, ignoring the chunk threshold and
         *              the failure backoff (used when a context overflow already happened)
         */
        [[nodiscard]] coro::task<void> maybeCompactHistory(ContextBuildStats const & stats,
                                                           DesignContextSnapshot const & snapshot,
                                                           bool force = false);
        [[nodiscard]] coro::task<TurnOutcome> handleEmptyCompletion(CompletionResponse const & response,
                                                                  std::string const & providerName);
        /// @brief `truncated` reports a provider stop reason at the output limit; `cutOffMidSentence`
        ///        detects a cut-off even when the provider did not report it.
        [[nodiscard]] coro::task<TurnOutcome> finishTextOnlyTurn(bool truncated,
                                                                 bool cutOffMidSentence);
        [[nodiscard]] coro::task<TurnOutcome> executeToolCalls(std::vector<ToolCall> const & calls,
                                                              TurnContext const & turn,
                                                              bool & turnHadFailure);

        // --- tool helpers ----------------------------------------------------
        [[nodiscard]] coro::task<ToolCallOutcome> executeSingleToolCall(ToolCall const & call);
        void extractImage(ToolCall const & call, ToolCallOutcome & outcome);
        void traceToolCall(ToolCall const & call,
                           TurnContext const & turn,
                           ToolCallOutcome const & outcome,
                           std::int64_t startedMark);
        void appendUnansweredToolResults(std::vector<ToolCall> const & calls,
                                         std::size_t firstUnanswered,
                                         std::string const & reason);

        // --- collaborators ---------------------------------------------------
        Conversation & m_conversation;
        IAiProvider & m_provider;
        tools::ToolRegistry const & m_registry;
        tools::ToolExecutor const & m_executor;
        PermissionPolicy const & m_policy;
        AgentEventQueue & m_eventQueue;
        AgentLimits const & m_limits;
        io::CancellationToken const & m_cancellation;
        AgentRunOptions m_options;
        trace::AgentTraceRecorder * const m_trace;
        AgentRunControl * const m_runControl;
        SteeringQueue * const m_steering;
        IAiProvider * const m_problemSolver;

        // --- run state -------------------------------------------------------
        AgentRunResult m_result;
        ContextBuilder m_contextBuilder;
        std::string m_lastAssistantText;
        Conversation m_providerConversation;
        std::size_t m_syncedConversationSize = 0;

        // Segment budgets: a limit parks the run instead of failing it, and Continue starts a
        // fresh segment while the cumulative statistics stay in m_result.
        int m_turnCap = 0;
        std::size_t m_toolCap = 0;
        std::size_t m_turnSegmentBase = 0;
        std::size_t m_toolSegmentBase = 0;
        std::chrono::steady_clock::time_point m_segmentStart;
        std::chrono::milliseconds m_wallCap{0};
        std::chrono::milliseconds m_pausedInSegment{0};
        std::set<AgentLimitKind> m_autonomousGraceUsed;
        bool m_secondaryLimitSuppressed = false;
        std::string m_pendingLimitWarning;

        // Rolling history compaction: the provider conversation mirror is append-only, so the
        // summary covers a prefix window [1, m_summarizedThrough) of it; index 0 (the design
        // request itself) is never summarized away.
        HistoryCompactor m_compactor;
        std::string m_historySummary;
        PrivacySettings m_historySummaryProducedWith = allPrivacyAllowed();
        std::size_t m_summarizedThrough = 1;
        /// @brief Prune point a failed summary will not be retried before
        std::size_t m_compactionNotBefore = 0;

        // Retry and escalation bookkeeping
        std::size_t m_autonomousNudges = 0;
        std::size_t m_emptyCompletionRetries = 0;
        std::size_t m_contextOverflowRetries = 0;
        /// @brief Policy before the first overflow retry tightened it; restored on a successful turn
        std::optional<ContextPolicy> m_contextPolicyBeforeOverflow;
        bool m_previousTurnHadFailure = false;
        std::size_t m_consecutiveFailedTurns = 0;
        bool m_previousTurnTruncated = false;
        std::size_t m_escalatedTurnsRemaining = 0;
        bool m_wasEscalated = false;

        // Repetition-stall detection: counts identical observations between mutations
        ObservationStallDetector m_stallDetector;
        bool m_stallEscalationRequested = false;
        bool m_stallBlockEndsRun = false; ///< Set when a blocked todo should end the run

        // Repeated failures of one identical tool call: the model must change the call, not
        // re-issue it. Keyed by tool name plus serialized arguments.
        std::map<std::string, std::size_t> m_identicalFailureCounts;

        // Prompt-cache latch: `isIncremental` and `autonomy` are the only snapshot fields that
        // reach the system prompt, so the first turn's values hold for the rest of the run.
        bool m_havePromptLatch = false;
        bool m_latchIncremental = false;
        AutonomyLevel m_latchAutonomy = defaultAutonomyLevel;

        bool const m_initiallyComplete;
    };

    /// @brief Assembles the `turn` trace record for one model completion
    [[nodiscard]] nlohmann::json buildTurnRecord(trace::AgentTraceRecorder & recorder,
                                                 std::size_t turnIndex,
                                                 std::int64_t turnStartMs,
                                                 std::int64_t buildMs,
                                                 CompletionRequest const & request,
                                                 CompletionResponse const & response,
                                                 ContextBuildStats const & contextStats,
                                                 std::string const & modelName,
                                                 std::string const & roleName,
                                                 std::string const & phaseName,
                                                 std::string const & taskId,
                                                 bool escalated);
} // namespace gladius::agent::detail
