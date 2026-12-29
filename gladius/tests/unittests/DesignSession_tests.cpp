#include "agent/DesignSession.h"
#include "Document.h"
#include "EnvironmentVariableOverrides.h"
#include "EventLogger.h"
#include "TestDataPath.h"
#include "design/DesignCatalogue.h"
#include "design/DesignGraph.h"
#include "design/DesignTools.h"
#include "design/TemplateSeed.h"
#include "design/TodoStore.h"
#include "tools/CheckpointManager.h"
#include "tools/ToolExecutor.h"
#include "tools/ToolRegistry.h"
#include "tools/TransactionManager.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <thread>

namespace gladius::agent::tests
{
    namespace
    {
        struct SessionHarness
        {
            design::DesignGraph graph;
            design::TodoStore todos;
            design::DesignCatalogue catalogue;
            tools::TransactionManager transactions;
            tools::CheckpointManager checkpoints;
            design::DesignToolContext ctx;

            SessionHarness()
                : ctx{graph, catalogue, transactions, checkpoints}
            {
            }
        };

        /// @brief First trace record of the given type, empty object when none exists
        nlohmann::json findTraceRecord(std::vector<nlohmann::json> const & records,
                                       std::string const & type)
        {
            for (auto const & record : records)
            {
                if (record.value("type", std::string{}) == type)
                {
                    return record;
                }
            }
            return {};
        }

        /// @brief Adds a requirement and one acceptance checklist entry
        void addRequirementsWithChecklist(SessionHarness & harness)
        {
            (void) harness.graph.addRequirement("Envelope <= 100 mm", "geometry", true);
            design::ChecklistEntry entry;
            entry.label = "bounding box within 100 mm";
            entry.kind = design::ChecklistKind::Geometry;
            (void) harness.todos.addItem("Acceptance", "checklist", {entry});
        }

        /// @brief Writes a three-milestone plan; returns why it failed, empty on success
        std::string addPlan(SessionHarness & harness,
                            std::vector<std::string> const & requirementIds,
                            std::vector<std::string> const & verification = {"check_printability"})
        {
            std::vector<design::PlanMilestone> milestones(3);
            for (std::size_t i = 0; i < milestones.size(); ++i)
            {
                milestones[i].title = "Step " + std::to_string(i + 1);
                milestones[i].doneWhen = "observable check " + std::to_string(i + 1);
                milestones[i].verification = verification;
            }
            for (std::size_t i = 0; i < requirementIds.size(); ++i)
            {
                milestones[i % milestones.size()].addressesRequirements.push_back(
                  requirementIds[i]);
            }
            std::string reason;
            if (!harness.graph.plan().create(
                  "Build the requested part.", {"stays in bounds"}, {}, milestones, {}, {}, &reason))
            {
                return reason;
            }
            (void) harness.graph.plan().activateMilestone("m1");
            return {};
        }

        /// @brief Adds one leaf that satisfies the decomposition gate
        std::string addReadyLeaf(SessionHarness & harness)
        {
            std::vector<std::string> addressed;
            for (auto const & requirement : harness.graph.requirements())
            {
                addressed.push_back(requirement.id);
            }
            auto const bodyId = harness.graph.addNode(
              design::DesignNodeType::Component, "Body", "", std::move(addressed));
            auto const variantId = harness.graph.createVariant(
              bodyId, "Shell", "one hollow shell", design::FidelityLevel::Symbolic);
            design::Interface iface;
            iface.name = "baseMount";
            iface.kind = "mount";
            iface.specification = {{"envelopeMm", 100.0}};
            (void) harness.graph.defineInterface(variantId, iface);
            design::ChecklistEntry entry;
            entry.label = "wall >= 1.2 mm";
            entry.kind = design::ChecklistKind::Manufacturing;
            entry.scopeNodeId = bodyId;
            (void) harness.todos.addItem("Body acceptance", "checklist", {entry});
            return bodyId;
        }
    } // namespace

    TEST(DesignSession_SimpleRequestClassifier, PrimitivesAreSimpleAndCompoundRequestsAreNot)
    {
        // One obvious primitive with a dimension: the hierarchy only adds ceremony
        EXPECT_TRUE(isSimpleDesignRequest("create a sphere with 12.34 mm radius"));
        EXPECT_TRUE(isSimpleDesignRequest("Make a box 10 x 10 x 10 mm"));
        EXPECT_TRUE(isSimpleDesignRequest("cylinder diameter 20 mm"));

        // Compound, feature-bearing or open requests keep the full session
        EXPECT_FALSE(isSimpleDesignRequest(
          "Design a two-part wheel assembly with a tyre and a rim, 40 mm diameter"));
        EXPECT_FALSE(isSimpleDesignRequest(
          "Create a 3x4 LEGO compatible brick with studs and a hollow underside"));
        EXPECT_FALSE(isSimpleDesignRequest(
          "Create a sphere with a 5 mm radius intersected with a gyroid lattice"));
        EXPECT_FALSE(isSimpleDesignRequest(
          "Design an air-cooled CPU heatsink for dual 120 mm fans with a graded TPMS core"));
        EXPECT_FALSE(isSimpleDesignRequest("make it nicer"));
        EXPECT_FALSE(isSimpleDesignRequest("create a sphere"));
    }

    TEST(DesignSession_DeriveComponentTasks, OnlyLeafNodesBecomeTasks)
    {
        // Arrange
        design::DesignGraph graph;
        auto const wheel = graph.addNode(design::DesignNodeType::Component, "Wheel");
        (void) graph.addNode(design::DesignNodeType::Feature, "Tread", wheel);
        (void) graph.addNode(design::DesignNodeType::Component, "Frame");

        // Act
        auto const tasks = DesignSession::deriveComponentTasks(graph);

        // Assert: the assembly node is not a task; its leaves are
        EXPECT_EQ(tasks.size(), 2u);
        for (auto const & task : tasks)
        {
            EXPECT_NE(task.nodeId, wheel);
        }
    }

    TEST(DesignSession_RequirementsGate, MissingChecklist_IsRejected)
    {
        // Arrange
        SessionHarness harness;
        (void) harness.graph.addRequirement("Envelope <= 100 mm", "geometry", true);

        // Act
        auto const error = requirementsPhaseGate(harness.graph, harness.todos);

        // Assert
        EXPECT_NE(error.find("checklist"), std::string::npos);
    }

    TEST(DesignSession_DesignPlanGate, EmptyPlan_IsRejected)
    {
        // Arrange
        SessionHarness harness;

        // Act
        auto const error = designPlanGate(harness.graph, harness.todos);

        // Assert
        EXPECT_NE(error.find("create_design_plan"), std::string::npos) << error;
    }

    TEST(DesignSession_DesignPlanGate, CompletePlan_IsAccepted)
    {
        // Arrange
        SessionHarness harness;
        auto const requirementId =
          harness.graph.addRequirement("Envelope <= 100 mm", "geometry", true);
        ASSERT_TRUE(addPlan(harness, {requirementId}).empty());

        // Act
        auto const error = designPlanGate(harness.graph, harness.todos);

        // Assert
        EXPECT_TRUE(error.empty()) << error;
    }

    TEST(DesignSession_DesignPlanGate, MandatoryRequirementNotAddressed_IsRejected)
    {
        // Arrange
        SessionHarness harness;
        auto const requirementId =
          harness.graph.addRequirement("Envelope <= 100 mm", "geometry", true);
        ASSERT_TRUE(addPlan(harness, {}).empty());

        // Act
        auto const error = designPlanGate(harness.graph, harness.todos);

        // Assert
        EXPECT_NE(error.find(requirementId), std::string::npos) << error;
        EXPECT_NE(error.find("addressesRequirements"), std::string::npos) << error;
    }

    TEST(DesignSession_DesignPlanGate, UnresolvableVerificationAnchor_IsRejected)
    {
        // Arrange
        SessionHarness harness;
        auto const requirementId =
          harness.graph.addRequirement("Envelope <= 100 mm", "geometry", true);
        ASSERT_TRUE(addPlan(harness, {requirementId}, {"looks about right"}).empty());

        // Act
        auto const error = designPlanGate(harness.graph, harness.todos);

        // Assert
        EXPECT_NE(error.find("looks about right"), std::string::npos) << error;
        EXPECT_NE(error.find("check_printability"), std::string::npos) << error;
    }

    TEST(DesignSession_DesignPlanGate, ChecklistLabel_ResolvesAsVerificationAnchor)
    {
        // Arrange
        SessionHarness harness;
        addRequirementsWithChecklist(harness);
        auto const requirementId = harness.graph.requirements().front().id;
        ASSERT_TRUE(addPlan(harness, {requirementId}, {"bounding box within 100 mm"}).empty());

        // Act
        auto const error = designPlanGate(harness.graph, harness.todos);

        // Assert
        EXPECT_TRUE(error.empty()) << error;
    }

    TEST(DesignSession_DesignPlanGate, ChecklistKind_ResolvesAsVerificationAnchor)
    {
        // Arrange: "geometry" is the kind of the checklist entry, a natural anchor to write
        SessionHarness harness;
        addRequirementsWithChecklist(harness);
        auto const requirementId = harness.graph.requirements().front().id;
        ASSERT_TRUE(addPlan(harness, {requirementId}, {"geometry"}).empty());

        // Act
        auto const error = designPlanGate(harness.graph, harness.todos);

        // Assert
        EXPECT_TRUE(error.empty()) << error;
    }

    TEST(DesignSession_DecompositionGate, LeafWithoutContract_ReportsEveryGap)
    {
        // Arrange
        SessionHarness harness;
        (void) harness.graph.addNode(design::DesignNodeType::Component, "Body");

        // Act
        auto const error = decompositionPhaseGate(harness.graph, harness.todos);

        // Assert: the model gets one message naming variant and checklist entry (a single leaf
        // needs no interface)
        EXPECT_NE(error.find("'Body'"), std::string::npos) << error;
        EXPECT_NE(error.find("create_variant"), std::string::npos) << error;
        EXPECT_NE(error.find("checklist entry scoped to"), std::string::npos) << error;
        EXPECT_NE(error.find("scopeNodeId"), std::string::npos) << error;
        EXPECT_EQ(error.find("interface"), std::string::npos) << error;
    }

    TEST(DesignSession_DecompositionGate, MissingRequirementCoverage_IsRejected)
    {
        SessionHarness harness;
        (void) harness.graph.addRequirement("Envelope <= 100 mm", "geometry", true);
        auto const bodyId = harness.graph.addNode(design::DesignNodeType::Component, "Body");
        (void) harness.graph.createVariant(
          bodyId, "Shell", "shell", design::FidelityLevel::Symbolic);
        design::ChecklistEntry entry;
        entry.label = "wall >= 1.2 mm";
        entry.kind = design::ChecklistKind::Manufacturing;
        entry.scopeNodeId = bodyId;
        (void) harness.todos.addItem("Body acceptance", "checklist", {entry});

        auto const error = decompositionPhaseGate(harness.graph, harness.todos);
        EXPECT_NE(error.find("req_1"), std::string::npos) << error;

        ASSERT_TRUE(harness.graph.setNodeAddressedRequirements(bodyId, {"req_1"}));
        EXPECT_TRUE(decompositionPhaseGate(harness.graph, harness.todos).empty());
    }

    TEST(DesignSession_DecompositionGate, SingleLeafWithoutInterface_IsAccepted)
    {
        // Arrange: one primitive has nothing to mate with, so an interface would be invented
        SessionHarness harness;
        auto const bodyId = harness.graph.addNode(design::DesignNodeType::Component, "Body");
        (void) harness.graph.createVariant(
          bodyId, "Sphere", "analytic sphere", design::FidelityLevel::Detailed);
        design::ChecklistEntry entry;
        entry.label = "equatorial area 478 mm2";
        entry.kind = design::ChecklistKind::PlaneIntersection;
        entry.scopeNodeId = bodyId;
        (void) harness.todos.addItem("Body acceptance", "checklist", {entry});

        // Act / Assert
        EXPECT_TRUE(decompositionPhaseGate(harness.graph, harness.todos).empty());
    }

    TEST(DesignSession_DecompositionGate, MultiLeafMissingInterface_IsRejected)
    {
        // Arrange: two leaves mate, so both need a contract
        SessionHarness harness;
        (void) addReadyLeaf(harness);
        auto const secondId = harness.graph.addNode(design::DesignNodeType::Component, "Shaft");
        (void) harness.graph.createVariant(
          secondId, "Pin", "plain pin", design::FidelityLevel::Symbolic);
        design::ChecklistEntry entry;
        entry.label = "bore 6 mm";
        entry.kind = design::ChecklistKind::Interface;
        entry.scopeNodeId = secondId;
        (void) harness.todos.addItem("Shaft acceptance", "checklist", {entry});

        // Act
        auto const error = decompositionPhaseGate(harness.graph, harness.todos);

        // Assert
        EXPECT_NE(error.find("'Shaft'"), std::string::npos) << error;
        EXPECT_NE(error.find("interface"), std::string::npos) << error;
    }

    TEST(DesignSession_DecompositionGate, ReadyLeaf_IsAccepted)
    {
        // Arrange
        SessionHarness harness;
        (void) addReadyLeaf(harness);

        // Act / Assert
        EXPECT_TRUE(decompositionPhaseGate(harness.graph, harness.todos).empty());
    }

    TEST(DesignSession_Run, PhaseRunner_CreatesRequirementsAndComponentTasks)
    {
        // Arrange
        SessionHarness harness;
        DesignSession session(harness.ctx, harness.graph, harness.todos, nullptr);
        session.setPhaseRunner(
          [&harness](AgentRole role, std::string const &, AgentLimits const &)
          {
              SessionPhaseOutcome outcome;
              outcome.completed = true;
              if (role == AgentRole::Requirements)
              {
                  addRequirementsWithChecklist(harness);
              }
              else if (role == AgentRole::Decomposition)
              {
                  (void) addReadyLeaf(harness);
              }
              return outcome;
          });

        DesignSessionConfig config;
        config.runComponents = false;
        config.finishAtEnd = false;

        // Act
        auto const result = session.run("Design a bracket", config, io::CancellationToken{});

        // Assert
        EXPECT_TRUE(result.completed) << result.error;
        EXPECT_TRUE(result.error.empty());
        EXPECT_EQ(harness.graph.requirements().size(), 1u);
        ASSERT_EQ(result.componentTasks.size(), 1u);
    }

    TEST(DesignSession_Run, HierarchicalSkipsConceptPhaseEvenWhenDesignPlanEnabled)
    {
        SessionHarness harness;
        DesignSession session(harness.ctx, harness.graph, harness.todos, nullptr);
        std::vector<AgentRole> roles;
        session.setPhaseRunner(
          [&](AgentRole role, std::string const &, AgentLimits const &)
          {
              SessionPhaseOutcome outcome;
              outcome.completed = true;
              roles.push_back(role);
              if (role == AgentRole::Requirements)
              {
                  addRequirementsWithChecklist(harness);
              }
              else if (role == AgentRole::Decomposition)
              {
                  (void) addReadyLeaf(harness);
              }
              return outcome;
          });

        DesignSessionConfig config;
        config.runComponents = false;
        config.finishAtEnd = false;
        config.runConcept = true;
        config.designPlanMode = DesignPlanMode::Full;

        auto const result = session.run("Design a bracket", config, io::CancellationToken{});

        EXPECT_TRUE(result.completed) << result.error;
        EXPECT_TRUE(std::find(roles.begin(), roles.end(), AgentRole::Concept) == roles.end());
        EXPECT_TRUE(harness.graph.plan().empty());
        EXPECT_EQ(result.conceptTurns, 0u);
    }

    TEST(DesignSession_Run, LibrarianRunsAfterDecompositionAndFeedsCandidates)
    {
        // Arrange: a sandbox library the librarian prompt can list
        auto const root =
          std::filesystem::temp_directory_path() / "gladius_librarian_session_test";
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root / "widgets");
        std::filesystem::copy_file(
          gladius::tests::resolveTestDataPath("testdata/SimpleGyroid.3mf"),
          root / "widgets" / "gyroid_widget.3mf",
          std::filesystem::copy_options::overwrite_existing);
        gladius::tests::setEnvironmentVariable("GLADIUS_USER_LIBRARY_DIR", root.string());

        SessionHarness harness;
        DesignSession session(harness.ctx, harness.graph, harness.todos, nullptr);
        std::vector<AgentRole> roles;
        std::string librarianPrompt;
        session.setPhaseRunner(
          [&](AgentRole role, std::string const & prompt, AgentLimits const &)
          {
              SessionPhaseOutcome outcome;
              outcome.completed = true;
              roles.push_back(role);
              if (role == AgentRole::Requirements)
              {
                  addRequirementsWithChecklist(harness);
              }
              else if (role == AgentRole::Decomposition)
              {
                  (void) addReadyLeaf(harness);
              }
              else if (role == AgentRole::Librarian)
              {
                  librarianPrompt = prompt;
                  harness.ctx.librarySelection["body"] = {
                    design::LibraryRef{"widgets", "gyroid_widget", "gyroid", {}, 24}};
              }
              return outcome;
          });

        DesignSessionConfig config;
        config.runComponents = false;
        config.finishAtEnd = false;

        // Act
        auto const result = session.run("Design a bracket", config, io::CancellationToken{});
        gladius::tests::unsetEnvironmentVariable("GLADIUS_USER_LIBRARY_DIR");
        std::filesystem::remove_all(root);

        // Assert: the librarian runs between decomposition and components, sees the component
        // and the whole catalogue, and its selection reaches the task
        ASSERT_TRUE(result.completed) << result.error;
        auto const librarian = std::find(roles.begin(), roles.end(), AgentRole::Librarian);
        ASSERT_NE(librarian, roles.end());
        auto const decomposition =
          std::find(roles.begin(), roles.end(), AgentRole::Decomposition);
        ASSERT_NE(decomposition, roles.end());
        EXPECT_LT(decomposition, librarian);
        EXPECT_NE(librarianPrompt.find("body"), std::string::npos);
        EXPECT_NE(librarianPrompt.find("gyroid_widget"), std::string::npos);
        ASSERT_EQ(result.componentTasks.size(), 1u);
        ASSERT_EQ(result.componentTasks[0].libraryCandidates.size(), 1u);
        EXPECT_EQ(result.componentTasks[0].libraryCandidates[0].functionId, 24u);
    }

    TEST(DesignSession_Run, LibrarianFailure_DoesNotAbortTheDesign)
    {
        // Arrange
        SessionHarness harness;
        DesignSession session(harness.ctx, harness.graph, harness.todos, nullptr);
        session.setPhaseRunner(
          [&harness](AgentRole role, std::string const &, AgentLimits const &)
          {
              SessionPhaseOutcome outcome;
              outcome.completed = true;
              if (role == AgentRole::Requirements)
              {
                  addRequirementsWithChecklist(harness);
              }
              else if (role == AgentRole::Decomposition)
              {
                  (void) addReadyLeaf(harness);
              }
              else if (role == AgentRole::Librarian)
              {
                  outcome.completed = false;
                  outcome.error = "no catalog";
              }
              return outcome;
          });

        DesignSessionConfig config;
        config.runComponents = false;
        config.finishAtEnd = false;

        // Act
        auto const result = session.run("Design a bracket", config, io::CancellationToken{});

        // Assert: advisory only
        EXPECT_TRUE(result.completed) << result.error;
        EXPECT_EQ(result.librarianError, "no catalog");
        ASSERT_EQ(result.componentTasks.size(), 1u);
        EXPECT_TRUE(result.componentTasks[0].libraryCandidates.empty());
    }

    TEST(DesignSession_Run, IncompleteDecomposition_FailsBeforeComponentPhase)
    {
        // Arrange: a leaf without variant, interface or checklist entry
        SessionHarness harness;
        DesignSession session(harness.ctx, harness.graph, harness.todos, nullptr);
        session.setPhaseRunner(
          [&harness](AgentRole role, std::string const &, AgentLimits const &)
          {
              SessionPhaseOutcome outcome;
              outcome.completed = true;
              if (role == AgentRole::Requirements)
              {
                  addRequirementsWithChecklist(harness);
              }
              else if (role == AgentRole::Decomposition)
              {
                  (void) harness.graph.addNode(design::DesignNodeType::Component, "Body");
              }
              return outcome;
          });

        DesignSessionConfig config;
        config.runComponents = false;
        config.finishAtEnd = false;

        // Act
        auto const result = session.run("Design a bracket", config, io::CancellationToken{});

        // Assert
        EXPECT_FALSE(result.completed);
        EXPECT_NE(result.error.find("Decomposition incomplete"), std::string::npos) << result.error;
    }

    TEST(DesignSession_Run, LimitHit_ParksAndContinuesInsteadOfFailing)
    {
        // Arrange: the requirements phase hits its tool-call cap; the run control must park the
        // phase so the host can continue it instead of the session failing outright. The phase
        // satisfies its gate up front so the continued run can finish via report_subtask.
        SessionHarness harness;
        addRequirementsWithChecklist(harness);
        DesignSession session(harness.ctx, harness.graph, harness.todos, nullptr);

        // Two cap-filling calls per turn, then report_subtask: the first segment parks on the
        // tool cap, the continued segment reports completion and the phase ends.
        struct CyclingProvider final : IAiProvider
        {
            [[nodiscard]] std::string name() const override
            {
                return "cycling";
            }

            coro::task<CompletionResponse> complete(CompletionRequest const &,
                                                    TextDeltaCallback,
                                                    io::CancellationToken const &) override
            {
                const std::size_t turn = turns++;
                if (turn < 2)
                {
                    co_return CompletionResponse{
                      "Working " + std::to_string(turn),
                      {ToolCall{"s" + std::to_string(turn) + "a", "get_design_summary", {}},
                       ToolCall{"s" + std::to_string(turn) + "b", "get_model_summary", {}}},
                      "tool_calls",
                      true,
                      ""};
                }
                co_return CompletionResponse{
                  "Requirements are recorded and checked.",
                  {ToolCall{"done", "report_subtask", {{"summary", "done"}}}},
                  "tool_calls",
                  true,
                  ""};
            }

          private:
            std::size_t turns = 0;
        };
        session.setProviderFactory(
          []() -> std::unique_ptr<IAiProvider> { return std::make_unique<CyclingProvider>(); });

        DesignSessionConfig config;
        config.autonomy = AutonomyLevel::AskAtMajorDecisions;
        config.requirementsLimits.maxToolCalls = 2;
        config.runDecomposition = false;
        config.runComponents = false;
        config.finishAtEnd = false;

        AgentRunControl runControl;
        session.setRunControl(&runControl);
        AgentEventQueue queue;
        session.setEventQueue(&queue);

        // Act: the host keeps continuing every parked run until the session returns
        std::atomic_bool finished{false};
        std::thread resumer([&]() {
            while (!finished.load())
            {
                if (runControl.isPaused())
                {
                    runControl.resume(false);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });
        auto const result = session.run("Design a bracket", config, io::CancellationToken{});
        finished = true;
        resumer.join();

        // Assert: the limit surfaced as a parkable event, and the continued run completed the
        // phase instead of failing the session
        bool sawToolCallLimit = false;
        for (auto const & ev : queue.drain())
        {
            if (auto const * lim = std::get_if<AgentLimitReachedEvent>(&ev);
                lim != nullptr && lim->kind == AgentLimitKind::ToolCalls)
            {
                sawToolCallLimit = true;
            }
        }
        EXPECT_TRUE(sawToolCallLimit);
        EXPECT_TRUE(result.error.empty()) << result.error;
        EXPECT_TRUE(result.completed);
    }

    TEST(DesignSession_Run, UncheckedChecklistEntry_PreventsFinish)
    {
        // Arrange
        SessionHarness harness;
        DesignSession session(harness.ctx, harness.graph, harness.todos, nullptr);
        session.setPhaseRunner(
          [&harness](AgentRole role, std::string const &, AgentLimits const &)
          {
              SessionPhaseOutcome outcome;
              outcome.completed = true;
              if (role == AgentRole::Requirements)
              {
                  (void) harness.graph.addRequirement("Wall >= 1.2 mm", "geometry", true);
                  design::ChecklistEntry entry;
                  entry.label = "wall thickness at the base";
                  (void) harness.todos.addItem("Acceptance", "checklist", {entry});
              }
              else if (role == AgentRole::Decomposition)
              {
                  (void) addReadyLeaf(harness);
              }
              return outcome;
          });

        DesignSessionConfig config;
        config.runComponents = false;
        config.finishAtEnd = true;

        // Act
        auto const result = session.run("Design a bracket", config, io::CancellationToken{});

        // Assert
        EXPECT_FALSE(result.completed);
        EXPECT_NE(result.error.find("Unchecked checklist entry"), std::string::npos);
        EXPECT_NE(harness.graph.phase(), design::DesignPhase::Complete);
    }

    TEST(DesignSession_DeriveTasks, BooleanFeatureNode_DependsOnTargetsAndSkipsLeafRun)
    {
        // Arrange: two component leaves and a declarative intersection Feature targeting both
        SessionHarness harness;
        auto const compA = harness.graph.addNode(design::DesignNodeType::Component, "Box");
        auto const compB = harness.graph.addNode(design::DesignNodeType::Component, "Gyroid");
        auto const feat =
          harness.graph.addNode(design::DesignNodeType::Feature, "Box INTERSECT Gyroid", "");
        harness.graph.setNodeComposition(
          feat, design::CompositionMode::Intersection, 0.0, {compA, compB});

        // Act
        auto const tasks = DesignSession::deriveComponentTasks(harness.graph);

        // Assert: Feature depends on both target leaves
        ASSERT_EQ(tasks.size(), 3u);
        auto const featIt = std::find_if(tasks.begin(),
                                         tasks.end(),
                                         [&](ComponentTask const & t) { return t.nodeId == feat; });
        ASSERT_NE(featIt, tasks.end());
        ASSERT_EQ(featIt->dependsOn.size(), 2u);
        EXPECT_EQ(featIt->dependsOn[0], compA);
        EXPECT_EQ(featIt->dependsOn[1], compB);
    }

    TEST(DesignSession_DeriveTasks, FeatureTargetingAncestor_DependsOnSolidLeavesOnly)
    {
        // Arrange: features that modify the whole assembly target the system node, which is
        // not a task and therefore never freezes
        SessionHarness harness;
        auto const system = harness.graph.addNode(design::DesignNodeType::System, "Assembly");
        auto const body = harness.graph.addNode(design::DesignNodeType::Component, "Body", system);
        auto const studs = harness.graph.addNode(design::DesignNodeType::Feature, "Studs", system);
        auto const cavity =
          harness.graph.addNode(design::DesignNodeType::Feature, "Cavity", system);
        harness.graph.setNodeComposition(studs, design::CompositionMode::Union, 0.0, {system});
        harness.graph.setNodeComposition(
          cavity, design::CompositionMode::Difference, 0.0, {system});

        // Act
        auto const tasks = DesignSession::deriveComponentTasks(harness.graph);

        // Assert: features wait for the solid leaf, never for the non-task system or each other,
        // and the returned list is already in execution order
        ASSERT_EQ(tasks.size(), 3u);
        EXPECT_EQ(tasks.front().nodeId, body);
        for (auto const & task : tasks)
        {
            if (task.nodeId == body)
            {
                EXPECT_TRUE(task.dependsOn.empty());
                continue;
            }
            ASSERT_EQ(task.dependsOn.size(), 1u) << task.nodeId;
            EXPECT_EQ(task.dependsOn[0], body);
        }
    }

    TEST(DesignSession_DeriveTasks, MutualFeatureTargets_KeepBothInsteadOfDroppingThem)
    {
        // Arrange: two features that target each other, which is a dependency cycle
        SessionHarness harness;
        auto const first = harness.graph.addNode(design::DesignNodeType::Feature, "First");
        auto const second = harness.graph.addNode(design::DesignNodeType::Feature, "Second");
        harness.graph.setNodeComposition(first, design::CompositionMode::Union, 0.0, {second});
        harness.graph.setNodeComposition(second, design::CompositionMode::Union, 0.0, {first});

        // Act
        auto const tasks = DesignSession::deriveComponentTasks(harness.graph);

        // Assert: a cycle must not hang or drop tasks; the orchestrator's fallback runs them
        ASSERT_EQ(tasks.size(), 2u);
        EXPECT_EQ(tasks[0].nodeId, first);
        EXPECT_EQ(tasks[1].nodeId, second);
    }

    TEST(DesignSession_Run, ProviderThrowsDuringRolePhase_SubtaskGateIsCleared)
    {
        // Arrange: a provider that blows up mid-run while the requirements phase gate is armed
        struct ThrowingProvider final : IAiProvider
        {
            [[nodiscard]] std::string name() const override
            {
                return "throwing";
            }

            coro::task<CompletionResponse> complete(CompletionRequest const &,
                                                    TextDeltaCallback,
                                                    io::CancellationToken const &) override
            {
                throw std::runtime_error{"provider exploded"};
                co_return CompletionResponse{};
            }
        };

        SessionHarness harness;
        DesignSession session(harness.ctx, harness.graph, harness.todos, nullptr);
        session.setProviderFactory([]() -> std::unique_ptr<IAiProvider>
                                   { return std::make_unique<ThrowingProvider>(); });

        // Act: the throw escapes runRolePhase and propagates through run()
        EXPECT_THROW({ (void) session.run("Design a bracket",
                                          DesignSessionConfig{},
                                          io::CancellationToken{}); },
                     std::runtime_error);

        // Assert: the phase gate must not outlive the failed run, otherwise a later phase
        // would be gated by the requirements criteria installed for the dead run
        EXPECT_FALSE(static_cast<bool>(harness.ctx.subtaskGate));
    }

    TEST(DesignSession_ConversationReuse, SharedAcrossAllRuns_RunsPhasesOnOneTimeline)
    {
        // Arrange: requirements and decomposition both go through the real phase path; the
        // provider records every request and answers without completing a gate
        auto recordingRequests = std::make_shared<std::vector<CompletionRequest>>();
        struct RecordingPhaseProvider final : IAiProvider
        {
            explicit RecordingPhaseProvider(std::shared_ptr<std::vector<CompletionRequest>> requestsArg)
                : requests(std::move(requestsArg))
            {
            }

            std::shared_ptr<std::vector<CompletionRequest>> requests;

            [[nodiscard]] std::string name() const override
            {
                return "recording_phase";
            }

            coro::task<CompletionResponse> complete(CompletionRequest const & request,
                                                    TextDeltaCallback,
                                                    io::CancellationToken const &) override
            {
                requests->push_back(request);
                co_return CompletionResponse{"Done", {}, "stop", true, ""};
            }
        };

        SessionHarness harness;
        DesignSession session(harness.ctx, harness.graph, harness.todos, nullptr);
        session.setProviderFactory(
          [requests = recordingRequests]() -> std::unique_ptr<IAiProvider>
          { return std::make_unique<RecordingPhaseProvider>(requests); });

        DesignSessionConfig config;
        config.orchestrator.conversationReuse = ConversationReuse::SharedAcrossAllRuns;
        std::vector<std::byte> const section{std::byte{0x89}, std::byte{0x50}};
        config.requirementsImages.push_back({section, "image/png"});
        harness.ctx.supportsVision = true;
        config.runDecomposition = false;
        config.runComponents = false;

        // Act: the requirements phase fails its gate (the provider wrote no requirements), so the
        // session stops there without leaving the shared path
        auto const result = session.run("Design a bracket", config, io::CancellationToken{});
        EXPECT_FALSE(result.completed);

        // Assert: the shared timeline carries the phase prompt
        EXPECT_FALSE(recordingRequests->empty());
        bool sawRequirementsPrompt = false;
        bool sawSectionWithPrompt = false;
        for (auto const & request : *recordingRequests)
        {
            for (auto const & message : request.messages)
            {
                for (auto const & part : message.parts)
                {
                    auto const * text = std::get_if<TextContent>(&part);
                    if (text != nullptr && text->text.find("PHASE: REQUIREMENTS") != std::string::npos)
                    {
                        sawRequirementsPrompt = true;
                        sawSectionWithPrompt |= std::ranges::any_of(message.parts,
                          [&section](Content const & candidate)
                          {
                              auto const * image = std::get_if<ImageContent>(&candidate);
                              return image && image->mimeType == "image/png" && image->data == section;
                          });
                    }
                }
            }
        }
        EXPECT_TRUE(sawRequirementsPrompt);
        EXPECT_TRUE(sawSectionWithPrompt);
    }

    TEST(DesignSession_ContinuousDevelop, RunsRequirementsThenSingleDevelopAndFinishes)
    {
        // Arrange: provider runs Requirements phase, then a single ContinuousDevelop phase calling
        // finish_design (no Decomposition/Librarian/Orchestrator runs).
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        SessionHarness harness;
        design::DesignToolContext ctx{
          harness.graph, harness.catalogue, harness.transactions, harness.checkpoints, &targetDoc};
        ctx.todos = &harness.todos;

        bool sawUserGoalInDevelopContext = false;
        bool sawAiDerivedRequirementInDevelopContext = false;

        class ContinuousProvider final : public IAiProvider
        {
          public:
            ContinuousProvider(std::size_t & step,
                               bool & sawUserGoal,
                               bool & sawAiDerivedRequirement)
              : m_step(step),
                m_sawUserGoal(sawUserGoal),
                m_sawAiDerivedRequirement(sawAiDerivedRequirement)
            {
            }
            std::string name() const override { return "continuous-mock"; }
            coro::task<CompletionResponse> complete(CompletionRequest const & req,
                                                    TextDeltaCallback,
                                                    io::CancellationToken const &) override
            {
                std::string userText;
                std::string allText;
                for (std::size_t messageIndex = 0; messageIndex < req.messages.size(); ++messageIndex)
                {
                    for (auto const & part : req.messages[messageIndex].parts)
                    {
                        if (auto const * t = std::get_if<TextContent>(&part))
                        {
                            allText += t->text;
                            if (messageIndex == 0)
                            {
                                userText += t->text;
                            }
                        }
                    }
                }
                std::size_t const step = m_step++;
                if (userText.find("PHASE: REQUIREMENTS") != std::string::npos)
                {
                    if (step == 0)
                    {
                        co_return CompletionResponse{
                          "Req",
                          {ToolCall{"r1",
                                    "add_requirement",
                                    {{"category", "functional"},
                                     {"description", "Radius 5 mm sphere"},
                                     {"mandatory", true}}},
                           ToolCall{"r2",
                                    "create_todo_list",
                                    {{"items",
                                      {{{"title", "Verify"},
                                        {"description", "Check geometry"},
                                        {"checklist",
                                         nlohmann::json::array(
                                           {nlohmann::json{{"kind", "renderability"},
                                                           {"label", "Model is renderable"}}})}}}}}}},
                          "tool_calls",
                          true,
                          ""};
                    }
                    co_return CompletionResponse{
                      "Report",
                      {ToolCall{"r3",
                                "report_subtask",
                                {{"summary", "Requirements ready"}}}},
                      "tool_calls",
                      true,
                      ""};
                }
                m_sawUserGoal = allText.find(
                                  "User goal (source of truth): Design a 5mm sphere")
                                != std::string::npos;
                m_sawAiDerivedRequirement
                  = allText.find("req_1 [functional, mandatory, AI-derived]")
                    != std::string::npos;
                co_return CompletionResponse{
                  "Finish",
                  {ToolCall{"f1", "finish_design", nlohmann::json::object()}},
                  "tool_calls",
                  true,
                  ""};
            }
          private:
            std::size_t & m_step;
            bool & m_sawUserGoal;
            bool & m_sawAiDerivedRequirement;
        };

        std::size_t step = 0;
        DesignSession session(ctx, harness.graph, harness.todos, &targetDoc);
        session.setProviderFactory(
          [&]() -> std::unique_ptr<IAiProvider> {
              return std::make_unique<ContinuousProvider>(
                step, sawUserGoalInDevelopContext, sawAiDerivedRequirementInDevelopContext);
          });

        DesignSessionConfig config;
        config.continuousDevelop = true;
        config.designPlanMode = DesignPlanMode::Off;
        config.developLimits.maxModelTurns = 8;

        // Act
        auto const result = session.run("Design a 5mm sphere", config, io::CancellationToken{});

        // Assert
        EXPECT_TRUE(result.completed) << result.error;
        EXPECT_GT(result.requirementsTurns, 0u);
        EXPECT_EQ(result.decompositionTurns, 0u);
        EXPECT_GT(result.developTurns, 0u);
        EXPECT_TRUE(sawUserGoalInDevelopContext);
        EXPECT_TRUE(sawAiDerivedRequirementInDevelopContext);
        EXPECT_EQ(harness.graph.phase(), design::DesignPhase::Complete);
    }

    TEST(DesignSession_ContinuousDevelop, FallsBackToFinishAtEndWhenLoopStopsWithoutFinishDesign)
    {
        // Arrange: develop loop stops on turn limit before calling finish_design, while the
        // template geometry and checklist already satisfy finish_design.
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        SessionHarness harness;
        design::DesignToolContext ctx{
          harness.graph, harness.catalogue, harness.transactions, harness.checkpoints, &targetDoc};
        ctx.todos = &harness.todos;
        ASSERT_TRUE(harness.graph.addRequirement("Renderable solid", "functional", true).size() > 0);
        harness.todos.addItem(
          "Verify",
          "Check geometry",
          {design::ChecklistEntry{.label = "Model is renderable",
                                  .kind = design::ChecklistKind::Renderability}});

        class NoFinishProvider final : public IAiProvider
        {
          public:
            std::string name() const override { return "no-finish-mock"; }
            coro::task<CompletionResponse> complete(CompletionRequest const &,
                                                    TextDeltaCallback,
                                                    io::CancellationToken const &) override
            {
                co_return CompletionResponse{
                  "Still thinking",
                  {ToolCall{"s1", "get_model_summary", nlohmann::json::object()}},
                  "tool_calls",
                  true,
                  ""};
            }
        };

        DesignSession session(ctx, harness.graph, harness.todos, &targetDoc);
        session.setProviderFactory(
          []() -> std::unique_ptr<IAiProvider> { return std::make_unique<NoFinishProvider>(); });

        DesignSessionConfig config;
        config.runRequirements = false;
        config.continuousDevelop = true;
        config.designPlanMode = DesignPlanMode::Off;
        config.finishAtEnd = true;
        config.developLimits.maxModelTurns = 1;

        // Act
        auto const result = session.run("Design a 5mm sphere", config, io::CancellationToken{});

        // Assert: finishAtEnd ran finish_design and succeeded. The exact turn count is a budget
        // detail (the autonomous grace extends a spent cap), not the contract under test.
        EXPECT_TRUE(result.completed) << result.error;
        EXPECT_GE(result.developTurns, 1u);
        EXPECT_EQ(harness.graph.phase(), design::DesignPhase::Complete);
    }

    TEST(DesignSession_ContinuousDevelop, PlanCreatedInSingleLoop_ActivatesFirstStepAndSurfacesCard)
    {
        // Arrange: single-loop continuous develop with lightweight create_design_plan
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        SessionHarness harness;
        design::DesignToolContext ctx{
          harness.graph, harness.catalogue, harness.transactions, harness.checkpoints, &targetDoc};
        ctx.todos = &harness.todos;

        struct PlanProvider final : IAiProvider
        {
            bool & sawPlanCard;
            int step = 0;

            explicit PlanProvider(bool & sawPlanCardArg)
              : sawPlanCard(sawPlanCardArg)
            {
            }

            std::string name() const override
            {
                return "simple-plan-mock";
            }

            coro::task<CompletionResponse> complete(CompletionRequest const & req,
                                                    TextDeltaCallback,
                                                    io::CancellationToken const &) override
            {
                std::string allText;
                for (auto const & message : req.messages)
                {
                    for (auto const & part : message.parts)
                    {
                        if (auto const * text = std::get_if<TextContent>(&part))
                        {
                            allText += text->text;
                            allText += "\n";
                        }
                    }
                }
                if (step == 0)
                {
                    ++step;
                    nlohmann::json milestones = nlohmann::json::array({
                      {{"title", "Sphere body"}, {"doneWhen", "radius 5 mm in bounds"}}});
                    co_return CompletionResponse{
                      "Plan",
                      {ToolCall{"p1",
                                "create_design_plan",
                                {{"intent", "A 5 mm sphere."},
                                 {"milestones", std::move(milestones)}}}},
                      "tool_calls",
                      true,
                      ""};
                }
                sawPlanCard = allText.find("DESIGN PLAN (active step 1/1") != std::string::npos
                              || allText.find("DESIGN PLAN") != std::string::npos;
                co_return CompletionResponse{
                  "Finish",
                  {ToolCall{"f1", "finish_design", nlohmann::json::object()}},
                  "tool_calls",
                  true,
                  ""};
            }
        };

        bool sawPlanCard = false;
        DesignSession session(ctx, harness.graph, harness.todos, &targetDoc);
        session.setProviderFactory([&]() -> std::unique_ptr<IAiProvider>
                                   { return std::make_unique<PlanProvider>(sawPlanCard); });

        DesignSessionConfig config;
        config.runRequirements = false;
        config.continuousDevelop = true;
        config.developLimits.maxModelTurns = 4;

        // Act
        auto const result = session.run("Design a 5mm sphere", config, io::CancellationToken{});

        // Assert: plan was created in 1 call with step 1 auto-activated and surfaced in develop
        EXPECT_TRUE(result.completed) << result.error;
        EXPECT_TRUE(result.planCreated);
        EXPECT_FALSE(result.planDerivedByHarness);
        EXPECT_EQ(result.conceptTurns, 0u);
        ASSERT_EQ(harness.graph.plan().milestones().size(), 1u);
        ASSERT_NE(harness.graph.plan().activeMilestone(), nullptr);
        EXPECT_EQ(harness.graph.plan().activeMilestone()->id, "m1");
        EXPECT_TRUE(sawPlanCard);
    }

    TEST(DesignSession_ConceptPhase, RunsBeforeDevelopAndSurfacesItsPlan)
    {
        // Arrange: no requirements, a scripted concept phase that writes a valid plan, then a
        // develop loop that only has to finish.
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        SessionHarness harness;
        design::DesignToolContext ctx{
          harness.graph, harness.catalogue, harness.transactions, harness.checkpoints, &targetDoc};
        ctx.todos = &harness.todos;

        bool sawPlanCardInDevelop = false;
        struct FinishProvider final : IAiProvider
        {
            bool & sawPlanCard;
            explicit FinishProvider(bool & flag)
              : sawPlanCard(flag)
            {
            }
            std::string name() const override
            {
                return "finish-mock";
            }
            coro::task<CompletionResponse> complete(CompletionRequest const & req,
                                                    TextDeltaCallback,
                                                    io::CancellationToken const &) override
            {
                std::string allText;
                for (auto const & message : req.messages)
                {
                    for (auto const & part : message.parts)
                    {
                        if (auto const * text = std::get_if<TextContent>(&part))
                        {
                            allText += text->text;
                        }
                    }
                }
                sawPlanCard = sawPlanCard || allText.find("DESIGN PLAN") != std::string::npos;
                co_return CompletionResponse{
                  "Finish",
                  {ToolCall{"f1", "finish_design", nlohmann::json::object()}},
                  "tool_calls",
                  true,
                  ""};
            }
        };

        DesignSession session(ctx, harness.graph, harness.todos, &targetDoc);
        session.setProviderFactory(
          [&]() -> std::unique_ptr<IAiProvider> {
              return std::make_unique<FinishProvider>(sawPlanCardInDevelop);
          });
        session.setPhaseRunner(
          [&](AgentRole role, std::string const &, AgentLimits const &) {
              SessionPhaseOutcome outcome;
              if (role != AgentRole::Concept)
              {
                  return outcome;
              }
              design::DesignPlan & plan = harness.graph.plan();
              std::vector<design::PlanMilestone> milestones(3);
              milestones[0].title = "Body";
              milestones[0].doneWhen = "outer spans measure 24 x 32 x 9.6 mm";
              milestones[0].verification = {"get_bounding_box"};
              milestones[1].title = "Studs";
              milestones[1].doneWhen = "twelve studs are visible on the top face";
              milestones[1].verification = {"check_printability"};
              milestones[2].title = "Underside";
              milestones[2].doneWhen = "a mid-height section shows the cavity";
              milestones[2].verification = {"finish_design"};
              std::string reason;
              plan.create("3x4 brick", {"8 mm LEGO pitch"}, {}, std::move(milestones), {}, {}, &reason);
              plan.activateMilestone(plan.milestones().front().id);
              outcome.completed = true;
              outcome.modelTurns = 2;
              outcome.toolCalls = 2;
              return outcome;
          });

        DesignSessionConfig config;
        config.runRequirements = false;
        config.continuousDevelop = true;
        config.runConcept = true;
        config.designPlanMode = DesignPlanMode::Full;
        config.developLimits.maxModelTurns = 4;

        // Act
        auto const result = session.run("Design a 3x4 LEGO brick", config, io::CancellationToken{});

        // Assert
        EXPECT_TRUE(result.completed) << result.error;
        EXPECT_EQ(result.conceptTurns, 2u);
        EXPECT_TRUE(result.planCreated);
        EXPECT_FALSE(result.planDerivedByHarness);
        ASSERT_NE(harness.graph.plan().activeMilestone(), nullptr);
        EXPECT_TRUE(sawPlanCardInDevelop);
    }

    TEST(DesignSession_ConceptPhase, UnusablePlan_FallsBackToRequirementsDerivedPlan)
    {
        // Arrange: the concept phase runs but never writes a plan.
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document targetDoc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
        SessionHarness harness;
        design::DesignToolContext ctx{
          harness.graph, harness.catalogue, harness.transactions, harness.checkpoints, &targetDoc};
        ctx.todos = &harness.todos;

        struct FinishProvider final : IAiProvider
        {
            std::string name() const override
            {
                return "finish-mock";
            }
            coro::task<CompletionResponse> complete(CompletionRequest const &,
                                                    TextDeltaCallback,
                                                    io::CancellationToken const &) override
            {
                co_return CompletionResponse{
                  "Finish",
                  {ToolCall{"f1", "finish_design", nlohmann::json::object()}},
                  "tool_calls",
                  true,
                  ""};
            }
        };

        DesignSession session(ctx, harness.graph, harness.todos, &targetDoc);
        session.setProviderFactory(
          []() -> std::unique_ptr<IAiProvider> { return std::make_unique<FinishProvider>(); });
        session.setPhaseRunner(
          [](AgentRole role, std::string const &, AgentLimits const &) {
              SessionPhaseOutcome outcome;
              if (role == AgentRole::Concept)
              {
                  outcome.modelTurns = 1;
                  outcome.error = "concept budget spent";
              }
              return outcome;
          });

        DesignSessionConfig config;
        config.runRequirements = false;
        config.continuousDevelop = true;
        config.runConcept = true;
        config.designPlanMode = DesignPlanMode::Full;
        config.developLimits.maxModelTurns = 4;

        // Act
        auto const result = session.run("Design a 3x4 LEGO brick", config, io::CancellationToken{});

        // Assert: the harness derived a plan instead of failing the session
        EXPECT_TRUE(result.completed) << result.error;
        EXPECT_TRUE(result.planCreated);
        EXPECT_TRUE(result.planDerivedByHarness);
        EXPECT_GE(harness.graph.plan().milestones().size(), 3u);
    }

    namespace
    {
        /// @brief Develop provider that never finishes, and records whether the rejection reached it
        class RejectAwareProvider final : public IAiProvider
        {
          public:
            explicit RejectAwareProvider(std::shared_ptr<std::string> seenText)
              : m_seenText(std::move(seenText))
            {
            }
            std::string name() const override { return "reject-aware-mock"; }
            coro::task<CompletionResponse> complete(CompletionRequest const & request,
                                                    TextDeltaCallback,
                                                    io::CancellationToken const &) override
            {
                for (auto const & message : request.messages)
                {
                    for (auto const & part : message.parts)
                    {
                        if (auto const * text = std::get_if<TextContent>(&part))
                        {
                            *m_seenText += text->text;
                        }
                    }
                }
                co_return CompletionResponse{
                  "Inspecting",
                  {ToolCall{"s1", "get_model_summary", nlohmann::json::object()}},
                  "tool_calls",
                  true,
                  ""};
            }

          private:
            std::shared_ptr<std::string> m_seenText;
        };

        /// @brief Session harness whose finish_design is rejected by a failing visual entry
        struct RejectedFinishHarness
        {
            std::shared_ptr<events::Logger> logger
              = std::make_shared<events::Logger>(events::OutputMode::Silent);
            Document targetDoc;
            SessionHarness harness;
            design::DesignToolContext ctx;

            RejectedFinishHarness()
                : targetDoc(logger)
                , ctx{harness.graph,
                      harness.catalogue,
                      harness.transactions,
                      harness.checkpoints,
                      &targetDoc}
            {
                EXPECT_TRUE(design::seedVolumetricTemplate(&targetDoc).success);
                ctx.todos = &harness.todos;
                ctx.supportsVision = true;
                ctx.captureViewport =
                  [](int, int, std::string const &, compute::ProjectionMode)
                    -> coro::task<design::ViewportCaptureResult>
                {
                    co_return design::ViewportCaptureResult{
                      {std::byte{0x89}, std::byte{0x50}, std::byte{0x4e}, std::byte{0x47}},
                      nlohmann::json::object(),
                      {}};
                };
                ctx.visualJudge =
                  [](std::string const &,
                     std::string const &,
                     std::vector<std::string> const &,
                     std::vector<std::string> const &,
                     std::vector<std::pair<std::string, std::vector<std::byte>>> const &,
                     std::vector<std::pair<std::string, nlohmann::json>> const &,
                     std::vector<design::ReferenceImage> const &)
                    -> coro::task<design::VisualJudgeResult>
                {
                    co_return design::VisualJudgeResult{
                      .available = true,
                      .passes = false,
                      .confidence = 0.9,
                      .observed = "No handle on the body",
                      .issues = std::vector<std::string>{"Missing handle"}};
                };
                (void)harness.graph.addRequirement("Body with a handle", "functional", true);
                harness.todos.addItem(
                  "Verify",
                  "Check geometry",
                  {design::ChecklistEntry{.label = "Handle visible",
                                          .kind = design::ChecklistKind::Visual}});
            }

            DesignSessionConfig config()
            {
                DesignSessionConfig config;
                config.runRequirements = false;
                config.continuousDevelop = true;
                config.designPlanMode = DesignPlanMode::Off;
                config.finishAtEnd = true;
                config.developLimits.maxModelTurns = 1;
                return config;
            }
        };
    } // namespace

    TEST(DesignSession_ContinuousDevelop, AutoFinishRejected_FeedsTheEvidenceBackToTheAgent)
    {
        // Arrange
        RejectedFinishHarness h;
        auto const seenText = std::make_shared<std::string>();
        DesignSession session(h.ctx, h.harness.graph, h.harness.todos, &h.targetDoc);
        session.setProviderFactory([&]() -> std::unique_ptr<IAiProvider>
                                   { return std::make_unique<RejectAwareProvider>(seenText); });
        auto config = h.config();
        config.maxFinishContinuations = 1;

        // Act
        auto const result = session.run("Design a mug with a handle", config,
                                        io::CancellationToken{});

        // Assert: the judge verdict reached the acting agent instead of only the user
        EXPECT_FALSE(result.completed);
        EXPECT_NE(result.error.find("Visual"), std::string::npos) << result.error;
        EXPECT_NE(seenText->find("REJECTED"), std::string::npos);
        EXPECT_NE(seenText->find("Missing handle"), std::string::npos);
        EXPECT_GE(result.developTurns, 2u);
    }

    TEST(DesignSession_ContinuousDevelop, AutoFinishRejectedWithoutContinuation_FailsImmediately)
    {
        // Arrange
        RejectedFinishHarness h;
        auto const seenText = std::make_shared<std::string>();
        DesignSession session(h.ctx, h.harness.graph, h.harness.todos, &h.targetDoc);
        session.setProviderFactory([&]() -> std::unique_ptr<IAiProvider>
                                   { return std::make_unique<RejectAwareProvider>(seenText); });
        auto config = h.config();
        config.maxFinishContinuations = 0;

        // Act
        auto const result = session.run("Design a mug with a handle", config,
                                        io::CancellationToken{});

        // Assert: the budget escape hatch keeps the old fail-immediately behaviour
        EXPECT_FALSE(result.completed);
        EXPECT_EQ(seenText->find("REJECTED"), std::string::npos);
    }

    namespace
    {
        /// @brief Provider that cancels the run after `callsBeforeCancel` completions
        class CancellingProvider final : public IAiProvider
        {
          public:
            CancellingProvider(io::CancellationToken & token, std::size_t callsBeforeCancel)
              : m_token(token)
              , m_callsBeforeCancel(callsBeforeCancel)
            {
            }
            std::string name() const override { return "cancelling-mock"; }
            coro::task<CompletionResponse> complete(CompletionRequest const &,
                                                    TextDeltaCallback,
                                                    io::CancellationToken const &) override
            {
                if (++m_calls >= m_callsBeforeCancel)
                {
                    m_token.requestCancellation();
                }
                co_return CompletionResponse{
                  "Inspecting",
                  {ToolCall{"s1", "get_model_summary", nlohmann::json::object()}},
                  "tool_calls",
                  true,
                  ""};
            }

          private:
            io::CancellationToken & m_token;
            std::size_t m_callsBeforeCancel;
            std::size_t m_calls = 0;
        };
    } // namespace

    TEST(DesignSession_ContinuousDevelop, UnlimitedContinuations_CancelStopsTheLoop)
    {
        // Arrange: an unlimited continuation budget must stay cancellable, never park or hang
        RejectedFinishHarness h;
        io::CancellationToken cancellation;
        DesignSession session(h.ctx, h.harness.graph, h.harness.todos, &h.targetDoc);
        session.setProviderFactory(
          [&]() -> std::unique_ptr<IAiProvider>
          { return std::make_unique<CancellingProvider>(cancellation, 3); });
        auto config = h.config();
        config.maxFinishContinuations = -1;

        // Act
        auto const result = session.run("Design a mug with a handle", config, cancellation);

        // Assert
        EXPECT_FALSE(result.completed);
        EXPECT_GE(result.developTurns, 2u);
    }
} // namespace gladius::agent::tests
