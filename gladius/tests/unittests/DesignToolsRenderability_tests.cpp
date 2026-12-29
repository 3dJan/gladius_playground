/**
 * @file DesignToolsRenderability_tests.cpp
 * @brief Tests for the renderability facts the design tools feed back into the agent loop.
 */

#include "Document.h"
#include "EventLogger.h"
#include "ExpressionParser.h"
#include "ExpressionToGraphConverter.h"
#include "ProgramSnippetApplier.h"
#include "EnvironmentVariableOverrides.h"
#include "TestDataPath.h"
#include "nodes/DerivedNodes.h"
#include "nodes/IssueList.h"
#include "design/DesignCatalogue.h"
#include "design/DesignGraph.h"
#include "design/DesignTools.h"
#include "design/DesignToolsInternal.h"
#include "design/MainComposition.h"
#include "design/Renderability.h"
#include "design/TemplateSeed.h"
#include "io/CancellationToken.h"
#include "tools/CheckpointManager.h"
#include "tools/ToolExecutor.h"
#include "tools/TransactionManager.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

namespace gladius::design::tests
{
    namespace
    {
        /// @brief Harness with a real (coreless) document and the geometry-only tool surface
        struct DocumentHarness
        {
            events::SharedLogger logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
            std::unique_ptr<Document> document = std::make_unique<Document>(logger);
            DesignGraph graph;
            DesignCatalogue catalogue;
            tools::TransactionManager transactions;
            tools::CheckpointManager checkpoints;
            /// @brief Declared before ctx so it outlives the tool lambdas; only attached on demand
            TodoStore todos;
            /// @brief Must outlive the registered tool lambdas, therefore a member
            DesignToolContext ctx;
            tools::ToolRegistry registry;
            tools::ToolExecutor executor;
            io::CancellationToken cancellation;

            explicit DocumentHarness(bool autoCompleteOnFinish = true,
                                     DesignToolSurface surface = DesignToolSurface::GeometryOnly)
                : ctx{graph,
                      catalogue,
                      transactions,
                      checkpoints,
                      document.get(),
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
                      nullptr,
                      nullptr,
                      autoCompleteOnFinish,
                      0}
                , executor(registry)
            {
                document->newModel();
                registerDesignTools(registry, ctx, surface);
            }

            /// @brief Replaces the blank document with the volumetric project template the app seeds
            void seedTemplate()
            {
                auto const seed = design::seedVolumetricTemplate(document.get());
                ASSERT_TRUE(seed.success) << seed.error;
            }

            /// @brief Adds a shape function the way a snippet does: as an assembly model whose
            /// output sink is sourced. The 3MF function only appears once the document is synced.
            ResourceId addShapeFunction(std::string const & name, ResourceId id)
            {
                auto const assembly = document->getAssembly();
                EXPECT_TRUE(assembly->addModelIfNotExisting(id));
                auto const model = assembly->findModel(id);
                EXPECT_NE(model, nullptr);
                model->createValidVoid();
                model->setDisplayName(name);
                return id;
            }
        };
    } // namespace

    TEST(FinishDesign_BlankDocument, ToolCall_FailsWithRenderabilityBlockers)
    {
        // Arrange: nothing but the valid-void scaffold, so the design cannot render
        DocumentHarness harness;

        // Act
        auto const result = harness.executor.executeSync("finish_design", {}, harness.cancellation);

        // Assert: the doc is checked before the graph bookkeeping, so the failure names the scene
        EXPECT_FALSE(result.value("success", true));
        EXPECT_NE(result.value("error", "").find("does not render"), std::string::npos)
          << result.dump();
        ASSERT_TRUE(result.contains("renderabilityBlockers"));
        EXPECT_GE(result["renderabilityBlockers"].size(), 2u);
        // The scene gate answers before any graph bookkeeping happens, so a rejected finish must
        // not leave derived graph state behind.
        EXPECT_FALSE(harness.graph.activeConfiguration().has_value());
    }

    TEST(BeginEdit_ActiveTransaction, ToolCall_KeepsTheExistingTransactionInsteadOfFailing)
    {
        // Arrange: the agent already opened a transaction
        DocumentHarness harness;
        auto const first = harness.executor.executeSync(
          "begin_edit", {{"description", "first edit"}}, harness.cancellation);
        ASSERT_TRUE(first.value("success", false)) << first.dump();

        // Act: a second begin_edit is the model forgetting to commit, not a new intent
        auto const second = harness.executor.executeSync(
          "begin_edit", {{"description", "second edit"}}, harness.cancellation);

        // Assert: the call succeeds and the original transaction stays the active one
        EXPECT_TRUE(second.value("success", false)) << second.dump();
        EXPECT_TRUE(harness.transactions.isActive());
        EXPECT_EQ(harness.transactions.activeDescription(), "first edit");
    }

    TEST(EnsureOutputChain_FunctionWithoutOutputChain, ToolCall_MakesTheModelRenderable)
    {
        // Arrange
        DocumentHarness harness;
        auto const functionId = harness.addShapeFunction("main", 3);

        // Act
        auto const result = harness.executor.executeSync(
          "ensure_output_chain", {{"functionId", static_cast<int>(functionId)}},
          harness.cancellation);

        // Assert
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_TRUE(result.value("isRenderable", false));
        EXPECT_EQ(result.value("channel", ""), "shape");
    }

    TEST(EnsureOutputChain_ScalarResultFunction, ToolCall_WiresTheResultChannel)
    {
        // Arrange: a leaf SDF function returns one float named result, not shape
        DocumentHarness harness;
        harness.seedTemplate();
        auto const assembly = harness.document->getAssembly();
        ASSERT_NE(assembly, nullptr);
        ExpressionParser parser;
        auto const applied = ProgramSnippetApplier::apply(
          "// Function: LeafPart (ID: 60)\n"
          "float LeafPart_60(vec3 pos) {\n"
          "  return length(pos) - 3.0;\n"
          "}\n",
          *assembly,
          parser);
        ASSERT_TRUE(applied.failed.empty()) << applied.failed.front().message;
        harness.document->update3mfModel();

        // Act
        auto const result = harness.executor.executeSync(
          "ensure_output_chain",
          {{"functionId", 60}, {"minPoint", {-4, -4, -4}}, {"maxPoint", {4, 4, 4}}},
          harness.cancellation);

        // Assert: the scalar output is geometry, sampled through the result channel
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_EQ(result.value("channel", ""), "result");
        EXPECT_TRUE(result.value("isRenderable", false)) << result.dump();
    }

    TEST(SetProgramSnippet_DuplicateFunctionName, ToolCall_NamesTheExistingId)
    {
        // Arrange
        DocumentHarness harness;
        auto const first = harness.executor.executeSync(
          "set_program_snippet",
          {{"snippet", "// Function: Part (ID: 60)\nfloat Part_60(vec3 pos) {\n  return length(pos) - 2.0;\n}\n"}},
          harness.cancellation);
        ASSERT_TRUE(first.value("success", false)) << first.dump();

        // Act: the same name under a new id would create a second Part
        auto const duplicate = harness.executor.executeSync(
          "set_program_snippet",
          {{"snippet", "// Function: Part (ID: 61)\nfloat Part_61(vec3 pos) {\n  return length(pos) - 3.0;\n}\n"}},
          harness.cancellation);

        // Assert
        EXPECT_FALSE(duplicate.value("success", true)) << duplicate.dump();
        EXPECT_NE(duplicate.value("error", "").find("already exists"), std::string::npos)
          << duplicate.dump();
        EXPECT_NE(duplicate.value("error", "").find("60"), std::string::npos) << duplicate.dump();

        // Editing by the existing id is still allowed
        auto const edited = harness.executor.executeSync(
          "set_program_snippet",
          {{"snippet", "// Function: Part (ID: 60)\nfloat Part_60(vec3 pos) {\n  return length(pos) - 3.0;\n}\n"}},
          harness.cancellation);
        EXPECT_TRUE(edited.value("success", false)) << edited.dump();
    }

    TEST(EnsureOutputChain_UnknownFunctionId, ToolCall_NamesTheMissingFunction)
    {
        DocumentHarness harness;

        auto const result = harness.executor.executeSync(
          "ensure_output_chain", {{"functionId", 4242}}, harness.cancellation);

        EXPECT_FALSE(result.value("success", false));
        EXPECT_NE(result.value("error", "").find("4242"), std::string::npos) << result.dump();
    }

    TEST(EnsureOutputChain_MultipleCandidateFunctions, ToolCall_NamesTheMissingFunctionId)
    {
        // Arrange: two candidate functions, so guessing would be a coin flip
        DocumentHarness harness;
        harness.addShapeFunction("first", 3);
        harness.addShapeFunction("second", 4);

        // Act
        auto const result = harness.executor.executeSync("ensure_output_chain",
                                                         nlohmann::json::object(),
                                                         harness.cancellation);

        // Assert
        EXPECT_FALSE(result.value("success", false));
        EXPECT_NE(result.value("error", "").find("functionId"), std::string::npos) << result.dump();
    }

    TEST(FinishDesign_RepairedDocument, ToolCall_Completes)
    {
        // Arrange
        DocumentHarness harness;
        auto const functionId = harness.addShapeFunction("main", 3);
        auto const repair = harness.executor.executeSync(
          "ensure_output_chain", {{"functionId", static_cast<int>(functionId)}},
          harness.cancellation);
        ASSERT_TRUE(repair.value("success", false)) << repair.dump();

        // Act
        auto const result = harness.executor.executeSync("finish_design", {}, harness.cancellation);

        // Assert
        EXPECT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_TRUE(result.value("valid", false));
        EXPECT_EQ(toString(harness.graph.phase()), "Complete");
    }

    TEST(EnsureOutputChain_SeededTemplate, ToolCall_ReusesTheExistingChainInsteadOfAddingOne)
    {
        // Arrange: the template already has level set + domain + build item
        DocumentHarness harness;
        harness.seedTemplate();
        auto const before = collectRenderabilityFacts(harness.document.get());
        ASSERT_EQ(before.levelSetCount, 1);
        ASSERT_EQ(before.buildItemCount, 1);

        // Act: the agent repairs a scene that is already fine (it happens after a failed attempt)
        auto const result = harness.executor.executeSync(
          "ensure_output_chain",
          {{"functionId", static_cast<int>(before.rootFunctionId)}},
          harness.cancellation);

        // Assert: the second chain that used to double the geometry is never added
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_EQ(result.value("chainAction", ""), "already-wired");
        auto const after = collectRenderabilityFacts(harness.document.get());
        EXPECT_EQ(after.levelSetCount, before.levelSetCount);
        EXPECT_EQ(after.buildItemCount, before.buildItemCount);
    }

    TEST(EnsureOutputChain_FunctionWithoutShapeOutput, ToolCall_NamesTheMissingPort)
    {
        // Arrange: a root that only returns a colour, the way a mistaken snippet often reads
        DocumentHarness harness;
        (void)harness.executor.executeSync("begin_edit", nlohmann::json::object(), harness.cancellation);
        auto const applied = harness.executor.executeSync(
          "set_program_snippet",
          {{"snippet",
            "// Function: main (ID: 3) [root]\n(vec3 color) main_3(vec3 pos)\n{\n"
            "    color = pos;\n}\n"}},
          harness.cancellation);
        ASSERT_TRUE(applied.value("success", false)) << applied.dump();
        (void)harness.executor.executeSync("commit_edit", nlohmann::json::object(), harness.cancellation);

        // Act
        auto const result = harness.executor.executeSync(
          "ensure_output_chain", {{"functionId", 3}}, harness.cancellation);

        // Assert: the failure comes before any resource is added, and it names the port
        EXPECT_FALSE(result.value("success", false)) << result.dump();
        EXPECT_NE(result.value("error", "").find("shape"), std::string::npos) << result.dump();
        EXPECT_EQ(collectRenderabilityFacts(harness.document.get()).levelSetCount, 0);
    }

    TEST(SetProgramSnippets_EnsureOutputChain_BlankDocument, ToolCall_ReturnsWithoutDeadlock)
    {
        // Arrange: the snippet parses cleanly, so the call reaches the output-chain block.
        // That block used to hold the assembly token while calling
        // updateDocumentFrom3mfModel(), which re-locks it: the tool hung and the agent
        // never issued another model request.
        DocumentHarness harness;
        (void)harness.executor.executeSync("begin_edit", nlohmann::json::object(), harness.cancellation);

        // Act
        auto const result = harness.executor.executeSync(
          "set_program_snippets",
          {{"snippets",
            nlohmann::json::array({
              "// Function: main (ID: 3) [root]\n(vec3 color, float shape) main_3(vec3 pos)\n{\n"
              "    color = vec3(0.9, 0.4, 0.1);\n"
              "    shape = length(in_pos) - 5.0;\n}\n"})},
           {"ensureOutputChain", true},
           {"minPoint", nlohmann::json::array({-24.0, -24.0, -24.0})},
           {"maxPoint", nlohmann::json::array({24.0, 24.0, 24.0})}},
          harness.cancellation);

        // Assert: the call returns, the geometry applied, and the scene was re-synced from the
        // 3MF model (the exact call that used to self-deadlock).
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_EQ(result.value("appliedFunctions", 0), 1);
        EXPECT_TRUE(result.contains("outputChainWired"));
    }

    TEST(PreviewComponent_WiredModel, ToolCall_ReturnsWithoutDeadlock)
    {
        // Arrange: the seeded template root composed from a leaf function, so
        // preview_component reaches the preview-domain wiring. That path used to hold the
        // assembly token while calling updateDocumentFrom3mfModel() and
        // refreshModelBlocking(), which re-lock it: the tool hung and the UI froze on the
        // same mutex.
        DocumentHarness harness{};
        std::filesystem::path templatePath;
        for (auto const & candidate :
             {std::filesystem::path{"examples/template.3mf"},
              std::filesystem::path{GLADIUS_SOURCE_DIR "/examples/template.3mf"}})
        {
            if (std::filesystem::exists(candidate))
            {
                templatePath = candidate;
                break;
            }
        }
        ASSERT_FALSE(templatePath.empty()) << "Volumetric template not found";
        harness.document->load(templatePath);
        // preview_component/restore_main live on the component surface, not GeometryOnly,
        // so they are registered manually into the harness registry with the same context.
        auto & ctx = harness.ctx;
        auto const previewCallback = [&ctx](nlohmann::json const & args) -> nlohmann::json
        {
            std::string const functionName = args.value("function", "");
            if (functionName.empty())
            {
                return {{"success", false}, {"error", "function is required"}};
            }
            std::string previewError;
            if (!detail::applyPreview(ctx, functionName, 0, std::nullopt, std::nullopt, previewError))
            {
                return {{"success", false}, {"error", previewError}};
            }
            auto const facts = design::collectRenderabilityFacts(ctx.document);
            return {{"success", true},
                    {"previewing", functionName},
                    {"rootFunctionId", facts.rootFunctionId},
                    {"isRenderable", facts.isRenderable()}};
        };
        harness.registry.registerSyncTool(
          {"preview_component", "Preview a function as the root output.",
           {{"type", "object"},
            {"required", nlohmann::json::array({"function"})},
            {"properties", {{"function", {{"type", "string"}}}}}},
           tools::ToolPolicy::ModelModification},
          previewCallback);
        harness.registry.registerSyncTool(
          {"restore_main", "Restore the previewed root output.",
           {{"type", "object"}, {"properties", nlohmann::json::object()}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const &) -> nlohmann::json
          {
              std::string error;
              if (!detail::restorePreview(ctx, error))
              {
                  return {{"success", false}, {"error", error}};
              }
              return {{"success", true}, {"restored", true}};
          });

        ExpressionParser parser;
        auto const applied = ProgramSnippetApplier::apply(
          "// Function: leaf_a (ID: 100)\n"
          "float leaf_a_100(vec3 pos) {\n"
          "  return length(pos) - 5.0;\n}\n",
          *harness.document->getAssembly(),
          parser);
        ASSERT_TRUE(applied.failed.empty()) << applied.failed.front().message;
        std::string composeError;
        ASSERT_TRUE(design::composeMain3Union(*harness.document, {"leaf_a"}, composeError))
          << composeError;

        // Act: reaches wirePreviewDomain(), which used to hold the assembly token across
        // updateDocumentFrom3mfModel()/refreshModelBlocking() and self-deadlock
        auto const result = harness.executor.executeSync(
          "preview_component",
          {{"function", "leaf_a"},
           {"minPoint", nlohmann::json::array({-8.0, -8.0, -8.0})},
           {"maxPoint", nlohmann::json::array({8.0, 8.0, 8.0})}},
          harness.cancellation);

        // Assert: the call returns and the previewed function is wired as the root
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_EQ(result.value("previewing", ""), "leaf_a");

        auto const restoreResult = harness.executor.executeSync(
          "restore_main", nlohmann::json::object(), harness.cancellation);
        ASSERT_TRUE(restoreResult.value("success", false)) << restoreResult.dump();
    }

    TEST(SetProgramSnippets_EnsureOutputChain_ColorOnlyRoot, ToolCall_ReportsUnwiredChain)
    {
        // Arrange: a root without a scalar shape output, so nothing can be sampled from it
        DocumentHarness harness;
        (void)harness.executor.executeSync("begin_edit", nlohmann::json::object(), harness.cancellation);

        auto const result = harness.executor.executeSync(
          "set_program_snippets",
          {{"snippets",
            nlohmann::json::array({
              "// Function: main (ID: 3) [root]\n(vec3 color) main_3(vec3 pos)\n{\n"
              "    color = pos;\n}\n"})},
           {"ensureOutputChain", true}},
          harness.cancellation);

        // Assert: the geometry applied, the chain stayed unwired, and no level set was added
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_FALSE(result.value("outputChainWired", true));
        EXPECT_EQ(collectRenderabilityFacts(harness.document.get()).levelSetCount, 0);
    }

    TEST(GetModelSummary_BlankDocument, ToolCall_ReportsWhyNothingRenders)
    {
        DocumentHarness harness;

        auto const result = harness.executor.executeSync("get_model_summary",
                                                         nlohmann::json::object(),
                                                         harness.cancellation);

        ASSERT_TRUE(result.value("success", false));
        EXPECT_EQ(result.value("buildItemCount", -1), 0);
        EXPECT_EQ(result.value("levelSetCount", -1), 0);
        EXPECT_FALSE(result.value("isRenderable", true));
        EXPECT_NE(result.value("notRenderedBecause", "").find("no_levelset"), std::string::npos)
          << result.dump();
    }

    TEST(GetModelSummary_WithFunctions, ToolCall_ListsCallableSignatures)
    {
        // Arrange: a function the agent could reuse if it knew what it takes
        DocumentHarness harness;
        (void)harness.addShapeFunction("box", 100);

        // Act
        auto const result = harness.executor.executeSync("get_model_summary",
                                                         nlohmann::json::object(),
                                                         harness.cancellation);

        // Assert: the listing exposes the callable signature, not just the name
        ASSERT_TRUE(result.value("success", false));
        ASSERT_TRUE(result.contains("functions")) << result.dump();
        bool found = false;
        for (auto const & function : result["functions"])
        {
            if (function.value("name", "") != "box")
            {
                continue;
            }
            found = true;
            EXPECT_EQ(function.value("signature", "").rfind("box(", 0), 0u) << function.dump();
            EXPECT_TRUE(function.contains("outputs"));
        }
        EXPECT_TRUE(found) << result.dump();
    }

    TEST(GetModelSummary_SeededTemplate, ToolCall_ReportsSceneGraphAndObjectOrigin)
    {
        // Arrange: the template is placed by a build item away from the world origin
        DocumentHarness harness;
        harness.seedTemplate();

        // Act
        auto const result = harness.executor.executeSync(
          "get_model_summary", nlohmann::json::object(), harness.cancellation);

        // Assert: the model can see where its local coordinates land on the plate
        ASSERT_TRUE(result.value("success", false));
        ASSERT_TRUE(result.contains("scene")) << result.dump();
        auto const & scene = result["scene"];
        EXPECT_TRUE(scene.contains("coordinateSystem"));
        ASSERT_TRUE(scene["buildItems"].is_array());
        ASSERT_FALSE(scene["buildItems"].empty());
        EXPECT_TRUE(scene["buildItems"][0].contains("transform"));
        EXPECT_EQ(scene["buildItems"][0]["transform"].size(), 4u);
        ASSERT_TRUE(scene.contains("objectOriginMm"));
        EXPECT_EQ(scene["objectOriginMm"].size(), 3u);
        if (scene["buildItems"].size() == 1)
        {
            EXPECT_TRUE(scene.contains("mainObjectTransform"));
        }
    }

    TEST(GetBoundingBox_UnmeasuredModel, ToolCall_MarksTheBoxAsNotMeasured)
    {
        // Arrange: a coreless document can only report the placeholder build volume
        DocumentHarness harness{true, DesignToolSurface::Full};

        // Act
        auto const result = harness.executor.executeSync("get_bounding_box",
                                                         nlohmann::json::object(),
                                                         harness.cancellation);

        // Assert: an invented 400 mm box must not read as a measurement
        ASSERT_TRUE(result.value("success", false));
        EXPECT_FALSE(result.value("measured", true)) << result.dump();
    }

    TEST(CaptureViewport_BlankDocument, ToolCall_NotesTheEmptyScene)
    {
        DocumentHarness harness;

        auto const result = harness.executor.executeSync("capture_viewport",
                                                         {{"width", 64}, {"height", 64}},
                                                         harness.cancellation);

        // Assert: the image itself still comes back, but the reason for the blank scene rides along
        ASSERT_TRUE(result.value("success", false));
        EXPECT_TRUE(result.value("emptyBuildVolume", false)) << result.dump();
        EXPECT_NE(result.value("emptySceneNote", "").find("no_levelset"), std::string::npos)
          << result.dump();
    }

    TEST(InspectPlaneIntersection_BlankDocument, ToolCall_HintsEmptyBuildVolumeAndIncludesCorners)
    {
        DocumentHarness harness;

        auto const result = harness.executor.executeSync(
          "inspect_plane_intersection",
          {{"preset", "xy"}, {"offsetMm", 250.0}, {"width", 64}, {"height", 64}},
          harness.cancellation);

        ASSERT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_TRUE(result.value("emptyBuildVolume", false)) << result.dump();
        EXPECT_FALSE(result.value("planeMissesModel", false)) << result.dump();
        EXPECT_NE(result.value("planeHint", "").find("empty"), std::string::npos)
          << result.dump();
        EXPECT_NE(result.value("emptySceneNote", "").find("no_levelset"), std::string::npos)
          << result.dump();
        ASSERT_TRUE(result.contains("plane")) << result.dump();
        EXPECT_TRUE(result["plane"].contains("cornersWorldMm")) << result["plane"].dump();
    }

    TEST(SetProgramSnippet_OutOfScopeWithParseError, ToolCall_SurfacesParseErrorInsteadOfHidingIt)
    {
        // Arrange: scoped component where the agent both used the wrong prefix and called a
        // non-existent function. The parse error must not be hidden behind the naming check.
        DocumentHarness harness{true, DesignToolSurface::Component};
        harness.ctx.componentScope = ComponentScope{"node_4", "outer_block", {}, {}};

        // Act
        auto const result = harness.executor.executeSync(
          "set_program_snippet",
          {{"snippet",
            "// Function: node4_outer_block (ID: 50)\n"
            "float node4_outer_block(vec3 pos) {\n"
            "  return unknown_sdf_helper(pos);\n"
            "}"}},
          harness.cancellation);

        // Assert: parse failure is primary, and scopeError is also surfaced
        EXPECT_FALSE(result.value("success", true));
        EXPECT_NE(result.value("error", "").find("unknown_sdf_helper"), std::string::npos)
          << result.dump();
        EXPECT_TRUE(result.contains("failed")) << result.dump();
        EXPECT_TRUE(result.contains("scopeError")) << result.dump();
    }

    TEST(SetProgramSnippet_MissingFunctionCallArgument, ToolCall_ReturnsDescriptiveArityError)
    {
        // Arrange: a 2-argument function called with only 1 argument
        DocumentHarness harness{true, DesignToolSurface::Full};
        auto const calleeId = harness.addShapeFunction("box_two_args", 50);
        auto calleeModel = harness.document->getAssembly()->findModel(calleeId);
        ASSERT_NE(calleeModel, nullptr);
        ExpressionParser parser;
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return length(pos) - size;",
          *calleeModel,
          parser,
          {{"pos", ArgumentType::Vector}, {"size", ArgumentType::Scalar}},
          FunctionOutput::defaultOutput());

        // Act
        auto const result = harness.executor.executeSync(
          "set_program_snippet",
          {{"snippet",
            "// Function: caller (ID: 51)\n"
            "float caller(vec3 pos) {\n"
            "  return box_two_args_50(pos);\n"
            "}"}},
          harness.cancellation);

        // Assert
        EXPECT_FALSE(result.value("success", true));
        EXPECT_NE(result.value("error", "").find("expects 2 argument(s), got 1"), std::string::npos)
          << result.dump();
    }

    TEST(QueryTools_InvalidProgramState, ToolCalls_ReturnOnlyProgramValidAndErrorCount)
    {
        // Arrange: create a function with an unconnected Addition node (MissingConnection)
        DocumentHarness harness{true, DesignToolSurface::Full};
        auto const fnId = harness.addShapeFunction("broken_fn", 60);
        auto fnModel = harness.document->getAssembly()->findModel(fnId);
        ASSERT_NE(fnModel, nullptr);
        auto * addNode = fnModel->create<nodes::Addition>();
        ASSERT_NE(addNode, nullptr);
        harness.document->markValidationDirty();

        // Act: query tools surface only the invalid state and its count
        auto const summaryResult = harness.executor.executeSync(
          "get_model_summary", {{"bounds", false}}, harness.cancellation);
        auto const bboxResult = harness.executor.executeSync(
          "get_bounding_box", nlohmann::json::object(), harness.cancellation);
        auto const captureResult = harness.executor.executeSync(
          "capture_viewport", {{"width", 64}, {"height", 64}}, harness.cancellation);

        // Assert: no multi-KB validation lists on routine read/inspection calls
        for (auto const & res : {summaryResult, bboxResult, captureResult})
        {
            EXPECT_FALSE(res.value("programValid", true)) << res.dump();
            EXPECT_GE(res.value("validationErrorCount", 0), 1) << res.dump();
            EXPECT_FALSE(res.contains("validationSummary")) << res.dump();
            EXPECT_FALSE(res.contains("validationErrors")) << res.dump();
        }

        // The dedicated tool still exposes compact, scoped error details on demand
        auto const details = harness.executor.executeSync(
          "get_program_validation", {{"functionId", static_cast<int>(fnId)}},
          harness.cancellation);
        EXPECT_TRUE(details.value("success", false)) << details.dump();
        EXPECT_FALSE(details.value("programValid", true)) << details.dump();
        EXPECT_GE(details.value("validationErrorCount", 0), 1) << details.dump();
        ASSERT_TRUE(details.contains("validationErrors")) << details.dump();
        EXPECT_LE(details["validationErrors"].size(), 8u) << details.dump();
        EXPECT_FALSE(details.contains("validationSummary")) << details.dump();
    }

    TEST(SetProgramSnippet_InvalidProgram, ToolCall_AllowsUnrelatedPreexistingValidationError)
    {
        // Arrange: a pre-existing unconnected node keeps the whole program invalid
        DocumentHarness harness{true, DesignToolSurface::Full};
        auto const brokenId = harness.addShapeFunction("broken_fn", 60);
        auto brokenModel = harness.document->getAssembly()->findModel(brokenId);
        ASSERT_NE(brokenModel, nullptr);
        auto * brokenNode = brokenModel->create<nodes::Addition>();
        ASSERT_NE(brokenNode, nullptr);
        auto * endNode = brokenModel->getEndNode();
        ASSERT_NE(endNode, nullptr);
        // Keep the half-connected node on the output path: the snippet tool optimizes every
        // function, and a dead node would simply be pruned instead of failing validation.
        ASSERT_TRUE(brokenModel->addLink(
          brokenNode->getResultOutputPort().getId(),
          endNode->parameter().at(nodes::FieldNames::Shape).getId()));
        brokenModel->updateGraphAndOrderIfNeeded();
        harness.document->markValidationDirty();
        ASSERT_EQ(harness.document->getAssembly()->findModel(61), nullptr);

        // Act: an otherwise valid new function is applied to a program with an unrelated error
        auto const result = harness.executor.executeSync(
          "set_program_snippet",
          {{"snippet",
            "// Function: fresh_fn (ID: 61)\n"
            "float fresh_fn_61(vec3 pos) {\n"
            "  return length(pos) - 1.0;\n"
            "}"}},
          harness.cancellation);

        // Assert: the unrelated pre-existing error does not block the local edit
        EXPECT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_GE(result.value("preExistingValidationErrorCount", 0), 1u) << result.dump();
        EXPECT_FALSE(result.contains("candidateSnippet")) << result.dump();
        auto const assembly = harness.document->getAssembly();
        ASSERT_NE(assembly->findModel(61), nullptr);
        EXPECT_NE(assembly->findModel(brokenId), nullptr);
    }

    TEST(SetProgramSnippet_InvalidProgram, ToolCall_RollsBackWhenEditIntroducesNewError)
    {
        // Arrange: a valid callee/caller pair; redefining the callee with an extra required input
        // leaves the existing caller with an unconnected parameter
        DocumentHarness harness{true, DesignToolSurface::Full};
        harness.seedTemplate();
        auto const setup = harness.executor.executeSync(
          "set_program_snippet",
          {{"snippet",
            "// Function: callee (ID: 60)\n"
            "float callee_60(vec3 pos, float a) {\n"
            "  return length(pos) - a;\n"
            "}\n"
            "// Function: caller (ID: 61)\n"
            "float caller_61(vec3 pos) {\n"
            "  return callee_60(pos, 1.0);\n"
            "}"}},
          harness.cancellation);
        ASSERT_TRUE(setup.value("success", false)) << setup.dump();

        // Act: the new callee parameter is required but the caller was not updated
        auto const result = harness.executor.executeSync(
          "set_program_snippet",
          {{"snippet",
            "// Function: callee (ID: 60)\n"
            "float callee_60(vec3 pos, float a, float b) {\n"
            "  return length(pos) - a - b;\n"
            "}"}},
          harness.cancellation);

        // Assert: rolled back and the new error is reported without the candidate program
        EXPECT_FALSE(result.value("success", true)) << result.dump();
        EXPECT_TRUE(result.value("rolledBack", false)) << result.dump();
        EXPECT_GE(result.value("newValidationErrorCount", 0), 1u) << result.dump();
        EXPECT_FALSE(result.contains("candidateSnippet")) << result.dump();
        EXPECT_FALSE(result.contains("validationSummary")) << result.dump();
        auto const callee = harness.document->getAssembly()->findModel(60);
        ASSERT_NE(callee, nullptr);
        EXPECT_EQ(callee->getInputs().size(), 2u);
    }

    TEST(SetProgramSnippet_ParseError, ToolCall_RollsBackAndKeepsGraph)
    {
        // Arrange
        DocumentHarness harness{true, DesignToolSurface::Full};
        harness.seedTemplate();
        ASSERT_EQ(harness.document->getAssembly()->findModel(1001), nullptr);
        auto const functionCount = harness.document->getAssembly()->getFunctions().size();

        // Act
        auto const result = harness.executor.executeSync(
          "set_program_snippet",
          {{"snippet",
            "// Function: fresh_fn (ID: 1001)\n"
            "float fresh_fn_1001(vec3 pos) {\n"
            "  return unknown_helper(pos);\n"
            "}"}},
          harness.cancellation);

        // Assert: the partial application is discarded
        EXPECT_FALSE(result.value("success", true)) << result.dump();
        EXPECT_TRUE(result.value("rolledBack", false)) << result.dump();
        EXPECT_EQ(harness.document->getAssembly()->findModel(1001), nullptr);
        EXPECT_EQ(harness.document->getAssembly()->getFunctions().size(), functionCount);
    }

    TEST(SetProgramSnippet_ParseError_GLSLIsm, ToolCall_ReturnsTargetedSyntaxHint)
    {
        // Arrange
        DocumentHarness harness{true, DesignToolSurface::Full};
        harness.seedTemplate();

        // Act: multi-variable declaration in one statement
        auto const multiDecl = harness.executor.executeSync(
          "set_program_snippet",
          {{"snippet",
            "// Function: hint_fn (ID: 61)\n"
            "float hint_fn_61(vec3 pos) {\n"
            "  float a, b = length(pos);\n"
            "  return a - b;\n"
            "}"}},
          harness.cancellation);

        // Assert: the failure names the one-variable-per-statement rule
        EXPECT_FALSE(multiDecl.value("success", true)) << multiDecl.dump();
        EXPECT_NE(multiDecl.value("hint", "").find("one variable per statement"),
                  std::string::npos)
          << multiDecl.dump();

        // Act: multi-component swizzle
        auto const swizzle = harness.executor.executeSync(
          "set_program_snippet",
          {{"snippet",
            "// Function: hint_fn (ID: 61)\n"
            "float hint_fn_61(vec3 pos) {\n"
            "  return length(pos.xy) - 1.0;\n"
            "}"}},
          harness.cancellation);

        // Assert: the failure points at single-component access only
        EXPECT_FALSE(swizzle.value("success", true)) << swizzle.dump();
        EXPECT_NE(swizzle.value("hint", "").find("single-component"), std::string::npos)
          << swizzle.dump();

        // Act: a vec2 constructor, which has no graph counterpart
        auto const vec2Ctor = harness.executor.executeSync(
          "set_program_snippet",
          {{"snippet",
            "// Function: hint_fn (ID: 61)\n"
            "float hint_fn_61(vec3 pos) {\n"
            "  vec2 q = vec2(pos.x, pos.y);\n"
            "  return length(pos) - q.x;\n"
            "}"}},
          harness.cancellation);

        // Assert: the failure explains that vec2 does not exist
        EXPECT_FALSE(vec2Ctor.value("success", true)) << vec2Ctor.dump();
        EXPECT_NE(vec2Ctor.value("hint", "").find("no vec2"), std::string::npos)
          << vec2Ctor.dump();

        // Act: tuple-destructuring assignment
        auto const tupleAssign = harness.executor.executeSync(
          "set_program_snippet",
          {{"snippet",
            "// Function: hint_fn (ID: 61)\n"
            "float hint_fn_61(vec3 pos) {\n"
            "  (float a, vec3 b) = smoothUnion_48(pos, 1.0, 0.5);\n"
            "  return length(pos) - a;\n"
            "}"}},
          harness.cancellation);

        // Assert: the failure explains how to take individual outputs instead
        EXPECT_FALSE(tupleAssign.value("success", true)) << tupleAssign.dump();
        EXPECT_NE(tupleAssign.value("hint", "").find("no tuple assignment"), std::string::npos)
          << tupleAssign.dump();
    }

    TEST(SetProgramSnippet_MultiLineAssignment, ToolCall_AppliesSuccessfully)
    {
        // Arrange
        DocumentHarness harness{true, DesignToolSurface::Full};
        harness.seedTemplate();

        // Act: an assignment whose right-hand side spans lines (splitting is on ';' only)
        auto const result = harness.executor.executeSync(
          "set_program_snippet",
          {{"snippet",
            "// Function: fresh_fn (ID: 61)\n"
            "float fresh_fn_61(vec3 pos) {\n"
            "  float d = min(\n"
            "    length(pos),\n"
            "    2.0);\n"
            "  return d;\n"
            "}"}},
          harness.cancellation);

        // Assert: the statement parses like its single-line equivalent
        EXPECT_TRUE(result.value("success", false)) << result.dump();
    }

    TEST(ValidateProgramSnippet_ValidSnippet, ToolCall_ReportsWithoutMutation)
    {
        // Arrange
        DocumentHarness harness{true, DesignToolSurface::Full};
        harness.seedTemplate();
        auto const functionCount = harness.document->getAssembly()->getFunctions().size();

        // Act
        auto const result = harness.executor.executeSync(
          "validate_program_snippet",
          {{"snippet",
            "// Function: dry_fn (ID: 1002)\n"
            "float dry_fn_1002(vec3 pos) {\n"
            "  return length(pos) - 1.0;\n"
            "}"}},
          harness.cancellation);

        // Assert: the dry run answers without adding anything
        EXPECT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_TRUE(result.value("dryRun", false)) << result.dump();
        EXPECT_EQ(harness.document->getAssembly()->findModel(1002), nullptr);
        EXPECT_EQ(harness.document->getAssembly()->getFunctions().size(), functionCount);
    }

    TEST(CheckpointTools_Restore, ToolCall_PublishesRestoredAssemblyAndReturnsDiff)
    {
        // Arrange: a known good state, then a mutation on top of it
        DocumentHarness harness{true, DesignToolSurface::Full};
        harness.seedTemplate();
        auto const keptId = harness.addShapeFunction("kept_fn", 1000);
        ASSERT_NE(harness.document->getAssembly()->findModel(keptId), nullptr);
        std::string const checkpointId = harness.checkpoints.createCheckpoint(
          "valid state", 0, *harness.document->getAssembly());
        auto const applied = harness.executor.executeSync(
          "set_program_snippet",
          {{"snippet",
            "// Function: temp_fn (ID: 1001)\n"
            "float temp_fn_1001(vec3 pos) {\n"
            "  return length(pos) - 2.0;\n"
            "}"}},
          harness.cancellation);
        ASSERT_TRUE(applied.value("success", false)) << applied.dump();
        ASSERT_NE(harness.document->getAssembly()->findModel(1001), nullptr);

        // Act
        auto const restored = harness.executor.executeSync(
          "restore_checkpoint", {{"checkpointId", checkpointId}}, harness.cancellation);

        // Assert: the restored assembly is live and the diff names what changed
        EXPECT_TRUE(restored.value("success", false)) << restored.dump();
        EXPECT_TRUE(restored.contains("diff")) << restored.dump();
        EXPECT_EQ(harness.document->getAssembly()->findModel(1001), nullptr);
        EXPECT_NE(harness.document->getAssembly()->findModel(keptId), nullptr);
    }

    TEST(CheckpointTools_List, ToolCall_ReturnsCreatedCheckpoints)
    {
        // Arrange
        DocumentHarness harness{true, DesignToolSurface::Full};
        harness.seedTemplate();
        (void) harness.checkpoints.createCheckpoint("first", 0, *harness.document->getAssembly());

        // Act
        auto const result =
          harness.executor.executeSync("list_checkpoints", {}, harness.cancellation);

        // Assert
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        ASSERT_EQ(result["checkpoints"].size(), 1u) << result.dump();
        EXPECT_EQ(result["checkpoints"][0]["label"], "first");
    }

    TEST(ImportLibraryItem_ThenProgramSnippet, ToolCalls_FindTheImportedFunction)
    {
        // Arrange: a sandbox library with one importable item
        auto const root =
          std::filesystem::temp_directory_path() / "gladius_library_import_test";
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root / "widgets");
        std::filesystem::copy_file(
          gladius::tests::resolveTestDataPath("testdata/SimpleGyroid.3mf"),
          root / "widgets" / "gyroid_widget.3mf",
          std::filesystem::copy_options::overwrite_existing);
        gladius::tests::setEnvironmentVariable("GLADIUS_USER_LIBRARY_DIR", root.string());

        DocumentHarness harness{true, DesignToolSurface::Full};
        harness.seedTemplate();
        // Prime the listing cache the way a first inspection would.
        auto const before = harness.executor.executeSync(
          "get_program_snippet", {{"functions", {"main"}}}, harness.cancellation);
        ASSERT_TRUE(before.value("success", false)) << before.dump();

        // Act
        auto const imported = harness.executor.executeSync(
          "import_library_item",
          {{"category", "widgets"}, {"name", "gyroid_widget"}},
          harness.cancellation);
        ASSERT_TRUE(imported.value("success", false)) << imported.dump();
        std::string const functionName = imported.value("functionName", std::string{});
        ASSERT_FALSE(functionName.empty());
        auto const after = harness.executor.executeSync(
          "get_program_snippet", {{"functions", {functionName}}}, harness.cancellation);

        gladius::tests::unsetEnvironmentVariable("GLADIUS_USER_LIBRARY_DIR");
        std::filesystem::remove_all(root);

        // Assert: an import invalidates the cached listing, so the new function is addressable
        EXPECT_TRUE(after.value("success", false)) << after.dump();
        EXPECT_FALSE(after.value("snippet", std::string{}).empty()) << after.dump();
    }

    TEST(PlaneMissesBox, PlaneThroughBox_ReturnsFalse)
    {
        EXPECT_FALSE(design::detail::planeMissesBox({0.0f, 0.0f, 0.0f},
                                                    {0.0f, 0.0f, 1.0f},
                                                    {-10.0f, -10.0f, -10.0f},
                                                    {10.0f, 10.0f, 10.0f}));
    }

    TEST(PlaneMissesBox, OffsetPlaneOutsideBox_ReturnsTrue)
    {
        // Arrange: the preset offset resolved the plane to y = 0 while the model sits at y ~ 200
        EXPECT_TRUE(design::detail::planeMissesBox({0.0f, 0.0f, 0.0f},
                                                   {0.0f, 1.0f, 0.0f},
                                                   {185.0f, 194.0f, 104.0f},
                                                   {214.0f, 205.0f, 107.0f}));
    }

    TEST(ClassifyAgainstDomain, BoxInsideDomain_ReturnsInside)
    {
        EXPECT_EQ(design::detail::classifyAgainstDomain(
                    {-10.0, -10.0, -10.0}, {10.0, 10.0, 10.0}, 50.0),
                  design::detail::DomainRelation::Inside);
    }

    TEST(ClassifyAgainstDomain, BoxCrossingOneFace_ReturnsCrossing)
    {
        EXPECT_EQ(design::detail::classifyAgainstDomain(
                    {-10.0, -10.0, -10.0}, {10.0, 10.0, 60.0}, 50.0),
                  design::detail::DomainRelation::Crossing);
    }

    namespace
    {
        /// @brief Installs a counting vision judge that also records the forwarded request
        void installCountingJudge(DesignToolContext & ctx,
                                  std::shared_ptr<std::size_t> calls,
                                  std::shared_ptr<std::string> seenRequest = {})
        {
            ctx.visualJudge =
              [calls, seenRequest](std::string const &,
                      std::string const & userRequest,
                      std::vector<std::string> const &,
                      std::vector<std::string> const &,
                      std::vector<std::pair<std::string, std::vector<std::byte>>> const & views,
                      std::vector<std::pair<std::string, nlohmann::json>> const &,
                      std::vector<ReferenceImage> const &) -> coro::task<VisualJudgeResult>
              {
                  ++(*calls);
                  if (seenRequest != nullptr)
                  {
                      *seenRequest = userRequest;
                  }
                  co_return VisualJudgeResult{
                    .available = true, .passes = !views.empty(), .observed = "sphere visible"};
              };
        }
    } // namespace

    TEST(RequestVisualReview_ModelDoesNotRender, ToolCall_AbortsWithoutCallingTheJudge)
    {
        // Arrange: a blank document cannot produce a meaningful image
        DocumentHarness harness;
        auto const calls = std::make_shared<std::size_t>(0);
        installCountingJudge(harness.ctx, calls);

        // Act
        auto const result =
          harness.executor.executeSync("request_visual_review", {}, harness.cancellation);

        // Assert: the costliest step is skipped and the reason plus fixes reach the caller
        EXPECT_FALSE(result.value("success", true)) << result.dump();
        EXPECT_TRUE(result.value("abortedNotRenderable", false)) << result.dump();
        EXPECT_EQ(*calls, 0u);
        ASSERT_TRUE(result.contains("abortEvidence"));
        EXPECT_TRUE(result["abortEvidence"].contains("renderabilityBlockers")) << result.dump();
        EXPECT_NE(result.value("hint", "").find("cannot be judged visually"), std::string::npos);
    }

    TEST(RequestVisualReview_RenderableModel, SecondCall_ReusesTheCachedVerdict)
    {
        // Arrange: a wired sphere renders, so the judge is worth calling
        DocumentHarness harness;
        auto const functionId = harness.addShapeFunction("main", 3);
        ASSERT_TRUE(harness.executor
                      .executeSync("ensure_output_chain",
                                   {{"functionId", static_cast<int>(functionId)}},
                                   harness.cancellation)
                      .value("success", false));
        auto const calls = std::make_shared<std::size_t>(0);
        installCountingJudge(harness.ctx, calls);

        // Act
        auto const first =
          harness.executor.executeSync("request_visual_review", {}, harness.cancellation);
        auto const second =
          harness.executor.executeSync("request_visual_review", {}, harness.cancellation);

        // Assert: unchanged geometry is judged once
        EXPECT_TRUE(first.value("success", false)) << first.dump();
        EXPECT_EQ(*calls, 1u);
        EXPECT_TRUE(second.value("success", false)) << second.dump();
        EXPECT_TRUE(second["visualVerdict"].value("fromCache", false)) << second.dump();
        EXPECT_EQ(*calls, 1u);
    }

    TEST(RequestVisualReview_UserRequestSet, ToolCall_ForwardsTheVerbatimRequestToTheJudge)
    {
        // Arrange
        DocumentHarness harness;
        auto const functionId = harness.addShapeFunction("main", 3);
        ASSERT_TRUE(harness.executor
                      .executeSync("ensure_output_chain",
                                   {{"functionId", static_cast<int>(functionId)}},
                                   harness.cancellation)
                      .value("success", false));
        auto const calls = std::make_shared<std::size_t>(0);
        auto const seenRequest = std::make_shared<std::string>();
        installCountingJudge(harness.ctx, calls, seenRequest);
        harness.ctx.userRequest = "a birdhouse with a pitched roof";

        // Act
        auto const result =
          harness.executor.executeSync("request_visual_review", {}, harness.cancellation);

        // Assert: the judge judges the user's own words, not an agent paraphrase
        EXPECT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_EQ(*seenRequest, "a birdhouse with a pitched roof");
    }

    TEST(RequestVisualReview_ProductOwnerSurface, ToolCall_RunsOnceAndThenRefusesTheSecond)
    {
        // Arrange: the product owner may ask for one independent review per iteration
        DocumentHarness harness(true, DesignToolSurface::ProductOwner);
        harness.seedTemplate();
        auto const calls = std::make_shared<std::size_t>(0);
        installCountingJudge(harness.ctx, calls);
        harness.ctx.userRequest = "a birdhouse with a pitched roof";
        harness.ctx.maxVisualReviews = 1;

        // Act
        auto const first =
          harness.executor.executeSync("request_visual_review", {}, harness.cancellation);
        auto const second =
          harness.executor.executeSync("request_visual_review", {}, harness.cancellation);

        // Assert
        EXPECT_TRUE(first.value("success", false)) << first.dump();
        EXPECT_EQ(*calls, 1u);
        EXPECT_FALSE(second.value("success", true)) << second.dump();
        EXPECT_NE(second.value("error", "").find("budget"), std::string::npos) << second.dump();
        EXPECT_EQ(*calls, 1u);
    }

    TEST(ReclassifyChecklistEntry_VisionAvailable, ToolCall_StillPromotesTheEntryToAGate)
    {
        // Arrange: a visual entry exists while the model can see images
        DocumentHarness harness(
          true, DesignToolSurface::ContinuousDevelop);
        harness.ctx.supportsVision = true;
        harness.ctx.todos = &harness.todos;
        auto const todoId = harness.todos.addItem(
          "shape", "", {design::ChecklistEntry{.label = "looks symmetric",
                                               .kind = design::ChecklistKind::Visual}});

        // Act: promote it into a free deterministic gate
        auto const result = harness.executor.executeSync(
          "reclassify_checklist_entry",
          {{"todoId", todoId},
           {"checkIndex", 0},
           {"kind", "renderability"},
           {"justification", "symmetry is proved by the renderable scene"}},
          harness.cancellation);

        // Assert: a vision judge no longer blocks the cheaper permanent replacement
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        auto const * item = harness.todos.findItem(todoId);
        ASSERT_NE(item, nullptr);
        EXPECT_EQ(item->checklist.front().kind, design::ChecklistKind::Renderability);
    }

    TEST(ClassifyAgainstDomain, BoxFarFromDomain_ReturnsOutsideNotClipped)
    {
        // Arrange: the model sits at ~ (200, 200, 105), entirely outside the +/-50 domain
        EXPECT_EQ(design::detail::classifyAgainstDomain(
                    {185.0, 194.0, 104.0}, {214.0, 205.0, 107.0}, 50.0),
                  design::detail::DomainRelation::Outside);
    }

    TEST(GetProgramSnippet_AmbiguousFunctionName, ToolCall_ReturnsIdsAndNoBodies)
    {
        // Arrange: two functions share a display name, as happens after retries
        DocumentHarness harness{true, DesignToolSurface::Full};
        harness.addShapeFunction("Part", 60);
        harness.addShapeFunction("Part", 61);

        // Act
        auto const result = harness.executor.executeSync(
          "get_program_snippet", {{"functions", {"Part"}}}, harness.cancellation);

        // Assert: the ambiguity is reported instead of dumping both bodies
        EXPECT_FALSE(result.value("success", true)) << result.dump();
        ASSERT_TRUE(result.contains("ambiguousFunctions")) << result.dump();
        EXPECT_FALSE(result.contains("snippet")) << result.dump();
        auto const & ids = result["ambiguousFunctions"][0]["ids"];
        EXPECT_NE(std::find(ids.begin(), ids.end(), 60), ids.end()) << result.dump();
        EXPECT_NE(std::find(ids.begin(), ids.end(), 61), ids.end()) << result.dump();
    }

    TEST(GetProgramSnippet_FilteredRepeat, ToolCall_ReturnsUnchangedMarkerUntilForced)
    {
        // Arrange
        DocumentHarness harness{true, DesignToolSurface::Full};
        harness.seedTemplate();
        ExpressionParser parser;
        auto const applied = ProgramSnippetApplier::apply(
          "// Function: leaf_part (ID: 60)\n"
          "float leaf_part_60(vec3 pos) {\n"
          "  return length(pos) - 1.0;\n"
          "}\n",
          *harness.document->getAssembly(),
          parser);
        ASSERT_TRUE(applied.failed.empty());

        // Act
        auto const first = harness.executor.executeSync(
          "get_program_snippet", {{"functions", {"leaf_part"}}}, harness.cancellation);
        auto const second = harness.executor.executeSync(
          "get_program_snippet", {{"functions", {"leaf_part"}}}, harness.cancellation);
        auto const forced = harness.executor.executeSync(
          "get_program_snippet",
          {{"functions", {"leaf_part"}}, {"force", true}},
          harness.cancellation);

        // Assert
        ASSERT_TRUE(first.value("success", false)) << first.dump();
        EXPECT_NE(first.value("snippet", "").find("leaf_part_60"), std::string::npos)
          << first.dump();
        ASSERT_TRUE(second.value("success", false)) << second.dump();
        EXPECT_TRUE(second.value("unchanged", false)) << second.dump();
        EXPECT_TRUE(second.value("snippet", "x").empty()) << second.dump();
        ASSERT_TRUE(forced.value("success", false)) << forced.dump();
        EXPECT_NE(forced.value("snippet", "").find("leaf_part_60"), std::string::npos)
          << forced.dump();
    }

    TEST(GetModelSummary_ComponentScope, ToolCall_ListsOnlyOwnFunctionsByDefault)
    {
        // Arrange
        DocumentHarness harness{true, DesignToolSurface::Full};
        harness.addShapeFunction("own_part", 60);
        harness.addShapeFunction("other_part", 61);
        harness.ctx.componentScope = ComponentScope{"node_1", "own", {}, {}};

        // Act
        auto const result = harness.executor.executeSync(
          "get_model_summary", nlohmann::json::object(), harness.cancellation);

        // Assert
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        ASSERT_TRUE(result.contains("functions")) << result.dump();
        bool hasOwn = false;
        bool hasOther = false;
        for (auto const & fn : result["functions"])
        {
            hasOwn = hasOwn || fn.value("name", "") == "own_part";
            hasOther = hasOther || fn.value("name", "") == "other_part";
        }
        EXPECT_TRUE(hasOwn) << result.dump();
        EXPECT_FALSE(hasOther) << result.dump();
        EXPECT_TRUE(result.contains("functionsNote")) << result.dump();
        EXPECT_FALSE(result.contains("scene")) << result.dump();
    }

    TEST(GetModelSummary_BoundsTrue, ToolCall_SecondCallUsesCache)
    {
        // Arrange
        DocumentHarness harness{true, DesignToolSurface::Full};
        harness.seedTemplate();

        // Act
        auto const first = harness.executor.executeSync(
          "get_model_summary", {{"bounds", true}}, harness.cancellation);
        auto const second = harness.executor.executeSync(
          "get_model_summary", {{"bounds", true}}, harness.cancellation);

        // Assert
        ASSERT_TRUE(first.value("success", false)) << first.dump();
        ASSERT_TRUE(second.value("success", false)) << second.dump();
        EXPECT_FALSE(first.value("cached", false)) << first.dump();
        EXPECT_TRUE(second.value("cached", false)) << second.dump();
        EXPECT_EQ(first.value("functionCount", -1), second.value("functionCount", -2));
    }

    TEST(GetBoundingBox_RepeatedAtSameRevision, ToolCall_ReturnsCachedResult)
    {
        // Arrange
        DocumentHarness harness{true, DesignToolSurface::Full};

        // Act
        auto const first = harness.executor.executeSync(
          "get_bounding_box", nlohmann::json::object(), harness.cancellation);
        auto const second = harness.executor.executeSync(
          "get_bounding_box", nlohmann::json::object(), harness.cancellation);

        // Assert
        ASSERT_TRUE(first.value("success", false)) << first.dump();
        ASSERT_TRUE(second.value("success", false)) << second.dump();
        EXPECT_FALSE(first.value("cached", false)) << first.dump();
        EXPECT_TRUE(second.value("cached", false)) << second.dump();
    }

    TEST(InspectPlaneIntersection_RepeatedRequest, ToolCall_OmitsSpatialContextAfterFirst)
    {
        // Arrange
        DocumentHarness harness{true, DesignToolSurface::Full};
        nlohmann::json args = {
          {"preset", "xy"}, {"offsetMm", 250.0}, {"width", 64}, {"height", 64}};

        // Act
        auto const first = harness.executor.executeSync(
          "inspect_plane_intersection", args, harness.cancellation);
        auto const second = harness.executor.executeSync(
          "inspect_plane_intersection", args, harness.cancellation);

        // Assert
        ASSERT_TRUE(first.value("success", false)) << first.dump();
        ASSERT_TRUE(second.value("success", false)) << second.dump();
        EXPECT_TRUE(first.contains("spatialContext")) << first.dump();
        EXPECT_FALSE(second.contains("spatialContext")) << second.dump();
    }

    TEST(ImportLibraryItem_RepeatedCall, ToolCalls_AreIdempotent)
    {
        // Arrange
        auto const root =
          std::filesystem::temp_directory_path() / "gladius_library_import_idempotent_test";
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root / "widgets");
        std::filesystem::copy_file(
          gladius::tests::resolveTestDataPath("testdata/SimpleGyroid.3mf"),
          root / "widgets" / "gyroid_widget.3mf",
          std::filesystem::copy_options::overwrite_existing);
        gladius::tests::setEnvironmentVariable("GLADIUS_USER_LIBRARY_DIR", root.string());

        DocumentHarness harness{true, DesignToolSurface::Full};
        harness.seedTemplate();

        // Act
        auto const first = harness.executor.executeSync(
          "import_library_item",
          {{"category", "widgets"}, {"name", "gyroid_widget"}},
          harness.cancellation);
        auto const countAfterFirst = harness.document->getAssembly()->getFunctions().size();
        auto const second = harness.executor.executeSync(
          "import_library_item",
          {{"category", "widgets"}, {"name", "gyroid_widget"}},
          harness.cancellation);
        auto const countAfterSecond = harness.document->getAssembly()->getFunctions().size();

        gladius::tests::unsetEnvironmentVariable("GLADIUS_USER_LIBRARY_DIR");
        std::filesystem::remove_all(root);

        // Assert
        ASSERT_TRUE(first.value("success", false)) << first.dump();
        ASSERT_TRUE(second.value("success", false)) << second.dump();
        EXPECT_TRUE(second.value("alreadyImported", false)) << second.dump();
        EXPECT_EQ(first.value("functionId", 0), second.value("functionId", -1));
        EXPECT_EQ(countAfterFirst, countAfterSecond);
    }

    TEST(SetProgramSnippets_ComponentScope, ToolCall_TracksOwnedFunctionIdsAndRemapsForeignId)
    {
        // Arrange
        DocumentHarness harness{true, DesignToolSurface::Component};
        harness.seedTemplate();
        harness.addShapeFunction("other_fn", 200);
        harness.ctx.componentScope = ComponentScope{"node_1", "own", {}, {}};

        // Act
        auto const result = harness.executor.executeSync(
          "set_program_snippets",
          {{"snippets", {"// Function: own_part (ID: 200)\n"
                          "float own_part_200(vec3 pos) {\n"
                          "  return length(pos) - 1.0;\n"
                          "}\n"}}},
          harness.cancellation);

        // Assert
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        ASSERT_TRUE(harness.ctx.componentScope.has_value());
        EXPECT_FALSE(harness.ctx.componentScope->ownedFunctionIds.empty()) << result.dump();
        auto const newId = harness.ctx.componentScope->ownedFunctionIds.back();
        EXPECT_NE(newId, 200u) << result.dump();
        ASSERT_TRUE(result.contains("functions")) << result.dump();
        EXPECT_EQ(result["functions"][0].value("id", 0u), newId) << result.dump();
        auto const other = harness.document->getAssembly()->findModel(200);
        ASSERT_NE(other, nullptr);
        EXPECT_EQ(other->getDisplayName().value_or(""), "other_fn");
    }

    TEST(SetProgramSnippet_ParseError, ResponseDoesNotEchoCandidate)
    {
        // Arrange
        DocumentHarness harness{true, DesignToolSurface::Full};
        harness.seedTemplate();

        // Act
        auto const result = harness.executor.executeSync(
          "set_program_snippet",
          {{"snippet",
            "// Function: bad_fn (ID: 61)\n"
            "float bad_fn_61(vec3 pos) {\n"
            "  return (pos.x, pos.y);\n"
            "}"}},
          harness.cancellation);

        // Assert
        EXPECT_FALSE(result.value("success", true)) << result.dump();
        EXPECT_FALSE(result.contains("candidateSnippet")) << result.dump();
        EXPECT_TRUE(result.contains("hint")) << result.dump();
    }


    TEST(AppendProgramValidation, ManyRepeatedErrors_AreDeduplicatedAndCapped)
    {
        // Arrange: 12 instances of the same missing input plus 6 distinct errors
        nodes::IssueList issues;
        for (int i = 0; i < 12; ++i)
        {
            issues.add(nodes::ValidationIssue{
              .message = "Node 'groove' requires input for parameter 'centerY'.",
              .model = "own_part (ID: 60)",
              .node = "groove",
              .port = "unknown",
              .parameter = "centerY",
              .type = nodes::IssueType::MissingConnection,
              .severity = nodes::IssueSeverity::Error,
              .fixSuggestion = "Connect an input.",
              .modelId = 60,
              .nodeId = static_cast<nodes::NodeId>(i + 1)});
        }
        for (int i = 0; i < 6; ++i)
        {
            issues.add(nodes::ValidationIssue{
              .message = "Distinct error " + std::to_string(i),
              .model = "own_part (ID: 60)",
              .node = "other",
              .port = "unknown",
              .parameter = "p" + std::to_string(i),
              .type = nodes::IssueType::MissingConnection,
              .severity = nodes::IssueSeverity::Error,
              .fixSuggestion = "Connect an input.",
              .modelId = 60,
              .nodeId = static_cast<nodes::NodeId>(100 + i)});
        }
        nlohmann::json res = nlohmann::json::object();
        detail::ValidationAttachmentOptions options;
        options.detail = detail::ValidationDetail::Compact;
        options.maxErrors = 5;

        // Act
        bool const invalid = design::detail::appendProgramValidation(issues, res, options);

        // Assert
        EXPECT_TRUE(invalid);
        EXPECT_FALSE(res.value("programValid", true));
        EXPECT_EQ(res.value("validationErrorCount", 0), 18);
        ASSERT_TRUE(res.contains("validationErrors"));
        EXPECT_EQ(res["validationErrors"].size(), 5u);
        EXPECT_GE(res.value("omittedValidationErrorCount", 0), 1);
        EXPECT_FALSE(res.contains("validationSummary"));
        bool foundRepeated = false;
        for (auto const & error : res["validationErrors"])
        {
            if (error.value("node", "") == "groove")
            {
                foundRepeated = true;
                EXPECT_EQ(error.value("occurrences", 1), 12);
            }
        }
        EXPECT_TRUE(foundRepeated) << res.dump();
    }

    TEST(PreviewComponent_RealTool, ToolCall_ReturnsResolvedFunctionId)
    {
        // Arrange
        DocumentHarness harness{true, DesignToolSurface::Component};
        harness.seedTemplate();
        ExpressionParser parser;
        auto const applied = ProgramSnippetApplier::apply(
          "// Function: leaf_a (ID: 100)\n"
          "float leaf_a_100(vec3 pos) {\n"
          "  return length(pos) - 5.0;\n"
          "}\n",
          *harness.document->getAssembly(),
          parser);
        ASSERT_TRUE(applied.failed.empty()) << applied.failed.front().message;

        // Act
        auto const result = harness.executor.executeSync(
          "preview_component", {{"function", "leaf_a"}}, harness.cancellation);

        // Assert
        ASSERT_TRUE(result.value("success", false)) << result.dump();
        EXPECT_EQ(result.value("previewing", ""), "leaf_a");
        EXPECT_EQ(result.value("functionId", 0u), 100u) << result.dump();
        (void) harness.executor.executeSync(
          "restore_main", nlohmann::json::object(), harness.cancellation);
    }
}
