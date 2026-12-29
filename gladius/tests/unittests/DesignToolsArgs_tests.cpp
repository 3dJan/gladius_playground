#include "Document.h"
#include "EnvironmentVariableOverrides.h"
#include "EventLogger.h"
#include "agent/KnowledgeStore.h"
#include "design/DesignCatalogue.h"
#include "design/DesignGraph.h"
#include "design/DesignTools.h"
#include "design/LibraryIndex.h"
#include "design/TemplateSeed.h"
#include "design/TodoStore.h"
#include "tools/CheckpointManager.h"
#include "tools/ToolExecutor.h"
#include "tools/TransactionManager.h"
#include "io/CancellationToken.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace gladius::design::tests
{
    namespace
    {
        /// @brief Registers the design tools over an isolated context and returns the executor
        struct ToolHarness
        {
            DesignGraph graph;
            DesignCatalogue catalogue;
            tools::TransactionManager transactions;
            tools::CheckpointManager checkpoints;
            TodoStore todos;
            agent::KnowledgeStore knowledge;
            LibraryIndex libraryIndex;
            /// @brief Must outlive the registered tool lambdas, therefore a member
            DesignToolContext ctx;
            tools::ToolRegistry registry;
            tools::ToolExecutor executor;
            io::CancellationToken cancellation;

            ToolHarness()
                : knowledge(std::filesystem::temp_directory_path()
                            / "gladius_design_tools_args.json")
                , ctx{graph,
                      catalogue,
                      transactions,
                      checkpoints,
                      nullptr, // document: no geometry tools exercised here
                      nullptr, // manufacturingRules
                      {},      // manufacturingRulesUserFile
                      nullptr, // captureViewport
                      nullptr, // validateModel
                      nullptr, // onDocumentModified
                      nullptr, // skills
                      &todos,
                      &knowledge}
                , executor(registry)
            {
                ctx.libraryIndex = &libraryIndex;
                registerDesignTools(registry, ctx);
            }
        };

        /// @brief Collects every `properties` keyword whose value is not a JSON object
        /// @details llama-server rejects such a tool schema with "properties must be an object"
        void collectNonObjectProperties(nlohmann::json const & schema,
                                        std::string const & path,
                                        std::vector<std::string> & offenders)
        {
            if (schema.is_array())
            {
                for (std::size_t i = 0; i < schema.size(); ++i)
                {
                    collectNonObjectProperties(schema[i], path + "/" + std::to_string(i), offenders);
                }
                return;
            }
            if (!schema.is_object())
            {
                return;
            }
            for (auto const & [key, value] : schema.items())
            {
                std::string const childPath = path + "/" + key;
                if (key == "properties" && !value.is_object())
                {
                    offenders.push_back(childPath);
                }
                collectNonObjectProperties(value, childPath, offenders);
            }
        }
    } // namespace

    TEST(DesignToolSchemas, RegisteredTools_DeclareObjectProperties)
    {
        // Arrange
        ToolHarness harness;

        // Act
        std::vector<std::string> offenders;
        for (auto const & definition : harness.registry.definitions())
        {
            collectNonObjectProperties(definition.inputSchema, definition.name, offenders);
        }

        // Assert
        EXPECT_TRUE(offenders.empty()) << nlohmann::json(offenders).dump();
    }

    TEST(AddRequirement_DerivedByAi, ToolCall_RecordsAgentProvenance)
    {
        // Arrange
        ToolHarness harness;

        // Act
        auto const result = harness.executor.executeSync(
          "add_requirement",
          {{"description", "assumed 0.2 mm acceptance band"}, {"mandatory", true}},
          harness.cancellation);

        // Assert: anything the agent authors is marked as AI-derived
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        std::string const id = result.value("requirementId", "");
        auto const & requirements = harness.graph.requirements();
        auto const it = std::find_if(
          requirements.begin(),
          requirements.end(),
          [&](Requirement const & r) { return r.id == id; });
        ASSERT_NE(it, requirements.end());
        EXPECT_TRUE(it->derivedByAi);
    }

    TEST(AddRequirement_DefaultMandatory, OmittedFlag_DoesNotPromoteRequirement)
    {
        // Arrange
        ToolHarness harness;

        // Act
        auto const result = harness.executor.executeSync(
          "add_requirement",
          {{"description", "Possible wall-thickness assumption"}},
          harness.cancellation);

        // Assert
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        std::string const id = result.value("requirementId", "");
        auto const & requirements = harness.graph.requirements();
        auto const it = std::find_if(
          requirements.begin(),
          requirements.end(),
          [&](Requirement const & requirement) { return requirement.id == id; });
        ASSERT_NE(it, requirements.end());
        EXPECT_FALSE(it->mandatory);
    }

    TEST(StoreKnowledge_SingleStringTags, ToolCall_SucceedsWithOneTag)
    {
        ToolHarness harness;

        auto const result = harness.executor.executeSync("store_knowledge",
                                                        {{"title", "Gyroid walls"},
                                                         {"summary", "Wall thickness halves the SDF offset."},
                                                         {"tags", "gyroid"}},
                                                        harness.cancellation);

        ASSERT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_FALSE(result.value("knowledgeId", "").empty());
    }

    TEST(StoreKnowledge_ArrayTags, ToolCall_SucceedsWithSeveralTags)
    {
        ToolHarness harness;

        auto const result = harness.executor.executeSync("store_knowledge",
                                                        {{"title", "Lego grid"},
                                                         {"summary", "Pitch is 8 mm."},
                                                         {"tags", {"lego", "grid"}}},
                                                        harness.cancellation);

        ASSERT_TRUE(result.value("success", false)) << result.dump();
    }

    TEST(StoreKnowledge_AbsentTags, ToolCall_SucceedsWithoutTags)
    {
        ToolHarness harness;

        auto const result = harness.executor.executeSync("store_knowledge",
                                                        {{"title", "No tags"},
                                                         {"summary", "Tags are optional."}},
                                                        harness.cancellation);

        ASSERT_TRUE(result.value("success", false)) << result.dump();
    }

    TEST(UpdateKnowledge_SingleStringTags, ToolCall_StoresTagAsArray)
    {
        ToolHarness harness;

        auto const stored = harness.executor.executeSync("store_knowledge",
                                                         {{"title", "Initial"},
                                                          {"summary", "Initial summary"}},
                                                         harness.cancellation);
        ASSERT_TRUE(stored.value("success", false)) << stored.dump();

        auto const updated = harness.executor.executeSync("update_knowledge",
                                                          {{"id", stored.at("knowledgeId")},
                                                           {"title", "Updated"},
                                                           {"summary", "Updated summary"},
                                                           {"tags", "updated"}},
                                                          harness.cancellation);
        ASSERT_TRUE(updated.value("success", false)) << updated.dump();

        auto const found = harness.executor.executeSync("search_knowledge",
                                                        {{"query", "Updated"}},
                                                        harness.cancellation);
        ASSERT_TRUE(found.value("success", false)) << found.dump();
        ASSERT_EQ(found.at("entries").size(), 1u);
        EXPECT_EQ(found.at("entries")[0]["tags"], nlohmann::json::array({"updated"}));
    }

    TEST(CreateTodoList_SingleStringChecklist, ToolCall_AcceptsLoneChecklistItem)
    {
        ToolHarness harness;

        auto const result = harness.executor.executeSync("create_todo_list",
                                                        {{"title", "Sphere"},
                                                         {"items",
                                                          nlohmann::json::array({{{"title", "Model"},
                                                                                  {"checklist", "set snippet"}}})}},
                                                        harness.cancellation);

        EXPECT_TRUE(result.value("success", false)) << result.dump();
    }

    TEST(CreateDesignPlan_EmptyDoneWhen, ToolCall_RejectsAndKeepsPlanEmpty)
    {
        // Arrange
        ToolHarness harness;

        // Act
        auto const result = harness.executor.executeSync(
          "create_design_plan",
          {{"intent", "a 5 mm sphere"},
           {"milestones", {{{"title", "Body"}, {"doneWhen", ""}}}}},
          harness.cancellation);

        // Assert
        EXPECT_FALSE(result.value("success", true)) << result.dump();
        EXPECT_NE(result.value("error", std::string{}).find("done-when"), std::string::npos);
        EXPECT_TRUE(harness.graph.plan().empty());
    }

    TEST(UpdateDesignPlan_AfterCreate, ToolCall_ActivatesAndCompletesWithEvidence)
    {
        // Arrange
        ToolHarness harness;
        nlohmann::json milestones = nlohmann::json::array();
        for (int i = 1; i <= 3; ++i)
        {
            milestones.push_back(
              {{"title", "Step " + std::to_string(i)},
               {"doneWhen", "observable check " + std::to_string(i)},
               {"verification", nlohmann::json::array({"check_printability"})}});
        }
        auto const created = harness.executor.executeSync(
          "create_design_plan",
          {{"intent", "a 5 mm sphere"},
           {"invariants", nlohmann::json::array({"stays in bounds"})},
           {"milestones", milestones}},
          harness.cancellation);
        ASSERT_TRUE(created.value("success", false)) << created.dump();

        // Act
        auto const activated = harness.executor.executeSync(
          "update_design_plan",
          {{"action", "activate_milestone"}, {"milestoneId", "m1"}},
          harness.cancellation);
        auto const completed = harness.executor.executeSync(
          "update_design_plan",
          {{"action", "complete_milestone"},
           {"milestoneId", "m1"},
           {"evidence", "measured span 10 mm"}},
          harness.cancellation);

        // Assert
        ASSERT_TRUE(activated.value("success", false)) << activated.dump();
        ASSERT_TRUE(completed.value("success", false)) << completed.dump();
        EXPECT_EQ(harness.graph.plan().findMilestone("m1")->status, MilestoneStatus::Done);
        EXPECT_EQ(harness.graph.plan().findMilestone("m1")->evidence, "measured span 10 mm");
    }

    TEST(BeginEdit_WithoutDesignPlan, ToolCall_IsBlockedAndNamesThePlanTool)
    {
        // Arrange
        ToolHarness harness;
        harness.ctx.requireDesignPlanBeforeEdit = true;

        // Act
        auto const result = harness.executor.executeSync(
          "begin_edit", {{"description", "body"}}, harness.cancellation);

        // Assert: the blocker runs before the (here missing) document check
        EXPECT_FALSE(result.value("success", true)) << result.dump();
        EXPECT_NE(result.value("error", std::string{}).find("create_design_plan"),
                  std::string::npos);
    }

    TEST(BeginEdit_WithDesignPlan, ToolCall_ReachesTheDocumentCheck)
    {
        // Arrange: a plan opens the gate; the remaining failure is the missing document
        ToolHarness harness;
        harness.ctx.requireDesignPlanBeforeEdit = true;
        nlohmann::json milestones = nlohmann::json::array();
        for (int i = 1; i <= 3; ++i)
        {
            milestones.push_back({{"title", "Step " + std::to_string(i)},
                                  {"doneWhen", "observable check " + std::to_string(i)}});
        }
        auto const created = harness.executor.executeSync(
          "create_design_plan",
          {{"intent", "a 5 mm sphere"}, {"milestones", milestones}},
          harness.cancellation);
        ASSERT_TRUE(created.value("success", false)) << created.dump();

        // Act
        auto const result = harness.executor.executeSync(
          "begin_edit", {{"description", "body"}}, harness.cancellation);

        // Assert
        EXPECT_FALSE(result.value("success", true)) << result.dump();
        EXPECT_NE(result.value("error", std::string{}).find("No active document"),
                  std::string::npos);
    }

    TEST(ScoreComponentReusability_NumericScoresAsStrings, ToolCall_ClampsParsedScores)
    {
        // Arrange: a model that quotes the declared numbers ("0.9" instead of 0.9)
        ToolHarness harness;

        // Act
        auto const result = harness.executor.executeSync("score_component_reusability",
                                                        {{"componentName", "gyroidBall"},
                                                         {"qualityScore", "0.9"},
                                                         {"reusabilityScore", "0.8"}},
                                                        harness.cancellation);

        // Assert
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_DOUBLE_EQ(result.at("qualityScore").get<double>(), 0.9);
        EXPECT_TRUE(result.at("recommendLibraryExport").get<bool>());
    }

    TEST(ActivateConfiguration_UnknownId, ToolCall_ListsExistingIdsForOneShotRetry)
    {
        // Arrange
        ToolHarness harness;
        (void)harness.executor.executeSync("add_requirement",
                                          {{"description", "stiff wall"}},
                                          harness.cancellation);
        auto const node = harness.executor.executeSync("add_function",
                                                       {{"name", "Wall"}},
                                                       harness.cancellation);
        auto const variant = harness.executor.executeSync("create_variant",
                                                          {{"nodeId", node.value("nodeId", "")},
                                                           {"name", "gyroid"}},
                                                          harness.cancellation);
        auto const config = harness.executor.executeSync("create_configuration",
                                                         {{"name", "Wall config"},
                                                          {"selectedVariants",
                                                           {variant.value("variantId", "")}}},
                                                         harness.cancellation);
        ASSERT_TRUE(config.value("success", false)) << config.dump();

        // Act: the model guesses the id instead of using the one it was handed
        auto const result = harness.executor.executeSync("activate_configuration",
                                                        {{"configurationId", "config_1"}},
                                                        harness.cancellation);

        // Assert: a bare "unknown id" costs a whole extra turn to re-read the graph, so the error
        // has to carry what is actually available.
        ASSERT_FALSE(result.value("success", true));
        EXPECT_NE(result.value("error", "").find("Wall config ("), std::string::npos)
          << result.value("error", "");
        auto const retry = harness.executor.executeSync(
          "activate_configuration",
          {{"configurationId", config.value("configurationId", "")}},
          harness.cancellation);
        ASSERT_TRUE(retry.value("success", false)) << retry.dump();
    }

    TEST(AddFunction_CompositionArgs, ToolCall_RecordsCutWithTargets)
    {
        // Arrange: a shell and a feature that cuts it
        ToolHarness harness;
        auto const shell = harness.executor.executeSync(
          "add_function", {{"name", "Shell"}, {"type", "component"}}, harness.cancellation);
        ASSERT_TRUE(shell.value("success", false)) << shell.dump();
        std::string const shellId = shell.value("nodeId", "");

        // Act
        auto const ring = harness.executor.executeSync(
          "add_function",
          {{"name", "Aperture ring"},
           {"type", "feature"},
           {"parentNodeId", shellId},
           {"operation", "difference"},
           {"targets", {shellId}}},
          harness.cancellation);

        // Assert
        ASSERT_TRUE(ring.value("success", false)) << ring.dump();
        auto const * node = harness.graph.findNode(ring.value("nodeId", ""));
        ASSERT_NE(node, nullptr);
        EXPECT_EQ(node->composition, CompositionMode::Difference);
        ASSERT_EQ(node->targets.size(), 1u);
        EXPECT_EQ(node->targets.front(), shellId);

        // A cut without targets or an unknown target is rejected before it enters the graph
        auto const noTarget = harness.executor.executeSync(
          "add_function",
          {{"name", "Loose cut"}, {"operation", "difference"}},
          harness.cancellation);
        EXPECT_FALSE(noTarget.value("success", true));
        auto const badTarget = harness.executor.executeSync(
          "add_function",
          {{"name", "Bad cut"}, {"operation", "difference"}, {"targets", {"nope"}}},
          harness.cancellation);
        EXPECT_FALSE(badTarget.value("success", true));
        EXPECT_NE(badTarget.value("error", "").find("Unknown target"), std::string::npos);
    }

    TEST(CreateVariant_UnknownNodeId, ToolCall_ListsExistingNodes)
    {
        // Arrange
        ToolHarness harness;
        (void)harness.executor.executeSync("add_function", {{"name", "Wall"}},
                                          harness.cancellation);

        // Act
        auto const result = harness.executor.executeSync("create_variant",
                                                        {{"nodeId", "nope"}, {"name", "gyroid"}},
                                                        harness.cancellation);

        // Assert
        ASSERT_FALSE(result.value("success", true));
        EXPECT_NE(result.value("error", "").find("Wall ("), std::string::npos)
          << result.value("error", "");
    }

    TEST(GetDesignSummary_ToolCall, ReturnedWithoutInternalCountersOrPreviews)
    {
        // Arrange
        ToolHarness harness;
        (void)harness.executor.executeSync("add_requirement",
                                          {{"description", "3x4 brick footprint"}},
                                          harness.cancellation);

        // Act
        auto const result = harness.executor.executeSync("get_design_summary", {},
                                                        harness.cancellation);

        // Assert: the tool result rides along in history for every later turn, so the internal
        // bookkeeping fields must not be part of it
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_FALSE(result.contains("nextReqId"));
        EXPECT_FALSE(result.contains("nextNodeId"));
        EXPECT_FALSE(result.contains("nextVariantId"));
        EXPECT_FALSE(result.contains("nextConfigId"));
        EXPECT_NE(result.value("summary", "").find("Requirements: 1"), std::string::npos);
        EXPECT_EQ(result["requirements"].size(), 1u);
        EXPECT_FALSE(result.contains("goal")) << result.dump();
    }

    TEST(GetDesignSummary_ToolCall, GoalIsCarriedOnlyOnceBySummary)
    {
        // Arrange
        ToolHarness harness;
        harness.graph.setGoal("Build a BRICK-like stackable toy");

        // Act
        auto const result = harness.executor.executeSync("get_design_summary", {},
                                                        harness.cancellation);

        // Assert
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_FALSE(result.contains("goal")) << result.dump();
        EXPECT_NE(result.value("summary", "").find("Build a BRICK-like stackable toy"),
                  std::string::npos)
          << result.dump();
    }

    TEST(AddTodoItem_WithLeafAndUnscopedChecklist, ToolCall_ReturnsWarningWithLeafId)
    {
        // Arrange: a decomposition leaf exists
        ToolHarness harness;
        auto const added = harness.executor.executeSync(
          "add_function",
          {{"name", "Leaf Part"}, {"type", "component"}},
          harness.cancellation);
        ASSERT_TRUE(added.value("success", false)) << added.dump();
        std::string const leafId = added.value("nodeId", std::string{});
        ASSERT_FALSE(leafId.empty());

        // Act: checklist entries carry no scopeNodeId
        auto const todo = harness.executor.executeSync(
          "add_todo_item",
          {{"title", "Leaf checks"},
           {"checklist", nlohmann::json::array({{{"label", "shape fits"}}})}},
          harness.cancellation);

        // Assert
        ASSERT_TRUE(todo.value("success", false)) << todo.dump();
        EXPECT_NE(todo.value("warning", "").find(leafId), std::string::npos) << todo.dump();
    }

    TEST(ScoreComponentReusability_UnparsableScore, ToolCall_FallsBackToZero)
    {
        ToolHarness harness;

        auto const result = harness.executor.executeSync("score_component_reusability",
                                                        {{"componentName", "gyroidBall"},
                                                         {"qualityScore", "high"},
                                                         {"reusabilityScore", 0.9}},
                                                        harness.cancellation);

        ASSERT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_DOUBLE_EQ(result.at("qualityScore").get<double>(), 0.0);
        EXPECT_FALSE(result.at("recommendLibraryExport").get<bool>());
    }

    namespace
    {
        /// @brief Harness with the geometry-only tool surface and an optional finish/graph policy
        struct SurfaceHarness
        {
            DesignGraph graph;
            DesignCatalogue catalogue;
            tools::TransactionManager transactions;
            tools::CheckpointManager checkpoints;
            /// @brief Must outlive the registered tool lambdas, therefore a member
            DesignToolContext ctx;
            tools::ToolRegistry registry;
            tools::ToolExecutor executor;
            io::CancellationToken cancellation;
            std::size_t captures = 0;

            explicit SurfaceHarness(DesignToolSurface surface,
                                    bool autoCompleteOnFinish = false,
                                    std::size_t maxViewportReviews = 0)
                : ctx{graph,
                      catalogue,
                      transactions,
                      checkpoints,
                      nullptr,
                      /*manufacturingRules=*/nullptr,
                      /*manufacturingRulesUserFile=*/{},
                      [this](int, int, std::string const &, compute::ProjectionMode) -> coro::task<ViewportCaptureResult>
                      {
                          ++captures;
                          co_return ViewportCaptureResult{
                            {std::byte{0x89}, std::byte{0x50}, std::byte{0x4e}, std::byte{0x47}},
                            {{"projection", "orthographic"},
                             {"mmPerPixel", 0.5},
                             {"boundsSource", "model_bounds"},
                             {"warning", "test fallback"}},
                            {}};
                      },
                      nullptr,
                      nullptr,
                      nullptr,
                      nullptr,
                      nullptr,
                      autoCompleteOnFinish,
                      maxViewportReviews}
                , executor(registry)
            {
                registerDesignTools(registry, ctx, surface);
            }
        };
    } // namespace

    TEST(RegisterDesignTools_GeometryOnlySurface, Registry_KeepsOnlyAllowlistedTools)
    {
        // Arrange / Act
        SurfaceHarness full{DesignToolSurface::Full};
        SurfaceHarness geometry{DesignToolSurface::GeometryOnly};

        // Assert: the tool list is re-sent every turn, so the reduced surface must really be smaller
        EXPECT_GT(full.registry.definitions().size(), geometry.registry.definitions().size());
        auto const has = [&geometry](char const * const name)
        {
            auto const defs = geometry.registry.definitions();
            return std::any_of(defs.begin(), defs.end(),
                               [name](tools::ToolDefinition const & def) { return def.name == name; });
        };
        for (auto const * const kept : {"set_program_snippet", "get_program_snippet", "get_model_summary",
                                        "capture_viewport", "finish_design", "search_library_items",
                                        "get_library_item", "import_library_item"})
        {
            EXPECT_TRUE(has(kept)) << kept << " missing from the geometry surface";
        }
        for (auto const * const dropped : {"create_todo_list", "update_todo_item", "store_knowledge",
                                          "create_variant", "create_configuration",
                                          "activate_configuration", "add_function", "hybridize_variants",
                                          "get_design_summary"})
        {
            EXPECT_FALSE(has(dropped)) << dropped << " should not be offered on the geometry surface";
        }
    }

    TEST(FinishDesign_GeometryOnlyWithoutBookkeeping, ToolCall_FailsAndNamesTheCeremony)
    {
        // Arrange: geometry applied, but no node/variant/configuration exists
        SurfaceHarness harness{DesignToolSurface::GeometryOnly};

        // Act
        auto const result = harness.executor.executeSync("finish_design", {}, harness.cancellation);

        // Assert
        EXPECT_FALSE(result.value("success", true));
        EXPECT_NE(result.value("error", "").find("create_configuration"), std::string::npos)
          << result.dump();
        EXPECT_EQ(harness.graph.activeConfiguration(), std::nullopt);
    }

    TEST(RegisterDesignTools_RoleSurfaces, Registry_KeepsOnlyAllowlistedTools)
    {
        // Arrange / Act
        SurfaceHarness requirements{DesignToolSurface::Requirements};
        SurfaceHarness decomposition{DesignToolSurface::Decomposition};
        SurfaceHarness component{DesignToolSurface::Component};
        SurfaceHarness review{DesignToolSurface::Review};
        SurfaceHarness conceptSurface{DesignToolSurface::Concept};
        auto const has = [](tools::ToolRegistry & registry, char const * const name)
        {
            return registry.hasTool(name);
        };
        auto const expectOrchestratorOnly = [&](tools::ToolRegistry & registry)
        {
            // Assert: leaf and review roles cannot complete or inspect project knowledge
            EXPECT_FALSE(has(registry, "finish_design"));
            EXPECT_FALSE(has(registry, "store_knowledge"));
            EXPECT_LT(registry.definitions().size(), 25u) << "a role surface must stay cheap per turn";
        };

        expectOrchestratorOnly(requirements.registry);
        expectOrchestratorOnly(decomposition.registry);
        expectOrchestratorOnly(component.registry);
        expectOrchestratorOnly(review.registry);
        EXPECT_TRUE(has(requirements.registry, "add_requirement"));
        EXPECT_TRUE(has(requirements.registry, "create_todo_list"));
        EXPECT_FALSE(has(requirements.registry, "set_program_snippet"));

        EXPECT_TRUE(has(decomposition.registry, "add_function"));
        EXPECT_TRUE(has(decomposition.registry, "define_interface"));
        EXPECT_TRUE(has(decomposition.registry, "create_variant"));
        EXPECT_TRUE(has(decomposition.registry, "create_configuration"));
        EXPECT_TRUE(has(decomposition.registry, "activate_configuration"));
        EXPECT_FALSE(has(decomposition.registry, "freeze_component"));
        EXPECT_FALSE(has(decomposition.registry, "begin_edit"));

        EXPECT_FALSE(has(requirements.registry, "create_configuration"));
        EXPECT_TRUE(has(component.registry, "set_program_snippet"));
        EXPECT_TRUE(has(component.registry, "import_library_item"));
        EXPECT_TRUE(has(component.registry, "preview_component"));
        EXPECT_TRUE(has(component.registry, "restore_main"));
        EXPECT_TRUE(has(component.registry, "set_preview_target"));
        EXPECT_FALSE(has(component.registry, "add_part_from_function"));
        EXPECT_FALSE(has(component.registry, "remove_part"));
        EXPECT_FALSE(has(component.registry, "create_variant"));
        EXPECT_FALSE(has(component.registry, "create_configuration"));

        EXPECT_TRUE(has(review.registry, "capture_viewport"));
        EXPECT_TRUE(has(review.registry, "reject_variant"));
        EXPECT_TRUE(has(review.registry, "set_preview_target"));
        EXPECT_FALSE(has(review.registry, "add_part_from_function"));
        EXPECT_FALSE(has(review.registry, "remove_part"));
        EXPECT_FALSE(has(review.registry, "commit_edit"));
        EXPECT_FALSE(has(review.registry, "create_configuration"));

        SurfaceHarness productOwner{DesignToolSurface::ProductOwner};
        EXPECT_TRUE(has(productOwner.registry, "set_preview_target"));
        EXPECT_FALSE(has(productOwner.registry, "add_part_from_function"));
        EXPECT_FALSE(has(productOwner.registry, "remove_part"));

        EXPECT_FALSE(has(decomposition.registry, "add_part_from_function"));
        EXPECT_FALSE(has(decomposition.registry, "remove_part"));

        // The concept loop grounds a plan but can never write geometry
        EXPECT_TRUE(has(conceptSurface.registry, "create_design_plan"));
        EXPECT_TRUE(has(conceptSurface.registry, "get_design_plan"));
        EXPECT_TRUE(has(conceptSurface.registry, "update_design_plan"));
        EXPECT_TRUE(has(conceptSurface.registry, "report_subtask"));
        EXPECT_FALSE(has(conceptSurface.registry, "begin_edit"));
        EXPECT_FALSE(has(conceptSurface.registry, "set_program_snippet"));
        EXPECT_FALSE(has(conceptSurface.registry, "finish_design"));
        EXPECT_LT(conceptSurface.registry.definitions().size(), 23u);
    }

    TEST(RegisterDesignTools_PlanDisabled, Registry_OmitsPlanTools)
    {
        // Arrange
        ToolHarness harness;
        harness.ctx.designPlanEnabled = false;
        tools::ToolRegistry registry;

        // Act
        registerDesignTools(registry, harness.ctx, DesignToolSurface::ContinuousDevelop);

        // Assert: the off arm is a clean baseline, the rest of the planning tools stay
        EXPECT_FALSE(registry.hasTool("create_design_plan"));
        EXPECT_FALSE(registry.hasTool("get_design_plan"));
        EXPECT_FALSE(registry.hasTool("update_design_plan"));
        EXPECT_TRUE(registry.hasTool("list_todos"));
        EXPECT_TRUE(registry.hasTool("add_part_from_function"));
        EXPECT_TRUE(registry.hasTool("remove_part"));
        EXPECT_TRUE(registry.hasTool("set_preview_target"));
    }

    TEST(RegisterDesignTools_RoleSurfaces, GeometrySurface_StaysAtItsRecordedSize)
    {
        // Arrange / Act: baseline GeometryOnly surface plus add_part_from_function, remove_part & set_preview_target
        SurfaceHarness geometry{DesignToolSurface::GeometryOnly};
        auto const names = geometry.registry.definitions();

        // Assert
        EXPECT_EQ(names.size(), 18u);
        EXPECT_TRUE(geometry.registry.hasTool("add_part_from_function"));
        EXPECT_TRUE(geometry.registry.hasTool("remove_part"));
        EXPECT_TRUE(geometry.registry.hasTool("set_preview_target"));
        EXPECT_TRUE(geometry.registry.hasTool("inspect_plane_intersection"));
        EXPECT_TRUE(geometry.registry.hasTool("set_program_snippets"));
        EXPECT_TRUE(geometry.registry.hasTool("finish_design"));
        EXPECT_FALSE(geometry.registry.hasTool("get_node"));
    }

    TEST(FinishDesign_AutoCompleteEnabled, ToolCall_DerivesConfigurationAndCompletes)
    {
        // Arrange
        SurfaceHarness harness{DesignToolSurface::Full, /*autoCompleteOnFinish=*/true};

        // Act
        auto const result = harness.executor.executeSync("finish_design", {}, harness.cancellation);

        // Assert: the same validated end state without the four ceremony calls
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_TRUE(result.value("valid", false));
        EXPECT_EQ(harness.graph.phase(), DesignPhase::Complete);
        auto const active = harness.graph.activeConfiguration();
        ASSERT_TRUE(active.has_value());
        EXPECT_EQ(active->selectedVariants.size(), harness.graph.nodes().size());
        EXPECT_FALSE(active->evaluation.deterministicPassed.empty())
          << "finish_design must persist evaluation on the active configuration";
    }

    TEST(FinishDesign_AutoCompleteEnabledWithExistingSelections, ToolCall_KeepsThem)
    {
        // Arrange: a node and variant the model created itself
        SurfaceHarness harness{DesignToolSurface::Full, /*autoCompleteOnFinish=*/true};
        auto const nodeId = harness.graph.addNode(DesignNodeType::Component, "Body");
        auto const variantId = harness.graph.createVariant(nodeId, "Concept", "Manual", FidelityLevel::Envelope);

        // Act
        auto const result = harness.executor.executeSync("finish_design", {}, harness.cancellation);

        // Assert
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        auto const active = harness.graph.activeConfiguration();
        ASSERT_TRUE(active.has_value());
        EXPECT_EQ(active->selectedVariants.at(nodeId), variantId);
    }

    TEST(FinishDesign_VisualChecklistEntry, RejectsThenPassesWithVisualJudge)
    {
        DesignGraph graph;
        DesignCatalogue catalogue;
        tools::TransactionManager transactions;
        tools::CheckpointManager checkpoints;
        TodoStore todos;
        DesignToolContext ctx{
          graph,
          catalogue,
          transactions,
          checkpoints,
          nullptr,
          /*manufacturingRules=*/nullptr,
          /*manufacturingRulesUserFile=*/{},
           [](int, int, std::string const &, compute::ProjectionMode) -> coro::task<ViewportCaptureResult>
           {
              co_return ViewportCaptureResult{
                {std::byte{0x89}, std::byte{0x50}, std::byte{0x4e}, std::byte{0x47}},
                nlohmann::json::object(),
                {}};
          },
          nullptr,
          nullptr,
          nullptr,
          &todos,
          nullptr,
          true,
          0};
        bool shouldPass = false;
        ctx.visualJudge =
          [&shouldPass](
            std::string const &,
            std::string const &,
            std::vector<std::string> const &,
            std::vector<std::string> const &,
            std::vector<std::pair<std::string, std::vector<std::byte>>> const & views,
            std::vector<std::pair<std::string, nlohmann::json>> const &,
            std::vector<ReferenceImage> const &)
          -> coro::task<VisualJudgeResult> {
            EXPECT_EQ(views.size(), 4u);
            if (shouldPass)
            {
                co_return VisualJudgeResult{true, true, 0.95, "Connectors and grooves visible", {}, ""};
            }
            co_return VisualJudgeResult{true, false, 0.9, "Plain ramp", {"Missing end connectors"}, ""};
        };
        tools::ToolRegistry registry;
        registerDesignTools(registry, ctx, DesignToolSurface::Full);
        tools::ToolExecutor executor(registry);
        io::CancellationToken cancellation;

        auto const added = executor.executeSync(
          "add_todo_item",
          {{"title", "Visual QA"},
           {"checklist", {{{"label", "Brio connectors visible"}, {"kind", "visual"}}}}},
          cancellation);
        ASSERT_TRUE(added.value("success", false)) << added.dump();

        auto const failed = executor.executeSync("finish_design", {}, cancellation);
        EXPECT_FALSE(failed.value("success", true)) << failed.dump();
        EXPECT_TRUE(failed.contains("visualVerdict"));
        EXPECT_FALSE(todos.items()[0].checklist[0].checked);

        shouldPass = true;
        // A different verdict stands for different geometry, which is what clears the verdict cache
        ctx.cache.invalidate();
        auto const passed = executor.executeSync("finish_design", {}, cancellation);
        ASSERT_TRUE(passed.value("success", false)) << passed.dump();
        EXPECT_TRUE(todos.items()[0].checklist[0].checked);
    }

    TEST(CaptureViewport_ReviewBudgetExhausted, ToolCall_FailsWithActionableError)
    {
        // Arrange
        SurfaceHarness harness{DesignToolSurface::GeometryOnly, false, /*maxViewportReviews=*/1};

        // Act
        auto const first = harness.executor.executeSync("capture_viewport", nlohmann::json::object(), harness.cancellation);
        auto const second = harness.executor.executeSync("capture_viewport", nlohmann::json::object(), harness.cancellation);

        // Assert
        EXPECT_TRUE(first.value("success", false)) << first.dump();
        EXPECT_DOUBLE_EQ(first["framing"]["mmPerPixel"].get<double>(), 0.5);
        EXPECT_EQ(first["framing"]["boundsSource"], "model_bounds");
        EXPECT_EQ(first["framingWarning"], "test fallback");
        EXPECT_FALSE(second.value("success", true));
        EXPECT_NE(second.value("error", "").find("finish_design"), std::string::npos) << second.dump();
        EXPECT_EQ(harness.captures, 1u) << "Exhausted budget must not render again";
    }
    TEST(AddTodoItem_ChecklistWithUnknownKind, ToolCall_RejectsInsteadOfDefaultingToManual)
    {
        ToolHarness harness;

        // Arrange / Act: a misspelled kind would silently become self-certifiable
        auto const result = harness.executor.executeSync(
          "add_todo_item",
          {{"title", "Wheel"}, {"checklist", {{{"label", "Renders"}, {"kind", "rednerability"}}}}},
          harness.cancellation);

        // Assert
        EXPECT_FALSE(result.value("success", true)) << result.dump();
        EXPECT_NE(result.value("error", "").find("rednerability"), std::string::npos) << result.dump();
        EXPECT_TRUE(harness.todos.items().empty());
    }

    TEST(AddTodoItem_VisualChecklistWithoutVision, ToolCall_RejectsWithMeasurableAlternatives)
    {
        ToolHarness harness;
        harness.ctx.supportsVision = false;

        // Act: a visual entry could never be checked without a vision judge
        auto const result = harness.executor.executeSync(
          "add_todo_item",
          {{"title", "Visual QA"}, {"checklist", {{{"label", "Connectors visible"}, {"kind", "visual"}}}}},
          harness.cancellation);

        // Assert
        EXPECT_FALSE(result.value("success", true)) << result.dump();
        EXPECT_NE(result.value("error", "").find("no vision"), std::string::npos) << result.dump();
        EXPECT_NE(result.value("error", "").find("plane_intersection"), std::string::npos)
          << result.dump();
        EXPECT_TRUE(harness.todos.items().empty());
    }

    TEST(ReclassifyChecklistEntry_VisualEntryWithoutVision, ToolCall_ReplacesWithMeasurableGate)
    {
        ToolHarness harness;
        auto const added = harness.executor.executeSync(
          "add_todo_item",
          {{"title", "Visual QA"}, {"checklist", {{{"label", "Connectors visible"}, {"kind", "visual"}}}}},
          harness.cancellation);
        ASSERT_TRUE(added.value("success", false)) << added.dump();
        harness.ctx.supportsVision = false;

        // Act
        auto const reclassified = harness.executor.executeSync(
          "reclassify_checklist_entry",
          {{"todoId", added.value("todoId", "")},
           {"checkIndex", 0},
           {"kind", "geometry"},
           {"justification", "Bounding volume covers the connector envelope"}},
          harness.cancellation);

        // Assert
        ASSERT_TRUE(reclassified.value("success", false)) << reclassified.dump();
        ASSERT_EQ(harness.todos.items()[0].checklist.size(), 1u);
        auto const & entry = harness.todos.items()[0].checklist[0];
        EXPECT_EQ(entry.kind, ChecklistKind::Geometry);
        EXPECT_EQ(entry.evidence.value("reclassifiedFrom", ""), "visual");
        EXPECT_EQ(entry.evidence.value("justification", ""),
                  "Bounding volume covers the connector envelope");
    }

    TEST(ReclassifyChecklistEntry_WithVision, ToolCall_PromotesTheEntryToAGate)
    {
        ToolHarness harness;
        auto const added = harness.executor.executeSync(
          "add_todo_item",
          {{"title", "Visual QA"}, {"checklist", {{{"label", "Connectors visible"}, {"kind", "visual"}}}}},
          harness.cancellation);
        ASSERT_TRUE(added.value("success", false)) << added.dump();

        // Act: a vision judge is available, but a deterministic gate re-checks for free afterwards
        auto const promoted = harness.executor.executeSync(
          "reclassify_checklist_entry",
          {{"todoId", added.value("todoId", "")},
           {"checkIndex", 0},
           {"kind", "geometry"},
           {"justification", "Connector presence is proved by the plane intersection gate"}},
          harness.cancellation);

        // Assert
        ASSERT_TRUE(promoted.value("success", false)) << promoted.dump();
        EXPECT_EQ(harness.todos.items()[0].checklist[0].kind, ChecklistKind::Geometry);
    }

    TEST(FinishDesign_VisualChecklistWithoutVision, ToolCall_ReturnsReclassificationRemediation)
    {
        ToolHarness harness;
        harness.ctx.autoCompleteDesignGraphOnFinish = true;
        harness.ctx.captureViewport =
          [](int, int, std::string const &, compute::ProjectionMode) -> coro::task<ViewportCaptureResult>
        {
            co_return ViewportCaptureResult{
              {std::byte{0x89}, std::byte{0x50}, std::byte{0x4e}, std::byte{0x47}},
              nlohmann::json::object(),
              {}};
        };
        auto const added = harness.executor.executeSync(
          "add_todo_item",
          {{"title", "Visual QA"}, {"checklist", {{{"label", "Connectors visible"}, {"kind", "visual"}}}}},
          harness.cancellation);
        ASSERT_TRUE(added.value("success", false)) << added.dump();
        harness.ctx.supportsVision = false;

        // Act
        auto const failed = harness.executor.executeSync("finish_design", {}, harness.cancellation);

        // Assert: no generic gate error, but a named entry and a way out
        EXPECT_FALSE(failed.value("success", true)) << failed.dump();
        ASSERT_TRUE(failed.contains("unverifiedVisualEntries")) << failed.dump();
        EXPECT_EQ(failed["unverifiedVisualEntries"].size(), 1u);
        EXPECT_EQ(failed["unverifiedVisualEntries"][0].value("todoId", ""),
                  added.value("todoId", ""));
        EXPECT_NE(failed.value("error", "").find("reclassify_checklist_entry"), std::string::npos)
          << failed.dump();
        EXPECT_NE(failed.value("error", "").find("ask_user"), std::string::npos) << failed.dump();
    }

    TEST(AddTodoItem_PlaneIntersectionChecklist, ToolCall_RequiresCriteriaAndStoresSpecification)
    {
        ToolHarness harness;

        auto const added = harness.executor.executeSync(
          "add_todo_item",
          {{"title", "Bore cross-section"},
           {"checklist",
            {{{"label", "Bore area is at least 20 mm2"},
              {"kind", "plane_intersection"},
              {"specification",
               {{"plane", {{"preset", "xy"}, {"offsetMm", 2.0}, {"width", 128}, {"height", 128}}},
                {"minFilledAreaMm2", 20.0}}}}}}},
          harness.cancellation);

        ASSERT_TRUE(added.value("success", false)) << added.dump();
        ASSERT_EQ(harness.todos.items().size(), 1u);
        auto const & entry = harness.todos.items()[0].checklist[0];
        EXPECT_EQ(entry.kind, ChecklistKind::PlaneIntersection);
        EXPECT_DOUBLE_EQ(entry.specification.at("minFilledAreaMm2").get<double>(), 20.0);
        EXPECT_EQ(entry.specification.at("plane").at("preset"), "xy");

        auto const missingCriteria = harness.executor.executeSync(
          "add_todo_item",
          {{"title", "Unbounded cross-section"},
           {"checklist",
            {{{"label", "Inspect cross-section"},
              {"kind", "plane_intersection"},
              {"specification", {{"plane", {{"preset", "xy"}}}}}}}}},
          harness.cancellation);

        EXPECT_FALSE(missingCriteria.value("success", true)) << missingCriteria.dump();
        EXPECT_NE(missingCriteria.value("error", "").find("at least one"), std::string::npos)
          << missingCriteria.dump();
        EXPECT_EQ(harness.todos.items().size(), 1u);
    }

    TEST(AddTodoItem_ChecklistAsBareStrings, ToolCall_AcceptsTheLegacyShape)
    {
        ToolHarness harness;

        auto const result = harness.executor.executeSync(
          "add_todo_item", {{"title", "Wheel"}, {"checklist", {"Renders", "Fits the domain"}}},
          harness.cancellation);

        ASSERT_TRUE(result.value("success", false)) << result.dump();
        ASSERT_EQ(harness.todos.items().size(), 1u);
        EXPECT_EQ(harness.todos.items()[0].checklist.size(), 2u);
        EXPECT_EQ(harness.todos.items()[0].checklist[0].kind, ChecklistKind::Manual);
    }

    TEST(UpdateTodoItem_CheckIndexOnDeterministicEntry, ToolCall_RefusesTheSelfCheck)
    {
        ToolHarness harness;

        // Arrange: the model tries to certify its own geometry by flipping a flag
        auto const created = harness.executor.executeSync(
          "add_todo_item",
          {{"title", "Wheel"}, {"checklist", {{{"label", "Renders"}, {"kind", "renderability"}}}}},
          harness.cancellation);
        ASSERT_TRUE(created.value("success", false)) << created.dump();
        auto const todoId = created.at("todoId").get<std::string>();

        // Act
        auto const result = harness.executor.executeSync(
          "update_todo_item", {{"todoId", todoId}, {"status", "done"}, {"checkIndex", 0}}, harness.cancellation);

        // Assert: nothing is checked, and the error says who may check it
        EXPECT_FALSE(result.value("success", true)) << result.dump();
        EXPECT_NE(result.value("error", "").find("only by gates"), std::string::npos) << result.dump();
        EXPECT_FALSE(harness.todos.items()[0].checklist[0].checked);
    }

    TEST(AddTodoItem_ChecklistWithPreCheckedDeterministicEntry, ToolCall_RefusesSelfCheck)
    {
        ToolHarness harness;

        auto const result = harness.executor.executeSync(
          "add_todo_item",
          {{"title", "Track"},
           {"checklist",
            {{{"label", "Wall >= 1.2 mm"},
              {"kind", "manufacturing"},
              {"checked", true},
              {"evidence", {{"minWallThicknessMm", 1.2}}}}}}},
          harness.cancellation);

        EXPECT_FALSE(result.value("success", true)) << result.dump();
        EXPECT_NE(result.value("error", "").find("only validation gates"), std::string::npos)
          << result.dump();
        EXPECT_TRUE(harness.todos.items().empty());
    }

    TEST(UpdateTodoItem_ChecklistArrayWithCheckedDeterministicEntry, ToolCall_RefusesSelfCheck)
    {
        ToolHarness harness;
        auto const created = harness.executor.executeSync(
          "add_todo_item",
          {{"title", "Track"},
           {"checklist", {{{"label", "Groove 5x3.5 mm"}, {"kind", "geometry"}}}}},
          harness.cancellation);
        ASSERT_TRUE(created.value("success", false)) << created.dump();
        auto const todoId = created.at("todoId").get<std::string>();

        auto const result = harness.executor.executeSync(
          "update_todo_item",
          {{"todoId", todoId},
           {"status", "done"},
           {"checklist",
            {{{"label", "Groove 5x3.5 mm"}, {"kind", "geometry"}, {"checked", true}}}}},
          harness.cancellation);

        EXPECT_FALSE(result.value("success", true)) << result.dump();
        EXPECT_FALSE(harness.todos.items()[0].checklist[0].checked);
    }

    TEST(UpdateTodoItem_ChecklistArrayDropsDeterministicEntry, ToolCall_RefusesRemoval)
    {
        ToolHarness harness;
        auto const created = harness.executor.executeSync(
          "add_todo_item",
          {{"title", "Visual"},
           {"checklist", {{{"label", "Viewport confirmed"}, {"kind", "renderability"}}}}},
          harness.cancellation);
        ASSERT_TRUE(created.value("success", false)) << created.dump();
        auto const todoId = created.at("todoId").get<std::string>();

        auto const result = harness.executor.executeSync(
          "update_todo_item",
          {{"todoId", todoId},
           {"status", "done"},
           {"checklist", {{{"label", "Self-certified"}, {"kind", "manual"}, {"checked", true}}}}},
          harness.cancellation);

        EXPECT_FALSE(result.value("success", true)) << result.dump();
        EXPECT_NE(result.value("error", "").find("cannot remove or relabel"), std::string::npos)
          << result.dump();
        ASSERT_EQ(harness.todos.items()[0].checklist.size(), 1u);
        EXPECT_EQ(harness.todos.items()[0].checklist[0].kind, ChecklistKind::Renderability);
    }

    TEST(UpdateTodoItem_ChecklistArrayPreservesGateCheckedEntry, ToolCall_KeepsGateEvidence)
    {
        ToolHarness harness;
        auto const created = harness.executor.executeSync(
          "add_todo_item",
          {{"title", "Track"},
           {"checklist", {{{"label", "Renders"}, {"kind", "renderability"}}}}},
          harness.cancellation);
        ASSERT_TRUE(created.value("success", false)) << created.dump();
        auto const todoId = created.at("todoId").get<std::string>();
        ASSERT_TRUE(harness.todos.checkByGate(todoId, 0, {{"buildItemCount", 1}}));

        auto const result = harness.executor.executeSync(
          "update_todo_item",
          {{"todoId", todoId},
           {"status", "done"},
           {"checklist",
            {{{"label", "Renders"}, {"kind", "renderability"}},
             {{"label", "Human note"}, {"kind", "manual"}, {"checked", true}}}}},
          harness.cancellation);

        ASSERT_TRUE(result.value("success", false)) << result.dump();
        ASSERT_EQ(harness.todos.items()[0].checklist.size(), 2u);
        EXPECT_TRUE(harness.todos.items()[0].checklist[0].checked);
        EXPECT_EQ(harness.todos.items()[0].checklist[0].evidence.value("buildItemCount", 0), 1);
        EXPECT_TRUE(harness.todos.items()[0].checklist[1].checked);
    }

    TEST(SearchLibraryItems_PagedQuery, ToolCall_RanksMatchesAndNeverListsEverything)
    {
        // Arrange: a sandbox library with one real 3MF item
        auto const root = std::filesystem::temp_directory_path() / "gladius_lib_query_test";
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root / "widgets");
        std::filesystem::copy_file(std::filesystem::path("testdata") / "SimpleGyroid.3mf",
                                   root / "widgets" / "gyroid_widget.3mf",
                                   std::filesystem::copy_options::overwrite_existing);
        gladius::tests::setEnvironmentVariable("GLADIUS_USER_LIBRARY_DIR", root.string());

        ToolHarness harness;

        // Act
        auto const phrase = harness.executor.executeSync(
          "search_library_items", {{"query", "gyroid widget"}}, harness.cancellation);
        auto const miss = harness.executor.executeSync(
          "search_library_items", {{"query", "zzz-no-such-part"}}, harness.cancellation);
        auto const orientation = harness.executor.executeSync(
          "search_library_items", nlohmann::json::object(), harness.cancellation);
        gladius::tests::unsetEnvironmentVariable("GLADIUS_USER_LIBRARY_DIR");
        std::filesystem::remove_all(root);

        // Assert: ranked hits stay compact, an empty result says how to recover, and a query-less
        // call returns categories instead of the complete library
        EXPECT_TRUE(phrase.value("success", false)) << phrase.dump();
        EXPECT_GE(phrase.value("total", 0u), 1u) << phrase.dump();
        ASSERT_FALSE(phrase["items"].empty());
        EXPECT_EQ(phrase["items"][0]["name"], "gyroid_widget");
        EXPECT_EQ(phrase["items"][0]["category"], "widgets");
        EXPECT_TRUE(miss.value("success", false)) << miss.dump();
        EXPECT_EQ(miss.value("total", 999u), 0u);
        EXPECT_FALSE(miss.value("note", "").empty()) << "Empty result must say how to search";
        EXPECT_TRUE(orientation["items"].empty()) << "A query-less call must not list the library";
        EXPECT_GT(orientation["categories"].size(), 0u);
    }

    TEST(FinishDesign_ReferenceImagesWithoutVisualChecklist, ForwardsReferenceImagesAndBlocksOnRejection)
    {
        // Arrange
        DesignGraph graph;
        DesignCatalogue catalogue;
        tools::TransactionManager tx;
        tools::CheckpointManager checkpoints;
        TodoStore todos;
        graph.addReferenceImage(
          "organic branching cooler",
          "cooler.png",
          {std::byte{0x89}, std::byte{0x50}, std::byte{0x4E}, std::byte{0x47}});

        DesignToolContext ctx{
          graph,
          catalogue,
          tx,
          checkpoints,
          nullptr,
          /*manufacturingRules=*/nullptr,
          /*manufacturingRulesUserFile=*/{},
           [](int, int, std::string const &, compute::ProjectionMode) -> coro::task<ViewportCaptureResult>
           {
              co_return ViewportCaptureResult{
                {std::byte{0x89}, std::byte{0x50}, std::byte{0x4E}, std::byte{0x47}},
                nlohmann::json::object(),
                {}};
          },
          nullptr,
          nullptr,
          nullptr,
          &todos,
          nullptr,
          true,
          0};

        std::size_t forwardedRefCount = 0;
        bool shouldPass = false;
        ctx.visualJudge =
          [&forwardedRefCount, &shouldPass](
            std::string const &,
            std::string const &,
            std::vector<std::string> const &,
            std::vector<std::string> const &,
            std::vector<std::pair<std::string, std::vector<std::byte>>> const &,
            std::vector<std::pair<std::string, nlohmann::json>> const &,
            std::vector<ReferenceImage> const & refs)
          -> coro::task<VisualJudgeResult> {
            forwardedRefCount = refs.size();
            if (shouldPass)
            {
                co_return VisualJudgeResult{
                  true, true, 0.95, "Matches organic branching reference", {}, ""};
            }
            co_return VisualJudgeResult{
              true, false, 0.9, "Flat rectangular fin stack", {"Does not match reference"}, ""};
        };

        tools::ToolRegistry registry;
        registerDesignTools(registry, ctx, DesignToolSurface::GeometryOnly);
        tools::ToolExecutor executor(registry);
        io::CancellationToken cancel;

        // Act 1: judge rejects
        auto const rejected = executor.executeSync("finish_design", nlohmann::json::object(), cancel);
        EXPECT_EQ(forwardedRefCount, 1u);
        EXPECT_FALSE(rejected.value("success", true)) << rejected.dump();
        EXPECT_NE(rejected.value("error", "").find("reference image"), std::string::npos)
          << rejected.dump();

        // Act 2: the model was repaired, so the cached rejection no longer applies
        shouldPass = true;
        ctx.cache.invalidate();
        auto const accepted = executor.executeSync("finish_design", nlohmann::json::object(), cancel);
        EXPECT_TRUE(accepted.value("success", false)) << accepted.dump();
    }

    TEST(AskUserTool_AutonomousMode, AssumesRecommendedWithoutBlocking)
    {
        // Arrange
        design::DesignGraph graph;
        design::DesignCatalogue catalogue;
        tools::TransactionManager transactions;
        tools::CheckpointManager checkpoints;
        design::TodoStore todos;
        design::DesignToolContext ctx{graph, catalogue, transactions, checkpoints, nullptr, nullptr, {}, nullptr, nullptr, nullptr, nullptr, &todos};
        ctx.autonomous = true;
        bool callbackInvoked = false;
        ctx.askUser = [&](agent::UserQuestion const &, io::CancellationToken const &)
          -> coro::task<agent::UserDecisionResult> {
            callbackInvoked = true;
            co_return agent::UserDecisionResult{};
        };

        tools::ToolRegistry registry;
        registerDesignTools(registry, ctx, design::DesignToolSurface::Full);
        tools::ToolExecutor executor(registry);
        io::CancellationToken cancel;

        // Act
        auto const res = executor.executeSync(
          "ask_user",
          {{"question", "Which profile?"},
           {"options", {"Option A", "Option B"}},
           {"recommended", 1}},
          cancel);

        // Assert
        EXPECT_FALSE(callbackInvoked);
        EXPECT_TRUE(res.value("success", false)) << res.dump();
        EXPECT_TRUE(res.value("assumed", false));
        EXPECT_EQ(res.value("choice", ""), "Option B");
    }

    TEST(SurfaceInspectionTools, HeadlessSphere_ReturnsInstanceTargetsAndOpposingSurface)
    {
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document doc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&doc).success);
        ToolHarness harness;
        harness.ctx.document = &doc;
        registerDesignTools(harness.registry, harness.ctx, design::DesignToolSurface::GeometryOnly);
        std::string const snippet =
          "// Function: main (ID: 3)\n"
          "(vec3 color, float shape) main_3(vec3 pos) {\n"
          "  color = vec3(0.5, 0.5, 0.5);\n"
          "  /* Original radius;\n"
          "     units: millimetres. */\n"
          "  shape = length(pos)\n"
          "    - 5.0;\n"
          "}\n";
        auto const compiled =
          harness.executor.executeSync("set_program_snippet", {{"snippet", snippet}}, harness.cancellation);
        ASSERT_TRUE(compiled.value("success", false)) << compiled.dump();

        auto const surface = harness.executor.executeSync(
          "inspect_surface_point", {{"x", 5}, {"y", 0}, {"z", 0}}, harness.cancellation);
        auto const thickness = harness.executor.executeSync(
          "measure_wall_thickness", {{"x", 5}, {"y", 0}, {"z", 0}, {"min_thickness_threshold", 11}},
          harness.cancellation);

        ASSERT_TRUE(surface.value("success", false)) << surface.dump();
        EXPECT_EQ(surface.at("normal"), nlohmann::json::array({1.f, 0.f, 0.f}));
        EXPECT_TRUE(std::ranges::any_of(surface.at("contributions"), [](nlohmann::json const & item)
        {
            auto const source = item.find("authored_source");
            return item.at("model_resource_id") == 3 && !item.at("call_stack").empty() &&
                   item.contains("call_sites") && !item.at("call_sites").empty() &&
                   item.at("call_sites").back().at("node_id") == item.at("call_stack").back() &&
                   item.contains("dsl_line_start") && source != item.end() &&
                   source->at("kind") == "program_snippet" && source->at("line_start") == 6 &&
                   source->at("line_end") == 7 && source->at("symbol") == "shape" &&
                   source->at("excerpt") == "shape = length(pos)\n    - 5.0;";
        })) << surface.dump();
        ASSERT_TRUE(surface.contains("authored_expressions")) << surface.dump();
        auto const & expressions = surface.at("authored_expressions");
        ASSERT_EQ(expressions.size(), 1u) << expressions.dump();
        EXPECT_EQ(expressions.front().at("source").at("symbol"), "shape");
        EXPECT_GE(expressions.front().at("node_ids").size(), 2u);
        ASSERT_TRUE(thickness.value("success", false)) << thickness.dump();
        EXPECT_NEAR(thickness.at("thickness_mm").get<float>(), 10.f * std::cos(0.2617994f), 0.01f);
        EXPECT_EQ(thickness.at("below_threshold"), true);
        EXPECT_FALSE(thickness.at("back").at("contributions").empty());
    }

    TEST(SurfaceInspectionTools, RepeatedAuthoredCalls_ReportSeparateCallSiteSources)
    {
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document doc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&doc).success);
        ToolHarness harness;
        harness.ctx.document = &doc;
        registerDesignTools(harness.registry, harness.ctx, design::DesignToolSurface::GeometryOnly);
        std::string const snippet =
          "// Function: sphere (ID: 4)\n"
          "float sphere_4(vec3 pos) {\n"
          "  return length(pos) - 5.0;\n"
          "}\n"
          "// Function: main (ID: 3)\n"
          "(vec3 color, float shape) main_3(vec3 pos) {\n"
          "  float left = sphere_4(pos - vec3(3.0, 0.0, 0.0));\n"
          "  float right = sphere_4(pos + vec3(3.0, 0.0, 0.0));\n"
          "  color = vec3(0.5, 0.5, 0.5);\n"
          "  shape = min(left, right);\n"
          "}\n";
        auto const compiled =
          harness.executor.executeSync("set_program_snippet", {{"snippet", snippet}}, harness.cancellation);
        ASSERT_TRUE(compiled.value("success", false)) << compiled.dump();
        auto const surface = harness.executor.executeSync(
          "inspect_surface_point", {{"x", 0}, {"y", 4}, {"z", 0}}, harness.cancellation);
        ASSERT_TRUE(surface.value("success", false)) << surface.dump();
        ASSERT_TRUE(surface.contains("authored_expressions")) << surface.dump();

        auto const hasCallSource = [&](std::size_t const line, std::string_view const symbol)
        {
            return std::ranges::any_of(surface.at("contributions"), [&](nlohmann::json const & item)
            {
                if (item.at("model_resource_id") != 4 || !item.contains("authored_source") ||
                    !item.contains("call_sites") || item.at("call_sites").empty())
                {
                    return false;
                }
                auto const & site = item.at("call_sites").back();
                return site.at("model_resource_id") == 3 && site.contains("authored_source") &&
                       site.at("authored_source").at("line_start") == line &&
                       site.at("authored_source").at("symbol") == symbol;
            });
        };
        EXPECT_TRUE(hasCallSource(7, "left")) << surface.dump();
        EXPECT_TRUE(hasCallSource(8, "right")) << surface.dump();
        EXPECT_EQ(std::ranges::count_if(surface.at("authored_expressions"), [](nlohmann::json const & group)
        {
            return group.at("model_resource_id") == 4 && group.at("source").at("line_start") == 3;
        }), 2);
    }

    TEST(SetProgramSnippet_IdenticalRepeat, ReturnsUnchangedAndRevision)
    {
        // Arrange
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document doc(logger);
        ASSERT_TRUE(design::seedVolumetricTemplate(&doc).success);
        design::DesignGraph graph;
        design::DesignCatalogue catalogue;
        tools::TransactionManager transactions;
        tools::CheckpointManager checkpoints;
        design::DesignToolContext ctx{graph, catalogue, transactions, checkpoints, &doc};

        tools::ToolRegistry registry;
        registerDesignTools(registry, ctx, design::DesignToolSurface::GeometryOnly);
        tools::ToolExecutor executor(registry);
        io::CancellationToken cancel;

        std::string const snippet =
          "// Function: main (ID: 3)\n"
          "(vec3 color, float shape) main_3(vec3 pos) {\n"
          "  color = vec3(0.5, 0.5, 0.5);\n"
          "  shape = length(pos) - 5.0;\n"
          "}\n";

        // Act 1: initial apply returns programRevision and isRenderable
        auto const first =
          executor.executeSync("set_program_snippet", {{"snippet", snippet}}, cancel);
        ASSERT_TRUE(first.value("success", false)) << first.dump();
        EXPECT_FALSE(first.value("unchanged", false));
        EXPECT_TRUE(first.contains("programRevision"));
        EXPECT_TRUE(first.contains("isRenderable"));

        // Act 2: identical repeat at same revision returns unchanged: true
        auto const second =
          executor.executeSync("set_program_snippet", {{"snippet", snippet}}, cancel);
        EXPECT_TRUE(second.value("success", false)) << second.dump();
        EXPECT_TRUE(second.value("unchanged", false));
        EXPECT_EQ(second.value("programRevision", std::uint64_t{0}),
                  first.value("programRevision", std::uint64_t{999}));
    }

    namespace
    {
        /// @brief Context wired for milestone reviews: capture + counting judge, no document
        struct MilestoneReviewHarness
        {
            DesignGraph graph;
            DesignCatalogue catalogue;
            tools::TransactionManager transactions;
            tools::CheckpointManager checkpoints;
            TodoStore todos;
            agent::KnowledgeStore knowledge;
            LibraryIndex libraryIndex;
            DesignToolContext ctx;
            tools::ToolRegistry registry;
            tools::ToolExecutor executor;
            io::CancellationToken cancellation;
            std::shared_ptr<std::size_t> judgeCalls = std::make_shared<std::size_t>(0);
            bool judgePasses = true;

            MilestoneReviewHarness()
                : knowledge(std::filesystem::temp_directory_path()
                            / "gladius_milestone_review.json")
                , ctx{graph,
                      catalogue,
                      transactions,
                      checkpoints,
                      nullptr,
                      nullptr,
                      {},
                      [](int, int, std::string const &, compute::ProjectionMode)
                        -> coro::task<ViewportCaptureResult>
                      {
                          co_return ViewportCaptureResult{
                            {std::byte{0x89}, std::byte{0x50}, std::byte{0x4e}, std::byte{0x47}},
                            nlohmann::json::object(),
                            {}};
                      },
                      nullptr,
                      nullptr,
                      nullptr,
                      &todos,
                      &knowledge}
                , executor(registry)
            {
                ctx.libraryIndex = &libraryIndex;
                ctx.supportsVision = true;
                ctx.milestoneVisualReviewEnabled = true;
                ctx.visualJudge =
                  [calls = judgeCalls, this](std::string const &,
                                             std::string const &,
                                             std::vector<std::string> const &,
                                             std::vector<std::string> const &,
                                             std::vector<std::pair<std::string, std::vector<std::byte>>> const &,
                                             std::vector<std::pair<std::string, nlohmann::json>> const &,
                                             std::vector<ReferenceImage> const &)
                    -> coro::task<VisualJudgeResult>
                {
                    ++(*calls);
                    co_return VisualJudgeResult{
                      .available = true,
                      .passes = judgePasses,
                      .confidence = 0.8,
                      .observed = judgePasses ? "Matches the request" : "No handle",
                      .issues = judgePasses ? std::vector<std::string>{}
                                            : std::vector<std::string>{"Missing handle"}};
                };
                registerDesignTools(registry, ctx);
            }

            /// @brief Creates a one-step plan and activates it
            void createPlan()
            {
                auto const created = executor.executeSync(
                  "create_design_plan",
                  {{"intent", "A mug with a handle"},
                   {"milestones",
                    nlohmann::json::array(
                      {{{"title", "Body"}, {"doneWhen", "cylinder 80 mm tall"}}})}},
                  cancellation);
                EXPECT_TRUE(created.value("success", false)) << created.dump();
            }

            nlohmann::json completeMilestone()
            {
                return executor.executeSync(
                  "update_design_plan",
                  {{"action", "complete_milestone"},
                   {"milestoneId", "m1"},
                   {"evidence", "measured 80 mm height"}},
                  cancellation);
            }
        };
    } // namespace

    TEST(CompleteMilestone_MilestoneReviewEnabled, ToolCall_RunsTheJudgeAndReturnsTheVerdict)
    {
        // Arrange
        MilestoneReviewHarness h;
        h.createPlan();

        // Act
        auto const result = h.completeMilestone();

        // Assert: the harness reviewed the model at the milestone boundary
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_EQ(*h.judgeCalls, 1u);
        EXPECT_NE(result.value("visualReview", std::string{}).find("PASS"), std::string::npos)
          << result.dump();
        ASSERT_NE(h.graph.plan().findMilestone("m1"), nullptr);
        EXPECT_TRUE(h.graph.plan().findMilestone("m1")->visualChecked);
        EXPECT_TRUE(h.graph.plan().findMilestone("m1")->visualPasses);
    }

    TEST(CompleteMilestone_JudgeFails, ToolCall_ReportsIssuesAndStoresThemOnTheMilestone)
    {
        // Arrange
        MilestoneReviewHarness h;
        h.judgePasses = false;
        h.createPlan();

        // Act
        auto const result = h.completeMilestone();

        // Assert: the verdict is advisory text, and the plan keeps it for the next comparison
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        auto const review = result.value("visualReview", std::string{});
        EXPECT_NE(review.find("FAIL"), std::string::npos) << review;
        EXPECT_NE(review.find("Missing handle"), std::string::npos) << review;
        auto const * milestone = h.graph.plan().findMilestone("m1");
        ASSERT_NE(milestone, nullptr);
        EXPECT_FALSE(milestone->visualPasses);
        ASSERT_EQ(milestone->visualIssues.size(), 1u);
        EXPECT_EQ(milestone->visualIssues.front(), "Missing handle");
    }

    TEST(CompleteMilestone_ReviewDisabled, ToolCall_LeavesThePlanToolUntouched)
    {
        // Arrange
        MilestoneReviewHarness h;
        h.ctx.milestoneVisualReviewEnabled = false;
        h.createPlan();

        // Act
        auto const result = h.completeMilestone();

        // Assert
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_EQ(*h.judgeCalls, 0u);
        EXPECT_FALSE(result.contains("visualReview")) << result.dump();
    }

    TEST(CompleteMilestone_ReviewBudgetSpent, ToolCall_SkipsTheJudgeAndSaysSo)
    {
        // Arrange
        MilestoneReviewHarness h;
        h.ctx.maxVisualReviews = 1;
        h.ctx.visualReviewsUsed = 1;
        h.createPlan();

        // Act
        auto const result = h.completeMilestone();

        // Assert
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_EQ(*h.judgeCalls, 0u);
        EXPECT_NE(result.value("visualReview", std::string{}).find("budget"), std::string::npos)
          << result.dump();
    }

    TEST(DesignPlan_VisualVerdictRoundTrip, JsonSerialization_KeepsTheVerdictHistory)
    {
        // Arrange
        DesignPlan plan;
        std::string reason;
        ASSERT_TRUE(plan.create("intent",
                                {},
                                {},
                                {PlanMilestone{.id = "m1", .title = "Body", .doneWhen = "80 mm"}},
                                {},
                                {},
                                &reason)) << reason;
        ASSERT_TRUE(plan.recordVisualVerdict("m1", false, {"Missing handle"}, &reason));

        // Act
        DesignPlan restored;
        ASSERT_TRUE(restored.fromJson(plan.toJson()));

        // Assert
        auto const * milestone = restored.findMilestone("m1");
        ASSERT_NE(milestone, nullptr);
        EXPECT_TRUE(milestone->visualChecked);
        EXPECT_FALSE(milestone->visualPasses);
        ASSERT_EQ(milestone->visualIssues.size(), 1u);
        EXPECT_EQ(milestone->visualIssues.front(), "Missing handle");
    }

    TEST(CompleteMilestone_SameIssueAsEarlierMilestone, ToolCall_NamesItAsUnchanged)
    {
        // Arrange: two milestones, the judge reports the same issue at both
        MilestoneReviewHarness h;
        h.judgePasses = false;
        auto const created = h.executor.executeSync(
          "create_design_plan",
          {{"intent", "A mug with a handle"},
           {"milestones",
            nlohmann::json::array({{{"title", "Body"}, {"doneWhen", "80 mm tall"}},
                                   {{"title", "Handle"}, {"doneWhen", "visible handle"}}})}},
          h.cancellation);
        ASSERT_TRUE(created.value("success", false)) << created.dump();
        ASSERT_TRUE(h.executor
                      .executeSync("update_design_plan",
                                   {{"action", "complete_milestone"},
                                    {"milestoneId", "m1"},
                                    {"evidence", "measured 80 mm"}},
                                   h.cancellation)
                      .value("success", false));
        h.ctx.cache.invalidate();
        ASSERT_TRUE(h.executor
                      .executeSync("update_design_plan",
                                   {{"action", "activate_milestone"}, {"milestoneId", "m2"}},
                                   h.cancellation)
                      .value("success", false));

        // Act
        auto const second = h.executor.executeSync(
          "update_design_plan",
          {{"action", "complete_milestone"}, {"milestoneId", "m2"}, {"evidence", "still no handle"}},
          h.cancellation);

        // Assert: convergence memory tells the agent the issue did not move
        ASSERT_TRUE(second.value("success", false)) << second.dump();
        EXPECT_EQ(*h.judgeCalls, 2u);
        EXPECT_NE(second.value("visualReview", std::string{}).find("Unchanged since an earlier milestone"),
                  std::string::npos) << second.dump();
    }
} // namespace gladius::design::tests
