#pragma once

#include "DesignCatalogue.h"
#include "DesignGraph.h"
#include "TodoStore.h"
#include "../compute/RenderContracts.h"
#include "../agent/KnowledgeStore.h"
#include "../agent/SkillLoader.h"
#include "../agent/UserDecision.h"
#include "../agent/providers/ImageProvider.h"
#include "../tools/CheckpointManager.h"
#include "../tools/ToolRegistry.h"
#include "../tools/TransactionManager.h"

#include <array>
#include <coro/coro.hpp>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gladius
{
    class Document;
}

namespace gladius::design
{
    class LibraryIndex;

    /// @brief Captured image and the framing information needed to interpret its scale
    struct ViewportCaptureResult
    {
        std::vector<std::byte> png;
        nlohmann::json framing = nlohmann::json::object();
        std::string error;
    };

    /// @brief Callback for capturing the current 3D viewport with a typed projection mode.
    /// Coroutines keep the capture awaitable in the single-threaded browser build.
    using ViewportCaptureCallback = std::function<coro::task<ViewportCaptureResult>(
      int width,
      int height,
      std::string const & cameraPreset,
      compute::ProjectionMode projection)>;

    /// @brief Callback for running deterministic model/manufacturing validation
    using ModelValidationCallback = std::function<Evaluation(DesignGraph const &, Configuration const &)>;

    /// @brief Callback for generating a reference image asynchronously via the configured image provider
    using ImageGenerationCallback = std::function<coro::task<agent::ImageGenerationResponse>(
      agent::ImageGenerationRequest const & request,
      io::CancellationToken const & cancellation)>;

    /// @brief Result of an interactive rubric-based visual inspection
    struct VisualJudgeResult
    {
        bool available = false;
        bool passes = false;
        double confidence = 0.0;
        std::string observed;
        std::vector<std::string> issues;
        std::string error;
        /// @brief Tokens the judge call consumed; a review is far costlier than a gate
        agent::TokenUsage usage;
        /// @brief True when the verdict was served from the per-revision cache
        bool fromCache = false;
        /**
         * @brief True when the review was skipped because the model cannot produce a meaningful image.
         * @details Judging an empty or uncompilable scene costs a vision call and tells the agent
         *          nothing it does not already know from the deterministic gates, so the caller gets
         *          the blockers and fixes instead of a verdict.
         */
        bool abortedNotRenderable = false;
        /// @brief Why the review was aborted, one entry per blocker or compile error
        nlohmann::json abortEvidence = nlohmann::json::array();
        /// @brief Repair the caller can act on, empty when the review produced a verdict
        std::string hint;
    };

    /// @brief Callback that evaluates rendered views against the user's request, design goal, requirements, visual rubric, and reference images
    using VisualJudgeCallback = std::function<coro::task<VisualJudgeResult>(
      std::string const & goal,
      std::string const & userRequest,
      std::vector<std::string> const & requirements,
      std::vector<std::string> const & visualChecks,
      std::vector<std::pair<std::string, std::vector<std::byte>>> const & views,
      std::vector<std::pair<std::string, nlohmann::json>> const & viewFraming,
      std::vector<ReferenceImage> const & referenceImages)>;

    /// @brief How much of the tool surface a host exposes to its model
    /// @details Every tool definition is re-sent on every model turn, so the tool list itself is a
    ///          large part of the prompt. A host that only needs geometry iteration can leave out
    ///          the planning, knowledge, checkpoint, and variant-selection tools without touching
    ///          the behaviour of the tools that remain.
    enum class DesignToolSurface
    {
        /// @brief The complete canonical tool set
        Full,
        /// @brief Only model read/write, viewport, library, requirements, and finish tools
        GeometryOnly,
        /// @brief Checklist-guided continuous develop on the live main assembly (no leaf isolation)
        ContinuousDevelop,
        Concept,
        /// @brief Requirement engineering: requirements and acceptance checklist, no geometry writes
        Requirements,
        /// @brief Decomposition: design tree, variants and interface contracts, no geometry writes
        Decomposition,
        /// @brief Component design: model read/write and library, without finish_design
        Component,
        /// @brief Review gate: reads, one viewport capture and verdict tools, no geometry writes
        Review,
        /// @brief Product owner: reviews an iteration and decides continue/complete/redecompose
        ProductOwner,
        /// @brief Librarian: selects and imports reusable library items before component runs
        Librarian,
        /// @brief Integrator: wires frozen component functions into the root main function
        Integrator
    };

    /// @brief Tools the given surface keeps; an empty span means "everything"
    /// @details Named role surfaces never offer finish_design: completing the design belongs to the
    ///          orchestrator, and a definition the agent cannot legitimately use is pure prompt cost.
    [[nodiscard]] std::span<char const * const> toolSurfaceAllowlist(DesignToolSurface surface);

    /// @brief Self-report submitted by a component designer at the end of its scoped run
    struct ComponentReport
    {
        std::string nodeId;
        std::vector<std::string> satisfied;
        std::vector<std::string> unsatisfied;
        nlohmann::json evidence = nlohmann::json::object();
    };

    /// @brief Revision-keyed intermediate cache for read-only tool queries and viewport captures
    struct DesignToolCache
    {
        std::uint64_t assemblyRevision = 0;
        std::uint64_t lastPreviewTargetRevision = 0;
        std::uint64_t cachedSnippetRevision = 0;
        std::string cachedProgramSnippet;
        /// @brief Revision of the last full program listing sent to the model
        /// @details The listing is large and append-only history keeps it cached; re-sending an
        ///          unchanged copy only costs tokens, so a repeat request answers "unchanged".
        std::uint64_t lastSentSnippetRevision = std::numeric_limits<std::uint64_t>::max();
        /// @brief Revision of the last filtered program listing sent to the model
        std::uint64_t lastFilteredSnippetRevision = std::numeric_limits<std::uint64_t>::max();
        /// @brief Requested names of the last filtered program listing
        std::string lastFilteredSnippetKey;
        std::uint64_t cachedSummaryRevision = 0;
        std::uint64_t cachedSummaryPreviewRevision = 0;
        std::string cachedSummaryKey;
        nlohmann::json cachedModelSummary;
        std::uint64_t cachedBoundingBoxRevision = std::numeric_limits<std::uint64_t>::max();
        std::uint64_t cachedBoundingBoxPreviewRevision = 0;
        nlohmann::json cachedBoundingBox;
        std::uint64_t lastSpatialContextRevision = std::numeric_limits<std::uint64_t>::max();
        std::uint64_t lastSpatialContextPreviewRevision = 0;
        std::uint64_t lastPlaneRevision = std::numeric_limits<std::uint64_t>::max();
        std::uint64_t lastPlanePreviewRevision = 0;
        std::string lastPlaneKey;
        nlohmann::json lastPlaneResult;
        std::uint64_t lastAppliedSnippetRevision = std::numeric_limits<std::uint64_t>::max();
        std::string lastAppliedSnippet;

        struct ViewportCacheEntry
        {
            std::uint64_t revision = 0;
            std::uint64_t previewRevision = 0;
            int width = 0;
            int height = 0;
            std::string cameraPreset;
            compute::ProjectionMode projection = compute::ProjectionMode::Orthographic;
            ViewportCaptureResult result;
        };
        std::vector<ViewportCacheEntry> viewportCache;

        /// @brief Memoised verdict key: revision plus the rubric and references it was judged against
        /// @details Judging unchanged geometry twice costs the same and answers the same question,
        ///          so a repeat call returns the stored verdict instead of a new vision completion.
        struct VerdictCacheEntry
        {
            std::uint64_t revision = 0;
            std::string rubricKey;
            std::size_t referenceCount = 0;
            VisualJudgeResult verdict;
        };
        std::vector<VerdictCacheEntry> verdictCache;

        void syncPreviewTargetRevision(std::uint64_t const currentPreviewRevision) noexcept
        {
            if (currentPreviewRevision != lastPreviewTargetRevision)
            {
                lastPreviewTargetRevision = currentPreviewRevision;
                cachedSummaryRevision = std::numeric_limits<std::uint64_t>::max();
                viewportCache.clear();
            }
        }

        void invalidate() noexcept
        {
            ++assemblyRevision;
            viewportCache.clear();
        }
    };

    /// @brief Ownership scope of one leaf component working in the shared design document
    /// @details A leaf may define functions only inside its namespace prefix and may call only
    ///          functions it owns, functions that existed when it started, or `main`. The scope
    ///          keeps concurrent-looking edits from different components distinguishable in one
    ///          document and makes composition resolve functions by identity, not by name.
    struct ComponentScope
    {
        std::string nodeId;
        /// @brief Namespace prefix every function this leaf defines must start with
        std::string namespacePrefix;
        /// @brief Function ids the leaf authored (primary first)
        std::vector<unsigned> ownedFunctionIds;
        /// @brief Function ids that already existed when the leaf started
        std::vector<unsigned> baselineFunctionIds;
    };

    /// @brief Root function and domain saved before a preview, restored afterwards
    struct PreviewGuard
    {
        bool active = false;
        std::string mainSnippet;
        bool hasDomain = false;
        std::array<float, 3> minPoint{};
        std::array<float, 3> maxPoint{};
    };

    /// @brief Shared context for design-space, transaction, checkpoint, and evaluation tools
    struct DesignToolContext
    {
        DesignGraph & graph;
        DesignCatalogue & catalogue;
        tools::TransactionManager & transactions;
        tools::CheckpointManager & checkpoints;
        Document * document = nullptr;
        /// @brief Shipped + user rule sets; when null, validation falls back to legacy limits
        ManufacturingRuleCatalog * manufacturingRules = nullptr;
        /// @brief User override file written by save_manufacturing_rules_as_default (empty ⇒ unavailable)
        std::filesystem::path manufacturingRulesUserFile{};
        ViewportCaptureCallback captureViewport;
        ModelValidationCallback validateModel;
        std::function<void()> onDocumentModified;
        agent::SkillLoader * skills = nullptr;
        TodoStore * todos = nullptr;
        agent::KnowledgeStore * knowledge = nullptr;

        /// @brief Let finish_design fill in the design graph it would otherwise demand
        /// @details Without an active configuration finish_design fails and names the four tools
        ///          needed to fix it, which costs the model several turns per design. When the
        ///          geometry is what matters, deriving the missing node, variant, and configuration
        ///          from the document keeps the same validated end state in zero turns.
        bool autoCompleteDesignGraphOnFinish = false;
        /// @brief Viewport images a run may request; 0 is unlimited
        /// @details Each image costs a fixed share of every later turn, so a bounded review budget
        ///          is cheaper than letting the model re-inspect the same model repeatedly.
        std::size_t maxViewportReviews = 0;
        /// @brief Viewport images already handed out; the host resets this per run
        std::size_t viewportReviewsUsed = 0;
        ImageGenerationCallback generateImage;

        /// @brief Decision-mode transport: show a question to the user and await the answer
        /// @details Without a callback `ask_user` refuses, which keeps headless or restricted hosts
        ///          from ever waiting on a human that is not there.
        agent::AskUserCallback askUser;
        /// @brief When true (WorkAutonomously), ask_user auto-assumes the recommended/default option
        bool autonomous = false;
        /// @brief Questions asked so far in this run; the host resets this per run
        std::size_t userQuestionsAsked = 0;
        /// @brief Component self-reports keyed by `nodeId` (missing report ⇒ work incomplete)
        std::unordered_map<std::string, ComponentReport> componentReports;
        /// @brief Called immediately when a design tool mutates the graph, phase, or todo store
        std::function<void()> onDesignStateChanged{};
        /// @brief Optional hook invoked after a committed edit/transaction to capture a safe snapshot
        std::function<void(std::string const & label)> onSnapshotRequested{};
        /// @brief Optional interactive rubric vision judge evaluated during finish_design
        VisualJudgeCallback visualJudge{};
        /// @brief False when the active model cannot see images
        /// @details Viewport captures are still rendered for the user, but no image reaches the
        ///          model and visual checklist entries cannot be verified by a judge.
        bool supportsVision = true;
        /// @brief Intermediate result cache invalidated on model mutations
        DesignToolCache cache{};
        /// @brief Cached library metadata for search/detail tools; null disables the library tools
        LibraryIndex * libraryIndex = nullptr;
        /// @brief When true, geometry edits are refused until a design plan exists
        /// @details Set by the continuous develop run: the plan is the anchor the loop
        ///          re-surfaces, so editing before one exists is exactly the drift it prevents.
        bool requireDesignPlanBeforeEdit = false;
        /// @brief When false, the plan tools are not registered at all
        /// @details The benchmark's `off` arm must be a clean baseline: leaving the tools in the
        ///          registry lets the model create a plan even though the harness does not
        ///          surface, gate or re-anchor it.
        bool designPlanEnabled = true;
        /// @brief Sub-task reports in the current phase; the session resets this per phase
        std::size_t subtaskReports = 0;
        /// @brief True once `report_iteration_decision` has been called in the current PO review
        bool iterationDecisionReported = false;
        /// @brief Summary of the most recent `report_subtask` call
        std::string lastSubtaskSummary;
        /// @brief Phase gate consulted by `report_subtask`: empty accepts, a message rejects
        /// @details The session owns phase completion criteria, so the tool asks it instead of
        ///          trusting the model's own judgement that the phase is done.
        ///          Lifetime: a gate that captures surrounding state is installed for the
        ///          duration of a single subtask run and cleared on every exit path; callers
        ///          must keep whatever the gate captures alive until the gate is reset.
        std::function<std::string()> subtaskGate;
        /// @brief Ownership scope when a leaf works in the shared design document
        std::optional<ComponentScope> componentScope;
        /// @brief Saved root function/domain of an active preview
        PreviewGuard previewGuard;
        /// @brief Decision written by `report_iteration_decision` during a product-owner review
        IterationDecision * iterationDecision = nullptr;
        /// @brief Identical validation-error signatures seen this run, for repeated-retry hints
        std::map<std::string, std::size_t> validationErrorCounts;
        /// @brief Library items the librarian imported, keyed by component node id
        /// @details Filled by `report_library_selection`; DesignSession merges it into the
        ///          ComponentTask candidates so a leaf inherits what was already imported.
        std::map<std::string, std::vector<LibraryRef>> librarySelection;
        /// @brief True once the librarian called report_library_selection (an empty selection counts)
        bool librarySelectionReported = false;
        /// @brief Vision-judge calls a run may make; 0 is unlimited
        /// @details A judge call costs several captures plus a separate vision completion, so it
        ///          gets its own budget instead of sharing the viewport one, which counts images
        ///          that enter the acting model's history.
        std::size_t maxVisualReviews = 0;
        /// @brief Vision-judge calls already made; the host resets this per run
        std::size_t visualReviewsUsed = 0;
        /// @brief Tokens the vision judge consumed in this run
        agent::TokenUsage visualReviewUsage;
        /// @brief The user's verbatim design request, forwarded to the vision judge
        /// @details Requirements are an agent interpretation of intent; the judge needs the
        ///          original wording to spot what the interpretation left out.
        std::string userRequest;
        /**
         * @brief True when the harness reviews the model each time a plan milestone completes.
         * @details Continuous mode owns the loop, so nothing else triggers a mid-run review; the
         *          hook keeps the review harness-driven rather than dependent on the agent asking.
         *          The verdict is advisory text in the tool result - no image enters the history.
         */
        bool milestoneVisualReviewEnabled = false;
    };

    /// @brief Register the canonical design-space, lifecycle, evaluation, and viewport tools
    void registerDesignTools(tools::ToolRegistry & registry,
                             DesignToolContext & ctx,
                             DesignToolSurface surface = DesignToolSurface::Full);
} // namespace gladius::design
