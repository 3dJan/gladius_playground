#pragma once

#include "AgentEvent.h"
#include "AgentLoop.h"
#include "ContextBuilder.h"
#include "DesignOrchestrator.h"
#include "PermissionPolicy.h"
#include "providers/IAiProvider.h"
#include "trace/AgentTrace.h"
#include "../design/DesignGraph.h"
#include "../design/DesignTools.h"
#include "../design/LibraryIndex.h"
#include "../design/TodoStore.h"
#include "../io/CancellationToken.h"

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace gladius
{
    class Document;

    namespace compute
    {
        class IBackendRuntime;
    }
}

namespace gladius::agent
{
    /// @brief Empty when the requirements phase produced requirements and acceptance criteria
    /// @details A phase is only done when its output is usable by the next phase; the message is
    ///          shown to the model as a tool error so it can repair the gaps in the same run.
    [[nodiscard]] std::string requirementsPhaseGate(design::DesignGraph const & graph,
                                                    design::TodoStore const & todos);

    /// @brief Empty when every leaf has a variant and a scoped checklist entry, plus an interface
    ///        once the design has more than one leaf (a single leaf has nothing to mate with)
    [[nodiscard]] std::string decompositionPhaseGate(design::DesignGraph const & graph,
                                                     design::TodoStore const & todos);

    /**
     * @brief Empty when the concept plan is usable by the develop loop
     * @details Structural only: intent, 3-6 milestones with a done-when and a verification
     *          anchor, exactly one active milestone, at least one invariant, and every mandatory
     *          requirement addressed by some milestone. The message is returned to the model as a
     *          tool error by `report_subtask`, so it names the gap and how to fix it.
     */
    [[nodiscard]] std::string designPlanGate(design::DesignGraph const & graph,
                                             design::TodoStore const & todos);

    /**
     * @brief True when a request is one obvious primitive, so the hierarchy would only add
     *        ceremony around a single short agent run.
     * @details Conservative by design: any sign of multiple parts, features, a lattice or a
     *          compound request keeps the full divide-and-conquer session.
     */
    [[nodiscard]] bool isSimpleDesignRequest(std::string const & request);

    /// @brief How much of the concept-plan machinery a run uses
    enum class DesignPlanMode
    {
        Off,    ///< Baseline: no concept loop, no card, no edit gate
        Recall, ///< Concept loop, per-turn card and edit gate, but no stall re-anchor
        Full    ///< Recall plus plan-aware stall re-anchor
    };

    /// @brief Outcome of one role phase (requirements or decomposition)
    struct SessionPhaseOutcome
    {
        bool completed = false;
        bool stallBlocked = false;
        std::string stallReason;
        std::string error;
        std::size_t modelTurns = 0;
        std::size_t toolCalls = 0;
        TokenUsage usage;
    };

    struct DesignSessionConfig
    {
        std::vector<ImageContent> requirementsImages;
        AgentLimits requirementsLimits{
          .maxModelTurns = 12,
          .maxToolCalls = 32,
          .maxWallTime = std::chrono::minutes(3)};
        AgentLimits decompositionLimits{
          .maxModelTurns = 16,
          .maxToolCalls = 48,
          .maxWallTime = std::chrono::minutes(4)};
        /// @brief Budget of the bounded concept loop that grounds and writes the design plan
        /// @details Deliberately small: the plan is a convenience, the fallback is deterministic,
        ///          and every turn here is spent before any geometry exists.
        AgentLimits conceptLimits{
          .maxModelTurns = 3,
          .maxToolCalls = 12,
          .maxWallTime = std::chrono::seconds(60)};
        /// @brief Budget of the librarian pass that pre-imports library items for the components
        AgentLimits librarianLimits{
          .maxModelTurns = 6,
          .maxToolCalls = 24,
          .maxWallTime = std::chrono::minutes(2)};
        OrchestratorConfig orchestrator;
        /// @brief Budget for the continuous live-assembly develop loop when continuousDevelop is true
        AgentLimits developLimits{};
        AutonomyLevel autonomy = AutonomyLevel::WorkAutonomously;
        bool runRequirements = true;
        bool runDecomposition = true;
        /// @brief Run the bounded concept phase that grounds the request and writes the plan
        /// @details Skipped when designPlanMode is Off. A failed concept phase falls back to a
        ///          plan derived from the requirements and never fails the session.
        bool runConcept = false;
        /// @brief Let hierarchical mode pay for the concept phase even though no hierarchical
        ///        role currently consumes the plan
        bool runConceptInHierarchical = false;
        /// @brief Select and import library items before any component context is built
        bool runLibrarian = true;
        bool runComponents = true;
        /// @brief Skip leaf isolation/decomposition and run one continuous Develop+Validate loop
        ///        on the live main assembly after Requirements
        bool continuousDevelop = false;
        /// @brief Concept plan, recall card and stall re-anchor in the continuous run
        DesignPlanMode designPlanMode = DesignPlanMode::Full;
        /// @brief Mark the design complete once every checklist entry is checked
        bool finishAtEnd = true;
        /// @brief Vision-judge calls the continuous run may make; 0 is unlimited (cost-free models)
        std::size_t maxVisualReviewsPerRun = 0;
        /**
         * @brief Extra bounded agent turns after the harness's own `finish_design` was rejected.
         * @details The rejection carries the judge verdict and the failing gates; without a
         *          continuation the agent never sees that evidence. 0 keeps the old behaviour
         *          (fail immediately), a negative value is unlimited.
         */
        int maxFinishContinuations = 1;
        /// @brief Budget of each finish continuation
        AgentLimits continuationLimits{
          .maxModelTurns = 4,
          .maxToolCalls = 8,
          .maxWallTime = std::chrono::minutes(5)};
    };

    struct DesignSessionResult
    {
        bool completed = false;
        std::string error;
        std::size_t requirementsTurns = 0;
        std::size_t decompositionTurns = 0;
        std::size_t developTurns = 0;
        /// @brief Tool calls of the role phases; the orchestration counts its own
        std::size_t requirementsToolCalls = 0;
        std::size_t decompositionToolCalls = 0;
        std::size_t librarianTurns = 0;
        std::size_t librarianToolCalls = 0;
        std::size_t developToolCalls = 0;
        /// @brief Model turns and tool calls of the concept loop that wrote the plan
        std::size_t conceptTurns = 0;
        std::size_t conceptToolCalls = 0;
        /// @brief True when the concept loop produced the plan before any fallback
        bool planCreated = false;
        /// @brief True when the harness derived the plan because the concept gate failed
        bool planDerivedByHarness = false;
        /// @brief Develop-loop repetition stalls, escalated and blocked
        std::size_t developStallEscalations = 0;
        bool developStallBlocked = false;
        TokenUsage requirementsUsage;
        TokenUsage decompositionUsage;
        TokenUsage librarianUsage;
        TokenUsage conceptUsage;
        TokenUsage developUsage;
        /// @brief Why the librarian pass failed, when it did (the design continues regardless)
        std::string librarianError;
        OrchestratorResult orchestration;
        std::vector<ComponentTask> componentTasks;
    };

    /**
     * @brief Runs the hierarchical design session: requirements, decomposition, components
     * @details Each phase is a separate `AgentLoop` run with its own role prompt, tool surface and
     *          budget. Phases report completion through `report_subtask`; the session owns the
     *          phase transitions and never lets the model skip a phase by writing geometry early.
     *          Leaf components run through `DesignOrchestrator`, which freezes, validates and
     *          exports them.
     */
    class DesignSession
    {
      public:
        DesignSession(design::DesignToolContext & toolContext,
                      design::DesignGraph & graph,
                      design::TodoStore & todos,
                      Document * targetDocument,
                      compute::IBackendRuntime * runtime = nullptr);

        void setProviderFactory(std::function<std::unique_ptr<IAiProvider>()> factory)
        {
            m_providerFactory = std::move(factory);
        }

        /// @brief Provider factory for leaf component runs; falls back to the role factory
        /// @details The session drives requirements, decomposition and the component orchestrator.
        ///          A host that scripts each phase differently (like the benchmark) can hand the
        ///          orchestrator its own provider without changing the role phases.
        void setComponentProviderFactory(std::function<std::unique_ptr<IAiProvider>()> factory)
        {
            m_componentProviderFactory = std::move(factory);
        }

        /// @brief Provider factory for orchestrator planning and retry/escalation passes
        void setOrchestratorProviderFactory(std::function<std::unique_ptr<IAiProvider>()> factory)
        {
            m_orchestratorProviderFactory = std::move(factory);
        }

        void setEventQueue(AgentEventQueue * eventQueue) noexcept
        {
            m_eventQueue = eventQueue;
        }

        /// @brief Required recovery decision shown after an automatic stall retry fails
        /// @details Unlike ordinary autonomous design questions, this callback must not assume an
        ///          answer: retrying requires an explicit user choice.
        using StallDecisionCallback = std::function<coro::task<UserDecisionResult>(
          AgentRole role, std::string const & reason, io::CancellationToken const & cancellation)>;
        void setStallDecisionCallback(StallDecisionCallback callback)
        {
            m_stallDecisionCallback = std::move(callback);
        }

        /// @brief Forward the host's pause/resume control to every phase run when supplied
        /// @details Without it a phase that hits an execution limit fails the session instead of
        ///          parking it, so the host never sees the continue choice.
        void setRunControl(AgentRunControl * runControl) noexcept
        {
            m_runControl = runControl;
        }

        /// @brief Use the host's autonomy and privacy policy for every phase
        void setPermissionPolicy(PermissionPolicy policy) noexcept
        {
            m_policy = std::move(policy);
            m_permissionPolicySet = true;
        }

        /// @brief Use the host's context policy (model window, payload and image budgets) in
        ///        every phase instead of ContextBuilder's unlimited defaults
        void setContextPolicy(ContextPolicy policy)
        {
            m_contextPolicy = std::move(policy);
        }

        /// @brief Forward host interaction hooks to every nested agent run
        void setRunHooks(AgentRunHooks hooks) noexcept
        {
            m_runHooks = std::move(hooks);
        }

        /// @brief Test seam: replace the LLM phase with a deterministic runner
        using PhaseRunner = std::function<SessionPhaseOutcome(
          AgentRole role, std::string const & prompt, AgentLimits const & limits)>;
        void setPhaseRunner(PhaseRunner runner)
        {
            m_phaseRunner = std::move(runner);
        }

        [[nodiscard]] DesignSessionResult run(std::string const & userRequest,
                                              DesignSessionConfig const & config,
                                              io::CancellationToken const & cancellation,
                                              trace::AgentTraceRecorder * trace = nullptr);

        /// @brief Leaf component tasks of a design graph, in dependency-free tree order
        [[nodiscard]] static std::vector<ComponentTask>
        deriveComponentTasks(design::DesignGraph const & graph);

      private:
        /// @brief Prompt of the librarian pass: component list, full catalogue, imported functions
        [[nodiscard]] std::string buildLibrarianPrompt(
          std::string const & userRequest,
          std::vector<ComponentTask> const & tasks);

        /// @brief Bounded concept loop in the shared continuous conversation; writes the plan
        [[nodiscard]] SessionPhaseOutcome runConceptPhase(std::string const & userRequest,
                                                          Conversation & conversation,
                                                          AgentLimits const & limits,
                                                          AutonomyLevel autonomy,
                                                          io::CancellationToken const & cancellation,
                                                          trace::AgentTraceRecorder * trace);

        [[nodiscard]] SessionPhaseOutcome runRolePhase(AgentRole role,
                                                       design::DesignToolSurface surface,
                                                       std::string const & prompt,
                                                       AgentLimits const & limits,
                                                       AutonomyLevel autonomy,
                                                       io::CancellationToken const & cancellation,
                                                       trace::AgentTraceRecorder * trace,
                                                       std::span<ImageContent const> images = {});

        /// @brief Runs `finish_design` on the full surface and returns its result JSON
        [[nodiscard]] nlohmann::json attemptFinish(io::CancellationToken const & cancellation);

        /// @brief Rejection text fed back to the agent as a user message
        [[nodiscard]] static std::string finishRejectionText(nlohmann::json const & rejected);

        design::DesignToolContext & m_ctx;
        design::DesignGraph & m_graph;
        design::TodoStore & m_todos;
        Document * m_targetDocument = nullptr;
        compute::IBackendRuntime * m_runtime = nullptr;
        design::LibraryIndex m_libraryIndex;
        std::function<std::unique_ptr<IAiProvider>()> m_providerFactory;
        /// @brief Overrides the leaf-run factory of the orchestrator; empty reuses m_providerFactory
        std::function<std::unique_ptr<IAiProvider>()> m_componentProviderFactory;
        /// @brief Overrides the orchestrator retry/escalation factory; empty reuses leaf factory
        std::function<std::unique_ptr<IAiProvider>()> m_orchestratorProviderFactory;
        AgentEventQueue * m_eventQueue = nullptr;
        /// @brief Host pause/resume control forwarded to phase runs; null fails on a limit
        AgentRunControl * m_runControl = nullptr;
        PermissionPolicy m_policy;
        bool m_permissionPolicySet = false;
        std::optional<ContextPolicy> m_contextPolicy;
        AgentRunHooks m_runHooks;
        StallDecisionCallback m_stallDecisionCallback;
        PhaseRunner m_phaseRunner;
        /// @brief Timeline shared by role phases and the component orchestrator (all-runs reuse)
        Conversation * m_sharedRunConversation = nullptr;
        Conversation m_sharedRunConversationStorage;
    };
} // namespace gladius::agent
