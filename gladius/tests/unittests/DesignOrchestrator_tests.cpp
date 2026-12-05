#include "Document.h"
#include "EventLogger.h"
#include "ExpressionParser.h"
#include "ExpressionToGraphConverter.h"
#include "ProgramSnippetApplier.h"
#include "agent/DesignOrchestrator.h"
#include "design/DesignCatalogue.h"
#include "design/DesignGraph.h"
#include "design/DesignTools.h"
#include "design/ScratchDocument.h"
#include "design/TemplateSeed.h"
#include "design/TodoStore.h"
#include "io/CancellationToken.h"
#include "nodes/Assembly.h"
#include "tools/CheckpointManager.h"
#include "tools/ToolExecutor.h"
#include "tools/ToolRegistry.h"
#include "tools/TransactionManager.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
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
            outcome.scratchValidation.passed = true;
            outcome.scratchValidation.flatNodeCount = 12;
            outcome.importedFunctionName = fnName;
            return outcome;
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
        EXPECT_EQ(result.subAgentRuns, 3u);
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
        EXPECT_NE(result.error.find("declares interfaces but has no active configuration"),
                  std::string::npos) << result.error;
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

    TEST(ScratchComponentDocument_MergeAndCompose, BuildsValidMultiComponentAssembly)
    {
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        auto const seed = design::seedVolumetricTemplate(&targetDoc);
        ASSERT_TRUE(seed.success) << seed.error;

        design::ScratchComponentDocument scratchA(logger, nullptr);
        design::ScratchComponentDocument scratchB(logger, nullptr);
        std::string err;
        ASSERT_TRUE(scratchA.initialize(err)) << err;
        ASSERT_TRUE(scratchB.initialize(err)) << err;

        auto const valA = scratchA.validateStandalone();
        auto const valB = scratchB.validateStandalone();
        ASSERT_TRUE(valA.passed) << valA.error;
        ASSERT_TRUE(valB.passed) << valB.error;

        std::string fnA;
        std::string fnB;
        ASSERT_TRUE(scratchA.mergeInto(targetDoc, "", fnA, err)) << err;
        ASSERT_TRUE(scratchB.mergeInto(targetDoc, "", fnB, err)) << err;
        EXPECT_FALSE(fnA.empty());
        EXPECT_FALSE(fnB.empty());
        EXPECT_NE(fnA, fnB);
        // Without a requested function the root is imported, not an arbitrary helper.
        EXPECT_EQ(fnA.rfind("main", 0), 0u) << fnA;

        ASSERT_TRUE(design::composeMain3Union(targetDoc, {fnA, fnB}, err)) << err;
        auto const facts = design::collectRenderabilityFacts(&targetDoc);
        EXPECT_TRUE(facts.isRenderable()) << facts.blockersAsText();
    }

    TEST(ScratchComponentDocument_MergeTarget, NamedFunction_IsImportedInsteadOfTemplateRoot)
    {
        // Arrange: a leaf function next to the seeded template functions
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);

        design::ScratchComponentDocument scratch(logger, nullptr);
        std::string err;
        ASSERT_TRUE(scratch.initialize(err)) << err;
        ASSERT_NE(scratch.document(), nullptr);
        ASSERT_NE(scratch.document()->getAssembly(), nullptr);
        ExpressionParser parser;
        auto const applied = ProgramSnippetApplier::apply(
          "// Function: LeafPart (ID: 60)\n"
          "float LeafPart_60(vec3 pos) {\n"
          "  return length(pos) - 3.0;\n"
          "}\n",
          *scratch.document()->getAssembly(),
          parser);
        ASSERT_TRUE(applied.failed.empty()) << applied.failed.front().message;

        // Act
        std::string imported;
        ASSERT_TRUE(scratch.mergeInto(targetDoc, "LeafPart", imported, err)) << err;

        // Assert: the designed function is integrated, never the template root
        EXPECT_EQ(imported.rfind("LeafPart_", 0), 0u) << imported;
    }

    TEST(DesignOrchestrator_IncrementalComposition, MainReferencesFrozenComponentBeforeNextLeafRuns)
    {
        // Arrange: two independent components, each merging a seeded scratch function
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);

        design::DesignGraph graph;
        design::TodoStore todos;
        auto const firstId = graph.addNode(design::DesignNodeType::Component, "First");
        auto const secondId = graph.addNode(design::DesignNodeType::Component, "Second");

        std::string firstImported;
        bool mainReferencedFirstDuringSecondLeaf = false;
        DesignOrchestrator orchestrator(graph, todos, &targetDoc);
        orchestrator.setLeafRunner(
          [&](ComponentTask const & task,
              std::size_t,
              std::string const &,
              design::DesignGraph &,
              design::TodoStore &,
              io::CancellationToken const &)
          {
              LeafExecutionOutcome outcome = makePassingOutcome(task.nodeId);
              design::ScratchComponentDocument scratch(logger, nullptr);
              std::string err;
              if (!scratch.initialize(err))
              {
                  outcome.scratchValidation.passed = false;
                  outcome.scratchValidation.error = err;
                  return outcome;
              }
              if (!firstImported.empty() && targetDoc.getAssembly() != nullptr)
              {
                  auto const snippet = ExpressionToGraphConverter::convertProgramToSnippet(
                    *targetDoc.getAssembly());
                  mainReferencedFirstDuringSecondLeaf =
                    snippet.find(firstImported) != std::string::npos;
              }
              if (!scratch.mergeInto(targetDoc, "", outcome.importedFunctionName, err))
              {
                  outcome.scratchValidation.passed = false;
                  outcome.scratchValidation.error = err;
                  return outcome;
              }
              if (task.nodeId == firstId)
              {
                  firstImported = outcome.importedFunctionName;
              }
              return outcome;
          });

        OrchestratorConfig cfg;
        cfg.composeIntoTargetDocument = true;
        io::CancellationToken cancellation;

        // Act
        auto const result = orchestrator.run(
          {ComponentTask{.nodeId = firstId}, ComponentTask{.nodeId = secondId}}, cfg, cancellation);

        // Assert: main was recomposed after the first freeze, before the second leaf started
        ASSERT_TRUE(result.completed) << result.error;
        ASSERT_EQ(result.importedFunctions.size(), 2u);
        EXPECT_TRUE(mainReferencedFirstDuringSecondLeaf);
        auto const finalSnippet =
          ExpressionToGraphConverter::convertProgramToSnippet(*targetDoc.getAssembly());
        for (auto const & fnName : result.importedFunctions)
        {
            EXPECT_NE(finalSnippet.find(fnName), std::string::npos) << fnName;
        }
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
} // namespace gladius::agent::tests
