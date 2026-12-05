#include "agent/DesignSession.h"
#include "design/DesignCatalogue.h"
#include "design/DesignGraph.h"
#include "design/DesignTools.h"
#include "design/TodoStore.h"
#include "tools/CheckpointManager.h"
#include "tools/TransactionManager.h"

#include <gtest/gtest.h>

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
    } // namespace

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
                  (void) harness.graph.addRequirement("Envelope <= 100 mm", "geometry", true);
                  (void) harness.todos.addItem("Acceptance", "checklist");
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
        EXPECT_TRUE(result.completed) << result.error;
        EXPECT_TRUE(result.error.empty());
        EXPECT_EQ(harness.graph.requirements().size(), 1u);
        ASSERT_EQ(result.componentTasks.size(), 1u);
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
                  (void) harness.graph.addNode(design::DesignNodeType::Component, "Body");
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
} // namespace gladius::agent::tests
