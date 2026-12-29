#pragma once

#include "AgentEvent.h"
#include "AgentLoop.h"
#include "ContextBuilder.h"
#include "DesignIntegrator.h"
#include "PermissionPolicy.h"
#include "UserDecision.h"
#include "providers/IAiProvider.h"
#include "trace/AgentTrace.h"
#include "../design/CadGates.h"
#include "../design/DesignGraph.h"
#include "../design/DesignTools.h"
#include "../design/LibraryIndex.h"
#include "../design/ComponentValidation.h"
#include "../design/TodoStore.h"
#include "../io/CancellationToken.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace gladius
{
    class Document;

    namespace compute
    {
        class IBackendRuntime;
    }
} // namespace gladius

namespace gladius::agent
{
    /// @brief Maximum redesign attempts per leaf node before escalating to failure
    inline constexpr std::size_t kMaxRedesignsPerNode = 3;

    /// @brief Order nodes so a modifier is integrated after every node it targets
    /// @details Unrelated nodes keep their input order; a target cycle falls back to input order
    ///          for the remaining nodes instead of dropping them.
    [[nodiscard]] std::vector<std::string>
    orderNodesForIntegration(design::DesignGraph const & graph,
                             std::vector<std::string> const & nodeIds);

    /// @brief Actions the review/orchestrator step can decide on after a component run
    enum class OrchestratorAction
    {
        AcceptAndFreeze,
        Redesign,
        RefineInterface,
        ReviseRequirement,
        ReDecompose,
        AskUser,
        Complete
    };

    /// @brief One leaf component scheduled by the orchestrator
    struct ComponentTask
    {
        std::string nodeId;
        std::vector<std::string> dependsOn;
        std::size_t maxFlatNodes = design::kDefaultFlatNodeBudget;
        /// @brief Library entries that may already implement this node (filled before dispatch)
        std::vector<design::LibraryRef> libraryCandidates;
    };

    /// @brief Deterministic review verdict for one component after its scoped run
    struct ComponentReviewVerdict
    {
        bool passed = false;
        OrchestratorAction action = OrchestratorAction::Redesign;
        std::string reason;
        std::size_t gatesPassed = 0;
        std::size_t gatesFailed = 0;
        design::ComponentValidationResult componentValidation;
        std::string importedFunctionName;
    };

    /// @brief Outcome of running one leaf component (either via LLM or a test double)
    struct LeafExecutionOutcome
    {
        bool loopCompleted = false;
        std::string error;
        std::size_t modelTurns = 0;
        std::size_t toolCalls = 0;
        TokenUsage usage;
        std::size_t emptyTurns = 0;
        std::size_t truncatedTurns = 0;
        /// @brief Times a repetition stall was escalated during the leaf run
        std::size_t stallEscalations = 0;
        /// @brief True when the leaf's stall detector blocked its todo
        bool stallBlocked = false;
        /// @brief Half extent of the evaluation domain the leaf was validated against
        double domainHalfExtentMm = 0.0;
        bool hasReport = false;
        /// @brief True when the leaf run already evaluated its scoped deterministic checklist
        ///        entries while the component preview was the active root
        bool scopedChecklistEvaluated = false;
        /// @brief Failing scoped deterministic entries measured by the leaf run
        std::string scopedChecklistGapText;
        design::ComponentReport report;
        design::ComponentValidationResult componentValidation;
        std::string importedFunctionName;
    };

    /// @brief How agent runs of one orchestrated run share their conversation history
    /// @details Every run so far started from a fresh conversation, which forces the endpoint to
    ///          prefill the stable system prefix again for each leaf. Reusing one append-only
    ///          conversation keeps that prefix in the endpoint's prompt cache between leaves.
    enum class ConversationReuse
    {
        /// @brief Each agent run gets its own conversation (baseline)
        FreshPerRun,
        /// @brief Every run starts from the same immutable user-request prefix, then gets its
        ///        own history (KV-cache friendly without cross-leaf history bleed)
        SharedPrefix,
        /// @brief Component leaves and their retries share one conversation
        SharedAcrossLeaves,
        /// @brief Leaves, product-owner reviews and integrator runs share one conversation
        SharedAcrossAllRuns
    };

    /// @brief Parse a `ConversationReuse` name; throws std::invalid_argument on unknown names
    [[nodiscard]] ConversationReuse conversationReuseFromString(std::string const & name);

    /// @brief Global and per-role budgets for an orchestrated hierarchical run
    struct OrchestratorConfig
    {
        AgentLimits componentLimits{
          .maxModelTurns = 16,
          .maxToolCalls = 80,
          .maxWallTime = std::chrono::minutes(10)};
        std::size_t maxTotalModelTurns = 80;
        std::size_t maxTotalToolCalls = 0;
        std::chrono::milliseconds maxTotalWallTime{std::chrono::minutes(25)};
        /// @brief Maximum redesigns per node; 0 is unlimited (bounded per iteration, stopped by stalemate)
        std::size_t maxRedesignsPerNode = kMaxRedesignsPerNode;
        std::size_t maxFlatNodesPerComponent = design::kDefaultFlatNodeBudget;
        /// @brief Prompt-token budget of one leaf conversation; 0 is unlimited
        /// @details A leaf solves one small task, so a long history is pure prefill cost. Pruning
        ///          drops whole messages in chunks, which keeps the sent prefix cache-friendly.
        std::size_t componentMaxContextTokens = 0;
        bool composeIntoTargetDocument = true;
        /// @brief Wire frozen components into root main after every freeze instead of once per
        ///        iteration; ticks up integrator model turns and is mainly kept for tests
        bool integrateAfterEveryFreeze = false;
        /// @brief Budget of one integrator agent run after a freeze
        AgentLimits integratorLimits{
          .maxModelTurns = 6,
          .maxToolCalls = 24,
          .maxWallTime = std::chrono::minutes(3)};
        /// @brief Attempts after the first one per integration step before the run fails
        /// @details The step retries once with the deterministic gate's failure appended; a second
        ///          failure is a run error, because there is no deterministic fallback anymore.
        std::size_t maxIntegrationRetries = 1;
        /// @brief Effort of one refinement leaf; iteration 1 always uses componentLimits as the MVP
        AgentLimits refineLimits{
          .maxModelTurns = 8,
          .maxToolCalls = 40,
          .maxWallTime = std::chrono::minutes(5)};
        /// @brief Attempts per node inside one iteration before the owner decides
        std::size_t maxAttemptsPerNodePerIteration = 1;
        /// @brief Safety cap on scrum iterations; 0 is unlimited (stops on completion or stalemate)
        std::size_t hardMaxIterations = 6;
        /// @brief Run the product-owner review between iterations (always on in production)
        bool runProductOwnerReview = true;
        /// @brief When true (WorkAutonomously), never block on ask_user decisions
        bool autonomous = false;
        /// @brief Iteration 1 accepts on MVP gates, later iterations on the full acceptance gates
        /// @details Off by default so callers opt in; the productive session turns it on.
        bool mvpGateRelaxed = false;
        /// @brief Share one conversation between agent runs to keep the prompt-cache prefix warm
        /// @details The default shares only the immutable user-request prefix between leaves: every
        ///          leaf gets its own history but the provider sees the same cached prefix. The
        ///          full-history modes stay available for the A/B benchmark.
        ConversationReuse conversationReuse = ConversationReuse::SharedPrefix;
    };

    /// @brief One scrum iteration and what the product owner decided about it
    struct IterationRecord
    {
        std::size_t number = 0;
        std::string decision = "continue";
        std::string rationale;
        std::size_t acceptedNodes = 0;
        std::size_t refinedNodes = 0;
        std::size_t totalNodes = 0;
        std::string snapshotPath;
        /// @brief False when no visual review ran (no capture/judge or no vision)
        bool visualAvailable = false;
        /// @brief The judge's verdict when the review ran
        bool visualPasses = false;
        /// @brief What the judge observed in the rendered views
        std::string visualObserved;
        /// @brief Issues the judge listed when the verdict failed
        std::vector<std::string> visualIssues;
        /// @brief Renders attached to the product-owner prompt for that iteration
        std::size_t poImagesAttached = 0;
    };

    /// @brief Outcome of the advisory visual review at the close of one iteration
    struct IterationVisualReview
    {
        /// @brief False when no review ran (no capture/judge callbacks or no vision support)
        bool available = false;
        /// @brief The judge's verdict when the review ran
        bool passes = false;
        /// @brief What the judge observed in the rendered views
        std::string observed;
        /// @brief Issues the judge listed when the verdict failed
        std::vector<std::string> issues;
        /// @brief Why the review could not run or the judge failed
        std::string error;
        /**
         * @brief The rendered views the verdict was based on, named by camera preset
         * @details The product owner re-reads these itself instead of acting only on the judge's
         *          paraphrase; they are reused captures, so no extra viewport cost. Held only when
         *          the product-owner review can use them.
         */
        std::vector<std::pair<std::string, std::vector<std::byte>>> views;
    };

    /// @brief Aggregate metrics emitted by `DesignOrchestrator::run`
    struct OrchestratorResult
    {
        bool completed = false;
        std::string error;
        std::size_t subAgentRuns = 0;
        std::size_t redesigns = 0;
        std::size_t totalModelTurns = 0;
        std::size_t totalToolCalls = 0;
        std::size_t emptyTurns = 0;
        std::size_t truncatedTurns = 0;
        TokenUsage totalUsage;
        std::map<std::string, std::size_t> perRoleTurns;
        std::map<std::string, TokenUsage> perRoleUsage;
        std::vector<std::string> executionOrder;
        std::vector<std::string> frozenNodes;
        std::vector<std::string> importedFunctions;
        /// @brief Non-fatal workarounds the orchestrator had to take to keep the run going
        std::vector<std::string> notes;
        /// @brief Library entries written while freezing reusable components
        std::vector<std::string> exportedLibraryEntries;
        std::map<std::string, ComponentReviewVerdict> verdicts;
        /// @brief Integrator agent runs performed while composing the frozen components
        std::size_t integrationSteps = 0;
        /// @brief Integration retries after a failed agent run or gate
        std::size_t integrationRetries = 0;
        /// @brief Times the deterministic integration gate rejected an integrator run
        std::size_t integrationGateFailures = 0;
        /// @brief One record per scrum iteration, in order
        std::vector<IterationRecord> iterations;
        /// @brief Snapshot files written during the run (3MF and manifest)
        std::vector<std::string> snapshotPaths;
    };

    /**
     * @brief Runs a hierarchical design sequentially across leaf components.
     * @details Dispatches each leaf only when its `dependsOn` predecessors are frozen, runs it on
     *          the shared design document (or a custom `LeafRunner`), evaluates deterministic CAD
     *          gates before accepting/freezing, enforces `kMaxRedesignsPerNode` with strictly-better
     *          progress checks, and wires the frozen leaf functions into the root main function with
     *          a bounded integrator agent plus a deterministic gate.
     */
    class DesignOrchestrator
    {
      public:
        /// @brief Custom leaf executor hook (used in unit tests; production uses `AgentLoop`)
        using LeafRunner = std::function<LeafExecutionOutcome(
          ComponentTask const & task,
          std::size_t attempt,
          std::string const & feedbackForRetry,
          design::DesignGraph & graph,
          design::TodoStore & todos,
          io::CancellationToken const & cancellation)>;

        DesignOrchestrator(design::DesignGraph & graph,
                           design::TodoStore & todos,
                           Document * targetDocument,
                           compute::IBackendRuntime * runtime = nullptr);

        /// @brief Override the default `AgentLoop`-based leaf runner (for deterministic tests)
        void setLeafRunner(LeafRunner runner);

        /// @brief Provide a provider factory for production `AgentLoop` leaf runs
        void setProviderFactory(std::function<std::unique_ptr<IAiProvider>()> factory);

        /// @brief Provide an optional stronger provider factory for orchestrator/retry problem solving
        void setOrchestratorProviderFactory(std::function<std::unique_ptr<IAiProvider>()> factory);

        /// @brief Forward leaf-agent events to the owning host when supplied
        void setEventQueue(AgentEventQueue * eventQueue) noexcept
        {
            m_eventQueue = eventQueue;
        }

        /// @brief Forward the host's pause/resume control to every leaf-agent run when supplied
        /// @details Without it a leaf that hits an execution limit fails the run instead of
        ///          parking it, so the host never sees the continue choice.
        void setRunControl(AgentRunControl * runControl) noexcept
        {
            m_runControl = runControl;
        }

        /// @brief Use the host's autonomy and privacy policy for every sub-run
        void setPermissionPolicy(PermissionPolicy policy) noexcept
        {
            m_policy = std::move(policy);
            m_permissionPolicySet = true;
        }

        /// @brief Use the host's context policy as the base for every sub-run
        void setContextPolicy(ContextPolicy policy)
        {
            m_contextPolicy = std::move(policy);
        }

        /// @brief Forward host interaction hooks to every nested agent run
        void setRunHooks(AgentRunHooks hooks) noexcept
        {
            m_runHooks = std::move(hooks);
        }

        /// @brief Let the shared run conversation live outside the orchestrator when supplied
        /// @details `ConversationReuse::SharedAcrossAllRuns` runs still need it to share state;
        ///          without an override the orchestrator uses its own member instead.
        void setSharedConversation(Conversation * conversation) noexcept
        {
            m_sharedConversationOverride = conversation;
        }

        /// @brief Timeline every run appends to when reuse is enabled; empty in fresh mode
        /// @details Exposed so hosts and tests can verify that the prompt-cache prefix actually
        ///          accumulated across runs.
        [[nodiscard]] Conversation const & sharedConversation() const noexcept
        {
            return m_sharedConversationOverride != nullptr ? *m_sharedConversationOverride
                                                            : m_sharedConversation;
        }

        [[nodiscard]] Conversation & sharedConversation() noexcept
        {
            return m_sharedConversationOverride != nullptr ? *m_sharedConversationOverride
                                                            : m_sharedConversation;
        }

        /// @brief Provide the host's viewport capture and vision judge for iteration reviews
        /// @details The orchestrator renders four orthographic views at the close of every
        ///          iteration and hands them to the judge; the verdict informs the product owner
        ///          and is recorded on the iteration. Without the callbacks the review is skipped.
        void setVisualCallbacks(design::ViewportCaptureCallback captureViewport,
                                design::VisualJudgeCallback visualJudge,
                                bool supportsVision) noexcept
        {
            m_captureViewport = std::move(captureViewport);
            m_visualJudge = std::move(visualJudge);
            m_supportsVision = supportsVision;
        }

        /// @brief The user's verbatim request, forwarded to the judge as the intent of record
        void setUserRequest(std::string userRequest)
        {
            m_userRequest = std::move(userRequest);
        }

        /// @brief Re-queue `nodeId` and any downstream dependents after a requirement revision
        void reviseRequirementAndRequeue(std::string const & requirementId,
                                         std::string const & newDescription,
                                         std::vector<ComponentTask> const & tasks,
                                         std::vector<std::string> & pendingQueue,
                                         std::map<std::string, bool> & frozenState);

        /**
         * @brief Evaluate deterministic gates for a component outcome in fixed order:
         *        1. Component self-report present (missing report ⇒ failed)
         *        2. CadGates / ComponentValidationResult
         *        3. Interface compliance (`checkScopedInterfaces`)
         *        4. Scoped checklist entries (`TodoStore`)
         */
        [[nodiscard]] ComponentReviewVerdict evaluateComponent(
          ComponentTask const & task,
          LeafExecutionOutcome const & outcome,
          bool relaxedGates = false) const;

        /// @brief Execute `tasks` sequentially respecting `dependsOn` and retry budgets
        [[nodiscard]] OrchestratorResult run(std::vector<ComponentTask> const & tasks,
                                             OrchestratorConfig const & config,
                                             io::CancellationToken const & cancellation,
                                             trace::AgentTraceRecorder * trace = nullptr);

      private:
        /**
         * @brief Evaluate deterministic scoped checklist entries for a node after its component
         *        validation passed, recording gate-backed evidence in `TodoStore`.
         * @details Deterministic entries can only be checked by the gate evaluator, which the
         *          leaf surface does not expose (`finish_design` is orchestrator-only). Running
         *          the evaluator here breaks the review deadlock: unchecked entries would fail
         *          gate 4 in `evaluateComponent` forever, preventing the merge.
         * @return Text describing failing gaps (empty when every scoped entry passes or none exist).
         */
        [[nodiscard]] std::string runScopedChecklistGate(ComponentTask const & task,
                                                         std::size_t maxFlatNodes) const;

        /**
         * @brief Product-owner review that closes one iteration.
         * @details Runs the LLM owner when a provider is configured and falls back to a
         *          deterministic decision (continue while work remains, otherwise complete).
         *          The owner can add requirements, add components, focus or accept nodes.
         *          `visualReview` carries the advisory iteration verdict shown to the owner.
         */
        [[nodiscard]] design::IterationDecision runProductOwnerReview(
          std::size_t iteration,
          std::vector<ComponentTask> const & tasks,
          std::map<std::string, std::string> const & verdictReasons,
          OrchestratorConfig const & config,
          io::CancellationToken const & cancellation,
          trace::AgentTraceRecorder * trace,
          IterationVisualReview const * visualReview = nullptr);

        /// @brief Advisory visual review at the close of one iteration
        /// @details Renders four orthographic views and asks the host's vision judge whether the
        ///          current geometry satisfies the goal, the requirements and the unchecked visual
        ///          checklist entries. Never blocks the iteration: a missing callback, a failed
        ///          capture or an unavailable judge simply records `available = false`.
        [[nodiscard]] IterationVisualReview runIterationVisualReview(
          std::size_t iteration,
          io::CancellationToken const & cancellation,
          trace::AgentTraceRecorder * trace,
          bool keepViews = false) const;

        /// @brief Write the iteration snapshot next to the design document
        std::string writeIterationSnapshot(std::size_t iteration,
                                           design::IterationDecision const & decision,
                                           IterationVisualReview const & visualReview);

        [[nodiscard]] LeafExecutionOutcome runLeafWithAgentLoop(
          ComponentTask const & task,
          std::size_t attempt,
          std::string const & feedbackForRetry,
          OrchestratorConfig const & config,
          io::CancellationToken const & cancellation,
          trace::AgentTraceRecorder * trace);

        /// @brief One bounded integrator agent run that rewrites the root function
        [[nodiscard]] IntegratorRunOutcome
        runIntegratorAgent(IntegrationRequest const & request,
                           std::string const & gateFeedback,
                           AgentLimits const & limits,
                           io::CancellationToken const & cancellation,
                           trace::AgentTraceRecorder * trace,
                           ConversationReuse reuseMode = ConversationReuse::FreshPerRun);

        /// @brief Wire the frozen components into the root function with the integrator agent
        /// @details Replaces the old deterministic `writeMain3` synthesis: the agent rewrites the
        ///          root function with the snippet tools, a deterministic gate checks that every
        ///          frozen function is called and the document still renders, and retries carry
        ///          the gate feedback back to the agent. A failed integration is reported through
        ///          `IntegrationOutcome::error` / `unresolvedComponents` and never fails the run.
        [[nodiscard]] IntegrationOutcome integrateMainFromFrozen(
          std::map<std::string, std::string> const & functionNameByNode,
          OrchestratorConfig const & config,
          io::CancellationToken const & cancellation,
          trace::AgentTraceRecorder * trace);

        design::DesignGraph & m_graph;
        design::TodoStore & m_todos;
        Document * m_targetDocument = nullptr;
        compute::IBackendRuntime * m_runtime = nullptr;
        /// @brief Shared library metadata for candidate lookup and automatic export
        design::LibraryIndex m_libraryIndex;
        LeafRunner m_leafRunner;
        std::function<std::unique_ptr<IAiProvider>()> m_providerFactory;
        std::function<std::unique_ptr<IAiProvider>()> m_orchestratorProviderFactory;
        AgentEventQueue * m_eventQueue = nullptr;
        /// @brief Host pause/resume control forwarded to leaf runs; null fails on a limit
        AgentRunControl * m_runControl = nullptr;
        PermissionPolicy m_policy;
        bool m_permissionPolicySet = false;
        std::optional<ContextPolicy> m_contextPolicy;
        AgentRunHooks m_runHooks;
        /// @brief Optional conversation owned by the host; overrides the member when set
        Conversation * m_sharedConversationOverride = nullptr;
        /// @brief Append-only conversation shared between runs when reuse is enabled
        Conversation m_sharedConversation;
        /// @brief Immutable user-request prefix copied into each run in SharedPrefix mode
        Conversation m_sharedPrefix;
        /// @brief Select the conversation for a run, seeding `scratch` from the shared prefix
        /// @param allowSharedLeaves True for component leaves (SharedAcrossLeaves applies), false
        ///        for Product Owner/integrator runs (only SharedAcrossAllRuns shares with leaves)
        [[nodiscard]] Conversation & selectConversation(ConversationReuse reuse,
                                                         Conversation & scratch,
                                                         bool allowSharedLeaves);
        /// @brief Host viewport capture used by the per-iteration visual review
        design::ViewportCaptureCallback m_captureViewport;
        /// @brief Host vision judge used by the per-iteration visual review
        design::VisualJudgeCallback m_visualJudge;
        std::string m_userRequest;
        /// @brief Renders attached by the most recent product-owner review, for the trace record
        std::size_t m_lastPoImagesAttached = 0;
        /// @brief Turns and usage of the most recent product-owner review, for budget accounting
        std::size_t m_lastProductOwnerTurns = 0;
        std::size_t m_lastProductOwnerToolCalls = 0;
        TokenUsage m_lastProductOwnerUsage;
        /// @brief False when the active model cannot see images; skips the visual review
        bool m_supportsVision = true;
    };
} // namespace gladius::agent
