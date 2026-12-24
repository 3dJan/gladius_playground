#pragma once

#include "AgentEvent.h"
#include "AgentLimitKind.h"
#include "AgentRunControl.h"
#include "ContextBuilder.h"
#include "Conversation.h"
#include "PermissionPolicy.h"
#include "SteeringQueue.h"
#include "providers/IAiProvider.h"
#include "providers/RetryPolicy.h"
#include "trace/AgentTrace.h"
#include "../io/CancellationToken.h"
#include "../tools/ToolExecutor.h"

#include <chrono>
#include <coro/coro.hpp>
#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>

namespace gladius::agent
{
    /// @brief Hard execution limits preventing runaway cost or infinite refinement
    /// @details A run is unlimited on a dimension by default: long design sessions with local
    ///          models are the normal case, and a limit that fires parks the run so the user can
    ///          continue it instead of failing it.
    struct AgentLimits
    {
        /// @brief Model-turn budget per segment; 0 or less means unlimited
        int maxModelTurns = 0;
        /// @brief Tool-call budget per segment; 0 means unlimited
        std::size_t maxToolCalls = 0;
        /// @brief Viewport images a segment may request; 0 means unlimited
        std::size_t maxViewportReviews = 0;
        /// @brief Wall-clock budget per segment; 0 or less means unlimited
        std::chrono::milliseconds maxWallTime{0};
        /// @brief False when the active model is known not to support vision/image inputs
        bool supportsVision = true;
        /**
         * @brief Turns a model may answer with nothing before the run fails; 0 fails at once.
         * @details An empty answer is a provider fault rather than an agent decision, so it gets a
         *          bounded number of extra turns instead of a failed run or a fake success.
         */
        std::size_t emptyAnswerRetries = 2;
        /**
         * @brief Delay to sit out before an empty-answer retry turn.
         * @details Only `delay` is used here: the host shares one retry delay between the provider
         *          retries and these retries, and it supplies it. Zero keeps the loop's own retries
         *          immediate, which is what a headless host or test wants.
         */
        RetryPolicy retry{1, std::chrono::milliseconds(0)};
        /**
         * @brief Identical observations allowed before a stall is reported; 0 disables detection.
         * @details A small model that cannot reconcile contradictory tool output can repeat the
         *          same inspection call or reasoning text forever while the document stays
         *          unchanged. The detector counts repeats between mutations and escalates on the
         *          first streak; a streak that survives escalation blocks the current todo.
         */
        std::size_t stallRepeatThreshold = 5;
    };

    /**
     * @brief Lifts a nested phase's caps on every dimension the run leaves unlimited
     * @details Nested phases such as the librarian, the integrator or a refinement leaf carry
     *          small default budgets. Enforcing one would park a run whose settings say
     *          "unlimited", so an unlimited dimension is unlimited in every phase too.
     * @param nested Phase budget to adjust in place
     * @param runLimits Limits of the whole run
     */
    inline void inheritUnlimited(AgentLimits & nested, AgentLimits const & runLimits) noexcept
    {
        if (runLimits.maxModelTurns <= 0)
        {
            nested.maxModelTurns = 0;
        }
        if (runLimits.maxToolCalls == 0)
        {
            nested.maxToolCalls = 0;
        }
        if (runLimits.maxViewportReviews == 0)
        {
            nested.maxViewportReviews = 0;
        }
        if (runLimits.maxWallTime.count() <= 0)
        {
            nested.maxWallTime = std::chrono::milliseconds(0);
        }
    }

    /// @brief Outcome of an AgentLoop execution
    struct AgentRunResult
    {
        bool completed = false;
        bool cancelled = false;
        std::size_t modelTurns = 0;
        std::size_t toolCalls = 0;
        /// @brief Tokens reported by the provider, summed over all model turns of the run
        TokenUsage usage;
        /// @brief Provider that answered the last model turn
        std::string providerName;
        /// @brief Execution topology actually used by the host
        std::string effectiveTopology = "single";
        /// @brief Hierarchical-run metrics; zero/empty for a single-agent run
        std::size_t subAgentRuns = 0;
        std::size_t redesigns = 0;
        /// @brief Integrator agent runs, retries and deterministic gate failures of the orchestrator
        std::size_t integrationSteps = 0;
        std::size_t integrationRetries = 0;
        std::size_t integrationGateFailures = 0;
        std::map<std::string, std::size_t> perRoleTurns;
        std::map<std::string, TokenUsage> perRoleUsage;
        /// @brief Model turns the provider cut off at its completion limit
        std::size_t truncatedTurns = 0;
        /// @brief Model turns that returned neither text nor tool calls
        std::size_t emptyTurns = 0;
        /// @brief Times a repetition stall was escalated to the stronger provider
        std::size_t stallEscalations = 0;
        /// @brief True when a stall persisted after escalation and the todo was blocked
        bool stallBlocked = false;
        /// @brief Human-readable cause of the blocked repetition streak
        std::string stallReason;
        /// @brief Steering messages the user submitted mid-run that reached the model
        std::size_t steersApplied = 0;
        /// @brief Steering messages still queued when the run ended; the host must not lose them
        std::vector<SteeringMessage> leftoverSteers;
        std::string finalMessage;
        std::string error;
    };

    /**
     * @brief Optional collaborators and callbacks of one AgentLoop run
     * @details Grouped into a struct so the required inputs stay readable at the call site and a
     *          new optional hook does not change every caller.
     */
    struct AgentRunOptions
    {
        using CompletionPredicate = std::function<bool()>;
        using ConfirmationCallback =
          std::function<coro::task<bool>(tools::ToolDefinition const &, nlohmann::json const &)>;
        using SnapshotProvider = std::function<DesignContextSnapshot()>;
        /// @brief Reports a host-side limit the loop does not count itself, with the amount used
        using SecondaryLimitProbe =
          std::function<std::optional<std::pair<AgentLimitKind, std::size_t>>()>;

        /// @brief True once the design is finished; scoped to this run by the loop
        CompletionPredicate isDesignComplete;
        /// @brief Asks the user before a tool that needs confirmation runs; null declines
        ConfirmationCallback confirmCallback;
        /// @brief Supplies the design context for every turn; null uses a default snapshot
        SnapshotProvider snapshotProvider;
        /// @brief Optional trace sink; null disables tracing
        trace::AgentTraceRecorder * traceRecorder = nullptr;
        /// @brief Optional pause/continue control; null makes limits fail instead of parking
        AgentRunControl * runControl = nullptr;
        SecondaryLimitProbe secondaryLimitProbe;
        /// @brief Messages the user typed mid-run; null means no steering
        SteeringQueue * steering = nullptr;
        /// @brief Stronger model used after repeated failures; null disables escalation
        IAiProvider * problemSolverProvider = nullptr;
        /// @brief Host hook invoked when a repetition stall survives escalation; receives the
        ///        reason and should record it (e.g. by marking the current todo blocked)
        std::function<void(std::string const &)> onStallBlocked;
        /// @brief Supplies plan-aware text appended to the first stall nudge
        /// @details The generic nudge says "stop repeating"; this says what to return to: the
        ///          active milestone, its done-when and the approaches already rejected. Null or
        ///          empty keeps the generic nudge unchanged.
        std::function<std::string()> stallReanchorProvider;
    };

    /// @brief Host-provided interaction hooks shared by nested agent runs
    struct AgentRunHooks
    {
        AgentRunOptions::ConfirmationCallback confirmCallback;
        SteeringQueue* steering = nullptr;
        AgentRunOptions::SecondaryLimitProbe secondaryLimitProbe;
        /// @brief Stronger provider used when a nested run escalates
        IAiProvider* problemSolverProvider = nullptr;
        /// @brief Host-side notification when a repetition stall blocks the run
        std::function<void(std::string const&)> onStallBlocked;
        /// @brief Optional plan-aware text used by the nested stall nudge
        std::function<std::string()> stallReanchorProvider;
    };

    /// @brief Bounded, policy-enforced iterative agent loop
    class AgentLoop
    {
      public:
        using CompletionPredicate = AgentRunOptions::CompletionPredicate;
        using ConfirmationCallback = AgentRunOptions::ConfirmationCallback;
        using SnapshotProvider = AgentRunOptions::SnapshotProvider;
        using SecondaryLimitProbe = AgentRunOptions::SecondaryLimitProbe;

        [[nodiscard]] coro::task<AgentRunResult> run(
          Conversation & conversation,
          IAiProvider & provider,
          tools::ToolRegistry const & registry,
          tools::ToolExecutor const & executor,
          ContextBuilder const & contextBuilder,
          PermissionPolicy const & policy,
          AgentEventQueue & eventQueue,
          AgentLimits const & limits,
          io::CancellationToken const & cancellation,
          AgentRunOptions options = {});
    };
} // namespace gladius::agent
