#include "DesignOrchestrator.h"

#include "../Document.h"
#include "../compute/ApplicationComputeRuntime.h"
#include "../compute/AsyncTaskBridge.h"
#if defined(GLADIUS_ENABLE_WEBGPU)
#include "../webgpu/WebGPUComputeContext.h"
#endif
#include "../design/CadGates.h"
#include "../design/DesignToolsInternal.h"
#include "../design/InterfaceCompliance.h"
#include "../design/LibraryExport.h"
#include "../design/Renderability.h"
#include "../tools/CheckpointManager.h"
#include "../tools/ToolExecutor.h"
#include "../tools/ToolRegistry.h"
#include "../tools/TransactionManager.h"
#include "KnowledgeStore.h"
#include "SkillLoader.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <set>
#include <sstream>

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
            for (auto const & candidate : candidates)
            {
                out << "- " << candidate.category << "/" << candidate.name;
                if (!candidate.description.empty())
                {
                    out << ": " << candidate.description;
                }
                out << "\n";
            }
            out << "If one of these already implements the node, import it and adapt it to the "
                   "interface contract instead of writing new math.\n";
            return out.str();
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
        m_graph.updateRequirement(requirementId, newDescription, std::move(category), mandatory, true);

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
      LeafExecutionOutcome const & outcome) const
    {
        ComponentReviewVerdict verdict;
        verdict.scratchValidation = outcome.scratchValidation;
        verdict.importedFunctionName = outcome.importedFunctionName;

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

        // 2. CadGates / ScratchDocument validation
        if (!outcome.scratchValidation.passed)
        {
            ++verdict.gatesFailed;
            verdict.action = OrchestratorAction::Redesign;
            std::string detail = outcome.scratchValidation.error;
            if (!outcome.scratchValidation.facts.warnings.empty())
            {
                detail += "\nRenderability warnings: " + outcome.scratchValidation.facts.warningsAsText();
            }
            verdict.reason = detail.empty() ? "Scratch validation failed" : detail;
            return verdict;
        }
        ++verdict.gatesPassed;

        // 3. Validate declared interfaces only against an active configuration that selects them.
        bool const hasDeclaredInterfaces =
          std::any_of(m_graph.variants().begin(), m_graph.variants().end(), [&](auto const & item)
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

        // 4. Scoped checklist entries (if any exist for this node)
        for (auto const & item : m_todos.items())
        {
            for (auto const & entry : item.checklist)
            {
                if (entry.scopeNodeId == task.nodeId && !entry.checked)
                {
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
        // and the scratch document is never merged into the target.
        std::vector<design::ChecklistGap> const gaps =
          m_todos.uncheckedDeterministicEntries(task.nodeId, /*includeGlobal=*/false);
        if (gaps.empty())
        {
            return {};
        }

        // Prefer the target document: once the scratch geometry has been merged, the node's
        // function lives there, and bounds measured on the scratch document are stale.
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
                                            maxFlatNodes, nullptr};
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

        auto logger = m_targetDocument != nullptr
                        ? m_targetDocument->getSharedLogger()
                        : std::make_shared<events::Logger>(events::OutputMode::Silent);
        design::ScratchComponentDocument scratch(logger, m_runtime);
        std::string initError;
        if (!scratch.initialize(initError))
        {
            outcome.error = initError;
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
          scratch.document(),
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

        tools::ToolRegistry registry;
        design::registerDesignTools(registry, ctx, design::DesignToolSurface::Component);

        PermissionPolicy policy;
        policy.setAutonomy(AutonomyLevel::WorkAutonomously);
        tools::ToolExecutor executor(registry,
                                     [&policy](tools::ToolDefinition const & def,
                                               nlohmann::json const & args)
                                     { return policy.evaluateTool(def, args); });

        ContextBuilder contextBuilder;
        contextBuilder.setGeometryToolSurface(true);
        contextBuilder.setRole(AgentRole::Component);
        {
            ContextPolicy compPolicy = contextBuilder.contextPolicy();
            compPolicy.maxImagesInHistory = 2;
            compPolicy.imagePruneChunk = 2;
            compPolicy.maxContextTokens = config.componentMaxContextTokens;
            contextBuilder.setContextPolicy(compPolicy);
        }

        Conversation conversation;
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
            prompt << "\nModel the geometry in the scratch document and call report_component when done.";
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
            .snapshotProvider =
              [this, &task, &scratch, &policy, &config]()
              {
                  DesignContextSnapshot snap;
                  snap.autonomy = policy.autonomy();
                  snap.supportsVision = config.componentLimits.supportsVision;
                  snap.designPhase = design::toString(m_graph.phase());
                  snap.scopeNodeId = task.nodeId;
                  snap.subtreeSummary = m_graph.describeSubtree(task.nodeId);
                  snap.inheritedContract = m_graph.describeInheritedContract(task.nodeId);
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
                  if (scratch.document() != nullptr)
                  {
                      auto const facts = design::collectRenderabilityFacts(scratch.document());
                      if (!facts.isRenderable())
                      {
                          snap.renderabilitySummary = facts.blockersAsText();
                      }
                      snap.renderWarningSummary = facts.warningsAsText();
                  }
                  return snap;
              },
            .traceRecorder = trace,
            .problemSolverProvider = attempt == 0 ? orchestratorProvider.get() : nullptr}));

        outcome.loopCompleted = runResult.completed;
        outcome.error = runResult.error;
        outcome.modelTurns = runResult.modelTurns;
        outcome.toolCalls = runResult.toolCalls;
        outcome.usage = runResult.usage;
        outcome.emptyTurns = runResult.emptyTurns;
        outcome.truncatedTurns = runResult.truncatedTurns;

        if (auto const it = ctx.componentReports.find(task.nodeId); it != ctx.componentReports.end())
        {
            outcome.hasReport = true;
            outcome.report = it->second;
        }

        outcome.scratchValidation = scratch.validateStandalone(task.maxFlatNodes);
        if (outcome.scratchValidation.passed && scratch.document() != nullptr)
        {
            if (auto const activeConfiguration = m_graph.activeConfiguration();
                activeConfiguration.has_value())
            {
                // The leaf owns its scoped checklist, but a deterministic entry may never be
                // checked by hand: prove it here with the same gates finish_design uses.
                auto const facts = design::collectRenderabilityFacts(scratch.document());
                auto const pumpWebGpu = [&scratch]
                {
#if defined(GLADIUS_ENABLE_WEBGPU)
                    if (auto * runtime = scratch.document()->getBackendRuntime())
                    {
                        if (auto context = runtime->getWebGPUContext())
                        {
                            context->processEvents();
                        }
                    }
#else
                    (void) scratch;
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
                                    *scratch.document(), entry, facts),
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
                                                      scratch.document(),
                                                      facts,
                                                      task.maxFlatNodes,
                                                      visualEvaluator,
                                                      planeIntersectionEvaluator));
            }
        }
        if (outcome.scratchValidation.passed && m_targetDocument != nullptr)
        {
            // Import the function of the selected variant, never whatever the scratch happens to
            // name first: the seeded template root would otherwise replace the designed geometry.
            std::string componentFunctionName;
            if (auto const active = m_graph.activeConfiguration())
            {
                if (auto const it = active->selectedVariants.find(task.nodeId);
                    it != active->selectedVariants.end())
                {
                    if (auto const * variant = m_graph.findVariant(it->second))
                    {
                        componentFunctionName = variant->functionName;
                    }
                }
            }
            std::string mergeError;
            if (!scratch.mergeInto(
                  *m_targetDocument, componentFunctionName, outcome.importedFunctionName, mergeError))
            {
                outcome.scratchValidation.passed = false;
                outcome.scratchValidation.error = mergeError;
            }
        }
        return outcome;
    }

    OrchestratorResult DesignOrchestrator::run(std::vector<ComponentTask> const & tasks,
                                               OrchestratorConfig const & config,
                                               io::CancellationToken const & cancellation,
                                               trace::AgentTraceRecorder * trace)
    {
        OrchestratorResult result;
        auto const startTime = std::chrono::steady_clock::now();

        std::map<std::string, ComponentTask> taskById;
        std::vector<std::string> pending;
        std::map<std::string, bool> frozen;
        std::map<std::string, std::size_t> attempts;
        std::map<std::string, std::size_t> bestGatesPassed;
        std::map<std::string, std::string> retryFeedback;
        /// @brief Frozen leaf function per node, in freeze order
        std::map<std::string, std::string> functionByNode;

        /// @brief Rewrites the root function from the components frozen so far
        /// @details Recomposing after every freeze keeps the document's main function in sync with
        ///          the work already accepted, instead of leaving stale geometry until the last
        ///          component finishes.
        auto composeMainFromFrozen = [&]() -> std::string
        {
            if (!config.composeIntoTargetDocument || m_targetDocument == nullptr
                || functionByNode.empty())
            {
                return {};
            }
            std::vector<std::string> frozenNodeIds;
            frozenNodeIds.reserve(functionByNode.size());
            for (auto const & [nodeId, functionName] : functionByNode)
            {
                frozenNodeIds.push_back(nodeId);
            }
            // A cut must be applied after the solid it modifies, so the order comes from the
            // declared targets rather than from the (arbitrary) freeze order.
            std::vector<std::string> const orderedIds =
              orderNodesForIntegration(m_graph, frozenNodeIds);

            std::vector<design::ComposedComponent> components;
            components.reserve(orderedIds.size());
            for (auto const & nodeId : orderedIds)
            {
                design::ComposedComponent component;
                component.functionName = functionByNode.at(nodeId);
                bool compositionFromNode = false;
                if (auto const * node = m_graph.findNode(nodeId))
                {
                    compositionFromNode = node->composition != design::CompositionMode::Union
                                          || node->blendRadiusMm > 0.0
                                          || !node->targets.empty();
                    if (compositionFromNode)
                    {
                        component.composition = design::toString(node->composition);
                        component.blendRadiusMm = node->blendRadiusMm;
                    }
                }
                if (!compositionFromNode)
                {
                    // Fall back to the composition declared by the selected variant's interface.
                    if (auto const active = m_graph.activeConfiguration())
                    {
                        if (auto const selected = active->selectedVariants.find(nodeId);
                            selected != active->selectedVariants.end())
                        {
                            if (auto const * variant = m_graph.findVariant(selected->second))
                            {
                                for (auto const & interfaceSpec : variant->interfaces)
                                {
                                    auto const & spec = interfaceSpec.specification;
                                    if (!spec.contains("composition")
                                        || !spec["composition"].is_object())
                                    {
                                        continue;
                                    }
                                    auto const & composition = spec["composition"];
                                    component.composition = composition.value("mode", "union");
                                    component.blendRadiusMm =
                                      composition.value("blendRadiusMm", 0.0);
                                    break;
                                }
                            }
                        }
                    }
                }
                components.push_back(std::move(component));
            }
            // Declarative boolean Feature nodes (e.g. intersection/difference over two frozen
            // operands) specify how their targets combine in main_3.
            for (auto const & [featId, featNode] : m_graph.nodes())
            {
                if (featNode.type != design::DesignNodeType::Feature || featNode.targets.size() < 2)
                {
                    continue;
                }
                bool const allTargetsFrozen =
                  std::all_of(featNode.targets.begin(),
                              featNode.targets.end(),
                              [&](std::string const & tid) { return functionByNode.contains(tid); });
                if (!allTargetsFrozen)
                {
                    continue;
                }
                for (std::size_t ti = 1; ti < featNode.targets.size(); ++ti)
                {
                    auto const it = std::find(orderedIds.begin(), orderedIds.end(), featNode.targets[ti]);
                    if (it != orderedIds.end())
                    {
                        std::size_t const idx = static_cast<std::size_t>(it - orderedIds.begin());
                        components[idx].composition = design::toString(featNode.composition);
                        components[idx].blendRadiusMm = featNode.blendRadiusMm;
                    }
                }
            }
            std::string composeError;
            if (!design::composeMain3FromInterfaces(*m_targetDocument, components, composeError))
            {
                return "Integration composition failed: " + composeError;
            }
            return {};
        };

        for (auto const & task : tasks)
        {
            taskById[task.nodeId] = task;
            pending.push_back(task.nodeId);
            frozen[task.nodeId] = m_graph.isNodeFrozen(task.nodeId);
        }

        while (!pending.empty())
        {
            if (cancellation.isCancelled())
            {
                result.error = "Orchestrator cancelled";
                return result;
            }
            if (config.maxTotalModelTurns != 0 && result.totalModelTurns >= config.maxTotalModelTurns)
            {
                result.error = "Global model turn budget exceeded";
                return result;
            }
            if (config.maxTotalToolCalls != 0 && result.totalToolCalls >= config.maxTotalToolCalls)
            {
                result.error = "Global tool-call budget exceeded";
                return result;
            }
            if (config.maxTotalWallTime.count() > 0
                && std::chrono::steady_clock::now() - startTime >= config.maxTotalWallTime)
            {
                result.error = "Global wall time budget exceeded";
                return result;
            }

            // Pick the first pending task whose dependencies are all frozen.
            auto readyIt = std::find_if(pending.begin(),
                                        pending.end(),
                                        [&](std::string const & id)
                                        {
                                            auto const & deps = taskById.at(id).dependsOn;
                                            return std::all_of(deps.begin(),
                                                               deps.end(),
                                                               [&](std::string const & dep)
                                                               { return frozen[dep]; });
                                        });

            if (readyIt == pending.end())
            {
                result.error = "Dependency deadlock: no pending component has all dependencies frozen";
                return result;
            }

            std::string const nodeId = *readyIt;
            pending.erase(readyIt);

            if (frozen[nodeId])
            {
                result.frozenNodes.push_back(nodeId);
                continue;
            }

            // A Feature node that combines two or more already-frozen target functions is a
            // declarative boolean combinator; compose it deterministically in C++ instead of
            // spawning an isolated scratch leaf that cannot see its operands.
            if (auto const * featNode = m_graph.findNode(nodeId);
                featNode != nullptr && featNode->type == design::DesignNodeType::Feature
                && featNode->targets.size() >= 2
                && std::all_of(featNode->targets.begin(),
                               featNode->targets.end(),
                               [&](std::string const & tid) { return functionByNode.contains(tid); }))
            {
                frozen[nodeId] = true;
                (void) m_graph.freezeNode(nodeId);
                if (auto const composeError = composeMainFromFrozen(); !composeError.empty())
                {
                    result.error = composeError;
                    return result;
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
            ++result.subAgentRuns;
            result.executionOrder.push_back(nodeId);

            OrchestratorConfig leafConfig = config;
            if (config.maxTotalModelTurns != 0)
            {
                std::size_t const remainingTurns =
                  config.maxTotalModelTurns - result.totalModelTurns;
                if (leafConfig.componentLimits.maxModelTurns <= 0
                    || static_cast<std::size_t>(leafConfig.componentLimits.maxModelTurns) > remainingTurns)
                {
                    leafConfig.componentLimits.maxModelTurns =
                      static_cast<int>(std::min<std::size_t>(
                        remainingTurns, static_cast<std::size_t>(std::numeric_limits<int>::max())));
                }
            }
            if (config.maxTotalToolCalls != 0)
            {
                std::size_t const remainingToolCalls =
                  config.maxTotalToolCalls - result.totalToolCalls;
                if (leafConfig.componentLimits.maxToolCalls == 0
                    || leafConfig.componentLimits.maxToolCalls > remainingToolCalls)
                {
                    leafConfig.componentLimits.maxToolCalls = remainingToolCalls;
                }
            }
            if (config.maxTotalWallTime.count() > 0)
            {
                auto const elapsed = std::chrono::steady_clock::now() - startTime;
                auto const remainingWallTime =
                  std::chrono::duration_cast<std::chrono::milliseconds>(config.maxTotalWallTime - elapsed);
                if (leafConfig.componentLimits.maxWallTime.count() <= 0
                    || leafConfig.componentLimits.maxWallTime > remainingWallTime)
                {
                    leafConfig.componentLimits.maxWallTime = remainingWallTime;
                }
            }

            LeafExecutionOutcome const outcome =
              m_leafRunner
                ? m_leafRunner(task, attempt, retryFeedback[nodeId], m_graph, m_todos, cancellation)
                : runLeafWithAgentLoop(
                    task, attempt, retryFeedback[nodeId], leafConfig, cancellation, trace);

            result.totalModelTurns += outcome.modelTurns;
            result.totalToolCalls += outcome.toolCalls;
            result.emptyTurns += outcome.emptyTurns;
            result.truncatedTurns += outcome.truncatedTurns;
            accumulateUsage(result.totalUsage, outcome.usage);
            result.perRoleTurns["component"] += outcome.modelTurns;
            accumulateUsage(result.perRoleUsage["component"], outcome.usage);

            if (config.maxTotalToolCalls != 0 && result.totalToolCalls > config.maxTotalToolCalls)
            {
                result.error = "Global tool-call budget exceeded";
                return result;
            }

            // Deterministic checklist entries can only be proved by the gate evaluator, which the
            // leaf surface does not expose. Run it here (post-merge, so facts measure the target
            // document) so gate 4 of `evaluateComponent` can pass and the freeze/merge can happen.
            std::string checklistGapText;
            if (outcome.loopCompleted && outcome.scratchValidation.passed)
            {
                checklistGapText = runScopedChecklistGate(task, config.maxFlatNodesPerComponent);
            }

            ComponentReviewVerdict verdict = evaluateComponent(task, outcome);
            if (!verdict.passed && verdict.reason.find("Unchecked checklist entry") != std::string::npos
                && !checklistGapText.empty())
            {
                // Surface the measured gate failures instead of the bare unchecked-entry message.
                verdict.reason = "Unchecked checklist entries: " + checklistGapText;
            }
            result.verdicts[nodeId] = verdict;

            if (verdict.passed)
            {
                m_graph.freezeNode(nodeId);
                frozen[nodeId] = true;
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
                        std::uint32_t functionId = 0;
                        if (m_targetDocument->getAssembly())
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
                                    break;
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
                if (auto const composeError = composeMainFromFrozen(); !composeError.empty())
                {
                    result.error = composeError;
                    return result;
                }
                continue;
            }

            // Strictly-better progress guard on retries: if a redesign did not improve gate count,
            // only allow up to maxRedesignsPerNode total retries before escalating.
            if (attempt > 0 && verdict.gatesPassed <= bestGatesPassed[nodeId]
                && attempt >= config.maxRedesignsPerNode)
            {
                result.error = "Component '" + nodeId + "' failed review after "
                               + std::to_string(attempt + 1) + " attempts: " + verdict.reason;
                return result;
            }
            bestGatesPassed[nodeId] = std::max(bestGatesPassed[nodeId], verdict.gatesPassed);

            if (attempt >= config.maxRedesignsPerNode)
            {
                result.error = "Redesign budget exhausted for component '" + nodeId
                               + "': " + verdict.reason;
                return result;
            }

            ++result.redesigns;
            retryFeedback[nodeId] = verdict.reason;
            pending.push_back(nodeId);
        }

        result.completed = true;
        return result;
    }
} // namespace gladius::agent
