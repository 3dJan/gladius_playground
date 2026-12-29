#include "DesignOrchestrator.h"

#include "../Document.h"
#include "../compute/ApplicationComputeRuntime.h"
#include "../compute/AsyncTaskBridge.h"
#if defined(GLADIUS_ENABLE_WEBGPU)
#include "../webgpu/WebGPUComputeContext.h"
#endif
#include "../design/CadGates.h"
#include "../design/DesignDomain.h"
#include "../design/DesignToolsInternal.h"
#include "../design/InterfaceCompliance.h"
#include "../design/LibraryExport.h"
#include "../design/Renderability.h"
#include "../nodes/Assembly.h"
#include "../tools/CheckpointManager.h"
#include "../tools/ToolExecutor.h"
#include "../tools/ToolRegistry.h"
#include "../tools/TransactionManager.h"
#include "../ExpressionToGraphConverter.h"
#include "KnowledgeStore.h"
#include "SafeSnapshotWriter.h"
#include "SkillLoader.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>

namespace gladius::agent
{
    namespace
    {
        void accumulateUsage(TokenUsage & dst, TokenUsage const & src)
        {
            dst.inputTokens += src.inputTokens;
            dst.outputTokens += src.outputTokens;
            dst.cacheReadTokens += src.cacheReadTokens;
            dst.cacheWriteTokens += src.cacheWriteTokens;
        }

        /// @brief Stable library name for a node ("Wheel hub" -> "wheel_hub")
        std::string slugify(std::string const & text)
        {
            std::string out;
            bool lastWasSeparator = true;
            for (unsigned char c : text)
            {
                if (std::isalnum(c))
                {
                    out.push_back(static_cast<char>(std::tolower(c)));
                    lastWasSeparator = false;
                }
                else if (!lastWasSeparator && !out.empty())
                {
                    out.push_back('_');
                    lastWasSeparator = true;
                }
            }
            while (!out.empty() && out.back() == '_')
            {
                out.pop_back();
            }
            return out.empty() ? "component" : out;
        }

        /**
         * @brief Best-effort bounds measurement for the checklist gate.
         * @details Delegates to the document's blocking probe, which returns no result when no
         *          backend runtime is attached (e.g. a headless agent session). In that case the
         *          bounds gate fails closed rather than inventing a box: the placeholder build
         *          volume is a camera-framing hint, not a measurement, and passing it as one would
         *          fabricate gate evidence.
         */
        std::optional<compute::BoundsResult> measureBounds(Document * document)
        {
            if (document == nullptr)
            {
                return std::nullopt;
            }
            return document->computeModelBoundsBlocking();
        }

        std::string libraryCandidatesAsText(std::vector<design::LibraryRef> const & candidates)
        {
            if (candidates.empty())
            {
                return {};
            }
            std::ostringstream out;
            bool anyImported = false;
            for (auto const & candidate : candidates)
            {
                out << "- " << candidate.category << "/" << candidate.name;
                if (!candidate.description.empty())
                {
                    out << ": " << candidate.description;
                }
                if (candidate.functionId != 0)
                {
                    anyImported = true;
                    out << " (already imported as function id " << candidate.functionId << ")";
                }
                out << "\n";
            }
            out << (anyImported
                      ? "These entries are already imported: call the listed functions directly "
                        "instead of importing or re-deriving them.\n"
                      : "If one of these already implements the node, import it and adapt it to "
                        "the interface contract instead of writing new math.\n");
            return out.str();
        }

        /**
         * @brief True when a checklist entry proves a measurable contract property.
         * @details The MVP relaxation may defer judgement checks (visual, manufacturing, manual,
         *          user) but never the deterministic gates that prove the component's envelope,
         *          section metrics or domain: a leaf that oversteps its contract looks complete
         *          and is expensive to unwind later.
         */
        bool isContractGate(design::ChecklistKind kind) noexcept
        {
            switch (kind)
            {
            case design::ChecklistKind::Dimensions:
            case design::ChecklistKind::Geometry:
            case design::ChecklistKind::PlaneIntersection:
            case design::ChecklistKind::DomainBounds:
            case design::ChecklistKind::Interface:
            case design::ChecklistKind::Renderability:
            case design::ChecklistKind::FlatNodeBudget:
                return true;
            case design::ChecklistKind::Manufacturing:
            case design::ChecklistKind::Visual:
            case design::ChecklistKind::Manual:
            case design::ChecklistKind::User:
                return false;
            }
            return true;
        }
    } // namespace

    std::vector<std::string> orderNodesForIntegration(design::DesignGraph const & graph,
                                                     std::vector<std::string> const & nodeIds)
    {
        std::set<std::string> const inSet(nodeIds.begin(), nodeIds.end());
        std::set<std::string> emitted;
        std::vector<std::string> ordered;
        ordered.reserve(nodeIds.size());

        bool progress = true;
        while (progress && ordered.size() < nodeIds.size())
        {
            progress = false;
            for (auto const & id : nodeIds)
            {
                if (emitted.count(id) != 0)
                {
                    continue;
                }
                auto const * node = graph.findNode(id);
                bool ready = true;
                if (node != nullptr)
                {
                    for (auto const & target : node->targets)
                    {
                        if (inSet.count(target) != 0 && emitted.count(target) == 0)
                        {
                            ready = false;
                            break;
                        }
                    }
                }
                if (ready)
                {
                    ordered.push_back(id);
                    emitted.insert(id);
                    progress = true;
                }
            }
        }
        for (auto const & id : nodeIds)
        {
            if (emitted.count(id) == 0)
            {
                ordered.push_back(id);
            }
        }
        return ordered;
    }

    DesignOrchestrator::DesignOrchestrator(design::DesignGraph & graph,
                                           design::TodoStore & todos,
                                           Document * targetDocument,
                                           compute::IBackendRuntime * runtime)
        : m_graph(graph)
        , m_todos(todos)
        , m_targetDocument(targetDocument)
        , m_runtime(runtime)
    {
    }

    void DesignOrchestrator::setLeafRunner(LeafRunner runner)
    {
        m_leafRunner = std::move(runner);
    }

    void DesignOrchestrator::setProviderFactory(
      std::function<std::unique_ptr<IAiProvider>()> factory)
    {
        m_providerFactory = std::move(factory);
    }

    void DesignOrchestrator::setOrchestratorProviderFactory(
      std::function<std::unique_ptr<IAiProvider>()> factory)
    {
        m_orchestratorProviderFactory = std::move(factory);
    }

    Conversation & DesignOrchestrator::selectConversation(ConversationReuse reuse,
                                                           Conversation & scratch,
                                                           bool allowSharedLeaves)
    {
        switch (reuse)
        {
        case ConversationReuse::FreshPerRun:
            return scratch;
        case ConversationReuse::SharedPrefix:
            scratch.append(m_sharedPrefix);
            return scratch;
        case ConversationReuse::SharedAcrossLeaves:
            return allowSharedLeaves ? sharedConversation() : scratch;
        case ConversationReuse::SharedAcrossAllRuns:
            return sharedConversation();
        }
        return scratch;
    }

    void DesignOrchestrator::reviseRequirementAndRequeue(
      std::string const & requirementId,
      std::string const & newDescription,
      std::vector<ComponentTask> const & tasks,
      std::vector<std::string> & pendingQueue,
      std::map<std::string, bool> & frozenState)
    {
        std::string category = "functional";
        bool mandatory = true;
        for (auto const & req : m_graph.requirements())
        {
            if (req.id == requirementId)
            {
                category = req.category;
                mandatory = req.mandatory;
                break;
            }
        }
        m_graph.updateRequirement(requirementId, newDescription, std::move(category), mandatory, true, true);

        // Unfreeze every node that directly addresses this requirement, plus its dependents.
        std::set<std::string> affected;
        for (auto const & [nodeId, node] : m_graph.nodes())
        {
            if (std::find(node.addressedRequirements.begin(),
                          node.addressedRequirements.end(),
                          requirementId)
                != node.addressedRequirements.end())
            {
                affected.insert(nodeId);
            }
        }
        bool expanded = true;
        while (expanded)
        {
            expanded = false;
            for (auto const & task : tasks)
            {
                if (affected.contains(task.nodeId))
                {
                    continue;
                }
                for (auto const & dep : task.dependsOn)
                {
                    if (affected.contains(dep))
                    {
                        affected.insert(task.nodeId);
                        expanded = true;
                        break;
                    }
                }
            }
        }
        for (auto const & nodeId : affected)
        {
            m_graph.unfreezeNode(nodeId);
            frozenState[nodeId] = false;
            if (std::find(pendingQueue.begin(), pendingQueue.end(), nodeId) == pendingQueue.end())
            {
                pendingQueue.push_back(nodeId);
            }
        }
    }

    ComponentReviewVerdict DesignOrchestrator::evaluateComponent(
      ComponentTask const & task,
      LeafExecutionOutcome const & outcome,
      bool relaxedGates) const
    {
        ComponentReviewVerdict verdict;
        verdict.componentValidation = outcome.componentValidation;
        verdict.importedFunctionName = outcome.importedFunctionName;

        if (!outcome.error.empty())
        {
            ++verdict.gatesFailed;
            verdict.action = OrchestratorAction::Redesign;
            verdict.reason = "Component '" + task.nodeId + "' run failed: " + outcome.error;
            return verdict;
        }
        if (!outcome.loopCompleted)
        {
            ++verdict.gatesFailed;
            verdict.action = OrchestratorAction::Redesign;
            verdict.reason = "Component '" + task.nodeId + "' loop did not complete";
            return verdict;
        }

        // 1. Missing report_component => work treated as failed, not done.
        if (!outcome.hasReport)
        {
            ++verdict.gatesFailed;
            verdict.action = OrchestratorAction::Redesign;
            verdict.reason = "Component '" + task.nodeId + "' finished without calling report_component";
            return verdict;
        }
        ++verdict.gatesPassed;

        if (!outcome.report.unsatisfied.empty())
        {
            ++verdict.gatesFailed;
            verdict.action = OrchestratorAction::Redesign;
            verdict.reason = "Component '" + task.nodeId + "' self-reported unsatisfied items: "
                             + outcome.report.unsatisfied.front();
            return verdict;
        }
        ++verdict.gatesPassed;

        // 2. CadGates / component validation
        if (!outcome.componentValidation.passed)
        {
            ++verdict.gatesFailed;
            verdict.action = OrchestratorAction::Redesign;
            std::string detail = outcome.componentValidation.error;
            if (!outcome.componentValidation.facts.warnings.empty())
            {
                detail += "\nRenderability warnings: " + outcome.componentValidation.facts.warningsAsText();
            }
            verdict.reason = detail.empty() ? "Component validation failed" : detail;
            return verdict;
        }
        ++verdict.gatesPassed;

        // 3. Validate declared interfaces only against an active configuration that selects them.
        bool const hasDeclaredInterfaces = std::any_of(m_graph.variants().begin(), m_graph.variants().end(), [&](auto const & item)
                      {
                          auto const & variant = item.second;
                          return variant.nodeId == task.nodeId && !variant.interfaces.empty();
                      });
        if (hasDeclaredInterfaces)
        {
            auto const cfg = m_graph.activeConfiguration();
            if (!cfg)
            {
                ++verdict.gatesFailed;
                verdict.action = OrchestratorAction::RefineInterface;
                verdict.reason = "Component '" + task.nodeId
                                 + "' declares interfaces but has no active configuration";
                return verdict;
            }
            auto const ifaceGate = design::checkScopedInterfaces(m_graph, *cfg, task.nodeId);
            if (!ifaceGate.passed)
            {
                ++verdict.gatesFailed;
                verdict.action = OrchestratorAction::RefineInterface;
                verdict.reason = ifaceGate.message;
                return verdict;
            }
            ++verdict.gatesPassed;
        }

        // 4. Scoped checklist entries (if any exist for this node); MVP iterations accept on the
        //    coarse gates above and prove the judgement entries during refinement, but keep the
        //    measurable contract gates mandatory from the first iteration.
        for (auto const & item : m_todos.items())
        {
            for (auto const & entry : item.checklist)
            {
                if (entry.scopeNodeId != task.nodeId || entry.checked)
                {
                    continue;
                }
                if (relaxedGates && !isContractGate(entry.kind))
                {
                    continue;
                }
                ++verdict.gatesFailed;
                verdict.action = OrchestratorAction::Redesign;
                verdict.reason = "Unchecked checklist entry for node '" + task.nodeId
                                 + "': " + entry.label;
                if (auto const it = entry.evidence.find("lastGateError");
                    it != entry.evidence.end() && it->is_string())
                {
                    verdict.reason += " (" + it->get<std::string>() + ")";
                }
                else if (entry.kind == design::ChecklistKind::Manual)
                {
                    verdict.reason += " (check it with update_todo_item if it holds)";
                }
                else if (entry.kind == design::ChecklistKind::User)
                {
                    verdict.reason += " (ask the user and record the decision)";
                }
                return verdict;
            }
        }
        ++verdict.gatesPassed;

        verdict.passed = true;
        verdict.action = OrchestratorAction::AcceptAndFreeze;
        return verdict;
    }

    std::string DesignOrchestrator::runScopedChecklistGate(ComponentTask const & task,
                                                           std::size_t maxFlatNodes) const
    {
        // Deterministic entries can only be checked by the gate evaluator, which the leaf surface
        // never exposes: without this step gate 4 of `evaluateComponent` fails every node forever
        // and the component is never accepted.
        std::vector<design::ChecklistGap> const gaps =
          m_todos.uncheckedDeterministicEntries(task.nodeId, /*includeGlobal=*/false);
        if (gaps.empty())
        {
            return {};
        }

        // The leaf works directly in the target document, so its functions and bounds live there.
        Document * factsDocument = m_targetDocument;
        if (factsDocument == nullptr)
        {
            return design::detail::gapsAsText(gaps);
        }
        design::RenderabilityFacts facts =
          design::collectRenderabilityFacts(factsDocument, measureBounds(factsDocument));

        std::vector<design::ChecklistGap> failingGaps;
        auto const configuration = m_graph.activeConfiguration();
        for (auto const & gap : gaps)
        {
            design::GateResult result;
            if (gap.kind == design::ChecklistKind::Interface)
            {
                // Only interface entries need a configuration; everything else evaluates directly.
                if (configuration.has_value())
                {
                    result = design::checkScopedInterfaces(m_graph, *configuration, gap.scopeNodeId);
                }
                else
                {
                    result = design::GateResult::fail(
                      "Interface checklist entries require an active configuration", {{"measured", false}});
                }
            }
            else
            {
                design::GateContext context{facts, factsDocument, &m_graph,
                                            configuration.has_value() ? &*configuration : nullptr,
                                            maxFlatNodes, nullptr,
                                            design::designDomainHalfExtent(m_graph)};
                result = design::evaluateGate(gap.kind, context);
            }

            std::string reason;
            if (result.passed)
            {
                m_todos.checkByGate(gap.todoId, gap.index, result.evidence, &reason);
            }
            else
            {
                failingGaps.push_back(gap);
            }
        }
        return design::detail::gapsAsText(failingGaps);
    }

    IterationVisualReview DesignOrchestrator::runIterationVisualReview(
      std::size_t iteration,
      io::CancellationToken const & cancellation,
      trace::AgentTraceRecorder * trace,
      bool keepViews) const
    {
        IterationVisualReview review;
        if (!m_supportsVision || !m_captureViewport || !m_visualJudge || m_targetDocument == nullptr)
        {
            review.error =
              m_supportsVision ? "Viewport capture or vision judge is unavailable"
                               : "The active model has no vision";
            return review;
        }
        if (cancellation.isCancelled())
        {
            review.error = "Orchestrator cancelled";
            return review;
        }

        // The visual rubric is the unchecked visual checklist entries; requirements and the goal
        // give the judge the design intent. The views are the same four orthographic captures
        // finish_design uses, so the owner sees what the final gate would have seen.
        std::vector<std::string> visualLabels;
        for (auto const & item : m_todos.items())
        {
            for (auto const & entry : item.checklist)
            {
                if (entry.kind == design::ChecklistKind::Visual && !entry.checked)
                {
                    visualLabels.push_back(entry.label);
                }
            }
        }
        std::vector<std::string> requirements;
        requirements.reserve(m_graph.requirements().size());
        for (auto const & requirement : m_graph.requirements())
        {
            requirements.push_back(requirement.description);
        }

        trace::ScopedTracePhase judgePhase(trace, "judge");
        judgePhase.addFields({{"iteration", iteration}, {"stage", "iterationReview"}});

        std::vector<std::pair<std::string, std::vector<std::byte>>> views;
        std::vector<std::pair<std::string, nlohmann::json>> viewFraming;
        bool captureFailed = false;
        std::size_t const buildItemCount = m_targetDocument->getBuildItems().size();
        try
        {
            ScopedFullPreviewTarget const fullPreviewGuard(m_targetDocument);
            coro::sync_wait([&]() -> coro::task<void>
            {
                for (char const * preset : {"isometric", "front", "top", "side"})
                {
                    auto capture = co_await m_captureViewport(512,
                                                              512,
                                                              preset,
                                                              compute::ProjectionMode::Orthographic);
                    if (capture.png.empty())
                    {
                        captureFailed = true;
                        continue;
                    }
                    if (buildItemCount > 1u && capture.framing.is_object())
                    {
                        capture.framing["previewTarget"] = "Full Document";
                        capture.framing["buildItemCount"] = buildItemCount;
                    }
                    views.emplace_back(preset, std::move(capture.png));
                    viewFraming.emplace_back(preset, std::move(capture.framing));
                }
            }());
        }
        catch (std::exception const & exception)
        {
            review.error = std::string("Iteration visual review failed: ") + exception.what();
            return review;
        }
        if (captureFailed || views.empty())
        {
            review.error = "Viewport capture produced no images";
            return review;
        }

        std::optional<design::VisualJudgeResult> verdict;
        try
        {
            coro::sync_wait([&]() -> coro::task<void>
            {
                verdict = co_await m_visualJudge(m_graph.goal(),
                                                 m_userRequest,
                                                 requirements,
                                                 visualLabels,
                                                 views,
                                                 viewFraming,
                                                 m_graph.referenceImages());
            }());
        }
        catch (std::exception const & exception)
        {
            review.error = std::string("Iteration visual review failed: ") + exception.what();
            return review;
        }

        if (!verdict.has_value() || !verdict->available)
        {
            review.error = verdict.has_value() && !verdict->error.empty()
                             ? verdict->error
                             : "Vision judge unavailable";
            return review;
        }
        review.available = true;
        review.passes = verdict->passes;
        review.observed = verdict->observed;
        review.issues = verdict->issues;
        if (keepViews)
        {
            review.views = std::move(views);
        }
        judgePhase.addFields({{"available", true},
                              {"passes", verdict->passes},
                              {"confidence", verdict->confidence},
                              {"views", views.size()}});
        return review;
    }

    std::string DesignOrchestrator::writeIterationSnapshot(
      std::size_t iteration,
      design::IterationDecision const & decision,
      IterationVisualReview const & visualReview)
    {
        if (m_targetDocument == nullptr)
        {
            return {};
        }
        auto const filename = m_targetDocument->getCurrentAssemblyFilename();
        if (!filename.has_value() || filename->empty())
        {
            return {};
        }
        std::filesystem::path const directory = filename->parent_path() / "iterations";
        std::error_code ec;
        std::filesystem::create_directories(directory, ec);
        if (ec)
        {
            return {};
        }
        std::string const stem = filename->stem().string();
        std::filesystem::path const modelPath =
          directory / (stem + ".iter-" + std::to_string(iteration) + ".3mf");
        std::filesystem::path const manifestPath =
          directory / (stem + ".iter-" + std::to_string(iteration) + ".json");

        std::string mainSource;
        if (m_targetDocument->getAssembly() != nullptr)
        {
            auto const token = m_targetDocument->waitForAssemblyToken();
            mainSource = ExpressionToGraphConverter::convertProgramToSnippet(
              *m_targetDocument->getAssembly());
        }
        bool snapshotSaved = false;
        try
        {
            auto const snapshot = m_targetDocument->createSaveSnapshot();
            snapshotSaved = writeSnapshotAtomically(
              modelPath, snapshot, m_targetDocument->getSharedLogger());
        }
        catch (std::exception const & error)
        {
            if (auto const logger = m_targetDocument->getSharedLogger())
            {
                logger->addEvent(
                  {fmt::format("Failed to write iteration snapshot '{}': {}",
                               modelPath.string(),
                               error.what()),
                   events::Severity::Warning});
            }
        }
        if (!snapshotSaved)
        {
            return {};
        }

        nlohmann::json manifest = m_graph.toJson();
        manifest["iteration"] = iteration;
        manifest["decision"] = {{"decision", decision.decision},
                                {"rationale", decision.rationale},
                                {"focusNodes", decision.focusNodes},
                                {"acceptNodes", decision.acceptNodes},
                                {"rejectNodes", decision.rejectNodes},
                                {"instructionsByNode", decision.instructionsByNode},
                                {"addedRequirements", decision.addedRequirements},
                                {"addedNodes", decision.addedNodes}};
        manifest["visualReview"] = {
          {"available", visualReview.available},
          {"passes", visualReview.passes},
          {"observed", visualReview.observed},
          {"issues", visualReview.issues},
          {"error", visualReview.error}};
        manifest["mainSource"] = mainSource;
        manifest["model"] = modelPath.filename().string();
        std::ofstream out(manifestPath);
        if (out)
        {
            out << manifest.dump(2);
        }
        return modelPath.string();
    }

    ConversationReuse conversationReuseFromString(std::string const & name)
    {
        if (name == "none" || name == "fresh" || name.empty())
        {
            return ConversationReuse::FreshPerRun;
        }
        if (name == "prefix" || name == "shared_prefix")
        {
            return ConversationReuse::SharedPrefix;
        }
        if (name == "leaves" || name == "shared_leaves")
        {
            return ConversationReuse::SharedAcrossLeaves;
        }
        if (name == "all" || name == "shared_all")
        {
            return ConversationReuse::SharedAcrossAllRuns;
        }
        throw std::invalid_argument{"unknown conversation reuse mode: " + name};
    }

    design::IterationDecision DesignOrchestrator::runProductOwnerReview(
      std::size_t iteration,
      std::vector<ComponentTask> const & tasks,
      std::map<std::string, std::string> const & verdictReasons,
      OrchestratorConfig const & config,
      io::CancellationToken const & cancellation,
      trace::AgentTraceRecorder * trace,
      IterationVisualReview const * visualReview)
    {
        m_lastProductOwnerTurns = 0;
        m_lastProductOwnerToolCalls = 0;
        m_lastProductOwnerUsage = {};
        design::IterationDecision decision;
        std::size_t open = 0;
        for (auto const & task : tasks)
        {
            if (!m_graph.isNodeFrozen(task.nodeId))
            {
                ++open;
            }
        }
        decision.decision = open == 0 ? "complete" : "continue";
        decision.rationale = open == 0 ? "Every component is accepted"
                                      : std::to_string(open) + " component(s) remain open";

        auto const * factory = m_orchestratorProviderFactory ? &m_orchestratorProviderFactory
                                                             : &m_providerFactory;
        if (!config.runProductOwnerReview || !(*factory) || m_targetDocument == nullptr)
        {
            return decision;
        }
        auto provider = (*factory)();
        if (!provider)
        {
            return decision;
        }

        design::DesignCatalogue catalogue;
        tools::TransactionManager transactions;
        tools::CheckpointManager checkpoints;
        SkillLoader skills;
        KnowledgeStore knowledge;
        design::DesignToolContext ctx{m_graph,
                                      catalogue,
                                      transactions,
                                      checkpoints,
                                      m_targetDocument,
                                      /*manufacturingRules=*/nullptr,
                                      /*manufacturingRulesUserFile=*/{},
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      &skills,
                                      &m_todos,
                                      &knowledge,
                                      /*autoCompleteDesignGraphOnFinish=*/false,
                                      /*maxViewportReviews=*/0};
        ctx.libraryIndex = &m_libraryIndex;
        ctx.iterationDecision = &decision;
        ctx.autonomous = m_permissionPolicySet
                           ? m_policy.autonomy() == AutonomyLevel::WorkAutonomously
                           : config.autonomous;
        // The owner may ask the independent judge for a second opinion; the judge stays a
        // stateless call, so a capped number of asks cannot turn into self-assessment loops.
        ctx.captureViewport = m_captureViewport;
        ctx.visualJudge = m_visualJudge;
        ctx.userRequest = m_userRequest;
        ctx.supportsVision = m_supportsVision;
        ctx.maxVisualReviews = 1;

        tools::ToolRegistry registry;
        design::registerDesignTools(registry, ctx, design::DesignToolSurface::ProductOwner);
        PermissionPolicy policy = m_policy;
        ctx.autonomous = policy.autonomy() == AutonomyLevel::WorkAutonomously;
        tools::ToolExecutor executor(registry,
                                     [&policy](tools::ToolDefinition const & def,
                                               nlohmann::json const & args)
                                     { return policy.evaluateTool(def, args); });
        ContextBuilder contextBuilder;
        contextBuilder.setRole(AgentRole::ProductOwner);
        contextBuilder.setAvailableSkills(registry, skills);
        // With conversationReuse the owner's history spans iterations, so unbounded renders would
        // replay on every later turn. Four is one full review's worth of views, so pruning never
        // cuts into the evidence of the iteration being decided; older iterations go first.
        ContextPolicy poPolicy = m_contextPolicy.has_value() ? *m_contextPolicy
                                                              : contextBuilder.contextPolicy();
        poPolicy.maxImagesInHistory = 4;
        poPolicy.imagePruneChunk = 4;
        contextBuilder.setContextPolicy(poPolicy);

        Conversation localConversation;
        Conversation & conversation
          = selectConversation(config.conversationReuse, localConversation, false);
        std::ostringstream prompt;
        prompt << "Close scrum iteration " << iteration << " of the design '" << m_graph.goal()
               << "'.\n\nRequirements:\n";
        for (auto const & requirement : m_graph.requirements())
        {
            prompt << "- " << requirement.id << " [" << requirement.category
                   << (requirement.mandatory ? ", mandatory" : ", optional") << "] "
                   << requirement.description << "\n";
        }
        prompt << "\nNode status:\n";
        for (auto const & task : tasks)
        {
            auto const * node = m_graph.findNode(task.nodeId);
            prompt << "- " << task.nodeId << " '" << (node != nullptr ? node->name : std::string{})
                   << "' " << (m_graph.isNodeFrozen(task.nodeId) ? "accepted" : "open");
            if (auto const it = verdictReasons.find(task.nodeId); it != verdictReasons.end())
            {
                prompt << " :: " << it->second;
            }
            prompt << "\n";
        }
        if (visualReview != nullptr && visualReview->available)
        {
            prompt << "\nVisual review (iteration " << iteration << "): "
                   << (visualReview->passes ? "PASS" : "FAIL") << "\n";
            if (!visualReview->observed.empty())
            {
                prompt << "Observed: " << visualReview->observed << "\n";
            }
            for (auto const & issue : visualReview->issues)
            {
                prompt << "- Issue: " << issue << "\n";
            }
            prompt << "Weigh this visual verdict when deciding; a failed review is a reason to "
                      "refine the affected components, not a reason to stop.\n";
        }
        if (policy.autonomy() == AutonomyLevel::WorkAutonomously)
        {
            prompt << "\nAutonomous mode is active: do not use 'ask_user'; decide on the best "
                      "engineering choice and choose 'continue' or 'complete'.";
        }
        prompt << "\nDecide with report_iteration_decision.";
        conversation.appendUserText(prompt.str());

        // The owner reads the same renders the judge saw, so the verdict text and the owner's own
        // reading are independent evidence. Bounded: isometric only when the judge passed, all
        // views when it failed, and nothing while no component is frozen (the scene is not yet a
        // design worth inspecting). The ContextBuilder image budget prunes older iterations.
        if (visualReview != nullptr && visualReview->available && m_supportsVision
            && std::any_of(tasks.begin(), tasks.end(),
                           [this](ComponentTask const & t) { return m_graph.isNodeFrozen(t.nodeId); }))
        {
            std::vector<std::pair<std::string, std::vector<std::byte>>> attached;
            for (auto const & [preset, png] : visualReview->views)
            {
                if (visualReview->passes && preset != "isometric")
                {
                    continue;
                }
                attached.emplace_back(preset, png);
            }
            for (auto const & [preset, png] : attached)
            {
                conversation.appendUserLabeledImage("Rendered view (camera: " + preset + ")",
                                                    std::vector<std::byte>(png),
                                                    "image/png",
                                                    ImageContentKind::Viewport);
            }
            m_lastPoImagesAttached = attached.size();
        }
        else
        {
            m_lastPoImagesAttached = 0;
        }

        AgentEventQueue localEvents;
        AgentEventQueue & events = m_eventQueue != nullptr ? *m_eventQueue : localEvents;
        // The decision is a single tool call, so a tiny cap keeps a limited run fair. An
        // unlimited run must not park here, where the user has no cap to continue past.
        bool const unlimitedRequested =
          m_runControl != nullptr && m_runControl->isUnlimitedRequested();
        AgentLimits limits{
          .maxModelTurns = (config.maxTotalModelTurns == 0 || unlimitedRequested) ? 0 : 2,
          .maxToolCalls =
            (config.maxTotalToolCalls == 0 || unlimitedRequested) ? 0u : std::size_t{4},
          .maxWallTime =
            (config.maxTotalWallTime.count() == 0 || unlimitedRequested)
              ? std::chrono::milliseconds(0)
              : std::chrono::minutes(2)};
        AgentLoop loop;
        auto const poResult = coro::sync_wait(loop.run(
          conversation,
          *provider,
          registry,
          executor,
          contextBuilder,
          policy,
          events,
          limits,
          cancellation,
          AgentRunOptions{
            .isDesignComplete = [&ctx]() { return ctx.iterationDecisionReported; },
            .confirmCallback = m_runHooks.confirmCallback,
            .traceRecorder = trace,
            .runControl = m_runControl,
            .secondaryLimitProbe = m_runHooks.secondaryLimitProbe,
            .steering = m_runHooks.steering,
            .problemSolverProvider = m_runHooks.problemSolverProvider,
            .onStallBlocked = m_runHooks.onStallBlocked,
            .stallReanchorProvider = m_runHooks.stallReanchorProvider}));
        m_lastProductOwnerTurns = poResult.modelTurns;
        m_lastProductOwnerToolCalls = poResult.toolCalls;
        m_lastProductOwnerUsage = poResult.usage;
        if (policy.autonomy() == AutonomyLevel::WorkAutonomously
            && decision.decision == "ask_user")
        {
            decision.decision = "continue";
            if (decision.rationale.empty())
            {
                decision.rationale = "Autonomous mode: continuing without user input";
            }
        }
        return decision;
    }

    LeafExecutionOutcome DesignOrchestrator::runLeafWithAgentLoop(
      ComponentTask const & task,
      std::size_t attempt,
      std::string const & feedbackForRetry,
      OrchestratorConfig const & config,
      io::CancellationToken const & cancellation,
      trace::AgentTraceRecorder * trace)
    {
        LeafExecutionOutcome outcome;
        if (!m_providerFactory)
        {
            outcome.error = "No provider factory configured for DesignOrchestrator";
            return outcome;
        }
        std::unique_ptr<IAiProvider> orchestratorProvider;
        if (m_orchestratorProviderFactory)
        {
            orchestratorProvider = m_orchestratorProviderFactory();
        }
        auto provider = (attempt > 0 && orchestratorProvider) ? std::move(orchestratorProvider)
                                                              : m_providerFactory();
        if (!provider)
        {
            outcome.error = "Provider factory returned null";
            return outcome;
        }

        if (m_targetDocument == nullptr)
        {
            outcome.error = "DesignOrchestrator has no target document";
            return outcome;
        }

        design::DesignCatalogue catalogue;
        tools::TransactionManager transactions;
        tools::CheckpointManager checkpoints;
        SkillLoader skills;
        KnowledgeStore knowledge;
        design::DesignToolContext ctx{
          m_graph,
          catalogue,
          transactions,
          checkpoints,
          m_targetDocument,
          /*manufacturingRules=*/nullptr,
          /*manufacturingRulesUserFile=*/{},
          nullptr,
          nullptr,
          nullptr,
          &skills,
          &m_todos,
          &knowledge,
          /*autoCompleteDesignGraphOnFinish=*/false,
          /*maxViewportReviews=*/config.componentLimits.maxViewportReviews};
        ctx.libraryIndex = &m_libraryIndex;
        ctx.autonomous = m_policy.autonomy() == AutonomyLevel::WorkAutonomously;
        {
            // The leaf works in the shared document: give it an ownership scope so its edits
            // stay distinguishable and composition can resolve functions by identity.
            std::string namespacePrefix;
            std::string nodeName;
            if (auto const * node = m_graph.findNode(task.nodeId))
            {
                namespacePrefix = node->functionNamespace;
                nodeName = node->name;
            }
            if (namespacePrefix.empty())
            {
                namespacePrefix = design::detail::componentNamespace(m_graph, task.nodeId, nodeName);
                (void) m_graph.setNodeFunctionIdentity(task.nodeId, namespacePrefix, 0, {});
            }
            design::ComponentScope scope;
            scope.nodeId = task.nodeId;
            scope.namespacePrefix = namespacePrefix;
            if (m_targetDocument->getAssembly() != nullptr)
            {
                for (auto const & [fid, model] : m_targetDocument->getAssembly()->getFunctions())
                {
                    (void) model;
                    scope.baselineFunctionIds.push_back(fid);
                }
            }
            ctx.componentScope = std::move(scope);
        }

        tools::ToolRegistry registry;
        design::registerDesignTools(registry, ctx, design::DesignToolSurface::Component);

        PermissionPolicy policy = m_policy;
        ctx.autonomous = policy.autonomy() == AutonomyLevel::WorkAutonomously;
        tools::ToolExecutor executor(registry,
                                     [&policy](tools::ToolDefinition const & def,
                                               nlohmann::json const & args)
                                     { return policy.evaluateTool(def, args); });

        ContextBuilder contextBuilder;
        contextBuilder.setGeometryToolSurface(true);
        contextBuilder.setRole(AgentRole::Component);
        {
            ContextPolicy compPolicy = m_contextPolicy.has_value()
                                          ? *m_contextPolicy
                                          : contextBuilder.contextPolicy();
            compPolicy.maxImagesInHistory = 2;
            compPolicy.imagePruneChunk = 2;
            if (config.componentMaxContextTokens > 0)
            {
                compPolicy.maxContextTokens = config.componentMaxContextTokens;
            }
            if (config.conversationReuse != ConversationReuse::FreshPerRun)
            {
                // Shared conversations hold the history of every earlier run; pruning them
                // rewrites the cached prefix and forces the endpoint to re-prefill. Allow far
                // more messages so pruning only fires when the context actually grows too large.
                compPolicy.maxHistoryMessages = 512;
            }
            contextBuilder.setContextPolicy(compPolicy);
        }

        Conversation localConversation;
        Conversation & conversation
          = selectConversation(config.conversationReuse, localConversation, true);

        auto makeLeafStaticSnapshot = [&]() -> DesignContextSnapshot
        {
            DesignContextSnapshot snap;
            snap.scopeNodeId = task.nodeId;
            if (config.conversationReuse != ConversationReuse::SharedPrefix
                || m_sharedPrefix.empty())
            {
                snap.goalSummary = m_graph.goal().empty() ? m_userRequest : m_graph.goal();
            }
            snap.subtreeSummary = m_graph.describeSubtree(task.nodeId);
            snap.inheritedContract = m_graph.describeInheritedContract(task.nodeId);
            if (auto const * scopedNode = m_graph.findNode(task.nodeId))
            {
                std::ostringstream requirementContext;
                for (auto const & requirementId : scopedNode->addressedRequirements)
                {
                    auto const & requirements = m_graph.requirements();
                    auto const requirementIt
                      = std::find_if(requirements.begin(),
                                     requirements.end(),
                                     [&requirementId](design::Requirement const & requirement)
                                     { return requirement.id == requirementId; });
                    if (requirementIt == requirements.end())
                    {
                        continue;
                    }
                    requirementContext
                      << "- " << requirementIt->id << " [" << requirementIt->category
                      << (requirementIt->mandatory ? ", mandatory" : ", optional")
                      << (requirementIt->derivedByAi ? ", AI-derived" : ", user-stated")
                      << "]: " << requirementIt->description << "\n";
                }
                snap.componentRequirementsSummary = requirementContext.str();
            }
            if (m_targetDocument != nullptr && m_targetDocument->getAssembly() != nullptr)
            {
                // A scoped inventory beats the full listing: own functions and imported library
                // functions are what the leaf can call. Listing functions by ID alone fills the
                // whole budget with template builtins 1..24.
                constexpr std::size_t MAX_INVENTORY_FUNCTIONS = 24;
                std::set<ResourceId> libraryIds;
                for (auto const & candidate : task.libraryCandidates)
                {
                    if (candidate.functionId != 0)
                    {
                        libraryIds.insert(candidate.functionId);
                    }
                }
                std::vector<std::string> ownedLines;
                std::vector<std::string> libraryLines;
                std::size_t otherCount = 0;
                auto const assemblyToken = m_targetDocument->waitForAssemblyToken();
                auto const assembly = m_targetDocument->getAssembly();
                for (auto const & [functionId, model] : assembly->getFunctions())
                {
                    if (!model || functionId == 0)
                    {
                        continue;
                    }
                    std::string const name = model->getDisplayName().value_or("");
                    bool const isOwned =
                      ctx.componentScope.has_value()
                      && !ctx.componentScope->namespacePrefix.empty()
                      && name.rfind(ctx.componentScope->namespacePrefix, 0) == 0;
                    bool const isLibrary = libraryIds.contains(functionId);
                    if (isOwned || isLibrary)
                    {
                        std::string const line =
                          "- " + std::to_string(functionId) + ": "
                          + design::detail::functionSignature(*model) + "\n";
                        if (isOwned)
                        {
                            ownedLines.push_back(line);
                        }
                        else
                        {
                            libraryLines.push_back(line);
                        }
                    }
                    else
                    {
                        ++otherCount;
                    }
                }
                std::ostringstream inventory;
                std::size_t listed = 0;
                auto appendLines = [&](std::vector<std::string> const & source,
                                        char const * heading)
                {
                    if (source.empty())
                    {
                        return;
                    }
                    inventory << heading << "\n";
                    for (auto const & line : source)
                    {
                        if (listed >= MAX_INVENTORY_FUNCTIONS)
                        {
                            inventory << "- ... more functions omitted; get_model_summary "
                                         "lists the rest ...\n";
                            return;
                        }
                        inventory << line;
                        ++listed;
                    }
                };
                appendLines(ownedLines, "Functions in your namespace (edit these):");
                appendLines(libraryLines, "Imported library functions (reuse these):");
                if (listed == 0)
                {
                    inventory << "- No own or imported functions yet; create them under prefix '"
                              << (ctx.componentScope.has_value()
                                    ? ctx.componentScope->namespacePrefix
                                    : std::string{})
                              << "'.\n";
                }
                inventory << "- Other functions (template, other components): " << otherCount
                          << "; use get_program_snippet(<name>) when you need a signature.\n";
                snap.functionInventorySummary = inventory.str();
            }
            std::string selectedVariant;
            if (auto const active = m_graph.activeConfiguration())
            {
                if (auto const it = active->selectedVariants.find(task.nodeId);
                    it != active->selectedVariants.end())
                {
                    selectedVariant = it->second;
                }
            }
            if (selectedVariant.empty())
            {
                snap.assignedVariantSummary = "none selected";
            }
            else if (auto const * variant = m_graph.findVariant(selectedVariant))
            {
                snap.assignedVariantSummary = variant->id + " (" + variant->name + ")";
            }
            else
            {
                snap.assignedVariantSummary = selectedVariant + " (unknown variant id)";
            }
            snap.libraryCandidatesSummary = libraryCandidatesAsText(task.libraryCandidates);
            return snap;
        };

        auto makeLeafLiveSnapshot = [&]() -> DesignContextSnapshot
        {
            DesignContextSnapshot snap;
            snap.autonomy = policy.autonomy();
            snap.supportsVision = config.componentLimits.supportsVision;
            snap.designPhase = design::toString(m_graph.phase());
            snap.scopeNodeId = task.nodeId;
            if (ctx.componentScope.has_value())
            {
                snap.namespacePrefix = ctx.componentScope->namespacePrefix;
            }
            if (m_targetDocument != nullptr)
            {
                auto const facts = design::collectRenderabilityFacts(m_targetDocument);
                if (!facts.isRenderable())
                {
                    snap.renderabilitySummary = facts.blockersAsText();
                }
                snap.renderWarningSummary = facts.warningsAsText();
            }
            return snap;
        };

        std::ostringstream prompt;
        prompt << "Design component node '" << task.nodeId << "' (attempt " << (attempt + 1) << ").";
        if (auto const * node = m_graph.findNode(task.nodeId))
        {
            prompt << " Name: " << node->name << ".";
        }
        if (!feedbackForRetry.empty())
        {
            prompt << "\nPrevious attempt failed review: " << feedbackForRetry
                   << "\nFix the reported issues and call report_component when done.";
        }
        else
        {
            prompt << "\nModel the geometry in the design document and call report_component when done.";
        }
        if (std::string const staticContext
            = contextBuilder.renderStaticRunContext(makeLeafStaticSnapshot(), policy.privacy());
            !staticContext.empty())
        {
            prompt << "\n" << staticContext;
        }
        conversation.appendUserText(prompt.str());

        AgentEventQueue localEvents;
        AgentEventQueue & events = m_eventQueue != nullptr ? *m_eventQueue : localEvents;
        AgentLoop loop;
        auto const runResult = coro::sync_wait(loop.run(
          conversation,
          *provider,
          registry,
          executor,
          contextBuilder,
          policy,
          events,
          config.componentLimits,
          cancellation,
          AgentRunOptions{
            .isDesignComplete = [&ctx, &task]() { return ctx.componentReports.contains(task.nodeId); },
            .confirmCallback = m_runHooks.confirmCallback,
            .snapshotProvider = [&makeLeafLiveSnapshot]() { return makeLeafLiveSnapshot(); },
            .traceRecorder = trace,
            .runControl = m_runControl,
            .secondaryLimitProbe = m_runHooks.secondaryLimitProbe,
            .steering = m_runHooks.steering,
            .problemSolverProvider = attempt == 0
                                       ? (m_runHooks.problemSolverProvider != nullptr
                                            ? m_runHooks.problemSolverProvider
                                            : orchestratorProvider.get())
                                       : nullptr,
            .onStallBlocked = [this, &task](std::string const & reason)
            {
                if (m_runHooks.onStallBlocked)
                {
                    m_runHooks.onStallBlocked(reason);
                }
                // The loop's detector did not block anything itself; record the reason on the
                // node's todos so the blockage survives the run and the user sees why.
                for (auto const & item : m_todos.items())
                {
                    bool const scoped = std::any_of(item.checklist.begin(),
                                                    item.checklist.end(),
                                                    [&](auto const & entry)
                                                    { return entry.scopeNodeId == task.nodeId; });
                    if (scoped || item.description.find(task.nodeId) != std::string::npos)
                    {
                        (void) m_todos.updateItem(item.id, design::TodoStatus::Blocked, reason);
                    }
                }
            },
            .stallReanchorProvider = m_runHooks.stallReanchorProvider}));

        {
            // A preview must never outlive the leaf: the next component and the composition
            // both assume the root function is the composed design again.
            std::string restoreError;
            if (!design::detail::restorePreview(ctx, restoreError))
            {
                outcome.error = restoreError;
            }
        }

        outcome.loopCompleted = runResult.completed;
        if (!runResult.error.empty())
        {
            if (!outcome.error.empty())
            {
                outcome.error += "; ";
            }
            outcome.error += runResult.error;
        }
        outcome.modelTurns = runResult.modelTurns;
        outcome.toolCalls = runResult.toolCalls;
        outcome.usage = runResult.usage;
        outcome.emptyTurns = runResult.emptyTurns;
        outcome.truncatedTurns = runResult.truncatedTurns;
        outcome.stallEscalations = runResult.stallEscalations;
        outcome.stallBlocked = runResult.stallBlocked;

        if (auto const it = ctx.componentReports.find(task.nodeId); it != ctx.componentReports.end())
        {
            outcome.hasReport = true;
            outcome.report = it->second;
        }

        std::string componentFunctionName = [&]()
        {
            if (auto const active = m_graph.activeConfiguration())
            {
                if (auto const it = active->selectedVariants.find(task.nodeId);
                    it != active->selectedVariants.end())
                {
                    if (auto const * variant = m_graph.findVariant(it->second))
                    {
                        return variant->functionName;
                    }
                }
            }
            return std::string{};
        }();
        std::string const prefix = ctx.componentScope.has_value()
                                     ? ctx.componentScope->namespacePrefix
                                     : std::string{};
        unsigned primaryId = 0;
        std::vector<unsigned> helperIds;
        if (m_targetDocument->getAssembly() != nullptr && !prefix.empty())
        {
            // Names are not unique: a retry can leave several copies. The id written by the
            // latest apply is the one the agent means, so resolve through the scope's list
            // (newest first) instead of taking whichever copy the map iterates first.
            auto const & owned = ctx.componentScope->ownedFunctionIds;
            for (auto it = owned.rbegin(); it != owned.rend() && primaryId == 0; ++it)
            {
                auto const model = m_targetDocument->getAssembly()->findModel(*it);
                if (!model)
                {
                    continue;
                }
                std::string const name = model->getDisplayName().value_or("");
                if (name.empty())
                {
                    continue;
                }
                if (componentFunctionName.empty())
                {
                    // A node without a selected variant still has authored geometry; name it by
                    // the newest function the leaf actually wrote so it can be composed.
                    componentFunctionName = name;
                    primaryId = *it;
                }
                else if (name == componentFunctionName)
                {
                    primaryId = *it;
                }
            }
            for (auto const & [fid, model] : m_targetDocument->getAssembly()->getFunctions())
            {
                if (!model || fid == 0)
                {
                    continue;
                }
                std::string const name = model->getDisplayName().value_or("");
                if (name.rfind(prefix, 0) != 0 || fid == primaryId)
                {
                    continue;
                }
                if (componentFunctionName.empty())
                {
                    componentFunctionName = name;
                    primaryId = fid;
                }
                else if (name == componentFunctionName)
                {
                    if (primaryId < fid)
                    {
                        primaryId = fid;
                    }
                    else
                    {
                        helperIds.push_back(fid);
                    }
                }
                else
                {
                    helperIds.push_back(fid);
                }
            }
        }
        outcome.importedFunctionName = componentFunctionName;
        (void) m_graph.setNodeFunctionIdentity(task.nodeId, prefix, primaryId, helperIds);

        // Validate the component in isolation: preview it as the root output over the design
        // envelope, measure, then restore. Measuring the composed design instead would mix in
        // other components' geometry (and could lock a bad one in forever).
        double const designHalfExtent = design::designDomainHalfExtent(m_graph);
        outcome.domainHalfExtentMm = designHalfExtent;
        auto const halfExtent = static_cast<float>(designHalfExtent);
        // The level-set domain mesh is written in object space; the build-item transform places
        // it in the world, which is why the gate compares against designOriginMm +/- the same
        // half extent instead of assuming the model is centred at the origin.
        std::array<float, 3> const domainMin{-halfExtent, -halfExtent, -halfExtent};
        std::array<float, 3> const domainMax{halfExtent, halfExtent, halfExtent};
        // The scope guard restores the document root even if validation below throws.
        std::optional<design::detail::PreviewScope> previewScope;
        if (primaryId != 0 && !componentFunctionName.empty())
        {
            std::string previewError;
            previewScope.emplace(ctx,
                                 componentFunctionName,
                                 primaryId,
                                 domainMin,
                                 domainMax,
                                 previewError);
            if (!previewScope->applied())
            {
                outcome.componentValidation.error = previewError;
            }
        }
        bool const previewed = previewScope.has_value() && previewScope->applied();
        if (previewed || primaryId == 0)
        {
            outcome.componentValidation = design::validateComponentDocument(
              *m_targetDocument,
              task.maxFlatNodes,
              designHalfExtent,
              /*includeBounds=*/m_runtime != nullptr);
        }
        if (outcome.componentValidation.passed)
        {
            if (auto const activeConfiguration = m_graph.activeConfiguration();
                activeConfiguration.has_value())
            {
                // The leaf owns its scoped checklist, but a deterministic entry may never be
                // checked by hand: prove it here with the same gates finish_design uses.
                auto const facts = design::collectRenderabilityFacts(m_targetDocument);
                auto const pumpWebGpu = [this]
                {
#if defined(GLADIUS_ENABLE_WEBGPU)
                    if (auto * runtime = m_targetDocument->getBackendRuntime())
                    {
                        if (auto context = runtime->getWebGPUContext())
                        {
                            context->processEvents();
                        }
                    }
#endif
                };

                std::vector<std::pair<design::ChecklistEntry const *, design::GateResult>>
                  planeResults;
#if defined(GLADIUS_ENABLE_WEBGPU)
                // This function is not a coroutine, so the async gates are driven by a nested one.
                coro::sync_wait([&]() -> coro::task<void>
                {
                    for (auto const & item : m_todos.items())
                    {
                        for (auto const & entry : item.checklist)
                        {
                            if (entry.kind == design::ChecklistKind::PlaneIntersection
                                && !entry.checked && entry.scopeNodeId == task.nodeId)
                            {
                                auto gateResult = co_await compute::driveAsyncTask(
                                  design::checkPlaneIntersectionAsync(
                                    *m_targetDocument, entry, facts),
                                  pumpWebGpu);
                                planeResults.emplace_back(&entry, std::move(gateResult));
                            }
                        }
                    }
                }());
#endif
                std::function<design::GateResult(design::ChecklistEntry const &)>
                  planeIntersectionEvaluator;
                if (!planeResults.empty())
                {
                    planeIntersectionEvaluator =
                      [&planeResults](design::ChecklistEntry const & entry) -> design::GateResult
                    {
                        for (auto const & [ptr, result] : planeResults)
                        {
                            if (ptr == &entry)
                            {
                                return result;
                            }
                        }
                        return design::GateResult::fail(
                          "Plane-intersection checklist entry was not pre-evaluated",
                          {{"measured", false}});
                    };
                }
                std::function<design::GateResult(design::ChecklistEntry const &)>
                  visualEvaluator
                  = [](design::ChecklistEntry const &) -> design::GateResult
                {
                    return design::GateResult::fail(
                      "A component run has no vision judge, so visual checklist entries cannot be "
                      "checked. Reclassify it with reclassify_checklist_entry or let the user sign "
                      "it off with ask_user.",
                      {{"available", false}});
                };
                (void) m_todos.checkScopedDeterministicEntries(
                  task.nodeId,
                  design::buildChecklistGateEvaluator(m_graph,
                                                      *activeConfiguration,
                                                      m_targetDocument,
                                                      facts,
                                                      task.maxFlatNodes,
                                                      visualEvaluator,
                                                      planeIntersectionEvaluator));
                outcome.scopedChecklistEvaluated = true;
                outcome.scopedChecklistGapText
                  = design::detail::gapsAsText(m_todos.uncheckedDeterministicEntries(task.nodeId, false));
            }
        }
        // previewScope's destructor restores the root here (or on any early exit above).
        previewScope.reset();
        if (ctx.transactions.isActive() && m_targetDocument->getAssembly() != nullptr)
        {
            auto const assemblyToken = m_targetDocument->waitForAssemblyToken();
            (void) ctx.transactions.commitEdit(*m_targetDocument->getAssembly());
        }
        return outcome;
    }

    OrchestratorResult DesignOrchestrator::run(std::vector<ComponentTask> const & tasks,
                                               OrchestratorConfig const & config,
                                               io::CancellationToken const & cancellation,
                                               trace::AgentTraceRecorder * trace)
    {
        OrchestratorResult result;
        OrchestratorConfig activeConfig = config;
        if (!m_permissionPolicySet)
        {
            m_policy.setAutonomy(activeConfig.autonomous ? AutonomyLevel::WorkAutonomously
                                                         : AutonomyLevel::AskAtMajorDecisions);
        }
        else
        {
            activeConfig.autonomous =
              m_policy.autonomy() == AutonomyLevel::WorkAutonomously;
        }
        auto syncUnlimitedFromRunControl = [&]()
        {
            if (m_runControl != nullptr && m_runControl->isUnlimitedRequested())
            {
                activeConfig.maxTotalModelTurns = 0;
                activeConfig.maxTotalToolCalls = 0;
                activeConfig.maxTotalWallTime = std::chrono::milliseconds(0);
                activeConfig.componentLimits.maxModelTurns = 0;
                activeConfig.componentLimits.maxToolCalls = 0;
                activeConfig.componentLimits.maxWallTime = std::chrono::milliseconds(0);
                activeConfig.componentLimits.maxViewportReviews = 0;
                inheritUnlimited(activeConfig.integratorLimits, activeConfig.componentLimits);
                inheritUnlimited(activeConfig.refineLimits, activeConfig.componentLimits);
                if (activeConfig.autonomous)
                {
                    activeConfig.hardMaxIterations = 0;
                    activeConfig.maxRedesignsPerNode = 0;
                }
            }
        };
        syncUnlimitedFromRunControl();
        m_sharedPrefix.clear();
        if (activeConfig.conversationReuse == ConversationReuse::SharedPrefix)
        {
            std::string prefix = !m_userRequest.empty() ? m_userRequest : m_graph.goal();
            if (!prefix.empty() && m_policy.privacy().allowConversationText)
            {
                m_sharedPrefix.appendUserText(std::move(prefix));
            }
        }
        auto const startTime = std::chrono::steady_clock::now();

        std::map<std::string, ComponentTask> taskById;
        std::vector<std::string> pending;
        std::map<std::string, bool> frozen;
        std::map<std::string, std::size_t> attempts;
        std::map<std::string, std::size_t> bestGatesPassed;
        std::map<std::string, std::string> retryFeedback;
        /// @brief Frozen leaf function per node, in freeze order
        std::map<std::string, std::string> functionByNode;

        /// @brief Wires the components frozen so far into the root function
        /// @details Integrating after every freeze keeps the document's main function in sync with
        ///          the work already accepted, instead of leaving stale geometry until the last
        ///          component finishes. An integrator agent rewrites the root function and a
        ///          deterministic gate proves the wiring. A failed integration never fails the
        ///          run: it is recorded as a note and a document warning, and the next freeze
        ///          retries with the full frozen set. The integrated signature skips the run when
        ///          neither the frozen functions nor the active configuration changed, so a
        ///          provisional validation of the same node does not pay for the agent twice.
        std::string integratedSignature;
        std::string integrationError;
        auto integrateFrozen = [&]() -> bool
        {
            std::string signature;
            for (auto const & [nodeId, functionName] : functionByNode)
            {
                signature += nodeId;
                signature += ':';
                signature += functionName;
                signature += ';';
                if (auto const * node = m_graph.findNode(nodeId); node != nullptr)
                {
                    signature += "fid:";
                    signature += std::to_string(node->primaryFunctionId);
                    signature += ":comp:";
                    signature += design::toString(node->composition);
                    signature += ":blend:";
                    signature += std::to_string(node->blendRadiusMm);
                    for (auto const & target : node->targets)
                    {
                        signature += ":target:";
                        signature += target;
                    }
                    signature += ';';
                }
            }
            if (auto const configuration = m_graph.activeConfiguration();
                configuration.has_value())
            {
                signature += "cfg:";
                signature += configuration->id;
                for (auto const & [nodeId, variantId] : configuration->selectedVariants)
                {
                    signature += ":v:";
                    signature += nodeId;
                    signature += '=';
                    signature += variantId;
                }
            }
            if (signature == integratedSignature)
            {
                return integrationError.empty();
            }

            OrchestratorConfig integrationConfig = activeConfig;
            if (activeConfig.maxTotalModelTurns != 0)
            {
                if (result.totalModelTurns >= activeConfig.maxTotalModelTurns)
                {
                    integrationError = "Global model turn budget exceeded";
                    return false;
                }
                std::size_t const remainingTurnCount
                  = activeConfig.maxTotalModelTurns - result.totalModelTurns;
                if (integrationConfig.integratorLimits.maxModelTurns <= 0
                    || static_cast<std::size_t>(integrationConfig.integratorLimits.maxModelTurns)
                         > remainingTurnCount)
                {
                    integrationConfig.integratorLimits.maxModelTurns
                      = static_cast<int>(std::min<std::size_t>(
                        remainingTurnCount,
                        static_cast<std::size_t>(std::numeric_limits<int>::max())));
                }
            }
            if (activeConfig.maxTotalToolCalls != 0)
            {
                if (result.totalToolCalls >= activeConfig.maxTotalToolCalls)
                {
                    integrationError = "Global tool-call budget exceeded";
                    return false;
                }
                std::size_t const remainingToolCalls
                  = activeConfig.maxTotalToolCalls - result.totalToolCalls;
                if (integrationConfig.integratorLimits.maxToolCalls == 0
                    || integrationConfig.integratorLimits.maxToolCalls > remainingToolCalls)
                {
                    integrationConfig.integratorLimits.maxToolCalls = remainingToolCalls;
                }
            }
            if (activeConfig.maxTotalWallTime.count() > 0)
            {
                auto const elapsed = std::chrono::steady_clock::now() - startTime;
                if (elapsed >= activeConfig.maxTotalWallTime)
                {
                    integrationError = "Global wall time budget exceeded";
                    return false;
                }
                auto const remainingWallTime
                  = std::chrono::duration_cast<std::chrono::milliseconds>(
                    activeConfig.maxTotalWallTime - elapsed);
                if (integrationConfig.integratorLimits.maxWallTime.count() <= 0
                    || integrationConfig.integratorLimits.maxWallTime > remainingWallTime)
                {
                    integrationConfig.integratorLimits.maxWallTime = remainingWallTime;
                }
            }

            std::optional<nodes::Assembly> preIntegrationAssembly;
            if (m_targetDocument != nullptr && m_targetDocument->getAssembly() != nullptr)
            {
                auto const assemblyToken = m_targetDocument->waitForAssemblyToken();
                preIntegrationAssembly = *m_targetDocument->getAssembly();
            }

            IntegrationOutcome const integration =
              integrateMainFromFrozen(functionByNode, integrationConfig, cancellation, trace);
            result.integrationSteps += integration.steps;
            result.integrationRetries += integration.retries;
            result.integrationGateFailures += integration.gateFailures;
            result.totalModelTurns += integration.modelTurns;
            result.totalToolCalls += integration.toolCalls;
            accumulateUsage(result.totalUsage, integration.usage);
            result.perRoleTurns["integrator"] += integration.modelTurns;
            accumulateUsage(result.perRoleUsage["integrator"], integration.usage);
            for (auto const & unresolved : integration.unresolvedComponents)
            {
                result.notes.push_back("Skipped frozen component without a document function: "
                                       + unresolved);
            }
            if (!integration.error.empty())
            {
                result.notes.push_back("Integration failed: " + integration.error);
                if (auto const logger = m_targetDocument != nullptr
                                          ? m_targetDocument->getSharedLogger()
                                          : nullptr;
                    logger)
                {
                    logger->addEvent(
                      {fmt::format("Integration step failed: {}", integration.error),
                       events::Severity::Warning});
                }
                integrationError = integration.error;
                if (preIntegrationAssembly.has_value() && m_targetDocument != nullptr)
                {
                    auto const assemblyToken = m_targetDocument->waitForAssemblyToken();
                    *m_targetDocument->getAssembly() = std::move(*preIntegrationAssembly);
                    m_targetDocument->markValidationDirty();
                }
                return false;
            }
            if (!integration.unresolvedComponents.empty())
            {
                integrationError = "frozen component(s) have no document function: ";
                for (std::size_t i = 0; i < integration.unresolvedComponents.size(); ++i)
                {
                    if (i > 0)
                    {
                        integrationError += ", ";
                    }
                    integrationError += integration.unresolvedComponents[i];
                }
                return false;
            }
            integrationError.clear();
            integratedSignature = signature;
            return true;
        };
        for (auto const & task : tasks)
        {
            taskById[task.nodeId] = task;
            pending.push_back(task.nodeId);
            frozen[task.nodeId] = m_graph.isNodeFrozen(task.nodeId);
        }

        std::size_t iteration = 0;
        std::map<std::string, std::string> verdictReasons;
        std::map<std::string, std::string> prevVerdictReasons;
        while (true)
        {
            ++iteration;
            m_graph.setIteration(iteration);
            // Each iteration is a fresh scrum pass for the stalemate decision: only this
            // iteration's verdicts count, and the accepted counter is the per-iteration delta.
            // The per-node attempt counter stays global on purpose: an unwinnable-looking node
            // gets more attempts (and provider escalation) across iterations instead of a
            // repeating 0..N cycle.
            verdictReasons.clear();
            std::size_t acceptedThisIteration = 0;
            std::map<std::string, std::size_t> iterationAttempts;
            bool terminalBudgetExhausted = false;
        while (!pending.empty())
        {
            syncUnlimitedFromRunControl();
            if (cancellation.isCancelled())
            {
                result.error = "Orchestrator cancelled";
                return result;
            }
            if (activeConfig.maxTotalModelTurns != 0
                && result.totalModelTurns >= activeConfig.maxTotalModelTurns)
            {
                result.error = "Global model turn budget exceeded";
                return result;
            }
            if (activeConfig.maxTotalToolCalls != 0
                && result.totalToolCalls >= activeConfig.maxTotalToolCalls)
            {
                result.error = "Global tool-call budget exceeded";
                return result;
            }
            if (activeConfig.maxTotalWallTime.count() > 0
                && std::chrono::steady_clock::now() - startTime >= activeConfig.maxTotalWallTime)
            {
                result.error = "Global wall time budget exceeded";
                return result;
            }

            // Pick the first pending task whose dependencies are all frozen. A dependency that
            // is not a task (e.g. a feature targeting the assembly system) can never freeze, so
            // it counts as satisfied instead of deadlocking the run.
            auto readyIt = std::find_if(pending.begin(),
                                        pending.end(),
                                        [&](std::string const & id)
                                        {
                                            auto const & deps = taskById.at(id).dependsOn;
                                            return std::all_of(deps.begin(),
                                                               deps.end(),
                                                               [&](std::string const & dep)
                                                               {
                                                                   auto const depTask =
                                                                     taskById.find(dep);
                                                                   return depTask == taskById.end()
                                                                          || frozen[depTask->first];
                                                               });
                                        });

            std::string nodeId;
            if (readyIt == pending.end())
            {
                // Even a target cycle must not end the run: execute the first pending component
                // and let its own validation and retry budget decide what happens next.
                nodeId = pending.front();
                pending.erase(pending.begin());
                result.notes.push_back("Ignored unsatisfiable dependencies for '" + nodeId + "'");
            }
            else
            {
                nodeId = *readyIt;
                pending.erase(readyIt);
            }

            if (frozen[nodeId])
            {
                result.frozenNodes.push_back(nodeId);
                if (auto const * node = m_graph.findNode(nodeId);
                    node != nullptr && m_targetDocument != nullptr
                    && m_targetDocument->getAssembly() != nullptr)
                {
                    std::uint32_t functionId = node->primaryFunctionId;
                    if (functionId == 0 && node->libraryEntry.has_value())
                    {
                        functionId = node->libraryEntry->functionId;
                    }
                    if (functionId != 0)
                    {
                        if (auto const model
                            = m_targetDocument->getAssembly()->findModel(functionId);
                            model && !model->getDisplayName().value_or("").empty())
                        {
                            functionByNode[nodeId] = model->getDisplayName().value_or("");
                        }
                    }
                }
                continue;
            }

            // A Feature node that combines two or more already-frozen target functions is a
            // declarative boolean combinator; compose it deterministically in C++ instead of
            // spawning an isolated leaf that cannot see its operands.
            if (auto const * featNode = m_graph.findNode(nodeId);
                featNode != nullptr && featNode->type == design::DesignNodeType::Feature
                && featNode->targets.size() >= 2
                && std::all_of(featNode->targets.begin(),
                               featNode->targets.end(),
                               [&](std::string const & tid) { return functionByNode.contains(tid); }))
            {
                frozen[nodeId] = true;
                ++acceptedThisIteration;
                (void) m_graph.freezeNode(nodeId);
                ComponentReviewVerdict featureVerdict;
                featureVerdict.passed = true;
                featureVerdict.action = OrchestratorAction::AcceptAndFreeze;
                featureVerdict.reason = "deterministic boolean Feature combinator";
                result.verdicts[nodeId] = featureVerdict;
                verdictReasons[nodeId] = "accepted";
                if (activeConfig.integrateAfterEveryFreeze)
                {
                    integrateFrozen();
                }
                if (m_targetDocument != nullptr)
                {
                    if (auto const activeConfig = m_graph.activeConfiguration())
                    {
                        auto const facts = design::collectRenderabilityFacts(m_targetDocument);
                        (void) m_todos.checkScopedDeterministicEntries(
                          nodeId,
                          design::buildChecklistGateEvaluator(
                            m_graph, *activeConfig, m_targetDocument, facts, taskById.at(nodeId).maxFlatNodes));
                    }
                }
                result.executionOrder.push_back(nodeId);
                result.frozenNodes.push_back(nodeId);
                continue;
            }

            ComponentTask & task = taskById.at(nodeId);
            if (task.libraryCandidates.empty())
            {
                if (auto const * node = m_graph.findNode(nodeId))
                {
                    // Attach the best existing matches before the leaf writes any math, so a
                    // component that already exists in the library becomes import-and-adapt.
                    auto const hits = m_libraryIndex.search(node->name, "", 0, 3);
                    for (auto const & hit : hits.items)
                    {
                        task.libraryCandidates.push_back(design::LibraryRef{
                          hit.entry.category,
                          hit.entry.name,
                          hit.shortDescription,
                          {},
                          0});
                    }
                }
            }
            std::size_t const attempt = attempts[nodeId]++;
            std::size_t const iterAttempt = iterationAttempts[nodeId]++;
            ++result.subAgentRuns;
            result.executionOrder.push_back(nodeId);

            OrchestratorConfig leafConfig = activeConfig;
            if (activeConfig.maxTotalModelTurns != 0)
            {
                std::size_t const remainingTurns =
                  activeConfig.maxTotalModelTurns - result.totalModelTurns;
                if (leafConfig.componentLimits.maxModelTurns <= 0
                    || static_cast<std::size_t>(leafConfig.componentLimits.maxModelTurns) > remainingTurns)
                {
                    leafConfig.componentLimits.maxModelTurns =
                      static_cast<int>(std::min<std::size_t>(
                        remainingTurns, static_cast<std::size_t>(std::numeric_limits<int>::max())));
                }
            }
            if (activeConfig.maxTotalToolCalls != 0)
            {
                std::size_t const remainingToolCalls =
                  activeConfig.maxTotalToolCalls - result.totalToolCalls;
                if (leafConfig.componentLimits.maxToolCalls == 0
                    || leafConfig.componentLimits.maxToolCalls > remainingToolCalls)
                {
                    leafConfig.componentLimits.maxToolCalls = remainingToolCalls;
                }
            }
            if (activeConfig.maxTotalWallTime.count() > 0)
            {
                auto const elapsed = std::chrono::steady_clock::now() - startTime;
                auto const remainingWallTime =
                  std::chrono::duration_cast<std::chrono::milliseconds>(
                    activeConfig.maxTotalWallTime - elapsed);
                if (leafConfig.componentLimits.maxWallTime.count() <= 0
                    || leafConfig.componentLimits.maxWallTime > remainingWallTime)
                {
                    leafConfig.componentLimits.maxWallTime = remainingWallTime;
                }
            }

            std::optional<nodes::Assembly> preLeafAssembly;
            if (m_targetDocument != nullptr && m_targetDocument->getAssembly() != nullptr)
            {
                auto const assemblyToken = m_targetDocument->waitForAssemblyToken();
                preLeafAssembly = *m_targetDocument->getAssembly();
            }
            std::optional<design::TodoStore> preLeafTodos = m_todos;

            LeafExecutionOutcome const outcome =
              m_leafRunner
                ? m_leafRunner(task, attempt, retryFeedback[nodeId], m_graph, m_todos, cancellation)
                : runLeafWithAgentLoop(
                    task, attempt, retryFeedback[nodeId], leafConfig, cancellation, trace);

            syncUnlimitedFromRunControl();

            result.totalModelTurns += outcome.modelTurns;
            result.totalToolCalls += outcome.toolCalls;
            result.emptyTurns += outcome.emptyTurns;
            result.truncatedTurns += outcome.truncatedTurns;
            accumulateUsage(result.totalUsage, outcome.usage);
            result.perRoleTurns["component"] += outcome.modelTurns;
            accumulateUsage(result.perRoleUsage["component"], outcome.usage);

            if (activeConfig.maxTotalToolCalls != 0
                && result.totalToolCalls > activeConfig.maxTotalToolCalls)
            {
                result.error = "Global tool-call budget exceeded";
                return result;
            }

            // Deterministic checklist entries can only be proved by the gate evaluator, which the
            // leaf surface does not expose. Run it here (post-merge, so facts measure the target
            // document) so gate 4 of `evaluateComponent` can pass and the freeze/merge can happen.
            std::string checklistGapText;
            if (outcome.loopCompleted && outcome.componentValidation.passed
                && !outcome.scopedChecklistEvaluated)
            {
                checklistGapText = runScopedChecklistGate(task, activeConfig.maxFlatNodesPerComponent);
            }
            else if (outcome.scopedChecklistEvaluated)
            {
                checklistGapText = outcome.scopedChecklistGapText;
            }

            ComponentReviewVerdict verdict = evaluateComponent(
              task, outcome, activeConfig.mvpGateRelaxed && iteration == 1);
            if (!verdict.passed && verdict.reason.find("Unchecked checklist entry") != std::string::npos
                && !checklistGapText.empty())
            {
                // Surface the measured gate failures instead of the bare unchecked-entry message.
                verdict.reason = "Unchecked checklist entries: " + checklistGapText;
            }
            result.verdicts[nodeId] = verdict;
            verdictReasons[nodeId] = verdict.passed ? "accepted" : verdict.reason;
            if (!verdict.passed && m_targetDocument != nullptr)
            {
                if (auto const logger = m_targetDocument->getSharedLogger(); logger)
                {
                    logger->addEvent({fmt::format("Component '{}' attempt {} failed review: {}",
                                                  nodeId,
                                                  attempt + 1,
                                                  verdict.reason),
                                      events::Severity::Warning});
                }
            }

            if (!verdict.passed)
            {
                if (preLeafAssembly.has_value() && m_targetDocument != nullptr)
                {
                    auto const assemblyToken = m_targetDocument->waitForAssemblyToken();
                    *m_targetDocument->getAssembly() = std::move(*preLeafAssembly);
                    m_targetDocument->markValidationDirty();
                }
                if (preLeafTodos.has_value())
                {
                    m_todos = std::move(*preLeafTodos);
                }
                if (auto const * node = m_graph.findNode(nodeId))
                {
                    (void) m_graph.setNodeFunctionIdentity(
                      nodeId, node->functionNamespace, 0, {});
                }
            }

            if (verdict.action == OrchestratorAction::RefineInterface)
            {
                result.error =
                  "Interface contract failed for '" + nodeId + "': " + verdict.reason;
                return result;
            }

            if (verdict.passed)
            {
                m_graph.freezeNode(nodeId);
                frozen[nodeId] = true;
                ++acceptedThisIteration;
                result.frozenNodes.push_back(nodeId);
                if (!verdict.importedFunctionName.empty())
                {
                    result.importedFunctions.push_back(verdict.importedFunctionName);
                    functionByNode[nodeId] = verdict.importedFunctionName;
                }
                // A frozen component is reusable by definition: store it so the next design can
                // search and import it instead of re-deriving the math.
                if (m_targetDocument != nullptr && !verdict.importedFunctionName.empty())
                {
                    if (auto const * node = m_graph.findNode(nodeId);
                        node != nullptr && !node->libraryEntry.has_value()
                        && (node->type == design::DesignNodeType::Component
                            || node->type == design::DesignNodeType::Feature))
                    {
                        std::uint32_t functionId = node->primaryFunctionId;
                        if (functionId == 0 && m_targetDocument->getAssembly())
                        {
                            auto const assemblyToken = m_targetDocument->waitForAssemblyToken();
                            for (auto const & [fid, model] :
                                 m_targetDocument->getAssembly()->getFunctions())
                            {
                                if (model
                                    && model->getDisplayName().value_or("")
                                         == verdict.importedFunctionName)
                                {
                                    functionId = fid;
                                }
                            }
                        }
                        if (functionId != 0)
                        {
                            design::LibraryExportRequest request;
                            request.functionId = functionId;
                            request.category = "agent";
                            request.name = slugify(node->name);
                            request.description =
                              "Auto-exported " + std::string(design::toString(node->type)) + " '"
                              + node->name + "'";
                            request.tags = {"agent", std::string(design::toString(node->type))};
                            request.overwrite = true;
                            auto const exported =
                              design::exportFunctionToLibrary(*m_targetDocument, request);
                            if (exported.success)
                            {
                                m_graph.setNodeLibraryEntry(
                                  nodeId,
                                  design::LibraryRef{request.category,
                                                     request.name,
                                                     request.description,
                                                     request.tags,
                                                     functionId});
                                result.exportedLibraryEntries.push_back(request.category + "/"
                                                                        + request.name);
                            }
                        }
                    }
                }
                if (activeConfig.integrateAfterEveryFreeze)
                {
                    integrateFrozen();
                }
                continue;
            }

            // Strictly-better progress guard on retries: within one iteration, a redesign only
            // counts while it improves the gate count, and at most maxRedesignsPerNode retries
            // are spent per node. The attempt counter is global, so a node re-queued by the next
            // iteration keeps getting fresh attempts until stalemate detection ends the run.
            // A looping leaf is a signal for the orchestrator, not a reason to end the run: the
            // node goes back into the queue with the stall reason as feedback and the redesign
            // budget decides when to stop. Its blocked todos are reopened so the retry can still
            // report a component.
            if (outcome.stallBlocked)
            {
                for (auto const & item : m_todos.items())
                {
                    bool const scoped =
                      std::any_of(item.checklist.begin(),
                                  item.checklist.end(),
                                  [&](auto const & entry) { return entry.scopeNodeId == nodeId; });
                    if (item.status == design::TodoStatus::Blocked &&
                        (scoped || item.description.find(nodeId) != std::string::npos))
                    {
                        (void) m_todos.updateItem(item.id, design::TodoStatus::Pending);
                    }
                }
                retryFeedback[nodeId] =
                  "The previous attempt repeated observations without changing the model and "
                  "was blocked by the stall detector. Change the approach instead of repeating "
                  "the same calls. Review said: " +
                  verdict.reason;
            }
            bool const improved = verdict.gatesPassed > bestGatesPassed[nodeId];
            bool const budgetExhausted =
              activeConfig.maxRedesignsPerNode > 0
              && attempt >= activeConfig.maxRedesignsPerNode
              && (attempt == 0 || !improved);
            if (budgetExhausted)
            {
                terminalBudgetExhausted = true;
                result.error =
                  "Design stalled: " + nodeId + " failed review after " +
                  std::to_string(attempt + 1) + " attempts: " + verdict.reason +
                  (outcome.stallBlocked ? " (the last attempt was stopped by the stall detector)"
                                        : "");
                pending.clear();
                break;
            }
            bestGatesPassed[nodeId] = std::max(bestGatesPassed[nodeId], verdict.gatesPassed);

            ++result.redesigns;
            if (!outcome.stallBlocked)
            {
                retryFeedback[nodeId] = verdict.reason;
            }
            // When maxRedesignsPerNode is 0 (unlimited), cap retries per iteration so an open
            // node still yields to the iteration boundary (PO review + stalemate check).
            if (activeConfig.maxRedesignsPerNode == 0 && iterAttempt >= kMaxRedesignsPerNode
                && !improved)
            {
                continue;
            }
            pending.push_back(nodeId);
        }

        // Close the iteration: wire everything accepted so far once, then let the product owner
        // and the visual judge look at the composed model.
        if (!functionByNode.empty() && !activeConfig.integrateAfterEveryFreeze)
        {
            (void) integrateFrozen();
        }

        // Close the iteration: the product owner decides whether another scrum pass makes sense.
        design::IterationDecision decision;
        decision.decision = "complete";
        std::size_t const totalNodes = tasks.size();
        std::size_t acceptedNodes = 0;
        for (auto const & task : tasks)
        {
            if (m_graph.isNodeFrozen(task.nodeId))
            {
                ++acceptedNodes;
            }
        }
        // No-progress detection: with no product owner (or when the owner adds no focus work) the
        // fallback decision is "continue" while work remains, so a stalemate would burn every
        // remaining iteration. An iteration that accepted nothing while every open node carries
        // one shared failure reason is an unwinnable stalemate; stop there.
        bool const acceptedInIteration = acceptedThisIteration > 0u;
        bool stalemate = false;
        if (!acceptedInIteration)
        {
            if (activeConfig.autonomous)
            {
                // In autonomous mode, let the Product Owner review iteration 1; declare stalemate
                // only on iteration 2+ when every open node repeats its previous iteration reason.
                if (iteration >= 2)
                {
                    bool allMatchedPrev = true;
                    for (auto const & task : tasks)
                    {
                        if (m_graph.isNodeFrozen(task.nodeId))
                        {
                            continue;
                        }
                        auto const curIt = verdictReasons.find(task.nodeId);
                        auto const prevIt = prevVerdictReasons.find(task.nodeId);
                        if (curIt == verdictReasons.end() || prevIt == prevVerdictReasons.end()
                            || curIt->second.empty() || curIt->second != prevIt->second)
                        {
                            allMatchedPrev = false;
                            break;
                        }
                    }
                    stalemate = allMatchedPrev;
                }
            }
            else
            {
                // Every open node must have a verdict in this iteration that shares one reason; a
                // node without a verdict keeps the stalemate from being declared.
                std::string firstReason;
                bool sameReason = true;
                bool allHaveReason = true;
                for (auto const & task : tasks)
                {
                    if (m_graph.isNodeFrozen(task.nodeId))
                    {
                        continue;
                    }
                    auto const it = verdictReasons.find(task.nodeId);
                    if (it == verdictReasons.end())
                    {
                        allHaveReason = false;
                        break;
                    }
                    if (firstReason.empty())
                    {
                        firstReason = it->second;
                    }
                    else if (it->second != firstReason)
                    {
                        sameReason = false;
                        break;
                    }
                }
                stalemate = allHaveReason && sameReason && !firstReason.empty();
            }
        }
        prevVerdictReasons = verdictReasons;
        if (stalemate)
        {
            decision.decision = "complete";
            decision.rationale =
              "No iteration accepted a component and every open component repeats the same "
              "failure reason";
            if (result.error.empty())
            {
                result.error = "Design stalled: " + decision.rationale;
            }
        }

        syncUnlimitedFromRunControl();
        bool const budgetLeft =
          activeConfig.hardMaxIterations == 0 || iteration < activeConfig.hardMaxIterations;
        // The visual review is only evidence for a decision: when the budget is gone, the run
        // is already a stalemate, every component is accepted, the Product Owner is not running,
        // or nothing has been frozen yet, its four renders and judge call cannot change anything.
        bool const visualReviewMatters =
          budgetLeft && !stalemate && !terminalBudgetExhausted && acceptedNodes > 0u
          && (!activeConfig.runProductOwnerReview || acceptedNodes < totalNodes);
        IterationVisualReview const visualReview =
          visualReviewMatters
            ? runIterationVisualReview(iteration, cancellation, trace,
                                       activeConfig.runProductOwnerReview)
            : IterationVisualReview{};
        if (acceptedNodes < totalNodes && budgetLeft && !stalemate && !terminalBudgetExhausted
            && (activeConfig.maxTotalModelTurns == 0
                || result.totalModelTurns < activeConfig.maxTotalModelTurns))
        {
            if (activeConfig.runProductOwnerReview && budgetLeft)
            {
                decision = runProductOwnerReview(
                  iteration, tasks, verdictReasons, activeConfig, cancellation, trace, &visualReview);
                result.totalModelTurns += m_lastProductOwnerTurns;
                result.totalToolCalls += m_lastProductOwnerToolCalls;
                accumulateUsage(result.totalUsage, m_lastProductOwnerUsage);
                result.perRoleTurns["productOwner"] += m_lastProductOwnerTurns;
                accumulateUsage(result.perRoleUsage["productOwner"], m_lastProductOwnerUsage);
                syncUnlimitedFromRunControl();
                std::string budgetError;
                if (activeConfig.maxTotalModelTurns != 0
                    && result.totalModelTurns >= activeConfig.maxTotalModelTurns)
                {
                    budgetError = "Global model turn budget exceeded";
                }
                else if (activeConfig.maxTotalToolCalls != 0
                         && result.totalToolCalls >= activeConfig.maxTotalToolCalls)
                {
                    budgetError = "Global tool-call budget exceeded";
                }
                else if (activeConfig.maxTotalWallTime.count() > 0
                         && std::chrono::steady_clock::now() - startTime
                              >= activeConfig.maxTotalWallTime)
                {
                    budgetError = "Global wall time budget exceeded";
                }
                if (!budgetError.empty())
                {
                    terminalBudgetExhausted = true;
                    if (result.error.empty())
                    {
                        result.error = std::move(budgetError);
                    }
                }
            }
            else
            {
                decision.decision = "continue";
                decision.rationale = "Work remains and the iteration budget allows another pass";
            }
        }

        IterationRecord record;
        record.number = iteration;
        record.decision = decision.decision;
        record.rationale = decision.rationale;
        record.acceptedNodes = acceptedNodes;
        record.totalNodes = totalNodes;
        record.visualAvailable = visualReview.available;
        record.visualPasses = visualReview.passes;
        record.visualObserved = visualReview.observed;
        record.visualIssues = visualReview.issues;
        record.poImagesAttached = m_lastPoImagesAttached;
        if (trace != nullptr && m_lastPoImagesAttached != 0)
        {
            trace::ScopedTracePhase poPhase(trace, "productOwner");
            poPhase.addFields({{"iteration", iteration},
                               {"poImagesAttached", m_lastPoImagesAttached}});
        }
        record.snapshotPath = writeIterationSnapshot(iteration, decision, visualReview);
        if (!record.snapshotPath.empty())
        {
            result.snapshotPaths.push_back(record.snapshotPath);
        }
        result.iterations.push_back(record);

        if (decision.decision == "complete" && acceptedNodes < totalNodes && budgetLeft
            && !stalemate && !terminalBudgetExhausted)
        {
            // Complete with open components is contradictory. Keep iterating instead of
            // ending the run half-wired; the owner's focus and instructions are kept.
            decision.decision = "continue";
            decision.rationale = decision.rationale.empty()
                                   ? "Open components remain"
                                   : decision.rationale
                                       + " (overridden: open components remain)";
        }
        if (decision.decision == "continue" && budgetLeft && !terminalBudgetExhausted)
        {
            for (auto const & nodeId : decision.focusNodes)
            {
                // The owner may name a node that is not one of this run's tasks; queueing it
                // would make the task lookup below throw for a missing ComponentTask.
                if (taskById.find(nodeId) == taskById.end())
                {
                    result.notes.push_back("Ignored focus node not backed by a task: '"
                                           + nodeId + "'");
                    continue;
                }
                if (m_graph.isNodeFrozen(nodeId))
                {
                    (void) m_graph.unfreezeNode(nodeId);
                    frozen[nodeId] = false;
                }
                if (std::find(pending.begin(), pending.end(), nodeId) == pending.end())
                {
                    pending.push_back(nodeId);
                }
                if (!decision.instructionsByNode.empty())
                {
                    if (auto const it = decision.instructionsByNode.find(nodeId);
                        it != decision.instructionsByNode.end())
                    {
                        retryFeedback[nodeId] = it->second;
                    }
                }
                ++record.refinedNodes;
            }
            // Nodes that were never accepted stay in the queue for the next iteration.
            for (auto const & task : tasks)
            {
                if (!m_graph.isNodeFrozen(task.nodeId)
                    && std::find(pending.begin(), pending.end(), task.nodeId) == pending.end())
                {
                    pending.push_back(task.nodeId);
                }
            }
            if (!pending.empty())
            {
                result.iterations.back() = record;
                continue;
            }
        }
        break;
        }

        std::size_t openNodes = 0;
        for (auto const & task : tasks)
        {
            if (!m_graph.isNodeFrozen(task.nodeId))
            {
                ++openNodes;
            }
        }
        result.completed = openNodes == 0 && integrationError.empty();
        if (!integrationError.empty())
        {
            result.error = "Integration failed: " + integrationError;
        }
        else if (openNodes > 0 && result.error.empty())
        {
            result.error = "Design not accepted: " + std::to_string(openNodes)
                           + " component(s) remain open";
        }
        return result;
    }
} // namespace gladius::agent
