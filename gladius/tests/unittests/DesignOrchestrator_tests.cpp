#include "Document.h"
#include "EventLogger.h"
#include "ExpressionParser.h"
#include "ExpressionToGraphConverter.h"
#include "ProgramSnippetApplier.h"
#include "agent/DesignOrchestrator.h"
#include "design/DesignCatalogue.h"
#include "design/DesignGraph.h"
#include "design/DesignTools.h"
#include "design/ComponentValidation.h"
#include "design/DesignDomain.h"
#include "design/DesignToolsInternal.h"
#include "design/MainComposition.h"
#include "design/TemplateSeed.h"
#include "design/TodoStore.h"
#include "io/CancellationToken.h"
#include "nodes/Assembly.h"
#include "tools/CheckpointManager.h"
#include "tools/ToolExecutor.h"
#include "tools/ToolRegistry.h"
#include "tools/TransactionManager.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace gladius::agent::tests
{
    namespace
    {
        LeafExecutionOutcome makePassingOutcome(std::string const & nodeId,
                                                std::string const & fnName = "")
        {
            LeafExecutionOutcome outcome;
            outcome.loopCompleted = true;
            outcome.modelTurns = 2;
            outcome.usage.inputTokens = 100;
            outcome.usage.outputTokens = 40;
            outcome.hasReport = true;
            outcome.report.nodeId = nodeId;
            outcome.report.satisfied = {"envelope", "interfaces"};
            outcome.componentValidation.passed = true;
            outcome.componentValidation.flatNodeCount = 12;
            outcome.importedFunctionName = fnName;
            return outcome;
        }

        /// @brief Concatenated text parts of one conversation message
        std::string messageText(Message const & message)
        {
            std::string text;
            for (auto const & part : message.parts)
            {
                if (auto const * content = std::get_if<TextContent>(&part))
                {
                    text += content->text;
                }
            }
            return text;
        }

        /// @brief The integration prompt as the provider sees it (carries the component list)
        std::string integratorPromptText(CompletionRequest const & request)
        {
            for (auto const & message : request.messages)
            {
                auto const text = messageText(message);
                if (text.find("FROZEN COMPONENTS") != std::string::npos)
                {
                    return text;
                }
            }
            return {};
        }

        /// @brief Resource id of the root function stated in the integration prompt
        std::uint64_t rootFunctionIdFromPrompt(std::string const & promptText)
        {
            auto const marker = promptText.find("Root function: '");
            if (marker == std::string::npos)
            {
                return 0;
            }
            auto const idMarker = promptText.find("(ID: ", marker);
            if (idMarker == std::string::npos)
            {
                return 0;
            }
            return std::strtoull(promptText.c_str() + idMarker + 5, nullptr, 10);
        }

        /// @brief Qualified call names (like `leaf_first_100`) listed as frozen components
        std::vector<std::string> frozenNamesFromPrompt(std::string const & promptText)
        {
            std::vector<std::string> names;
            std::istringstream lines{promptText};
            std::string line;
            while (std::getline(lines, line))
            {
                // Component lines look like "- leaf_first_100 (ID: 100, node 'first'): union"
                if (line.rfind("- ", 0) != 0)
                {
                    continue;
                }
                auto const paren = line.find(" (ID: ");
                if (paren != std::string::npos && paren > 2)
                {
                    names.push_back(line.substr(2, paren - 2));
                }
            }
            return names;
        }

        /// @brief Root snippet wiring the qualified calls into main, mirroring the deterministic
        ///        composition it replaces (union of plain float-returning leaves)
        std::string mainSnippetWiring(std::uint64_t rootId,
                                      std::vector<std::string> const & qualifiedNames)
        {
            std::ostringstream snippet;
            snippet << "// Function: main (ID: " << rootId << ") [root]\n";
            snippet << "(vec3 color, float shape) main_" << rootId << "(vec3 pos) {\n";
            snippet << "    color = vec3(0.5, 0.5, 0.5);\n";
            for (std::size_t i = 0; i < qualifiedNames.size(); ++i)
            {
                snippet << "    float d" << i << " = " << qualifiedNames[i] << "(pos);\n";
            }
            snippet << "    float combined = d0;\n";
            for (std::size_t i = 1; i < qualifiedNames.size(); ++i)
            {
                snippet << "    combined = min(combined, d" << i << ");\n";
            }
            snippet << "    shape = combined;\n}\n";
            return snippet.str();
        }

        /**
         * @brief Mock integrator provider: wires whatever the integration prompt lists
         * @details Each orchestrator integration attempt gets a fresh provider instance, so the
         *        turn counter below restarts per attempt: turn 1 emits the set_program_snippet
         *        tool call, turn 2 ends the run with plain text. With `omitOnFirstAttempt` the
         *        first attempt of a multi-component step drops the last listed component so the
         *        deterministic gate rejects it; a retry prompt carries the gate feedback and is
         *        wired completely.
         */
        class MockIntegratorProvider final : public IAiProvider
        {
          public:
            MockIntegratorProvider(std::vector<CompletionRequest> * capturedRequests,
                                   bool omitOnFirstAttempt = false)
              : m_capturedRequests(capturedRequests)
              , m_omitOnFirstAttempt(omitOnFirstAttempt)
            {
            }

            std::string name() const override
            {
                return "mock_integrator";
            }

            coro::task<CompletionResponse> complete(CompletionRequest const & request,
                                                    TextDeltaCallback onDelta,
                                                    io::CancellationToken const & /*cancellation*/) override
            {
                m_capturedRequests->push_back(request);
                ++m_turn;
                CompletionResponse resp;
                if (m_turn == 1)
                {
                    auto const prompt = integratorPromptText(request);
                    auto names = frozenNamesFromPrompt(prompt);
                    auto const isRetry =
                      prompt.find("The previous attempt failed the integration gate")
                      != std::string::npos;
                    if (m_omitOnFirstAttempt && !isRetry && names.size() >= 2)
                    {
                        names.pop_back();
                    }
                    resp = CompletionResponse{
                      "Wiring the frozen components.",
                      {ToolCall{"w1",
                                "set_program_snippet",
                                {{"snippet",
                                  mainSnippetWiring(rootFunctionIdFromPrompt(prompt), names)}}}},
                      "tool_calls",
                      true,
                      ""};
                }
                else
                {
                    resp = CompletionResponse{"Integrated all frozen components.", {}, "stop", true, ""};
                }
                if (onDelta && !resp.text.empty())
                {
                    onDelta(resp.text);
                }
                co_return resp;
            }

          private:
            std::vector<CompletionRequest> * m_capturedRequests;
            bool m_omitOnFirstAttempt = false;
            std::size_t m_turn = 0;
        };

        /// @brief Leaf provider that records every request it serves and answers plainly
        class RecordingLeafProvider final : public IAiProvider
        {
          public:
            explicit RecordingLeafProvider(std::vector<CompletionRequest> * capturedRequests)
              : m_capturedRequests(capturedRequests)
            {
            }

            std::string name() const override
            {
                return "recording_leaf";
            }

            coro::task<CompletionResponse> complete(CompletionRequest const & request,
                                                    TextDeltaCallback onDelta,
                                                    io::CancellationToken const & /*cancellation*/) override
            {
                m_capturedRequests->push_back(request);
                co_return CompletionResponse{"Done", {}, "stop", true, ""};
            }

          private:
            std::vector<CompletionRequest> * m_capturedRequests;
        };

        /// @brief Concatenated text of all messages of one request; detects carry-over history
        std::string allRequestText(CompletionRequest const & request)
        {
            std::string text;
            for (auto const & message : request.messages)
            {
                text += messageText(message);
            }
            return text;
        }

        /// @brief Runs two components through the real AgentLoop leaf path and returns the
        ///        requests the recording provider saw
        /// @details Shared mode appends both runs into the orchestrator's conversation, so one
        ///          request must carry the first node's prompt next to the second's; fresh mode
        ///          keeps every request inside a single run.
        std::vector<CompletionRequest> runTwoComponentsWithReuse(ConversationReuse reuse)
        {
            auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
            Document targetDoc(logger);
            (void) design::seedVolumetricTemplate(&targetDoc);
            design::DesignGraph graph;
            design::TodoStore todos;
            auto const firstId = graph.addNode(design::DesignNodeType::Component, "First");
            auto const secondId = graph.addNode(design::DesignNodeType::Component, "Second");

            std::vector<CompletionRequest> capturedRequests;
            DesignOrchestrator orchestrator(graph, todos, &targetDoc);
            orchestrator.setUserRequest("Design a bracket");
            orchestrator.setProviderFactory(
              [&capturedRequests]() -> std::unique_ptr<IAiProvider>
              { return std::make_unique<RecordingLeafProvider>(&capturedRequests); });

            OrchestratorConfig cfg;
            cfg.conversationReuse = reuse;
            cfg.runProductOwnerReview = false;
            io::CancellationToken cancellation;
            (void) orchestrator.run(
              {ComponentTask{.nodeId = firstId}, ComponentTask{.nodeId = secondId}}, cfg, cancellation);
            return capturedRequests;
        }
    } // namespace

    TEST(DesignOrchestrator_Dependencies, DispatchesInDependencyOrderAndFreezes)
    {
        design::DesignGraph graph;
        design::TodoStore todos;
        auto const tyreId = graph.addNode(design::DesignNodeType::Component, "Tyre");
        auto const rimId = graph.addNode(design::DesignNodeType::Component, "Rim");

        DesignOrchestrator orchestrator(graph, todos, nullptr);
        orchestrator.setLeafRunner(
          [](ComponentTask const & task,
             std::size_t,
             std::string const &,
             design::DesignGraph &,
             design::TodoStore &,
             io::CancellationToken const &)
          { return makePassingOutcome(task.nodeId); });

        // Schedule Rim before Tyre even though Rim depends on Tyre.
        std::vector<ComponentTask> const tasks{
          ComponentTask{.nodeId = rimId, .dependsOn = {tyreId}},
          ComponentTask{.nodeId = tyreId, .dependsOn = {}}};

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = false;
        io::CancellationToken cancellation;

        auto const result = orchestrator.run(tasks, cfg, cancellation);

        ASSERT_TRUE(result.completed) << result.error;
        ASSERT_EQ(result.executionOrder.size(), 2u);
        EXPECT_EQ(result.executionOrder[0], tyreId);
        EXPECT_EQ(result.executionOrder[1], rimId);
        EXPECT_TRUE(graph.isNodeFrozen(tyreId));
        EXPECT_TRUE(graph.isNodeFrozen(rimId));
        EXPECT_EQ(result.subAgentRuns, 2u);
        EXPECT_EQ(result.redesigns, 0u);
        EXPECT_EQ(result.perRoleTurns.at("component"), 4u);
    }

    TEST(DesignOrchestrator_MissingReport, EscalatesAfterRedesignBudget)
    {
        design::DesignGraph graph;
        design::TodoStore todos;
        auto const tyreId = graph.addNode(design::DesignNodeType::Component, "Tyre");

        DesignOrchestrator orchestrator(graph, todos, nullptr);
        orchestrator.setLeafRunner(
          [](ComponentTask const &,
             std::size_t,
             std::string const &,
             design::DesignGraph &,
             design::TodoStore &,
             io::CancellationToken const &)
          {
              LeafExecutionOutcome outcome;
              outcome.loopCompleted = true;
              outcome.hasReport = false; // Missing report_component => treated as failure
              return outcome;
          });

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = false;
        cfg.maxRedesignsPerNode = 2;
        io::CancellationToken cancellation;

        auto const result =
          orchestrator.run({ComponentTask{.nodeId = tyreId}}, cfg, cancellation);

        EXPECT_FALSE(result.completed);
        EXPECT_FALSE(result.error.empty());
        EXPECT_EQ(result.error.rfind("Design stalled:", 0), 0u) << result.error;
        EXPECT_GT(result.subAgentRuns, 0u);
        EXPECT_FALSE(graph.isNodeFrozen(tyreId));
    }

    TEST(DesignOrchestrator_StalledLeaf, EscalatesToTheOrchestratorInsteadOfAborting)
    {
        design::DesignGraph graph;
        design::TodoStore todos;
        auto const tyreId = graph.addNode(design::DesignNodeType::Component, "Tyre");

        DesignOrchestrator orchestrator(graph, todos, nullptr);
        std::size_t leafRuns = 0;
        std::vector<std::string> feedback;
        orchestrator.setLeafRunner(
          [&leafRuns, &feedback](ComponentTask const &,
                                 std::size_t,
                                 std::string const & retryFeedback,
                                 design::DesignGraph &,
                                 design::TodoStore &,
                                 io::CancellationToken const &)
          {
              ++leafRuns;
              feedback.push_back(retryFeedback);
              LeafExecutionOutcome outcome;
              outcome.loopCompleted = true;
              outcome.stallBlocked = true; // The leaf's detector blocked its todo
              outcome.hasReport = false;
              return outcome;
          });

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = false;
        cfg.maxRedesignsPerNode = 3;
        io::CancellationToken cancellation;

        auto const result =
          orchestrator.run({ComponentTask{.nodeId = tyreId}}, cfg, cancellation);

        EXPECT_FALSE(result.completed);
        EXPECT_EQ(result.error.rfind("Design stalled:", 0), 0u) << result.error;
        // The stall is a failed attempt, not an abort: the node is retried through the
        // redesign budget like any other review failure.
        EXPECT_EQ(leafRuns, 4u);
        ASSERT_GE(feedback.size(), 2u);
        EXPECT_NE(feedback[1].find("stall detector"), std::string::npos) << feedback[1];
        EXPECT_FALSE(graph.isNodeFrozen(tyreId));
    }

    TEST(DesignOrchestrator_RetrySuccess, RedesignedLeafPassesAndFreezes)
    {
        design::DesignGraph graph;
        design::TodoStore todos;
        auto const tyreId = graph.addNode(design::DesignNodeType::Component, "Tyre");

        DesignOrchestrator orchestrator(graph, todos, nullptr);
        orchestrator.setLeafRunner(
          [](ComponentTask const & task,
             std::size_t attempt,
             std::string const & feedback,
             design::DesignGraph &,
             design::TodoStore &,
             io::CancellationToken const &)
          {
              if (attempt == 0)
              {
                  LeafExecutionOutcome bad;
                  bad.hasReport = true;
                  bad.report.nodeId = task.nodeId;
                  bad.report.unsatisfied = {"wall thickness < 1mm"};
                  return bad;
              }
              EXPECT_FALSE(feedback.empty());
              return makePassingOutcome(task.nodeId);
          });

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = false;
        io::CancellationToken cancellation;

        auto const result =
          orchestrator.run({ComponentTask{.nodeId = tyreId}}, cfg, cancellation);

        ASSERT_TRUE(result.completed) << result.error;
        EXPECT_EQ(result.redesigns, 1u);
        EXPECT_EQ(result.subAgentRuns, 2u);
        EXPECT_TRUE(graph.isNodeFrozen(tyreId));
    }

    TEST(DesignOrchestrator_InterfaceGate, DeclaredInterfacesWithoutConfiguration_FailClosed)
    {
        design::DesignGraph graph;
        design::TodoStore todos;
        auto const nodeId = graph.addNode(design::DesignNodeType::Component, "Wheel");
        auto const variantId = graph.createVariant(nodeId, "Ring", "Wheel ring");
        ASSERT_TRUE(graph.defineInterface(
          variantId, {"if_mount", "mount", "axle", {{"diameterMm", 5.0}}}));

        DesignOrchestrator orchestrator(graph, todos, nullptr);
        orchestrator.setLeafRunner(
          [](ComponentTask const & task,
             std::size_t,
             std::string const &,
             design::DesignGraph &,
             design::TodoStore &,
             io::CancellationToken const &)
          { return makePassingOutcome(task.nodeId); });

        OrchestratorConfig config;
        config.composeIntoTargetDocument = false;
        config.maxRedesignsPerNode = 0;
        io::CancellationToken cancellation;

        auto const result = orchestrator.run({ComponentTask{.nodeId = nodeId}}, config, cancellation);

        EXPECT_FALSE(result.completed);
        ASSERT_TRUE(result.verdicts.contains(nodeId));
        EXPECT_NE(result.verdicts.at(nodeId).reason.find(
                    "declares interfaces but has no active configuration"),
                  std::string::npos)
          << result.error;
        EXPECT_FALSE(graph.isNodeFrozen(nodeId));
    }

    TEST(DesignOrchestrator_RequirementRevision, UnfreezesAffectedNodeAndDependents)
    {
        design::DesignGraph graph;
        design::TodoStore todos;
        auto const reqId = graph.addRequirement("Outer diameter 40 mm", "dimensional", true);
        auto const tyreId =
          graph.addNode(design::DesignNodeType::Component, "Tyre", "", {reqId});
        auto const rimId = graph.addNode(design::DesignNodeType::Component, "Rim");
        graph.freezeNode(tyreId);
        graph.freezeNode(rimId);

        std::vector<ComponentTask> const tasks{
          ComponentTask{.nodeId = tyreId},
          ComponentTask{.nodeId = rimId, .dependsOn = {tyreId}}};
        std::vector<std::string> pending;
        std::map<std::string, bool> frozen{{tyreId, true}, {rimId, true}};

        DesignOrchestrator orchestrator(graph, todos, nullptr);
        orchestrator.reviseRequirementAndRequeue(
          reqId, "Outer diameter 44 mm", tasks, pending, frozen);

        EXPECT_FALSE(graph.isNodeFrozen(tyreId));
        EXPECT_FALSE(graph.isNodeFrozen(rimId));
        EXPECT_FALSE(frozen[tyreId]);
        EXPECT_FALSE(frozen[rimId]);
        EXPECT_EQ(pending.size(), 2u);
        EXPECT_TRUE(graph.hasPendingRequirementChanges());
    }

    TEST(MainComposition_MultipleComponents, ComposesUnionIntoRoot)
    {
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        auto const seed = design::seedVolumetricTemplate(&targetDoc);
        ASSERT_TRUE(seed.success) << seed.error;
        ASSERT_NE(targetDoc.getAssembly(), nullptr);

        ExpressionParser parser;
        auto const applied = ProgramSnippetApplier::apply(
          "// Function: leaf_a (ID: 100)\n"
          "float leaf_a_100(vec3 pos) {\n"
          "  return length(pos) - 5.0;\n"
          "}\n"
          "// Function: leaf_b (ID: 101)\n"
          "float leaf_b_101(vec3 pos) {\n"
          "  return length(pos - vec3(6, 0, 0)) - 3.0;\n"
          "}\n",
          *targetDoc.getAssembly(),
          parser);
        ASSERT_TRUE(applied.failed.empty()) << applied.failed.front().message;

        std::string err;
        ASSERT_TRUE(design::composeMain3Union(targetDoc, {"leaf_a", "leaf_b"}, err)) << err;
        auto const facts = design::collectRenderabilityFacts(&targetDoc);
        EXPECT_TRUE(facts.isRenderable()) << facts.blockersAsText();

        auto const snippet = ExpressionToGraphConverter::convertProgramToSnippet(*targetDoc.getAssembly());
        EXPECT_NE(snippet.find("leaf_a_100"), std::string::npos);
        EXPECT_NE(snippet.find("leaf_b_101"), std::string::npos);
    }

    TEST(DesignDomain_HalfExtent, EnvelopeLargerThanNominalDomain_IsAccepted)
    {
        // Arrange: a variant interface declaring a 123 mm envelope
        design::DesignGraph graph;
        auto const nodeId = graph.addNode(design::DesignNodeType::Component, "Gyroid Box");
        std::string const variantId =
          graph.createVariant(nodeId, "Detailed", "one solution");
        design::Interface iface;
        iface.id = "iface_1";
        iface.name = "clip";
        iface.kind = "boolean_intersection";
        iface.specification = {{"boxEnvelopeMm", {20, 123, 25}}};
        ASSERT_TRUE(graph.defineInterface(variantId, iface));
        auto const configId =
          graph.createConfiguration("Default", {{nodeId, variantId}});
        ASSERT_FALSE(configId.empty());
        ASSERT_TRUE(graph.activateConfiguration(configId));

        // Act
        double const halfExtent = design::designDomainHalfExtent(graph);

        // Assert: at least the 123 mm envelope's half extent plus margin
        EXPECT_GE(halfExtent, 61.5);
        EXPECT_LE(halfExtent, design::kMaxDesignDomainHalfExtentMm);
    }

    TEST(DesignDomain_HalfExtent, DimensionsMmOnlySpecification_IsRecognised)
    {
        // Arrange: an interface that only declares its part size as dimensionsMm
        design::DesignGraph graph;
        auto const nodeId = graph.addNode(design::DesignNodeType::Component, "Bracket");
        std::string const variantId = graph.createVariant(nodeId, "Detailed", "one solution");
        design::Interface iface;
        iface.id = "iface_1";
        iface.name = "mount";
        iface.kind = "boolean_intersection";
        iface.specification = {{"dimensionsMm", {500, 40, 25}}};
        ASSERT_TRUE(graph.defineInterface(variantId, iface));
        auto const configId = graph.createConfiguration("Default", {{nodeId, variantId}});
        ASSERT_FALSE(configId.empty());
        ASSERT_TRUE(graph.activateConfiguration(configId));

        // Act
        double const halfExtent = design::designDomainHalfExtent(graph);

        // Assert: the 500 mm dimension drives the domain instead of the 200 mm default
        EXPECT_GE(halfExtent, 300.0);
        EXPECT_LE(halfExtent, design::kMaxDesignDomainHalfExtentMm);
    }

    TEST(ComponentNamespace, SlugOnly_IsStableAndCollisionSuffixed)
    {
        // Arrange: two components with the same name and one with a distinct name
        design::DesignGraph graph;
        auto const first = graph.addNode(design::DesignNodeType::Component, "Outer Block");
        auto const second = graph.addNode(design::DesignNodeType::Component, "Outer Block");
        auto const third = graph.addNode(design::DesignNodeType::Component, "Bracket");
        ASSERT_TRUE(graph.setNodeFunctionIdentity(first, "outer_block", 0, {}));

        // Act & Assert: no graph index in the name, collisions get a numeric suffix
        EXPECT_EQ(design::detail::componentNamespace(graph, first, "Outer Block"),
                  "outer_block");
        EXPECT_EQ(design::detail::componentNamespace(graph, second, "Outer Block"),
                  "outer_block_2");
        EXPECT_EQ(design::detail::componentNamespace(graph, third, "Bracket"), "bracket");
    }

    TEST(ComponentScope_ForeignDefinition, IsRejectedBySnippetTool)
    {
        // Arrange: a leaf that owns the `node_1_leaf` namespace
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        design::DesignGraph graph;
        design::DesignCatalogue catalogue;
        design::TodoStore todos;
        tools::TransactionManager tx;
        tools::CheckpointManager checkpoints;
        design::DesignToolContext ctx{graph,
                                      catalogue,
                                      tx,
                                      checkpoints,
                                      &targetDoc,
                                      nullptr,
                                      {},
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      &todos,
                                      nullptr,
                                      false,
                                      0};
        design::ComponentScope scope;
        scope.nodeId = "node_1";
        scope.namespacePrefix = "node_1_leaf";
        ctx.componentScope = scope;
        tools::ToolRegistry registry;
        design::registerDesignTools(registry, ctx, design::DesignToolSurface::Component);
        auto const tool = registry.getTool("set_program_snippet");
        ASSERT_NE(tool, nullptr);

        // Act: a foreign name is refused
        auto const foreign = coro::sync_wait(tool->execute(
          {{"snippet", "// Function: someone_else (ID: 200)\nfloat someone_else_200(vec3 pos) {\n  return length(pos) - 1.0;\n}\n"}},
          io::CancellationToken{}));

        // Assert
        EXPECT_FALSE(foreign.value("success", true));
        EXPECT_NE(foreign.value("error", std::string{}).find("namespace"), std::string::npos);

        // Act: a namespaced name is accepted
        auto const own = coro::sync_wait(tool->execute(
          {{"snippet", "// Function: node_1_leaf_shape (ID: 201)\nfloat node_1_leaf_shape_201(vec3 pos) {\n  return length(pos) - 1.0;\n}\n"}},
          io::CancellationToken{}));
        EXPECT_TRUE(own.value("success", false)) << own.dump();
    }

    TEST(ComponentScope_MainDefinition, IsRejectedBySnippetTool)
    {
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        design::DesignGraph graph;
        design::DesignCatalogue catalogue;
        design::TodoStore todos;
        tools::TransactionManager tx;
        tools::CheckpointManager checkpoints;
        design::DesignToolContext ctx{graph,
                                      catalogue,
                                      tx,
                                      checkpoints,
                                      &targetDoc,
                                      nullptr,
                                      {},
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      &todos,
                                      nullptr,
                                      false,
                                      0};
        design::ComponentScope scope;
        scope.nodeId = "node_1";
        scope.namespacePrefix = "node_1_leaf";
        ctx.componentScope = scope;
        tools::ToolRegistry registry;
        design::registerDesignTools(registry, ctx, design::DesignToolSurface::Component);
        auto const tool = registry.getTool("set_program_snippet");
        ASSERT_NE(tool, nullptr);

        auto const result = coro::sync_wait(tool->execute(
          {{"snippet", "// Function: main (ID: 3) [root]\n(vec3 color, float shape) main_3(vec3 pos) {\n  color = vec3(0.5);\n  shape = length(pos) - 1.0;\n}\n"}},
          io::CancellationToken{}));

        EXPECT_FALSE(result.value("success", true));
        EXPECT_NE(result.value("error", std::string{}).find("main"), std::string::npos);
    }

    TEST(AutoQualifyCalls, UnqualifiedCall_IsRewrittenToIdQualifiedForm)
    {
        std::string const snippet =
          "// Function: wrapper (ID: 5)\nfloat wrapper_5(vec3 pos) {\n  return helper(pos);\n}\n";
        std::vector<std::string> const messages = {
          "Call to 'helper' must be qualified as 'helper_60' (function ID 60)."};

        std::string const fixed = design::detail::autoQualifyCalls(snippet, messages);

        EXPECT_NE(fixed.find("helper_60(pos)"), std::string::npos);
        EXPECT_EQ(fixed.find("helper(pos)"), std::string::npos);
    }

    TEST(NormalizeScopedSnippet, ReusesExistingIdAndAvoidsForeignId)
    {
        // Arrange: a document with an existing namespaced function and a template function
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        ExpressionParser parser;
        auto const applied = ProgramSnippetApplier::apply(
          "// Function: node_1_leaf_body (ID: 220)\n"
          "float node_1_leaf_body_220(vec3 pos) {\n  return length(pos) - 3.0;\n}\n",
          *targetDoc.getAssembly(),
          parser);
        ASSERT_TRUE(applied.failed.empty()) << applied.failed.front().message;

        design::DesignGraph graph;
        design::DesignCatalogue catalogue;
        design::TodoStore todos;
        tools::TransactionManager tx;
        tools::CheckpointManager checkpoints;
        design::DesignToolContext ctx{graph,
                                      catalogue,
                                      tx,
                                      checkpoints,
                                      &targetDoc,
                                      nullptr,
                                      {},
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      &todos,
                                      nullptr,
                                      false,
                                      0};
        design::ComponentScope scope;
        scope.nodeId = "node_1";
        scope.namespacePrefix = "node_1_leaf";
        ctx.componentScope = scope;

        // Act 1: a retry names the same function under a fresh id -> the existing id is reused
        std::string const retried =
          design::detail::normalizeScopedSnippet(ctx,
                                                 "// Function: node_1_leaf_body (ID: 999)\n"
                                                 "float node_1_leaf_body_999(vec3 pos) {\n"
                                                 "  return length(pos) - 4.0;\n}\n");
        EXPECT_NE(retried.find("node_1_leaf_body (ID: 220)"), std::string::npos);
        EXPECT_NE(retried.find("node_1_leaf_body_220(vec3 pos)"), std::string::npos);

        // Act 2: a guessed id that belongs to a template function is remapped, never clobbered
        std::string const foreign =
          design::detail::normalizeScopedSnippet(ctx,
                                                 "// Function: node_1_leaf_studs (ID: 4)\n"
                                                 "float node_1_leaf_studs_4(vec3 pos) {\n"
                                                 "  return length(pos) - 1.0;\n}\n");
        EXPECT_EQ(foreign.find("node_1_leaf_studs (ID: 4)"), std::string::npos);
        EXPECT_NE(foreign.find("node_1_leaf_studs (ID: "), std::string::npos);

        // Act 3: even a free guessed id is replaced by the next monotonic id, never reused
        std::string const freeGuess =
          design::detail::normalizeScopedSnippet(ctx,
                                                 "// Function: node_1_leaf_trim (ID: 500)\n"
                                                 "float node_1_leaf_trim_500(vec3 pos) {\n"
                                                 "  return length(pos) - 2.0;\n}\n");
        EXPECT_EQ(freeGuess.find("node_1_leaf_trim (ID: 500)"), std::string::npos);
        EXPECT_NE(freeGuess.find("node_1_leaf_trim (ID: 222)"), std::string::npos)
          << freeGuess;
    }

    TEST(NormalizeScopedSnippet, DuplicateHeadersAndStaleCalls_AllPointAtSurvivingId)
    {
        // Arrange: one existing namespaced function
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        ExpressionParser parser;
        auto const applied = ProgramSnippetApplier::apply(
          "// Function: node_1_leaf_body (ID: 220)\n"
          "float node_1_leaf_body_220(vec3 pos) {\n  return length(pos) - 3.0;\n}\n",
          *targetDoc.getAssembly(),
          parser);
        ASSERT_TRUE(applied.failed.empty()) << applied.failed.front().message;

        design::DesignGraph graph;
        design::DesignCatalogue catalogue;
        design::TodoStore todos;
        tools::TransactionManager tx;
        tools::CheckpointManager checkpoints;
        design::DesignToolContext ctx{graph,
                                      catalogue,
                                      tx,
                                      checkpoints,
                                      &targetDoc,
                                      nullptr,
                                      {},
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      &todos,
                                      nullptr,
                                      false,
                                      0};
        design::ComponentScope scope;
        scope.nodeId = "node_1";
        scope.namespacePrefix = "node_1_leaf";
        ctx.componentScope = scope;

        // Act: the snippet defines the same name twice under guessed ids and calls a stale one
        std::string const normalized = design::detail::normalizeScopedSnippet(
          ctx,
          "// Function: node_1_leaf_body (ID: 300)\n"
          "float node_1_leaf_body_300(vec3 pos) {\n  return node_1_leaf_body_999(pos);\n}\n"
          "// Function: node_1_leaf_body (ID: 301)\n"
          "float node_1_leaf_body_301(vec3 pos) {\n  return length(pos) - 2.0;\n}\n");

        // Assert: every header and call now names the one surviving function
        EXPECT_EQ(normalized.find("_300"), std::string::npos) << normalized;
        EXPECT_EQ(normalized.find("_301"), std::string::npos) << normalized;
        EXPECT_EQ(normalized.find("_999"), std::string::npos) << normalized;
        EXPECT_NE(normalized.find("node_1_leaf_body_220(vec3 pos)"), std::string::npos);
        EXPECT_NE(normalized.find("node_1_leaf_body_220(pos)"), std::string::npos);
    }

    TEST(PreviewRestore, RootFunctionRoundTrips)
    {
        // Arrange
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        ExpressionParser parser;
        auto const applied = ProgramSnippetApplier::apply(
          "// Function: node_1_leaf_shape (ID: 210)\n"
          "float node_1_leaf_shape_210(vec3 pos) {\n  return length(pos) - 4.0;\n}\n",
          *targetDoc.getAssembly(),
          parser);
        ASSERT_TRUE(applied.failed.empty()) << applied.failed.front().message;

        design::DesignGraph graph;
        design::DesignCatalogue catalogue;
        design::TodoStore todos;
        tools::TransactionManager tx;
        tools::CheckpointManager checkpoints;
        design::DesignToolContext ctx{graph,
                                      catalogue,
                                      tx,
                                      checkpoints,
                                      &targetDoc,
                                      nullptr,
                                      {},
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      &todos,
                                      nullptr,
                                      false,
                                      0};
        tools::ToolRegistry registry;
        design::registerDesignTools(registry, ctx, design::DesignToolSurface::Component);
        auto const preview = registry.getTool("preview_component");
        auto const restore = registry.getTool("restore_main");
        ASSERT_NE(preview, nullptr);
        ASSERT_NE(restore, nullptr);
        std::string const before =
          ExpressionToGraphConverter::convertProgramToSnippet(*targetDoc.getAssembly());

        // Act
        auto const previewResult = coro::sync_wait(
          preview->execute({{"function", "node_1_leaf_shape"}}, io::CancellationToken{}));

        // Assert: the root renders the previewed function
        EXPECT_TRUE(previewResult.value("success", false)) << previewResult.dump();
        auto const during =
          ExpressionToGraphConverter::convertProgramToSnippet(*targetDoc.getAssembly());
        EXPECT_NE(during.find("node_1_leaf_shape_210"), std::string::npos);

        // Act
        auto const restoreResult =
          coro::sync_wait(restore->execute(nlohmann::json::object(), io::CancellationToken{}));

        // Assert: the root is byte-identical to before the preview
        EXPECT_TRUE(restoreResult.value("success", false)) << restoreResult.dump();
        std::string const after =
          ExpressionToGraphConverter::convertProgramToSnippet(*targetDoc.getAssembly());
        EXPECT_EQ(after, before);
    }

    TEST(PreviewScope, LeavesScope_WhenValidationThrows_RestoresRoot)
    {
        // Arrange: same document and context as PreviewRestore.RootFunctionRoundTrips
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        ExpressionParser parser;
        auto const applied = ProgramSnippetApplier::apply(
          "// Function: node_1_leaf_shape (ID: 210)\n"
          "float node_1_leaf_shape_210(vec3 pos) {\n  return length(pos) - 4.0;\n}\n",
          *targetDoc.getAssembly(),
          parser);
        ASSERT_TRUE(applied.failed.empty()) << applied.failed.front().message;

        design::DesignGraph graph;
        design::DesignCatalogue catalogue;
        design::TodoStore todos;
        tools::TransactionManager tx;
        tools::CheckpointManager checkpoints;
        design::DesignToolContext ctx{graph,
                                      catalogue,
                                      tx,
                                      checkpoints,
                                      &targetDoc,
                                      nullptr,
                                      {},
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      &todos,
                                      nullptr,
                                      false,
                                      0};
        std::string const before =
          ExpressionToGraphConverter::convertProgramToSnippet(*targetDoc.getAssembly());

        // Act: apply through the scope guard, then abort like a failed validation would
        {
            std::string error;
            design::detail::PreviewScope scope(
              ctx, "node_1_leaf_shape", 210, std::nullopt, std::nullopt, error);
            ASSERT_TRUE(scope.applied()) << error;
            auto const during =
              ExpressionToGraphConverter::convertProgramToSnippet(*targetDoc.getAssembly());
            EXPECT_NE(during.find("node_1_leaf_shape_210"), std::string::npos);
        }

        // Assert: the destructor restored the root even without an explicit restore call
        std::string const after =
          ExpressionToGraphConverter::convertProgramToSnippet(*targetDoc.getAssembly());
        EXPECT_EQ(after, before);
    }

    TEST(DesignOrchestrator_Stalemate, StopsAfterIterationWithoutProgressOrNewReason)
    {
        // Arrange: the leaf always reports success, but a scoped geometry gate can never pass on
        // an empty document, so every attempt fails with the same deterministic reason.
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        design::DesignGraph graph;
        design::TodoStore todos;
        auto const nodeId = graph.addNode(design::DesignNodeType::Component, "Wheel");
        todos.addItem(
          "Wheel checklist", "", {design::ChecklistEntry{.label = "Has volume",
                                                          .kind = design::ChecklistKind::Geometry,
                                                          .scopeNodeId = nodeId}});

        DesignOrchestrator orchestrator(graph, todos, &targetDoc);
        orchestrator.setLeafRunner(
          [](ComponentTask const & task,
             std::size_t,
             std::string const &,
             design::DesignGraph &,
             design::TodoStore &,
             io::CancellationToken const &)
          { return makePassingOutcome(task.nodeId); });

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = false;
        cfg.runProductOwnerReview = false;
        cfg.hardMaxIterations = 3;
        cfg.maxRedesignsPerNode = 1; // One retry, then the iteration close sees the stalemate
        io::CancellationToken cancellation;

        // Act
        auto const result = orchestrator.run({ComponentTask{.nodeId = nodeId}}, cfg, cancellation);

        // Assert: the run stops at iteration 1 instead of burning the remaining budget
        ASSERT_EQ(result.iterations.size(), 1u);
        EXPECT_EQ(result.iterations.back().decision, "complete");
        EXPECT_NE(result.error.find("Design stalled"), std::string::npos) << result.error;
        EXPECT_FALSE(result.completed);
        EXPECT_FALSE(graph.isNodeFrozen(nodeId));
    }

    TEST(DesignOrchestrator_Iterations, RecordsOneIterationAndCompletes)
    {
        // Arrange: one component whose MVP is accepted
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        design::DesignGraph graph;
        design::TodoStore todos;
        auto const nodeId = graph.addNode(design::DesignNodeType::Component, "Only");
        DesignOrchestrator orchestrator(graph, todos, &targetDoc);
        orchestrator.setLeafRunner(
          [](ComponentTask const & task,
             std::size_t,
             std::string const &,
             design::DesignGraph &,
             design::TodoStore &,
             io::CancellationToken const &)
          {
              LeafExecutionOutcome outcome = makePassingOutcome(task.nodeId, "leaf_only");
              return outcome;
          });

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = false;
        cfg.hardMaxIterations = 2;
        cfg.runProductOwnerReview = false;
        io::CancellationToken cancellation;

        // Act
        auto const result = orchestrator.run({ComponentTask{.nodeId = nodeId}}, cfg, cancellation);

        // Assert
        ASSERT_TRUE(result.completed) << result.error;
        ASSERT_EQ(result.iterations.size(), 1u);
        EXPECT_EQ(result.iterations.front().number, 1u);
        EXPECT_EQ(result.iterations.front().decision, "complete");
        EXPECT_EQ(graph.iteration(), 1u);
    }

    TEST(DesignOrchestrator_Iterations, VisualReviewRunsEachIterationAndRecordsVerdict)
    {
        // Arrange: one component; capture and judge callbacks report a passing verdict
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        design::DesignGraph graph;
        design::TodoStore todos;
        auto const nodeId = graph.addNode(design::DesignNodeType::Component, "Only");
        DesignOrchestrator orchestrator(graph, todos, &targetDoc);
        orchestrator.setLeafRunner(
          [](ComponentTask const & task,
             std::size_t,
             std::string const &,
             design::DesignGraph &,
             design::TodoStore &,
             io::CancellationToken const &)
          { return makePassingOutcome(task.nodeId, "leaf_only"); });

        unsigned captureCalls = 0;
        unsigned judgeCalls = 0;
        orchestrator.setVisualCallbacks(
          [&captureCalls](int,
                          int,
                          std::string const &,
                          compute::ProjectionMode) -> coro::task<design::ViewportCaptureResult>
          {
              ++captureCalls;
              co_return design::ViewportCaptureResult{
                {std::byte{0x89}, std::byte{0x50}, std::byte{0x4e}, std::byte{0x47}},
                nlohmann::json::object(),
                {}};
          },
          [&judgeCalls](std::string const &,
                        std::string const &,
                        std::vector<std::string> const &,
                        std::vector<std::string> const &,
                        std::vector<std::pair<std::string, std::vector<std::byte>>> const & views,
                        std::vector<std::pair<std::string, nlohmann::json>> const &,
                        std::vector<design::ReferenceImage> const &) -> coro::task<design::VisualJudgeResult>
          {
              ++judgeCalls;
              EXPECT_EQ(views.size(), 4u);
              co_return design::VisualJudgeResult{
                true, true, 0.95, "Surface reads as a clean ramp", {}, ""};
          },
          /*supportsVision=*/true);

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = false;
        cfg.hardMaxIterations = 2;
        cfg.runProductOwnerReview = false;
        io::CancellationToken cancellation;

        // Act
        auto const result = orchestrator.run({ComponentTask{.nodeId = nodeId}}, cfg, cancellation);

        // Assert: the review ran for the single iteration and the verdict was recorded
        ASSERT_TRUE(result.completed) << result.error;
        ASSERT_EQ(result.iterations.size(), 1u);
        EXPECT_EQ(captureCalls, 4u);
        EXPECT_EQ(judgeCalls, 1u);
        EXPECT_TRUE(result.iterations.front().visualAvailable);
        EXPECT_TRUE(result.iterations.front().visualPasses);
        EXPECT_TRUE(result.iterations.front().visualIssues.empty());
    }

    TEST(DesignOrchestrator_Iterations, VisualReviewEmitsJudgeTracePhase)
    {
        // Arrange: a trace recorder plus working capture/judge callbacks
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        design::DesignGraph graph;
        design::TodoStore todos;
        auto const nodeId = graph.addNode(design::DesignNodeType::Component, "Only");
        DesignOrchestrator orchestrator(graph, todos, &targetDoc);
        orchestrator.setLeafRunner(
          [](ComponentTask const & task,
             std::size_t,
             std::string const &,
             design::DesignGraph &,
             design::TodoStore &,
             io::CancellationToken const &)
          { return makePassingOutcome(task.nodeId, "leaf_only"); });

        orchestrator.setVisualCallbacks(
          [](int, int, std::string const &, compute::ProjectionMode)
            -> coro::task<design::ViewportCaptureResult>
          {
              co_return design::ViewportCaptureResult{
                {std::byte{0x89}, std::byte{0x50}, std::byte{0x4e}, std::byte{0x47}},
                nlohmann::json::object(),
                {}};
          },
          [](std::string const &,
             std::string const &,
             std::vector<std::string> const &,
             std::vector<std::string> const &,
             std::vector<std::pair<std::string, std::vector<std::byte>>> const &,
             std::vector<std::pair<std::string, nlohmann::json>> const &,
             std::vector<design::ReferenceImage> const &) -> coro::task<design::VisualJudgeResult>
          {
              co_return design::VisualJudgeResult{true, false, 0.8, "Plain ramp", {"No texture"}, ""};
          },
          /*supportsVision=*/true);

        trace::AgentTraceRecorder recorder;
        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = false;
        cfg.hardMaxIterations = 2;
        cfg.runProductOwnerReview = false;
        io::CancellationToken cancellation;

        // Act
        auto const result = orchestrator.run(
          {ComponentTask{.nodeId = nodeId}}, cfg, cancellation, &recorder);

        // Assert: a `judge` phase record was emitted and the failed verdict recorded
        ASSERT_TRUE(result.completed) << result.error;
        bool judgePhaseSeen = false;
        for (auto const & record : recorder.recordsSnapshot())
        {
            if (record.value("type", std::string{}) == "phase" &&
                record.value("name", std::string{}) == "judge")
            {
                judgePhaseSeen = true;
            }
        }
        EXPECT_TRUE(judgePhaseSeen);
        ASSERT_EQ(result.iterations.size(), 1u);
        EXPECT_TRUE(result.iterations.front().visualAvailable);
        EXPECT_FALSE(result.iterations.front().visualPasses);
    }

    TEST(DesignOrchestrator_Iterations, VisualReviewSkippedWithoutCallbacks)
    {
        // Arrange: no capture/judge callbacks and vision disabled
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        design::DesignGraph graph;
        design::TodoStore todos;
        auto const nodeId = graph.addNode(design::DesignNodeType::Component, "Only");
        DesignOrchestrator orchestrator(graph, todos, &targetDoc);
        orchestrator.setLeafRunner(
          [](ComponentTask const & task,
             std::size_t,
             std::string const &,
             design::DesignGraph &,
             design::TodoStore &,
             io::CancellationToken const &)
          { return makePassingOutcome(task.nodeId, "leaf_only"); });
        orchestrator.setVisualCallbacks(nullptr, nullptr, /*supportsVision=*/false);

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = false;
        cfg.hardMaxIterations = 2;
        cfg.runProductOwnerReview = false;
        io::CancellationToken cancellation;

        // Act
        auto const result = orchestrator.run({ComponentTask{.nodeId = nodeId}}, cfg, cancellation);

        // Assert: the run still completes with no visual verdict recorded
        ASSERT_TRUE(result.completed) << result.error;
        ASSERT_EQ(result.iterations.size(), 1u);
        EXPECT_FALSE(result.iterations.front().visualAvailable);
        EXPECT_FALSE(result.iterations.front().visualPasses);
    }

    namespace
    {
        /// @brief Wires the mock leaf runner that authors `leaf_<nodeId>_<id>` in the document,
        ///        recording whether main already called the first component when the second runs
        struct CompositionFixture
        {
            std::string firstImported;
            bool mainReferencedFirstDuringSecondLeaf = false;
            unsigned nextFunctionId = 100;

            DesignOrchestrator::LeafRunner leafRunner(Document & targetDoc, std::string const & firstId)
            {
                // firstId goes by value: the runner outlives this method's stack frame
                return [&, firstId](ComponentTask const & task,
                           std::size_t,
                           std::string const &,
                           design::DesignGraph &,
                           design::TodoStore &,
                           io::CancellationToken const &)
                {
                    LeafExecutionOutcome outcome = makePassingOutcome(task.nodeId);
                    if (targetDoc.getAssembly() == nullptr)
                    {
                        outcome.componentValidation.passed = false;
                        outcome.componentValidation.error = "no assembly";
                        return outcome;
                    }
                    if (!firstImported.empty())
                    {
                        auto const snippet = ExpressionToGraphConverter::convertProgramToSnippet(
                          *targetDoc.getAssembly());
                        mainReferencedFirstDuringSecondLeaf =
                          snippet.find(firstImported) != std::string::npos;
                    }
                    unsigned const id = nextFunctionId++;
                    std::string const name = "leaf_" + task.nodeId;
                    std::string const snippet = "// Function: " + name + " (ID: "
                                                + std::to_string(id) + ")\nfloat " + name + "_"
                                                + std::to_string(id)
                                                + "(vec3 pos) {\n  return length(pos) - 4.0;\n}\n";
                    ExpressionParser parser;
                    auto const applied =
                      ProgramSnippetApplier::apply(snippet, *targetDoc.getAssembly(), parser);
                    if (!applied.failed.empty())
                    {
                        outcome.componentValidation.passed = false;
                        outcome.componentValidation.error = applied.failed.front().message;
                        return outcome;
                    }
                    outcome.importedFunctionName = name;
                    if (task.nodeId == firstId)
                    {
                        firstImported = outcome.importedFunctionName;
                    }
                    return outcome;
                };
            }
        };
    } // namespace

    TEST(DesignOrchestrator_IncrementalComposition, IntegratorWiresMainAfterEachFreeze)
    {
        // Arrange: two independent components authored directly in the design document
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);

        design::DesignGraph graph;
        design::TodoStore todos;
        auto const firstId = graph.addNode(design::DesignNodeType::Component, "First");
        auto const secondId = graph.addNode(design::DesignNodeType::Component, "Second");

        CompositionFixture fixture;
        std::vector<CompletionRequest> integratorRequests;
        DesignOrchestrator orchestrator(graph, todos, &targetDoc);
        orchestrator.setLeafRunner(fixture.leafRunner(targetDoc, firstId));
        orchestrator.setProviderFactory([&integratorRequests]() -> std::unique_ptr<IAiProvider>
                                        { return std::make_unique<MockIntegratorProvider>(&integratorRequests); });

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = true;
        cfg.runProductOwnerReview = false;
        cfg.integrateAfterEveryFreeze = true;
        io::CancellationToken cancellation;

        // Act
        auto const result = orchestrator.run(
          {ComponentTask{.nodeId = firstId}, ComponentTask{.nodeId = secondId}}, cfg, cancellation);

        // Assert: with the explicit per-freeze policy the integrator ran after each freeze and
        // main referenced the first component while the second leaf was running
        ASSERT_TRUE(result.completed) << result.error;
        ASSERT_EQ(result.importedFunctions.size(), 2u);
        EXPECT_TRUE(fixture.mainReferencedFirstDuringSecondLeaf);
        EXPECT_EQ(result.integrationSteps, 2u);
        EXPECT_EQ(result.integrationRetries, 0u);
        EXPECT_EQ(result.integrationGateFailures, 0u);
        EXPECT_EQ(integratorRequests.size(), 4u);
        EXPECT_EQ(result.perRoleTurns.count("integrator"), 1u);
        auto const finalSnippet =
          ExpressionToGraphConverter::convertProgramToSnippet(*targetDoc.getAssembly());
        for (auto const & fnName : result.importedFunctions)
        {
            EXPECT_NE(finalSnippet.find(fnName), std::string::npos) << fnName;
        }
    }

    TEST(DesignOrchestrator_IntegrationGate, RejectedMainFunction_RetriesOnceWithGateFeedback)
    {
        // Arrange: the integrator forgets the last component on its first attempt per freeze,
        // so the gate must reject once and the retry must complete the wiring
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);

        design::DesignGraph graph;
        design::TodoStore todos;
        auto const firstId = graph.addNode(design::DesignNodeType::Component, "First");
        auto const secondId = graph.addNode(design::DesignNodeType::Component, "Second");

        CompositionFixture fixture;
        std::vector<CompletionRequest> integratorRequests;
        DesignOrchestrator orchestrator(graph, todos, &targetDoc);
        orchestrator.setLeafRunner(fixture.leafRunner(targetDoc, firstId));
        // 4 requests in total: gate failure + retry per freeze; the mock omits the last listed
        // component only on non-retry attempts, so the retry wiring is always complete
        orchestrator.setProviderFactory(
          [&integratorRequests]() -> std::unique_ptr<IAiProvider>
          {
              return std::make_unique<MockIntegratorProvider>(
                &integratorRequests, /*omitOnFirstAttempt=*/true);
          });

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = true;
        cfg.runProductOwnerReview = false;
        io::CancellationToken cancellation;

        // Act
        auto const result = orchestrator.run(
          {ComponentTask{.nodeId = firstId}, ComponentTask{.nodeId = secondId}}, cfg, cancellation);

        // Assert: the single end-of-iteration integration is rejected once (the first attempt
        // omits the second component) and recovers through its retry
        ASSERT_TRUE(result.completed) << result.error;
        EXPECT_EQ(result.integrationSteps, 2u);
        EXPECT_EQ(result.integrationRetries, 1u);
        EXPECT_EQ(result.integrationGateFailures, 1u);
        // The retry prompt must carry the gate's complaint verbatim
        bool retryCarriedGateFeedback = false;
        for (auto const & request : integratorRequests)
        {
            auto const prompt = integratorPromptText(request);
            if (prompt.find("The previous attempt failed the integration gate") != std::string::npos)
            {
                retryCarriedGateFeedback = true;
                EXPECT_NE(prompt.find("does not call the frozen component"), std::string::npos);
            }
        }
        EXPECT_TRUE(retryCarriedGateFeedback);
        auto const finalSnippet =
          ExpressionToGraphConverter::convertProgramToSnippet(*targetDoc.getAssembly());
        EXPECT_NE(finalSnippet.find("leaf_second"), std::string::npos);
    }

    TEST(DesignOrchestrator_IntegrationFailures, IntegratorIgnoresPrompt_NotesFailureAndKeepsRun)
    {
        // Arrange: the integrator only answers with prose and never edits the root function
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);

        design::DesignGraph graph;
        design::TodoStore todos;
        auto const firstId = graph.addNode(design::DesignNodeType::Component, "First");

        CompositionFixture fixture;
        DesignOrchestrator orchestrator(graph, todos, &targetDoc);
        orchestrator.setLeafRunner(fixture.leafRunner(targetDoc, firstId));
        orchestrator.setProviderFactory([]() -> std::unique_ptr<IAiProvider>
                                        {
                                            class TalkativeProvider final : public IAiProvider
                                            {
                                              public:
                                                std::string name() const override
                                                {
                                                    return "talkative";
                                                }
                                                coro::task<CompletionResponse> complete(
                                                  CompletionRequest const &,
                                                  TextDeltaCallback,
                                                  io::CancellationToken const &) override
                                                {
                                                    co_return CompletionResponse{
                                                      "Looks good to me.", {}, "stop", true, ""};
                                                }
                                            };
                                            return std::make_unique<TalkativeProvider>();
                                        });

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = true;
        cfg.runProductOwnerReview = false;
        io::CancellationToken cancellation;

        // Act
        auto const result =
          orchestrator.run({ComponentTask{.nodeId = firstId}}, cfg, cancellation);

        // Assert: the retry budget was spent (one run plus one retry, both gate-rejected) and
        // the run fails explicitly because a frozen component could not be integrated
        EXPECT_FALSE(result.completed);
        EXPECT_NE(result.error.find("Integration failed:"), std::string::npos) << result.error;
        EXPECT_NE(result.error.find("leaf_first"), std::string::npos) << result.error;
        EXPECT_EQ(result.integrationSteps, 2u);
        EXPECT_EQ(result.integrationRetries, 1u);
        EXPECT_EQ(result.integrationGateFailures, 2u);
        bool notedIntegrationFailure = false;
        for (auto const & note : result.notes)
        {
            if (note.find("Integration failed:") != std::string::npos
                && note.find("leaf_first") != std::string::npos)
            {
                notedIntegrationFailure = true;
            }
        }
        EXPECT_TRUE(notedIntegrationFailure);
    }

    TEST(DesignOrchestrator_IntegrationFailures,
         UnresolvedFrozenComponent_IsSkippedAndRunKeepsGoing)
    {
        // Arrange: the first leaf reports a function that was never written into the document
        // (the stale-reference case), the second leaf authors its function for real
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);

        design::DesignGraph graph;
        design::TodoStore todos;
        auto const firstId = graph.addNode(design::DesignNodeType::Component, "First");
        auto const secondId = graph.addNode(design::DesignNodeType::Component, "Second");

        CompositionFixture fixture;
        auto baseRunner = fixture.leafRunner(targetDoc, firstId);
        DesignOrchestrator::LeafRunner ghostRunner =
          [&](ComponentTask const & task,
              std::size_t attempt,
              std::string const & feedbackForRetry,
              design::DesignGraph & graphArg,
              design::TodoStore & todosArg,
              io::CancellationToken const & cancellationArg)
          {
              if (task.nodeId == firstId)
              {
                  auto outcome = makePassingOutcome(task.nodeId);
                  outcome.importedFunctionName = "ghost_component";
                  return outcome;
              }
              return baseRunner(task,
                                attempt,
                                feedbackForRetry,
                                graphArg,
                                todosArg,
                                cancellationArg);
          };

        std::vector<CompletionRequest> integratorRequests;
        DesignOrchestrator orchestrator(graph, todos, &targetDoc);
        orchestrator.setLeafRunner(ghostRunner);
        orchestrator.setProviderFactory([&integratorRequests]() -> std::unique_ptr<IAiProvider>
                                        { return std::make_unique<MockIntegratorProvider>(&integratorRequests); });

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = true;
        cfg.runProductOwnerReview = false;
        io::CancellationToken cancellation;

        // Act
        auto const result = orchestrator.run(
          {ComponentTask{.nodeId = firstId}, ComponentTask{.nodeId = secondId}}, cfg, cancellation);

        // Assert: the unresolved component is skipped with a note, the phantom name never
        // reaches an integrator prompt, the resolvable component is integrated, and the
        // unresolved frozen component fails completion instead of being silently accepted
        EXPECT_FALSE(result.completed);
        EXPECT_NE(result.error.find("ghost_component"), std::string::npos) << result.error;
        bool notedSkip = false;
        for (auto const & note : result.notes)
        {
            if (note.find("Skipped frozen component without a document function")
                != std::string::npos)
            {
                notedSkip = true;
                EXPECT_NE(note.find("ghost_component"), std::string::npos) << note;
            }
        }
        EXPECT_TRUE(notedSkip);
        for (auto const & request : integratorRequests)
        {
            auto const prompt = integratorPromptText(request);
            EXPECT_EQ(prompt.find("ghost_component"), std::string::npos);
        }
        auto const finalSnippet =
          ExpressionToGraphConverter::convertProgramToSnippet(*targetDoc.getAssembly());
        EXPECT_NE(finalSnippet.find("leaf_second"), std::string::npos);
        EXPECT_EQ(finalSnippet.find("ghost_component"), std::string::npos);
    }

    TEST(DesignOrchestrator_IntegrationFailures, NoProviderConfigured_NotesFailureAndKeepsRun)
    {
        // Arrange: composition is on but no provider factory is set at all
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);

        design::DesignGraph graph;
        design::TodoStore todos;
        auto const firstId = graph.addNode(design::DesignNodeType::Component, "First");

        CompositionFixture fixture;
        DesignOrchestrator orchestrator(graph, todos, &targetDoc);
        orchestrator.setLeafRunner(fixture.leafRunner(targetDoc, firstId));

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = true;
        cfg.runProductOwnerReview = false;
        io::CancellationToken cancellation;

        // Act
        auto const result =
          orchestrator.run({ComponentTask{.nodeId = firstId}}, cfg, cancellation);

        // Assert: both attempts fail without any agent run and the run fails explicitly
        EXPECT_FALSE(result.completed);
        EXPECT_NE(result.error.find("no AI provider is configured for the integration step"),
                  std::string::npos)
          << result.error;
        bool notedNoProvider = false;
        for (auto const & note : result.notes)
        {
            if (note.find("no AI provider is configured for the integration step")
                != std::string::npos)
            {
                notedNoProvider = true;
            }
        }
        EXPECT_TRUE(notedNoProvider);
        EXPECT_EQ(result.integrationSteps, 2u);
        EXPECT_EQ(result.integrationRetries, 1u);
        EXPECT_EQ(result.integrationGateFailures, 0u);
    }

    TEST(AddFunction_DepthGuard, RequiresJustificationAtDepth4AndRefusesAtDepth6)
    {
        design::DesignGraph graph;
        design::DesignCatalogue catalogue;
        tools::TransactionManager transactions;
        tools::CheckpointManager checkpoints;
        design::TodoStore todos;
        KnowledgeStore knowledge(
          std::filesystem::temp_directory_path() / "gladius_depth_guard_test.json");
        design::DesignToolContext ctx{
          graph,    catalogue,      transactions, checkpoints, /*document=*/nullptr,
          /*manufacturingRules=*/nullptr, /*manufacturingRulesUserFile=*/{},
          /*captureViewport=*/nullptr,    /*validateModel=*/nullptr,
          /*onDocumentModified=*/nullptr, /*skills=*/nullptr, &todos, &knowledge};
        tools::ToolRegistry registry;
        design::registerDesignTools(registry, ctx, design::DesignToolSurface::Decomposition);
        tools::ToolExecutor executor(registry);
        io::CancellationToken cancellation;

        std::string parentId;
        for (int d = 0; d < 4; ++d)
        {
            auto const res = executor.executeSync(
              "add_function",
              {{"name", "Node_" + std::to_string(d)}, {"parentNodeId", parentId}},
              cancellation);
            ASSERT_TRUE(res.value("success", false)) << res.dump();
            parentId = res.value("nodeId", "");
        }

        // Depth 4 without justification -> rejected.
        auto const noJust = executor.executeSync(
          "add_function",
          {{"name", "Deep_4"}, {"parentNodeId", parentId}},
          cancellation);
        EXPECT_FALSE(noJust.value("success", true));

        // Depth 4 with justification -> accepted.
        auto const withJust = executor.executeSync(
          "add_function",
          {{"name", "Deep_4"}, {"parentNodeId", parentId}, {"justification", "Sub-seal"}},
          cancellation);
        ASSERT_TRUE(withJust.value("success", false)) << withJust.dump();
        std::string const depth4Id = withJust.value("nodeId", "");

        // Depth 5 with justification -> accepted.
        auto const depth5 = executor.executeSync(
          "add_function",
          {{"name", "Deep_5"}, {"parentNodeId", depth4Id}, {"justification", "Lip detail"}},
          cancellation);
        ASSERT_TRUE(depth5.value("success", false)) << depth5.dump();
        std::string const depth5Id = depth5.value("nodeId", "");

        // Depth 6 -> hard refused even with justification.
        auto const depth6 = executor.executeSync(
          "add_function",
          {{"name", "Deep_6"}, {"parentNodeId", depth5Id}, {"justification", "Too deep"}},
          cancellation);
        EXPECT_FALSE(depth6.value("success", true));
    }

    TEST(DesignOrchestrator_IntegrationOrder, CutNode_IsOrderedAfterItsTarget)
    {
        // Arrange: a shell, a cut that targets it, and an unrelated base
        design::DesignGraph graph;
        auto const shell = graph.addNode(design::DesignNodeType::Component, "Shell");
        auto const ring = graph.addNode(design::DesignNodeType::Feature, "Ring");
        auto const base = graph.addNode(design::DesignNodeType::Component, "Base");
        ASSERT_TRUE(graph.setNodeComposition(ring, design::CompositionMode::Difference, 0.0, {shell}));

        // Act: input order deliberately puts the cut first
        auto const ordered = orderNodesForIntegration(graph, {ring, base, shell});
        auto const indexOf = [&ordered](std::string const & id)
        {
            return std::distance(ordered.begin(), std::find(ordered.begin(), ordered.end(), id));
        };

        // Assert: the cut is applied after the solid it modifies, nothing is lost
        EXPECT_EQ(ordered.size(), 3u);
        EXPECT_LT(indexOf(shell), indexOf(ring));
    }

    TEST(DesignOrchestrator_IntegrationOrder, TargetCycle_KeepsEveryNode)
    {
        // Arrange: mutually targeting nodes (a malformed but possible graph)
        design::DesignGraph graph;
        auto const a = graph.addNode(design::DesignNodeType::Feature, "A");
        auto const b = graph.addNode(design::DesignNodeType::Feature, "B");
        ASSERT_TRUE(graph.setNodeComposition(a, design::CompositionMode::Difference, 0.0, {b}));
        ASSERT_TRUE(graph.setNodeComposition(b, design::CompositionMode::Difference, 0.0, {a}));

        // Act
        auto const ordered = orderNodesForIntegration(graph, {a, b});

        // Assert: a cycle falls back to input order instead of dropping nodes
        EXPECT_EQ(ordered.size(), 2u);
    }

    TEST(DesignOrchestrator_ScopedChecklistGate, PassingDeterministicEntry_IsCheckedByGateAndNodeFreezes)
    {
        // Arrange: a seeded target document plus one deterministic node-scoped entry that no
        // leaf tool can check on its own. FlatNodeBudget is measurable without a live backend.
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);

        design::DesignGraph graph;
        design::TodoStore todos;
        auto const nodeId = graph.addNode(design::DesignNodeType::Component, "Sphere");
        auto const itemId = todos.addItem(
          "Sphere checklist", "", {design::ChecklistEntry{.label = "Flattens within budget",
                                                          .checked = false,
                                                          .kind = design::ChecklistKind::FlatNodeBudget,
                                                          .scopeNodeId = nodeId}});
        ASSERT_FALSE(itemId.empty());

        DesignOrchestrator orchestrator(graph, todos, &targetDoc);
        orchestrator.setLeafRunner(
          [](ComponentTask const & task,
             std::size_t,
             std::string const &,
             design::DesignGraph &,
             design::TodoStore &,
             io::CancellationToken const &)
          { return makePassingOutcome(task.nodeId); });

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = false;
        io::CancellationToken cancellation;

        // Act
        auto const result = orchestrator.run({ComponentTask{.nodeId = nodeId}}, cfg, cancellation);

        // Assert: the gate checked the entry, so review passed and the node froze without redesign.
        ASSERT_TRUE(result.completed) << result.error;
        EXPECT_EQ(result.subAgentRuns, 1u);
        EXPECT_EQ(result.redesigns, 0u);
        EXPECT_TRUE(graph.isNodeFrozen(nodeId));
        bool const entryChecked = std::any_of(todos.items().begin(),
                                              todos.items().end(),
                                              [&](auto const & item) {
                                                  return item.id == itemId
                                                    && !item.checklist.empty() && item.checklist[0].checked;
                                              });
        EXPECT_TRUE(entryChecked);
    }

    TEST(DesignOrchestrator_ScopedChecklistGate, FailingGateBlocksFreezeAndFeedsRetryFeedback)
    {
        // Arrange: a checklist entry whose gate cannot pass (geometry gate on an empty document
        // has no measurable interior volume).
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);

        design::DesignGraph graph;
        design::TodoStore todos;
        auto const nodeId = graph.addNode(design::DesignNodeType::Component, "Sphere");
        todos.addItem(
          "Sphere checklist", "", {design::ChecklistEntry{.label = "Has volume",
                                                          .kind = design::ChecklistKind::Geometry,
                                                          .scopeNodeId = nodeId}});

        DesignOrchestrator orchestrator(graph, todos, &targetDoc);
        orchestrator.setLeafRunner(
          [](ComponentTask const & task,
             std::size_t,
             std::string const &,
             design::DesignGraph &,
             design::TodoStore &,
             io::CancellationToken const &)
          { return makePassingOutcome(task.nodeId); });

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = false;
        io::CancellationToken cancellation;

        // Act
        auto const result = orchestrator.run({ComponentTask{.nodeId = nodeId}}, cfg, cancellation);

        // Assert: the node is not frozen and the measured gate failure is reported.
        EXPECT_FALSE(graph.isNodeFrozen(nodeId));
        auto const it = result.verdicts.find(nodeId);
        ASSERT_NE(it, result.verdicts.end());
        EXPECT_FALSE(it->second.passed);
        EXPECT_NE(it->second.reason.find("checklist"), std::string::npos) << it->second.reason;
    }

    TEST(DesignOrchestrator_ScopedChecklistGate, NoTargetDocument_LeavesEntriesUnchecked)
    {
        // Arrange
        design::DesignGraph graph;
        design::TodoStore todos;
        auto const nodeId = graph.addNode(design::DesignNodeType::Component, "Sphere");
        todos.addItem(
          "Sphere checklist", "", {design::ChecklistEntry{.label = "Fits the domain",
                                                          .kind = design::ChecklistKind::DomainBounds,
                                                          .scopeNodeId = nodeId}});

        DesignOrchestrator orchestrator(graph, todos, /*targetDocument=*/nullptr);
        orchestrator.setLeafRunner(
          [](ComponentTask const & task,
             std::size_t,
             std::string const &,
             design::DesignGraph &,
             design::TodoStore &,
             io::CancellationToken const &)
          { return makePassingOutcome(task.nodeId); });

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = false;
        io::CancellationToken cancellation;

        // Act
        auto const result = orchestrator.run({ComponentTask{.nodeId = nodeId}}, cfg, cancellation);

        // Assert: without a document the gate cannot measure anything, so review fails closed.
        EXPECT_FALSE(result.completed);
        EXPECT_FALSE(graph.isNodeFrozen(nodeId));
        bool anyChecked = false;
        for (auto const & item : todos.items())
        {
            for (auto const & entry : item.checklist)
            {
                anyChecked = anyChecked || entry.checked;
            }
        }
        EXPECT_FALSE(anyChecked);
    }

    TEST(EvaluateComponent_MvpRelaxation, ContractGateStaysMandatoryButJudgementMayWait)
    {
        // Arrange: one leaf with a measurable envelope entry and one judgement entry
        design::DesignGraph graph;
        design::TodoStore todos;
        DesignOrchestrator orchestrator(graph, todos, nullptr);
        ComponentTask task;
        task.nodeId = "body_block";

        LeafExecutionOutcome outcome;
        outcome.hasReport = true;
        outcome.loopCompleted = true;
        outcome.componentValidation.passed = true;

        design::ChecklistEntry envelope;
        envelope.label = "Body block extent is 64.0 x 32.0 x 9.6 mm";
        envelope.kind = design::ChecklistKind::Dimensions;
        envelope.scopeNodeId = task.nodeId;
        design::ChecklistEntry appearance;
        appearance.label = "External edges sharp";
        appearance.kind = design::ChecklistKind::Visual;
        appearance.scopeNodeId = task.nodeId;
        (void) todos.addItem("Leaf gate", "checklist", {envelope, appearance});

        // Act: first iteration, MVP relaxation on
        auto const verdict = orchestrator.evaluateComponent(task, outcome, /*relaxedGates=*/true);

        // Assert: the measurable contract still blocks, so the leaf cannot overstep its envelope
        EXPECT_FALSE(verdict.passed);
        EXPECT_NE(verdict.reason.find("Body block extent"), std::string::npos)
          << verdict.reason;

        // Act: the envelope is proved, only the judgement entry is open
        std::vector<design::ChecklistEntry> proved{envelope, appearance};
        proved[0].checked = true;
        (void) todos.updateItem(
          todos.items().front().id, design::TodoStatus::Pending, {}, &proved);
        auto const relaxed =
          orchestrator.evaluateComponent(task, outcome, /*relaxedGates=*/true);
        auto const strict =
          orchestrator.evaluateComponent(task, outcome, /*relaxedGates=*/false);

        // Assert: MVP accepts with the judgement entry open, refinement does not
        EXPECT_TRUE(relaxed.passed) << relaxed.reason;
        EXPECT_FALSE(strict.passed);
    }

    TEST(ConversationReuseFromString, MapsBenchmarkNamesAndRejectsUnknown)
    {
        EXPECT_EQ(conversationReuseFromString("none"), ConversationReuse::FreshPerRun);
        EXPECT_EQ(conversationReuseFromString("fresh"), ConversationReuse::FreshPerRun);
        EXPECT_EQ(conversationReuseFromString(""), ConversationReuse::FreshPerRun);
        EXPECT_EQ(conversationReuseFromString("prefix"), ConversationReuse::SharedPrefix);
        EXPECT_EQ(conversationReuseFromString("shared_prefix"), ConversationReuse::SharedPrefix);
        EXPECT_EQ(conversationReuseFromString("leaves"), ConversationReuse::SharedAcrossLeaves);
        EXPECT_EQ(conversationReuseFromString("all"), ConversationReuse::SharedAcrossAllRuns);
        EXPECT_THROW((void) conversationReuseFromString("bogus"), std::invalid_argument);
    }

    TEST(DesignOrchestrator_ConversationReuse, SharedAcrossLeaves_SecondLeafSeesFirstLeafHistory)
    {
        // Act
        auto const requests = runTwoComponentsWithReuse(ConversationReuse::SharedAcrossLeaves);

        // Assert: both leaves ran and some request carried two leaf prompts, which only happens
        // when one conversation accumulated across runs
        ASSERT_GE(requests.size(), 2u);
        bool sawBothPromptsTogether = false;
        for (auto const & request : requests)
        {
            auto const text = allRequestText(request);
            auto const firstAt = text.find("Design component node '");
            auto const secondAt = text.find("Design component node '", firstAt + 1);
            if (firstAt != std::string::npos && secondAt != std::string::npos)
            {
                sawBothPromptsTogether = true;
            }
        }
        EXPECT_TRUE(sawBothPromptsTogether);
    }

    TEST(DesignOrchestrator_ConversationReuse, FreshPerRun_KeepLeafRunsIsolated)
    {
        // Act
        auto const requests = runTwoComponentsWithReuse(ConversationReuse::FreshPerRun);

        // Assert: no request carries two leaf prompts; every run started from its own history
        ASSERT_GE(requests.size(), 2u);
        for (auto const & request : requests)
        {
            auto const text = allRequestText(request);
            auto const firstAt = text.find("Design component node '");
            auto const secondAt = text.find("Design component node '", firstAt + 1);
            EXPECT_EQ(secondAt, std::string::npos)
              << "fresh mode must not stack leaf prompts on one conversation";
        }
    }

    TEST(DesignOrchestrator_ConversationReuse, LeafStaticContext_OmitsTemplateBuiltinsFromInventory)
    {
        // Act
        auto const requests = runTwoComponentsWithReuse(ConversationReuse::SharedPrefix);

        // Assert: the opening inventory names the component namespace instead of spending the
        // 24-line budget on template builtins 1..24
        ASSERT_FALSE(requests.empty());
        auto const text = allRequestText(requests.front());
        EXPECT_NE(text.find("No own or imported functions yet"), std::string::npos);
        EXPECT_EQ(text.find("- 1: "), std::string::npos);
    }

    TEST(DesignOrchestrator_ConversationReuse, SharedPrefix_SharesImmutablePrefixWithoutLeafBleed)
    {
        // Act
        auto const requests = runTwoComponentsWithReuse(ConversationReuse::SharedPrefix);

        // Assert: both leaves start with the same seeded user message and system prompt, but the
        // second leaf never sees the first leaf's prompt or working history
        auto const findLeaf = [&requests](std::string const & name)
        {
            return std::find_if(requests.begin(),
                                 requests.end(),
                                 [&name](CompletionRequest const & request)
                                 {
                                     return allRequestText(request).find("Design component node '"
                                                                          + name + "'")
                                            != std::string::npos;
                                 });
        };
        auto const first = findLeaf("first");
        auto const second = findLeaf("second");
        ASSERT_NE(first, requests.end());
        ASSERT_NE(second, requests.end());
        EXPECT_EQ(first->systemPrompt, second->systemPrompt);
        ASSERT_FALSE(first->messages.empty());
        ASSERT_FALSE(second->messages.empty());
        EXPECT_EQ(messageText(first->messages.front()), "Design a bracket");
        EXPECT_EQ(messageText(second->messages.front()), "Design a bracket");
        EXPECT_EQ(allRequestText(*second).find("node 'First'"), std::string::npos);
        EXPECT_NE(allRequestText(*first).find("FUNCTIONS ALREADY IN THE DOCUMENT"),
                  std::string::npos);
        EXPECT_EQ(messageText(first->messages.back()).find("FUNCTIONS ALREADY IN THE DOCUMENT"),
                  std::string::npos);
    }

    TEST(DesignOrchestrator_ConversationReuse, SharedAcrossAllRuns_UsesExternalConversation)
    {
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        design::DesignGraph graph;
        design::TodoStore todos;
        auto const nodeId = graph.addNode(design::DesignNodeType::Component, "Only");

        std::vector<CompletionRequest> capturedRequests;
        Conversation externalConversation;
        DesignOrchestrator orchestrator(graph, todos, &targetDoc);
        orchestrator.setUserRequest("Design a bracket");
        orchestrator.setSharedConversation(&externalConversation);
        orchestrator.setProviderFactory(
          [&capturedRequests]() -> std::unique_ptr<IAiProvider>
          { return std::make_unique<RecordingLeafProvider>(&capturedRequests); });

        OrchestratorConfig cfg;
        cfg.conversationReuse = ConversationReuse::SharedAcrossAllRuns;
        cfg.runProductOwnerReview = false;
        io::CancellationToken cancellation;
        (void) orchestrator.run({ComponentTask{.nodeId = nodeId}}, cfg, cancellation);

        EXPECT_FALSE(externalConversation.empty());
    }

    TEST(DesignOrchestrator_IntegrationTiming, SingleIntegrationAtIterationEnd)
    {
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        design::DesignGraph graph;
        design::TodoStore todos;
        auto const firstId = graph.addNode(design::DesignNodeType::Component, "First");
        auto const secondId = graph.addNode(design::DesignNodeType::Component, "Second");

        CompositionFixture fixture;
        std::vector<CompletionRequest> integratorRequests;
        DesignOrchestrator orchestrator(graph, todos, &targetDoc);
        orchestrator.setLeafRunner(fixture.leafRunner(targetDoc, firstId));
        orchestrator.setProviderFactory(
          [&integratorRequests]() -> std::unique_ptr<IAiProvider>
          { return std::make_unique<MockIntegratorProvider>(&integratorRequests); });

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = true;
        cfg.runProductOwnerReview = false;
        io::CancellationToken cancellation;

        auto const result = orchestrator.run(
          {ComponentTask{.nodeId = firstId}, ComponentTask{.nodeId = secondId}}, cfg, cancellation);

        ASSERT_TRUE(result.completed) << result.error;
        EXPECT_EQ(result.integrationSteps, 1u);
        EXPECT_EQ(result.integrationRetries, 0u);
        EXPECT_EQ(result.integrationGateFailures, 0u);
    }

    TEST(DesignOrchestrator_ProductOwner, UnlimitedToolCallsWhenGlobalLimitsZero)
    {
        // Arrange: leaf passes on iteration 2 after PO review; PO makes 5 read-only tool calls
        // (> old hardcoded cap of 4) before calling report_iteration_decision, with global limits 0.
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        design::DesignGraph graph;
        design::TodoStore todos;
        auto const nodeId = graph.addNode(design::DesignNodeType::Component, "Hub");
        auto const nodeId2 = graph.addNode(design::DesignNodeType::Component, "Flange");

        class PoScriptedProvider final : public IAiProvider
        {
          public:
            explicit PoScriptedProvider(std::size_t & toolSteps)
              : m_toolSteps(toolSteps)
            {
            }
            std::string name() const override { return "po-scripted"; }
            coro::task<CompletionResponse> complete(CompletionRequest const &,
                                                    TextDeltaCallback,
                                                    io::CancellationToken const &) override
            {
                std::size_t const step = m_toolSteps++;
                if (step < 5)
                {
                    co_return CompletionResponse{
                      "Inspecting",
                      {ToolCall{"t" + std::to_string(step),
                                "get_design_summary",
                                nlohmann::json::object()}},
                      "tool_calls",
                      true,
                      ""};
                }
                co_return CompletionResponse{
                  "Done",
                  {ToolCall{"t5",
                            "report_iteration_decision",
                            {{"decision", "continue"}, {"rationale", "Reviewed"}}}},
                  "tool_calls",
                  true,
                  ""};
            }
          private:
            std::size_t & m_toolSteps;
        };

        std::size_t poSteps = 0;
        DesignOrchestrator orchestrator(graph, todos, &targetDoc);
        orchestrator.setOrchestratorProviderFactory(
          [&]() -> std::unique_ptr<IAiProvider> {
              return std::make_unique<PoScriptedProvider>(poSteps);
          });
        std::size_t leafCalls = 0;
        orchestrator.setLeafRunner(
          [&](ComponentTask const & task,
              std::size_t attempt,
              std::string const &,
              design::DesignGraph &,
              design::TodoStore &,
              io::CancellationToken const &)
          {
              ++leafCalls;
              if (attempt < 4)
              {
                  LeafExecutionOutcome fail;
                  fail.loopCompleted = true;
                  fail.hasReport = true;
                  fail.componentValidation.passed = false;
                  fail.componentValidation.error = "Needs refinement: " + task.nodeId;
                  return fail;
              }
              return makePassingOutcome(task.nodeId);
          });

        AgentRunControl runControl;
        orchestrator.setRunControl(&runControl);

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = false;
        cfg.runProductOwnerReview = true;
        cfg.maxRedesignsPerNode = 0;
        cfg.maxAttemptsPerNodePerIteration = 1;
        cfg.maxTotalModelTurns = 0;
        cfg.maxTotalToolCalls = 0;
        cfg.maxTotalWallTime = std::chrono::milliseconds(0);
        io::CancellationToken cancellation;

        // Act
        auto const result = orchestrator.run(
          {ComponentTask{.nodeId = nodeId}, ComponentTask{.nodeId = nodeId2}}, cfg, cancellation);

        // Assert: PO was not parked at 4 tool calls and completed iteration 1 -> iteration 2
        EXPECT_FALSE(runControl.isPaused());
        EXPECT_GE(poSteps, 6u);
        EXPECT_TRUE(result.completed) << result.error;
    }

    TEST(DesignOrchestrator_AutonomousUnlimited, ContinuesPastIterationAndRedesignCapsUntilFreeze)
    {
        // Arrange: leaf fails with varying reasons for 8 attempts (past hardMaxIterations=6 and
        // maxRedesignsPerNode=3), then succeeds on attempt 8.
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        design::DesignGraph graph;
        design::TodoStore todos;
        auto const nodeId = graph.addNode(design::DesignNodeType::Component, "Bracket");

        std::size_t calls = 0;
        DesignOrchestrator orchestrator(graph, todos, &targetDoc);
        orchestrator.setLeafRunner(
          [&](ComponentTask const & task,
              std::size_t attempt,
              std::string const &,
              design::DesignGraph &,
              design::TodoStore &,
              io::CancellationToken const &)
          {
              ++calls;
              if (attempt < 8)
              {
                  LeafExecutionOutcome fail;
                  fail.loopCompleted = true;
                  fail.hasReport = true;
                  fail.componentValidation.passed = false;
                  fail.componentValidation.error = "Needs refinement #" + std::to_string(attempt);
                  return fail;
              }
              return makePassingOutcome(task.nodeId);
          });

        OrchestratorConfig cfg;
        cfg.autonomous = true;
        cfg.composeIntoTargetDocument = false;
        cfg.runProductOwnerReview = false;
        cfg.hardMaxIterations = 0;
        cfg.maxRedesignsPerNode = 0;
        cfg.maxTotalModelTurns = 0;
        cfg.maxTotalToolCalls = 0;
        cfg.maxTotalWallTime = std::chrono::milliseconds(0);
        io::CancellationToken cancellation;

        // Act
        auto const result = orchestrator.run({ComponentTask{.nodeId = nodeId}}, cfg, cancellation);

        // Assert: did not abort at 3 redesigns or 6 iterations; completed on attempt 8
        EXPECT_TRUE(result.completed) << result.error;
        EXPECT_TRUE(graph.isNodeFrozen(nodeId));
        EXPECT_EQ(calls, 9u);
    }

    TEST(DesignOrchestrator_ContinueUnlimited, LiftsRemainingLimitsAcrossSubRuns)
    {
        // Arrange: first leaf hits maxModelTurns=1, parks on runControl, user clicks
        // Continue unlimited (resume(true)). Second leaf needs 3 turns and must not re-hit 1.
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        design::DesignGraph graph;
        design::TodoStore todos;
        auto const n1 = graph.addNode(design::DesignNodeType::Component, "PartA");
        auto const n2 = graph.addNode(design::DesignNodeType::Component, "PartB");

        class MultiTurnLeafProvider final : public IAiProvider
        {
          public:
            std::string name() const override { return "multi-turn"; }
            coro::task<CompletionResponse> complete(CompletionRequest const & req,
                                                    TextDeltaCallback,
                                                    io::CancellationToken const &) override
            {
                std::size_t const step = m_step++;
                std::string nodeId = "part_b";
                if (!req.messages.empty()
                    && messageText(req.messages.front()).find("PartA") != std::string::npos)
                {
                    nodeId = "part_a";
                }
                if (step < 2)
                {
                    co_return CompletionResponse{
                      "Checking",
                      {ToolCall{"c" + std::to_string(step),
                                "get_model_summary",
                                nlohmann::json::object()}},
                      "tool_calls",
                      true,
                      ""};
                }
                co_return CompletionResponse{
                  "Reporting",
                  {ToolCall{"r" + std::to_string(step),
                            "report_component",
                            {{"nodeId", nodeId}, {"satisfied", nlohmann::json::array()}}}},
                  "tool_calls",
                  true,
                  ""};
            }
          private:
            std::size_t m_step = 0;
        };

        DesignOrchestrator orchestrator(graph, todos, &targetDoc);
        orchestrator.setProviderFactory(
          []() -> std::unique_ptr<IAiProvider> { return std::make_unique<MultiTurnLeafProvider>(); });

        AgentRunControl runControl;
        AgentEventQueue events;
        orchestrator.setRunControl(&runControl);
        orchestrator.setEventQueue(&events);

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = false;
        cfg.runProductOwnerReview = false;
        cfg.maxTotalModelTurns = 1;
        cfg.componentLimits.maxModelTurns = 1;
        io::CancellationToken cancellation;

        // Resume unlimited on the first pause event from a background thread
        std::atomic<bool> resumedUnlimited{false};
        std::thread resumer([&]() {
            while (!resumedUnlimited.load())
            {
                if (runControl.isPaused())
                {
                    resumedUnlimited.store(true);
                    runControl.resume(true);
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });

        auto const result = orchestrator.run(
          {ComponentTask{.nodeId = n1}, ComponentTask{.nodeId = n2}}, cfg, cancellation);
        resumer.join();

        EXPECT_TRUE(resumedUnlimited.load());
        EXPECT_TRUE(result.completed) << result.error;
        EXPECT_TRUE(graph.isNodeFrozen(n1));
        EXPECT_TRUE(graph.isNodeFrozen(n2));
    }

    namespace
    {
        /// @brief PO provider that counts image parts in the first request, then decides
        class PoImageCountingProvider final : public IAiProvider
        {
          public:
            PoImageCountingProvider(std::size_t & imageCount, std::size_t & calls)
                : m_imageCount(imageCount)
                , m_calls(calls)
            {
            }
            std::string name() const override { return "po-image-counter"; }
            coro::task<CompletionResponse> complete(CompletionRequest const & request,
                                                    TextDeltaCallback,
                                                    io::CancellationToken const &) override
            {
                if (m_calls++ == 0)
                {
                    for (auto const & message : request.messages)
                    {
                        for (auto const & part : message.parts)
                        {
                            if (std::holds_alternative<ImageContent>(part))
                            {
                                ++m_imageCount;
                            }
                        }
                    }
                }
                co_return CompletionResponse{
                  "Done",
                  {ToolCall{"dec",
                            "report_iteration_decision",
                            {{"decision", "complete"}, {"rationale", "Reviewed"}}}},
                  "tool_calls",
                  true,
                  ""};
            }

          private:
            std::size_t & m_imageCount;
            std::size_t & m_calls;
        };

        struct PoSightHarness
        {
            std::shared_ptr<events::Logger> logger
              = std::make_shared<events::Logger>(events::OutputMode::Silent);
            Document targetDoc;
            design::DesignGraph graph;
            design::TodoStore todos;
            std::string frozenNode;
            std::string openNode;

            explicit PoSightHarness()
                : targetDoc(logger)
            {
                EXPECT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
                frozenNode = graph.addNode(design::DesignNodeType::Component, "Accepted");
                openNode = graph.addNode(design::DesignNodeType::Component, "StillOpen");
            }

            /// @brief One component is accepted on the first attempt, the other needs a second
            void wireLeaf(DesignOrchestrator & orchestrator)
            {
                orchestrator.setLeafRunner(
                  [this](ComponentTask const & task,
                         std::size_t attempt,
                         std::string const &,
                         design::DesignGraph &,
                         design::TodoStore &,
                         io::CancellationToken const &)
                  {
                      if (task.nodeId == openNode)
                      {
                          LeafExecutionOutcome fail;
                          fail.loopCompleted = true;
                          fail.hasReport = true;
                          fail.componentValidation.passed = false;
                          // A fresh reason per attempt keeps the stalemate detector quiet, so the
                          // product owner is the one that ends the run.
                          fail.componentValidation.error = "Needs refinement " + task.nodeId
                                                          + "#" + std::to_string(attempt);
                          return fail;
                      }
                      return makePassingOutcome(task.nodeId, "leaf_only");
                  });
            }

            void wireVisual(DesignOrchestrator & orchestrator, bool judgePasses, bool vision)
            {
                orchestrator.setVisualCallbacks(
                  [](int, int, std::string const &, compute::ProjectionMode)
                    -> coro::task<design::ViewportCaptureResult>
                  {
                      co_return design::ViewportCaptureResult{
                        {std::byte{0x89}, std::byte{0x50}, std::byte{0x4e}, std::byte{0x47}},
                        nlohmann::json::object(),
                        {}};
                  },
                  [judgePasses](std::string const &,
                                std::string const &,
                                std::vector<std::string> const &,
                                std::vector<std::string> const &,
                                std::vector<std::pair<std::string, std::vector<std::byte>>> const &,
                                std::vector<std::pair<std::string, nlohmann::json>> const &,
                                std::vector<design::ReferenceImage> const &)
                    -> coro::task<design::VisualJudgeResult>
                  {
                      if (judgePasses)
                      {
                          co_return design::VisualJudgeResult{true, true, 0.9, "Clean", {}, ""};
                      }
                      co_return design::VisualJudgeResult{
                        true, false, 0.9, "Missing feature", {"No connector"}, ""};
                  },
                  vision);
            }

            OrchestratorConfig poConfig()
            {
                OrchestratorConfig cfg;
                cfg.composeIntoTargetDocument = false;
                cfg.runProductOwnerReview = true;
                cfg.maxRedesignsPerNode = 0;
                cfg.maxAttemptsPerNodePerIteration = 1;
                cfg.hardMaxIterations = 2;
                cfg.maxTotalModelTurns = 0;
                cfg.maxTotalToolCalls = 0;
                cfg.maxTotalWallTime = std::chrono::milliseconds(0);
                return cfg;
            }

            [[nodiscard]] std::vector<ComponentTask> tasks() const
            {
                return {ComponentTask{.nodeId = frozenNode}, ComponentTask{.nodeId = openNode}};
            }
        };
    } // namespace

    TEST(ProductOwnerReview_JudgePass, PromptCarriesOnlyTheIsometricView)
    {
        // Arrange
        PoSightHarness h;
        DesignOrchestrator orchestrator(h.graph, h.todos, &h.targetDoc);
        h.wireLeaf(orchestrator);
        h.wireVisual(orchestrator, /*judgePasses=*/true, /*vision=*/true);
        std::size_t imageCount = 0;
        std::size_t calls = 0;
        orchestrator.setOrchestratorProviderFactory(
          [&]() -> std::unique_ptr<IAiProvider>
          { return std::make_unique<PoImageCountingProvider>(imageCount, calls); });

        // Act
        auto const result = orchestrator.run(h.tasks(), h.poConfig(), io::CancellationToken{});

        // Assert: the run ends when the owner says so; one component stays open on purpose
        EXPECT_FALSE(result.completed);
        EXPECT_EQ(calls, 1u);
        EXPECT_EQ(imageCount, 1u);
        EXPECT_EQ(result.iterations.front().poImagesAttached, 1u);
    }

    TEST(ProductOwnerReview_JudgeFail, PromptCarriesAllFourViews)
    {
        // Arrange
        PoSightHarness h;
        DesignOrchestrator orchestrator(h.graph, h.todos, &h.targetDoc);
        h.wireLeaf(orchestrator);
        h.wireVisual(orchestrator, /*judgePasses=*/false, /*vision=*/true);
        std::size_t imageCount = 0;
        std::size_t calls = 0;
        orchestrator.setOrchestratorProviderFactory(
          [&]() -> std::unique_ptr<IAiProvider>
          { return std::make_unique<PoImageCountingProvider>(imageCount, calls); });

        // Act
        auto const result = orchestrator.run(h.tasks(), h.poConfig(), io::CancellationToken{});

        // Assert: a failed verdict widens the evidence the owner reads for itself
        EXPECT_EQ(calls, 1u);
        EXPECT_EQ(imageCount, 4u);
        EXPECT_EQ(result.iterations.front().poImagesAttached, 4u);
    }

    TEST(ProductOwnerReview_NoVision, PromptStaysTextOnly)
    {
        // Arrange
        PoSightHarness h;
        DesignOrchestrator orchestrator(h.graph, h.todos, &h.targetDoc);
        h.wireLeaf(orchestrator);
        h.wireVisual(orchestrator, /*judgePasses=*/true, /*vision=*/false);
        std::size_t imageCount = 0;
        std::size_t calls = 0;
        orchestrator.setOrchestratorProviderFactory(
          [&]() -> std::unique_ptr<IAiProvider>
          { return std::make_unique<PoImageCountingProvider>(imageCount, calls); });

        // Act
        auto const result = orchestrator.run(h.tasks(), h.poConfig(), io::CancellationToken{});

        // Assert
        EXPECT_EQ(calls, 1u);
        EXPECT_EQ(imageCount, 0u);
        EXPECT_EQ(result.iterations.front().poImagesAttached, 0u);
    }
} // namespace gladius::agent::tests
