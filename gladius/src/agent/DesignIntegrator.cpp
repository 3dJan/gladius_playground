#include "DesignIntegrator.h"

#include "../Document.h"
#include "../design/DesignCatalogue.h"
#include "../design/Renderability.h"
#include "../nodes/Assembly.h"
#include "../nodes/DerivedNodes.h"
#include "../nodes/Model.h"
#include "../nodes/Visitor.h"
#include "../tools/CheckpointManager.h"
#include "../tools/ToolExecutor.h"
#include "../tools/ToolRegistry.h"
#include "../tools/TransactionManager.h"
#include "DesignOrchestrator.h"
#include "KnowledgeStore.h"
#include "SkillLoader.h"

#include <algorithm>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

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

        /// @brief Resource id of the function with a display name in the assembly; 0 when absent
        std::uint64_t findFunctionIdByName(nodes::Assembly const & assembly,
                                           std::string const & displayName)
        {
            for (auto const & [fid, model] : assembly.getFunctions())
            {
                if (model && model->getDisplayName().value_or("") == displayName)
                {
                    return fid;
                }
            }
            return 0;
        }

        /// @brief True when the function's end node exposes a port named `shape`
        bool hasShapePort(nodes::Assembly const & assembly, std::uint64_t functionId)
        {
            for (auto const & [fid, model] : assembly.getFunctions())
            {
                if (fid != functionId || !model)
                {
                    continue;
                }
                auto * endNode = model->getEndNode();
                return endNode != nullptr
                       && endNode->parameter().find("shape") != endNode->parameter().end();
            }
            return false;
        }

        /// @brief Comma-separated list used in prompts and failure messages
        std::string joinNames(std::vector<std::string> const & names)
        {
            std::ostringstream out;
            for (std::size_t i = 0; i < names.size(); ++i)
            {
                if (i > 0)
                {
                    out << ", ";
                }
                out << names[i];
            }
            return out.str();
        }

        /// @brief Id-qualified call name of a component, matching what the snippet has to emit
        std::string qualifiedName(FrozenComponent const & component)
        {
            return component.functionId != 0
                     ? component.functionName + "_" + std::to_string(component.functionId)
                     : component.functionName;
        }
    } // namespace

    std::vector<FrozenComponent>
    collectFrozenComponents(design::DesignGraph const & graph,
                            std::map<std::string, std::string> const & functionNameByNode,
                            Document const * document)
    {
        std::vector<FrozenComponent> components;
        if (functionNameByNode.empty())
        {
            return components;
        }

        std::vector<std::string> nodeIds;
        nodeIds.reserve(functionNameByNode.size());
        for (auto const & [nodeId, functionName] : functionNameByNode)
        {
            nodeIds.push_back(nodeId);
        }
        // A cut must be applied after the solid it modifies, so the order comes from the
        // declared targets rather than from the (arbitrary) freeze order.
        auto const orderedIds = orderNodesForIntegration(graph, nodeIds);

        auto const assembly = document != nullptr ? document->getAssembly() : nullptr;

        for (auto const & nodeId : orderedIds)
        {
            FrozenComponent component;
            component.nodeId = nodeId;
            component.functionName = functionNameByNode.at(nodeId);
            bool compositionFromNode = false;
            if (auto const * node = graph.findNode(nodeId))
            {
                component.functionId = node->primaryFunctionId;
                compositionFromNode =
                  node->composition != design::CompositionMode::Union
                  || node->blendRadiusMm > 0.0
                  || !node->targets.empty();
                if (compositionFromNode)
                {
                    component.composition = design::toString(node->composition);
                    component.blendRadiusMm = node->blendRadiusMm;
                }
            }
            if (component.functionId == 0 && assembly)
            {
                component.functionId = findFunctionIdByName(*assembly, component.functionName);
            }
            if (!compositionFromNode)
            {
                // Fall back to the composition declared by the selected variant's interface.
                if (auto const active = graph.activeConfiguration())
                {
                    if (auto const selected = active->selectedVariants.find(nodeId);
                        selected != active->selectedVariants.end())
                    {
                        if (auto const * variant = graph.findVariant(selected->second))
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
                                component.blendRadiusMm = composition.value("blendRadiusMm", 0.0);
                                break;
                            }
                        }
                    }
                }
            }
            if (assembly && component.functionId != 0)
            {
                component.hasShapePort = hasShapePort(*assembly, component.functionId);
            }
            components.push_back(std::move(component));
        }

        // Declarative boolean Feature nodes (e.g. intersection/difference over two frozen
        // operands) specify how their non-first targets combine in the root function.
        for (auto const & [featId, featNode] : graph.nodes())
        {
            if (featNode.type != design::DesignNodeType::Feature || featNode.targets.size() < 2)
            {
                continue;
            }
            bool const allTargetsFrozen = std::all_of(featNode.targets.begin(),
                                                      featNode.targets.end(),
                                                      [&](std::string const & tid)
                                                      { return functionNameByNode.contains(tid); });
            if (!allTargetsFrozen)
            {
                continue;
            }
            for (std::size_t ti = 1; ti < featNode.targets.size(); ++ti)
            {
                auto const it = std::find_if(components.begin(),
                                             components.end(),
                                             [&](FrozenComponent const & candidate)
                                             { return candidate.nodeId == featNode.targets[ti]; });
                if (it != components.end())
                {
                    it->composition = design::toString(featNode.composition);
                    it->blendRadiusMm = featNode.blendRadiusMm;
                }
            }
        }

        // Cut targets become qualified names so the prompt can state what each cut follows.
        std::map<std::string, std::string> qualifiedByNode;
        for (auto const & component : components)
        {
            qualifiedByNode[component.nodeId] = qualifiedName(component);
        }
        for (auto & component : components)
        {
            auto const * node = graph.findNode(component.nodeId);
            if (node == nullptr)
            {
                continue;
            }
            for (auto const & targetId : node->targets)
            {
                if (auto const hit = qualifiedByNode.find(targetId); hit != qualifiedByNode.end())
                {
                    component.targetNames.push_back(hit->second);
                }
            }
        }
        return components;
    }

    std::string buildIntegrationPrompt(IntegrationRequest const & request,
                                       std::string const & gateFeedback)
    {
        std::ostringstream prompt;
        prompt << "Integrate the frozen components of design '" << request.goal
               << "' into the root function.\n\n";
        prompt << "Root function: '" << request.rootFunctionName << "' (ID: "
               << request.rootFunctionId << "). Rewrite only this function.\n\n";
        prompt << "FROZEN COMPONENTS (existence verified — call each exactly once):\n";
        for (auto const & component : request.components)
        {
            prompt << "- " << qualifiedName(component) << " (ID: " << component.functionId
                   << ", node '" << component.nodeId << "'): " << component.composition;
            if (component.composition == "smooth_union" && component.blendRadiusMm > 0.0)
            {
                prompt << ", blend radius " << component.blendRadiusMm << " mm";
            }
            if (!component.targetNames.empty())
            {
                prompt << " — apply after " << joinNames(component.targetNames);
            }
            if (component.hasShapePort)
            {
                prompt << " — returns (color, shape), so read .shape";
            }
            prompt << "\n";
        }
        prompt << "\nOrder the calls so every cut runs after the solid it targets, and combine "
                  "with the declared modes.\n"
               << "Read the current root body with get_program_snippet, keep the (color, shape) "
                  "output contract,\n"
               << "rewrite it with set_program_snippet, and commit only after "
                  "validate_program_snippet passes.\n"
               << "Call only functions that get_model_summary lists; never emit bare names.\n";
        if (!gateFeedback.empty())
        {
            prompt << "\nThe previous attempt failed the integration gate — fix exactly this:\n"
                   << gateFeedback << "\n";
        }
        return prompt.str();
    }

    std::string gateIntegration(Document & document, IntegrationRequest const & request)
    {
        auto assembly = document.getAssembly();
        if (!assembly)
        {
            return "the target document has no assembly";
        }
        auto const modelIt = assembly->getFunctions().find(
          static_cast<nodes::ResourceId>(request.rootFunctionId));
        if (modelIt == assembly->getFunctions().end() || !modelIt->second)
        {
            return "the root function is missing from the assembly";
        }

        // Every frozen component must be called under a resolved function id in the root body;
        // this catches both omitted components and calls that resolve to nothing.
        std::set<nodes::ResourceId> calledIds;
        nodes::OnTypeVisitor<nodes::FunctionCall> collectCalls([&](nodes::FunctionCall & call)
                                                               {
                                                                   call.resolveFunctionId();
                                                                   if (auto const id = call.getFunctionId();
                                                                       id != 0)
                                                                   {
                                                                       calledIds.insert(id);
                                                                   }
                                                               });
        modelIt->second->visitNodes(collectCalls);

        std::vector<std::string> missing;
        for (auto const & component : request.components)
        {
            if (!calledIds.contains(static_cast<nodes::ResourceId>(component.functionId)))
            {
                missing.push_back(qualifiedName(component));
            }
        }
        if (!missing.empty())
        {
            return "the root function '" + request.rootFunctionName + "' does not call the "
                   "frozen component(s): " + joinNames(missing);
        }

        auto const facts = design::collectRenderabilityFacts(&document);
        if (!facts.isRenderable())
        {
            return "the document stopped rendering after integration:\n" + facts.blockersAsText();
        }
        return {};
    }

    IntegratorRunOutcome DesignOrchestrator::runIntegratorAgent(
      IntegrationRequest const & request,
      std::string const & gateFeedback,
      AgentLimits const & limits,
      io::CancellationToken const & cancellation,
      trace::AgentTraceRecorder * trace,
      ConversationReuse reuseMode)
    {
        IntegratorRunOutcome outcome;
        auto const * factory =
          m_orchestratorProviderFactory ? &m_orchestratorProviderFactory : &m_providerFactory;
        if (!*factory)
        {
            outcome.error = "no AI provider is configured for the integration step";
            return outcome;
        }
        auto provider = (*factory)();
        if (!provider)
        {
            outcome.error = "the AI provider factory returned no provider";
            return outcome;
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
                                      /*captureViewport=*/nullptr,
                                      /*validateModel=*/nullptr,
                                      /*onDocumentModified=*/nullptr,
                                      &skills,
                                      &m_todos,
                                      &knowledge,
                                      /*autoCompleteDesignGraphOnFinish=*/false,
                                      /*maxViewportReviews=*/0};
        ctx.libraryIndex = &m_libraryIndex;

        tools::ToolRegistry registry;
        design::registerDesignTools(registry, ctx, design::DesignToolSurface::Integrator);
        PermissionPolicy policy = m_policy;
        ctx.autonomous = policy.autonomy() == AutonomyLevel::WorkAutonomously;
        tools::ToolExecutor executor(
          registry,
          [&policy](tools::ToolDefinition const & def, nlohmann::json const & args)
          { return policy.evaluateTool(def, args); });
        ContextBuilder contextBuilder;
        contextBuilder.setRole(AgentRole::Integrator);
        contextBuilder.setAvailableSkills(registry, skills);
        if (m_contextPolicy.has_value())
        {
            contextBuilder.setContextPolicy(*m_contextPolicy);
        }

        // Integration reuses the shared run conversation only in the all-runs mode.
        Conversation localConversation;
        Conversation & conversation = selectConversation(reuseMode, localConversation, false);
        conversation.appendUserText(buildIntegrationPrompt(request, gateFeedback));

        AgentEventQueue localEvents;
        AgentEventQueue & events = m_eventQueue != nullptr ? *m_eventQueue : localEvents;
        AgentLoop loop;
        auto const runResult =
          coro::sync_wait(loop.run(conversation,
                                   *provider,
                                   registry,
                                   executor,
                                   contextBuilder,
                                   policy,
                                   events,
                                   limits,
                                   cancellation,
                                   AgentRunOptions{.confirmCallback = m_runHooks.confirmCallback,
                                                   .traceRecorder = trace,
                                                   .runControl = m_runControl,
                                                   .secondaryLimitProbe = m_runHooks.secondaryLimitProbe,
                                                   .steering = m_runHooks.steering,
                                                   .problemSolverProvider = m_runHooks.problemSolverProvider,
                                                   .onStallBlocked = m_runHooks.onStallBlocked,
                                                   .stallReanchorProvider = m_runHooks.stallReanchorProvider}));
        outcome.error = runResult.error;
        outcome.modelTurns = runResult.modelTurns;
        outcome.toolCalls = runResult.toolCalls;
        outcome.usage = runResult.usage;
        return outcome;
    }

    IntegrationOutcome DesignOrchestrator::integrateMainFromFrozen(
      std::map<std::string, std::string> const & functionNameByNode,
      OrchestratorConfig const & config,
      io::CancellationToken const & cancellation,
      trace::AgentTraceRecorder * trace)
    {
        IntegrationOutcome outcome;
        if (!config.composeIntoTargetDocument || m_targetDocument == nullptr
            || functionNameByNode.empty())
        {
            return outcome;
        }

        auto components = collectFrozenComponents(m_graph, functionNameByNode, m_targetDocument);
        // Unresolved components stay out of the request so the phantom name never reaches the
        // model; the wiring of the resolvable ones still integrates. A cut that can only follow
        // dropped targets is dropped too, keeping the composition modes meaningful.
        std::set<std::string> unresolvedNodeIds;
        for (auto const & component : components)
        {
            if (component.functionId == 0)
            {
                unresolvedNodeIds.insert(component.nodeId);
                outcome.unresolvedComponents.push_back(
                  "'" + component.functionName + "' (node " + component.nodeId + ")");
            }
        }
        components.erase(
          std::remove_if(components.begin(),
                         components.end(),
                         [&](FrozenComponent const & component)
                         {
                             auto const * node = m_graph.findNode(component.nodeId);
                             if (node == nullptr || node->targets.empty())
                             {
                                 return component.functionId == 0;
                             }
                             return component.functionId == 0
                                    || std::all_of(node->targets.begin(),
                                                   node->targets.end(),
                                                   [&](std::string const & targetId)
                                                   { return unresolvedNodeIds.contains(targetId); });
                         }),
          components.end());
        if (components.empty())
        {
            outcome.error = "the target document has no function for the frozen component(s): "
                            + joinNames(outcome.unresolvedComponents);
            return outcome;
        }

        // Rebuild the cut target references only from the components that stay in the request.
        std::map<std::string, std::string> qualifiedByNode;
        for (auto const & component : components)
        {
            qualifiedByNode[component.nodeId] = qualifiedName(component);
        }
        for (auto & component : components)
        {
            auto const * node = m_graph.findNode(component.nodeId);
            if (node == nullptr)
            {
                continue;
            }
            component.targetNames.clear();
            for (auto const & targetId : node->targets)
            {
                if (unresolvedNodeIds.contains(targetId))
                {
                    continue;
                }
                auto const hit = qualifiedByNode.find(targetId);
                component.targetNames.push_back(hit != qualifiedByNode.end() ? hit->second
                                                                             : targetId);
            }
        }

        IntegrationRequest request;
        request.goal = m_graph.goal();
        request.components = std::move(components);
        // The render root is the main function that matters; fall back to the conventional names.
        auto const facts = design::collectRenderabilityFacts(m_targetDocument);
        request.rootFunctionId = facts.rootFunctionId;
        request.rootFunctionName = facts.rootFunctionName;
        auto assembly = m_targetDocument->getAssembly();
        if (request.rootFunctionId == 0 && assembly)
        {
            for (auto const & [fid, model] : assembly->getFunctions())
            {
                auto const displayName =
                  model != nullptr ? model->getDisplayName().value_or("") : std::string{};
                if (displayName == "main" || displayName == "main_3" || fid == 3)
                {
                    request.rootFunctionId = fid;
                    request.rootFunctionName = displayName.empty() ? "main" : displayName;
                    break;
                }
            }
        }
        if (request.rootFunctionId == 0)
        {
            outcome.error = "the target document has no root function";
            return outcome;
        }

        std::string gateFeedback;
        std::string lastFailure = "the integrator produced no verifiable main function";
        std::size_t const maxAttempts = 1 + config.maxIntegrationRetries;
        for (std::size_t attempt = 0; attempt < maxAttempts; ++attempt)
        {
            auto run =
              runIntegratorAgent(request,
                                 gateFeedback,
                                 config.integratorLimits,
                                 cancellation,
                                 trace,
                                 config.conversationReuse);
            outcome.steps += 1;
            if (attempt > 0)
            {
                outcome.retries += 1;
            }
            outcome.modelTurns += run.modelTurns;
            outcome.toolCalls += run.toolCalls;
            accumulateUsage(outcome.usage, run.usage);

            if (!run.error.empty())
            {
                lastFailure = "the integrator run failed: " + run.error;
                gateFeedback = lastFailure;
                continue;
            }
            auto const gateError = gateIntegration(*m_targetDocument, request);
            if (gateError.empty())
            {
                return outcome;
            }
            outcome.gateFailures += 1;
            lastFailure = gateError;
            gateFeedback = "The integration gate rejected the current main function: " + gateError
                           + "\nFix the root function and commit again.";
        }
        outcome.error = lastFailure;
        return outcome;
    }
} // namespace gladius::agent