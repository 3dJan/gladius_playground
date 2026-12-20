#include "Document.h"
#include "EventLogger.h"
#include "agent/KnowledgeStore.h"
#include "design/DesignCatalogue.h"
#include "design/DesignGraph.h"
#include "design/DesignTools.h"
#include "design/TodoStore.h"
#include "io/3mf/Importer3mf.h"
#include "io/CancellationToken.h"
#include "nodes/Model.h"
#include "nodes/nodesfwd.h"
#include "nodes/types.h"
#include "tools/CheckpointManager.h"
#include "tools/ToolExecutor.h"
#include "tools/TransactionManager.h"

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <memory>

namespace gladius::tests
{
    namespace
    {
        Lib3MF::sTransform makeTranslation(float x, float y, float z)
        {
            Lib3MF::sTransform t{};
            t.m_Fields[0][0] = 1.0f;
            t.m_Fields[1][1] = 1.0f;
            t.m_Fields[2][2] = 1.0f;
            t.m_Fields[3][0] = x;
            t.m_Fields[3][1] = y;
            t.m_Fields[3][2] = z;
            return t;
        }

        Lib3MF::PMeshObject addUnitCubeMesh(Lib3MF::PModel const & model, std::string const & name)
        {
            auto mesh = model->AddMeshObject();
            mesh->SetName(name);

            std::vector<Lib3MF::sPosition> const vertices = {
              {{0.0f, 0.0f, 0.0f}},
              {{1.0f, 0.0f, 0.0f}},
              {{1.0f, 1.0f, 0.0f}},
              {{0.0f, 1.0f, 0.0f}},
              {{0.0f, 0.0f, 1.0f}},
              {{1.0f, 0.0f, 1.0f}},
              {{1.0f, 1.0f, 1.0f}},
              {{0.0f, 1.0f, 1.0f}},
            };
            std::vector<Lib3MF::sTriangle> const triangles = {
              {{0, 2, 1}}, {{0, 3, 2}}, {{4, 5, 6}}, {{4, 6, 7}},
              {{0, 1, 5}}, {{0, 5, 4}}, {{2, 3, 7}}, {{2, 7, 6}},
              {{0, 4, 7}}, {{0, 7, 3}}, {{1, 2, 6}}, {{1, 6, 5}},
            };
            mesh->SetGeometry(vertices, triangles);
            return mesh;
        }

        std::size_t countResourceNodes(nodes::Model & model)
        {
            std::size_t count = 0;
            for (auto const & [id, node] : model)
            {
                (void) id;
                if (dynamic_cast<nodes::Resource const *>(node.get()) != nullptr)
                {
                    ++count;
                }
            }
            return count;
        }

        std::vector<nodes::Matrix4x4> collectTransformMatrices(nodes::Model & model)
        {
            std::vector<nodes::Matrix4x4> matrices;
            for (auto const & [id, node] : model)
            {
                (void) id;
                auto * trafoNode = dynamic_cast<nodes::Transformation *>(node.get());
                if (trafoNode == nullptr)
                {
                    continue;
                }
                auto * param = trafoNode->getParameter(nodes::FieldNames::Transformation);
                if (param == nullptr)
                {
                    continue;
                }
                auto const value = param->getValue();
                if (auto const * mat = std::get_if<nodes::Matrix4x4>(&value))
                {
                    matrices.push_back(*mat);
                }
            }
            return matrices;
        }
    } // namespace

    TEST(PreviewRenderTargetTests, EnumeratePreviewRenderTargets_NullModel_ReturnsOnlyFullDocument)
    {
        auto const options = io::Importer3mf::enumeratePreviewRenderTargets(nullptr);

        ASSERT_EQ(options.size(), 1u);
        EXPECT_TRUE(options.front().target.isFullDocument());
        EXPECT_EQ(options.front().label, "Full Document");
    }

    TEST(PreviewRenderTargetTests,
         EnumeratePreviewRenderTargets_NestedComponents_PreservesHierarchyAndPaths)
    {
        auto logger = std::make_shared<events::Logger>();
        io::Importer3mf importer{logger};
        auto model = importer.get3mfWrapper()->CreateModel();

        auto leafA = addUnitCubeMesh(model, "LeafA");
        auto leafB = addUnitCubeMesh(model, "LeafB");

        auto subAssembly = model->AddComponentsObject();
        subAssembly->SetName("SubAsm");
        subAssembly->AddComponent(leafA.get(), makeTranslation(1.0f, 0.0f, 0.0f));
        subAssembly->AddComponent(leafB.get(), makeTranslation(2.0f, 0.0f, 0.0f));

        auto topAssembly = model->AddComponentsObject();
        topAssembly->SetName("TopAsm");
        topAssembly->AddComponent(subAssembly.get(), makeTranslation(10.0f, 0.0f, 0.0f));

        model->AddBuildItem(topAssembly.get(), makeTranslation(100.0f, 0.0f, 0.0f));

        auto const options = io::Importer3mf::enumeratePreviewRenderTargets(model);

        ASSERT_EQ(options.size(), 5u);
        EXPECT_TRUE(options[0].target.isFullDocument());

        EXPECT_EQ(options[1].target.kind, PreviewRenderTarget::Kind::BuildItem);
        EXPECT_EQ(options[1].depth, 0u);
        EXPECT_FALSE(options[1].isLeaf);
        EXPECT_NE(options[1].label.find("TopAsm"), std::string::npos);

        EXPECT_EQ(options[2].target.kind, PreviewRenderTarget::Kind::Component);
        EXPECT_EQ(options[2].depth, 1u);
        EXPECT_FALSE(options[2].isLeaf);
        EXPECT_EQ(options[2].target.componentPath, (std::vector<std::size_t>{0}));

        EXPECT_EQ(options[3].target.kind, PreviewRenderTarget::Kind::Component);
        EXPECT_EQ(options[3].depth, 2u);
        EXPECT_TRUE(options[3].isLeaf);
        EXPECT_EQ(options[3].target.componentPath, (std::vector<std::size_t>{0, 0}));

        EXPECT_EQ(options[4].target.kind, PreviewRenderTarget::Kind::Component);
        EXPECT_EQ(options[4].depth, 2u);
        EXPECT_TRUE(options[4].isLeaf);
        EXPECT_EQ(options[4].target.componentPath, (std::vector<std::size_t>{0, 1}));
    }

    TEST(PreviewRenderTargetTests,
         BuildPreviewAssembly_SingleNestedComponent_ComposesPlacedTransformAndFiltersGeometry)
    {
        auto logger = std::make_shared<events::Logger>();
        Document doc{logger};
        doc.newEmptyModel();

        io::Importer3mf importer{logger};
        auto model = importer.get3mfWrapper()->CreateModel();

        auto leafA = addUnitCubeMesh(model, "LeafA");
        auto leafB = addUnitCubeMesh(model, "LeafB");

        auto subAssembly = model->AddComponentsObject();
        subAssembly->SetName("SubAsm");
        subAssembly->AddComponent(leafA.get(), makeTranslation(1.0f, 2.0f, 3.0f));
        subAssembly->AddComponent(leafB.get(), makeTranslation(20.0f, 0.0f, 0.0f));

        auto topAssembly = model->AddComponentsObject();
        topAssembly->SetName("TopAsm");
        topAssembly->AddComponent(subAssembly.get(), makeTranslation(10.0f, 20.0f, 30.0f));

        model->AddBuildItem(topAssembly.get(), makeTranslation(100.0f, 200.0f, 300.0f));

        doc.set3mfModel(model);
        importer.loadMeshes(model, doc);

        auto const options = io::Importer3mf::enumeratePreviewRenderTargets(model);
        ASSERT_EQ(options.size(), 5u);

        nodes::Model previewModel;
        previewModel.createBeginEndWithDefaultInAndOuts();

        bool const built =
          importer.buildPreviewAssembly(model, doc, options[3].target, previewModel);

        ASSERT_TRUE(built);
        EXPECT_EQ(countResourceNodes(previewModel), 1u);

        auto const matrices = collectTransformMatrices(previewModel);
        ASSERT_EQ(matrices.size(), 1u);
        // Composed world translation is (111, 222, 333); inverse SDF transform is (-111, -222, -333).
        EXPECT_NEAR(matrices[0][3][0], -111.0f, 1e-3f);
        EXPECT_NEAR(matrices[0][3][1], -222.0f, 1e-3f);
        EXPECT_NEAR(matrices[0][3][2], -333.0f, 1e-3f);
    }

    TEST(PreviewRenderTargetTests,
         DocumentSetPreviewRenderTarget_SelectComponent_KeepsFullAssemblyUntouched)
    {
        auto logger = std::make_shared<events::Logger>();
        Document doc{logger};
        doc.newEmptyModel();

        io::Importer3mf importer{logger};
        auto model = importer.get3mfWrapper()->CreateModel();

        auto meshA = addUnitCubeMesh(model, "MeshA");
        auto meshB = addUnitCubeMesh(model, "MeshB");
        model->AddBuildItem(meshA.get(), makeTranslation(0.0f, 0.0f, 0.0f));
        model->AddBuildItem(meshB.get(), makeTranslation(50.0f, 0.0f, 0.0f));

        doc.set3mfModel(model);
        importer.loadMeshes(model, doc);
        doc.updateDocumentFrom3mfModel(true);

        auto const fullResourceCount = countResourceNodes(*doc.getAssembly()->assemblyModel());
        EXPECT_EQ(fullResourceCount, 2u);

        auto const options = doc.getPreviewRenderTargetOptions();
        ASSERT_EQ(options.size(), 3u);

        doc.setPreviewRenderTarget(options[1].target);
        EXPECT_FALSE(doc.getPreviewRenderTarget().isFullDocument());
        EXPECT_EQ(countResourceNodes(*doc.getAssembly()->assemblyModel()), 2u);
        EXPECT_EQ(countResourceNodes(*doc.getPreviewAssembly()->assemblyModel()), 1u);

        doc.setPreviewRenderTarget(options[0].target);
        EXPECT_TRUE(doc.getPreviewRenderTarget().isFullDocument());
        EXPECT_EQ(doc.getPreviewAssembly(), doc.getAssembly());
    }

    TEST(PreviewRenderTargetTests,
         UpdateDocumentFrom3mfModel_AfterUpdate3mfModelEdit_ReplacesBuildItemsAndUpdatesOptions)
    {
        auto logger = std::make_shared<events::Logger>();
        Document doc{logger};
        doc.newEmptyModel();

        io::Importer3mf importer{logger};
        auto model = importer.get3mfWrapper()->CreateModel();
        auto meshA = addUnitCubeMesh(model, "MeshA");
        auto meshB = addUnitCubeMesh(model, "MeshB");
        model->AddBuildItem(meshA.get(), makeTranslation(0.0f, 0.0f, 0.0f));

        doc.set3mfModel(model);
        importer.loadMeshes(model, doc);
        doc.updateDocumentFrom3mfModel(true);
        ASSERT_EQ(countResourceNodes(*doc.getAssembly()->assemblyModel()), 1u);
        ASSERT_EQ(doc.getPreviewRenderTargetOptions().size(), 2u);

        // Simulate BuildItemView / ComponentsObjectView flow: stage/replace m_3mfmodel first,
        // then re-fetch the live model before mutating.
        doc.update3mfModel();
        auto liveModel = doc.get3mfModel();
        ASSERT_NE(liveModel, nullptr);

        auto compObj = liveModel->AddComponentsObject();
        compObj->SetName("EditedComp");
        Lib3MF::PObject meshBObject;
        auto resIter = liveModel->GetResources();
        while (resIter->MoveNext())
        {
            auto res = resIter->GetCurrent();
            if (auto obj = std::dynamic_pointer_cast<Lib3MF::CObject>(res);
                obj && obj->GetName() == "MeshB")
            {
                meshBObject = obj;
                break;
            }
        }
        ASSERT_NE(meshBObject, nullptr);
        compObj->AddComponent(meshBObject.get(), makeTranslation(10.0f, 0.0f, 0.0f));
        liveModel->AddBuildItem(compObj.get(), makeTranslation(5.0f, 0.0f, 0.0f));

        doc.updateDocumentFrom3mfModel(true);

        EXPECT_EQ(countResourceNodes(*doc.getAssembly()->assemblyModel()), 2u);
        auto const updatedOptions = doc.getPreviewRenderTargetOptions();
        // Full Document + MeshA build item + EditedComp build item + MeshB component
        ASSERT_EQ(updatedOptions.size(), 4u);
        EXPECT_NE(updatedOptions[2].label.find("EditedComp"), std::string::npos);
        EXPECT_EQ(updatedOptions[3].target.kind, PreviewRenderTarget::Kind::Component);
    }

    TEST(PreviewRenderTargetTests,
         DesignTools_SetPreviewTargetAndSummary_SwitchesTargetAndInvalidatesCache)
    {
        auto logger = std::make_shared<events::Logger>();
        Document doc{logger};
        doc.newEmptyModel();

        io::Importer3mf importer{logger};
        auto model = importer.get3mfWrapper()->CreateModel();
        auto meshA = addUnitCubeMesh(model, "Alpha");
        auto meshB = addUnitCubeMesh(model, "Beta");
        model->AddBuildItem(meshA.get(), makeTranslation(0.0f, 0.0f, 0.0f));
        model->AddBuildItem(meshB.get(), makeTranslation(20.0f, 0.0f, 0.0f));

        doc.set3mfModel(model);
        importer.loadMeshes(model, doc);
        doc.updateDocumentFrom3mfModel(true);

        design::DesignGraph graph;
        design::DesignCatalogue catalogue;
        tools::TransactionManager transactions;
        tools::CheckpointManager checkpoints;
        design::TodoStore todos;
        agent::KnowledgeStore knowledge(std::filesystem::temp_directory_path()
                                        / "gladius_preview_target_tools_test.json");
        design::DesignToolContext ctx{graph,
                                      catalogue,
                                      transactions,
                                      checkpoints,
                                      &doc,
                                      nullptr,
                                      {},
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      &todos,
                                      &knowledge};
        tools::ToolRegistry registry;
        design::registerDesignTools(registry, ctx, design::DesignToolSurface::ContinuousDevelop);
        tools::ToolExecutor executor(registry);
        io::CancellationToken cancel;

        auto const initialSummary =
          executor.executeSync("get_model_summary", nlohmann::json::object(), cancel);
        ASSERT_TRUE(initialSummary.value("success", false)) << initialSummary.dump();
        ASSERT_TRUE(initialSummary["scene"].contains("previewTargets"));
        ASSERT_EQ(initialSummary["scene"]["previewTargets"].size(), 3u);
        EXPECT_EQ(initialSummary["scene"]["activePreviewTarget"]["kind"], "full");

        // Seed viewportCache to verify target switch invalidates it
        ctx.cache.viewportCache.push_back({ctx.cache.assemblyRevision,
                                           doc.previewTargetRevision(),
                                           64,
                                           64,
                                           "isometric",
                                           compute::ProjectionMode::Orthographic,
                                           {}});
        std::uint64_t const revBefore = doc.previewTargetRevision();

        auto const switched =
          executor.executeSync("set_preview_target", {{"buildItemIndex", 1}}, cancel);
        ASSERT_TRUE(switched.value("success", false)) << switched.dump();
        EXPECT_EQ(switched["activePreviewTarget"]["kind"], "build_item");
        EXPECT_EQ(switched["activePreviewTarget"]["buildItemIndex"], 1u);
        EXPECT_GT(doc.previewTargetRevision(), revBefore);
        EXPECT_TRUE(ctx.cache.viewportCache.empty());
        EXPECT_EQ(countResourceNodes(*doc.getAssembly()->assemblyModel()), 2u);
        EXPECT_EQ(countResourceNodes(*doc.getPreviewAssembly()->assemblyModel()), 1u);

        auto const bad =
          executor.executeSync("set_preview_target", {{"target", "DoesNotExist"}}, cancel);
        EXPECT_FALSE(bad.value("success", true));
        ASSERT_TRUE(bad.contains("validTargets"));

        auto const reset = executor.executeSync("set_preview_target", {{"target", "full"}}, cancel);
        ASSERT_TRUE(reset.value("success", false)) << reset.dump();
        EXPECT_TRUE(doc.getPreviewRenderTarget().isFullDocument());
    }

    TEST(PreviewRenderTargetTests,
         DesignTools_AddPartFromFunction_AppendsBuildItemAndRejectsInvalidChannel)
    {
        auto logger = std::make_shared<events::Logger>();
        Document doc{logger};
        doc.newEmptyModel();

        design::DesignGraph graph;
        design::DesignCatalogue catalogue;
        tools::TransactionManager transactions;
        tools::CheckpointManager checkpoints;
        design::TodoStore todos;
        agent::KnowledgeStore knowledge(std::filesystem::temp_directory_path()
                                        / "gladius_add_part_tool_test.json");
        design::DesignToolContext ctx{graph,
                                      catalogue,
                                      transactions,
                                      checkpoints,
                                      &doc,
                                      nullptr,
                                      {},
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      &todos,
                                      &knowledge};
        tools::ToolRegistry registry;
        design::registerDesignTools(registry, ctx, design::DesignToolSurface::ContinuousDevelop);
        tools::ToolExecutor executor(registry);
        io::CancellationToken cancel;

        // Seed a minimal valid single-'pos' function
        std::string const snippet = "// Function: sphere_part (ID: 100)\n"
                                    "(float shape) sphere_part_100(vec3 pos) {\n"
                                    "  shape = length(in_pos) - 10.0;\n"
                                    "}\n";
        auto const applied =
          executor.executeSync("set_program_snippet", {{"snippet", snippet}}, cancel);
        ASSERT_TRUE(applied.value("success", false)) << applied.dump();

        auto const badChannel = executor.executeSync(
          "add_part_from_function",
          {{"function", "sphere_part"}, {"channel", "missing"}},
          cancel);
        EXPECT_FALSE(badChannel.value("success", true));

        auto const added = executor.executeSync(
          "add_part_from_function",
          {{"function", "sphere_part"},
           {"channel", "shape"},
           {"name", "SpherePart"},
           {"positionMm", {15.0, 0.0, 0.0}},
           {"minPoint", {-20.0, -20.0, -20.0}},
           {"maxPoint", {20.0, 20.0, 20.0}}},
          cancel);
        ASSERT_TRUE(added.value("success", false)) << added.dump();
        EXPECT_EQ(added["channel"], "shape");
        EXPECT_NE(added.value("label", std::string{}).find("SpherePart"), std::string::npos);

        auto const targets = doc.getPreviewRenderTargetOptions();
        EXPECT_GE(targets.size(), 2u);
        bool foundSpherePart = false;
        for (auto const & opt : targets)
        {
            if (opt.label.find("SpherePart") != std::string::npos)
            {
                foundSpherePart = true;
                break;
            }
        }
        EXPECT_TRUE(foundSpherePart);
    }

    TEST(PreviewRenderTarget_ScopedFullGuard, RestoresIsolatedAndHiddenTargetsOnExit)
    {
        // Arrange: create a two-part document
        auto logger = std::make_shared<events::Logger>();
        Document doc{logger};
        doc.newEmptyModel();

        design::DesignGraph graph;
        design::DesignCatalogue catalogue;
        tools::TransactionManager transactions;
        tools::CheckpointManager checkpoints;
        design::TodoStore todos;
        agent::KnowledgeStore knowledge(std::filesystem::temp_directory_path()
                                        / "gladius_scoped_full_guard_test.json");
        design::DesignToolContext ctx{graph,
                                      catalogue,
                                      transactions,
                                      checkpoints,
                                      &doc,
                                      nullptr,
                                      {},
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      &todos,
                                      &knowledge};

        tools::ToolRegistry registry;
        design::registerDesignTools(registry, ctx, design::DesignToolSurface::ContinuousDevelop);
        tools::ToolExecutor executor(registry);
        io::CancellationToken cancel;

        std::string const snippet = "// Function: testbed_part (ID: 100)\n"
                                    "(float shape) testbed_part_100(vec3 pos) {\n"
                                    "  shape = length(in_pos) - 10.0;\n"
                                    "}\n";
        auto const applied =
          executor.executeSync("set_program_snippet", {{"snippet", snippet}}, cancel);
        ASSERT_TRUE(applied.value("success", false)) << applied.dump();
        ASSERT_TRUE(executor
                      .executeSync("add_part_from_function",
                                   {{"function", "testbed_part"},
                                    {"channel", "shape"},
                                    {"name", "BasePart"},
                                    {"minPoint", {-20.0, -20.0, -20.0}},
                                    {"maxPoint", {20.0, 20.0, 20.0}}},
                                   cancel)
                      .value("success", false));
        ASSERT_TRUE(executor
                      .executeSync("add_part_from_function",
                                   {{"function", "testbed_part"},
                                    {"channel", "shape"},
                                    {"name", "TestbedPart"},
                                    {"positionMm", {40.0, 0.0, 0.0}},
                                    {"minPoint", {-20.0, -20.0, -20.0}},
                                    {"maxPoint", {20.0, 20.0, 20.0}}},
                                   cancel)
                      .value("success", false));

        // Isolate the second build item
        ASSERT_TRUE(executor
                      .executeSync("set_preview_target", {{"buildItemIndex", 1}}, cancel)
                      .value("success", false));
        ASSERT_FALSE(doc.getPreviewRenderTarget().isFullDocument());
        auto const isolatedIndex = doc.getPreviewRenderTarget().buildItemIndex;

        // Act: enter ScopedFullPreviewTarget
        {
            ScopedFullPreviewTarget const guard(&doc);
            EXPECT_TRUE(doc.getPreviewRenderTarget().isFullDocument());
            EXPECT_FALSE(doc.hasHiddenPreviewTargets());
        }

        // Assert: isolated target is restored on exit
        EXPECT_FALSE(doc.getPreviewRenderTarget().isFullDocument());
        EXPECT_EQ(doc.getPreviewRenderTarget().buildItemIndex, isolatedIndex);

        // Also verify hidden target set is cleared inside guard and restored on exit
        auto const options = doc.getPreviewRenderTargetOptions();
        PreviewRenderTarget partToHide;
        for (auto const & opt : options)
        {
            if (opt.target.kind == PreviewRenderTarget::Kind::BuildItem)
            {
                partToHide = opt.target;
                break;
            }
        }
        doc.setPreviewTargetHidden(partToHide, true);
        ASSERT_TRUE(doc.hasHiddenPreviewTargets());
        {
            ScopedFullPreviewTarget const guard(&doc);
            EXPECT_FALSE(doc.hasHiddenPreviewTargets());
        }
        EXPECT_TRUE(doc.hasHiddenPreviewTargets());
        EXPECT_TRUE(doc.isPreviewTargetHidden(partToHide));
    }

    TEST(RemovePartTool, RemovesTestbedPartAndKeepsFunctionAndRefusesLastItem)
    {
        // Arrange
        auto logger = std::make_shared<events::Logger>();
        Document doc{logger};
        doc.newEmptyModel();

        design::DesignGraph graph;
        design::DesignCatalogue catalogue;
        tools::TransactionManager transactions;
        tools::CheckpointManager checkpoints;
        design::TodoStore todos;
        agent::KnowledgeStore knowledge(std::filesystem::temp_directory_path()
                                        / "gladius_remove_part_test.json");
        design::DesignToolContext ctx{graph,
                                      catalogue,
                                      transactions,
                                      checkpoints,
                                      &doc,
                                      nullptr,
                                      {},
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      &todos,
                                      &knowledge};

        tools::ToolRegistry registry;
        design::registerDesignTools(registry, ctx, design::DesignToolSurface::ContinuousDevelop);
        tools::ToolExecutor executor(registry);
        io::CancellationToken cancel;

        // Cannot remove the sole initial build item
        auto const refused =
          executor.executeSync("remove_part", {{"buildItemIndex", 0}}, cancel);
        EXPECT_FALSE(refused.value("success", true));

        std::string const snippet = "// Function: temp_testbed (ID: 100)\n"
                                    "(float shape) temp_testbed_100(vec3 pos) {\n"
                                    "  shape = length(in_pos) - 8.0;\n"
                                    "}\n";
        auto const applied =
          executor.executeSync("set_program_snippet", {{"snippet", snippet}}, cancel);
        ASSERT_TRUE(applied.value("success", false)) << applied.dump();
        ASSERT_TRUE(executor
                      .executeSync("add_part_from_function",
                                   {{"function", "temp_testbed"},
                                    {"channel", "shape"},
                                    {"name", "MainPart"},
                                    {"minPoint", {-20.0, -20.0, -20.0}},
                                    {"maxPoint", {20.0, 20.0, 20.0}}},
                                   cancel)
                      .value("success", false));
        auto const added = executor.executeSync("add_part_from_function",
                                                {{"function", "temp_testbed"},
                                                 {"channel", "shape"},
                                                 {"name", "TempTestbed"},
                                                 {"positionMm", {40.0, 0.0, 0.0}},
                                                 {"minPoint", {-20.0, -20.0, -20.0}},
                                                 {"maxPoint", {20.0, 20.0, 20.0}}},
                                                cancel);
        ASSERT_TRUE(added.value("success", false)) << added.dump();
        auto const addedIdx = added.value("buildItemIndex", std::size_t{0});

        // Select the added part, then remove it
        ASSERT_TRUE(executor
                      .executeSync("set_preview_target", {{"buildItemIndex", addedIdx}}, cancel)
                      .value("success", false));

        // Act
        auto const removed =
          executor.executeSync("remove_part", {{"buildItemIndex", addedIdx}}, cancel);

        // Assert: removed, active target reset to full, and main function remains callable
        ASSERT_TRUE(removed.value("success", false)) << removed.dump();
        EXPECT_EQ(doc.getBuildItems().size(), 1u);
        EXPECT_TRUE(doc.getPreviewRenderTarget().isFullDocument());
        EXPECT_EQ(removed["activePreviewTarget"]["kind"], "full");
        auto const summary =
          executor.executeSync("get_model_summary", nlohmann::json::object(), cancel);
        EXPECT_NE(summary.dump().find("temp_testbed"), std::string::npos);
    }

    TEST(CaptureViewportAndVisualReview, ReportsActivePreviewTargetAndJudgesFullDocument)
    {
        // Arrange: two-part document with part 1 isolated
        auto logger = std::make_shared<events::Logger>();
        Document doc{logger};
        doc.newEmptyModel();

        design::DesignGraph graph;
        design::DesignCatalogue catalogue;
        tools::TransactionManager transactions;
        tools::CheckpointManager checkpoints;
        design::TodoStore todos;
        agent::KnowledgeStore knowledge(std::filesystem::temp_directory_path()
                                        / "gladius_capture_preview_target_test.json");
        design::DesignToolContext ctx{graph,
                                      catalogue,
                                      transactions,
                                      checkpoints,
                                      &doc,
                                      nullptr,
                                      {},
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      &todos,
                                      &knowledge};

        std::vector<bool> observedFullDuringJudgeCapture;
        ctx.captureViewport =
          [&](int, int, std::string const &, compute::ProjectionMode)
          -> coro::task<design::ViewportCaptureResult>
        {
            observedFullDuringJudgeCapture.push_back(
              doc.getPreviewRenderTarget().isFullDocument() && !doc.hasHiddenPreviewTargets());
            design::ViewportCaptureResult res;
            res.png = {std::byte{0x89}, std::byte{0x50}, std::byte{0x4E}, std::byte{0x47}};
            res.framing = nlohmann::json::object();
            co_return res;
        };
        ctx.visualJudge =
          [](std::string const &,
             std::string const &,
             std::vector<std::string> const &,
             std::vector<std::string> const &,
             std::vector<std::pair<std::string, std::vector<std::byte>>> const &,
             std::vector<std::pair<std::string, nlohmann::json>> const & framing,
             std::vector<design::ReferenceImage> const &)
          -> coro::task<design::VisualJudgeResult>
        {
            design::VisualJudgeResult res;
            res.available = true;
            res.passes = true;
            if (!framing.empty() && framing[0].second.contains("previewTarget"))
            {
                res.observed = framing[0].second["previewTarget"].get<std::string>();
            }
            co_return res;
        };

        tools::ToolRegistry registry;
        design::registerDesignTools(registry, ctx, design::DesignToolSurface::ContinuousDevelop);
        tools::ToolExecutor executor(registry);
        io::CancellationToken cancel;

        std::string const snippet = "// Function: second_part (ID: 100)\n"
                                    "(float shape) second_part_100(vec3 pos) {\n"
                                    "  shape = length(in_pos) - 8.0;\n"
                                    "}\n";
        auto const applied =
          executor.executeSync("set_program_snippet", {{"snippet", snippet}}, cancel);
        ASSERT_TRUE(applied.value("success", false)) << applied.dump();
        ASSERT_TRUE(executor
                      .executeSync("add_part_from_function",
                                   {{"function", "second_part"},
                                    {"channel", "shape"},
                                    {"name", "FirstPart"},
                                    {"minPoint", {-20.0, -20.0, -20.0}},
                                    {"maxPoint", {20.0, 20.0, 20.0}}},
                                   cancel)
                      .value("success", false));
        ASSERT_TRUE(executor
                      .executeSync("add_part_from_function",
                                   {{"function", "second_part"},
                                    {"channel", "shape"},
                                    {"name", "SecondPart"},
                                    {"positionMm", {40.0, 0.0, 0.0}},
                                    {"minPoint", {-20.0, -20.0, -20.0}},
                                    {"maxPoint", {20.0, 20.0, 20.0}}},
                                   cancel)
                      .value("success", false));
        ASSERT_TRUE(executor
                      .executeSync("set_preview_target", {{"buildItemIndex", 1}}, cancel)
                      .value("success", false));

        // Act 1: capture_viewport reports the isolated part
        auto const cap =
          executor.executeSync("capture_viewport", nlohmann::json::object(), cancel);
        ASSERT_TRUE(cap.value("success", false)) << cap.dump();
        EXPECT_EQ(cap["activePreviewTarget"]["kind"], "build_item");
        EXPECT_EQ(cap["activePreviewTarget"]["buildItemIndex"], 1);
        EXPECT_TRUE(cap.contains("viewNote"));

        // Act 2: request_visual_review switches to FullDocument during capture and restores afterward
        observedFullDuringJudgeCapture.clear();
        auto const review =
          executor.executeSync("request_visual_review", nlohmann::json::object(), cancel);
        ASSERT_TRUE(review.value("success", false)) << review.dump();
        EXPECT_EQ(review["activePreviewTarget"]["kind"], "full");
        ASSERT_FALSE(observedFullDuringJudgeCapture.empty());
        for (bool const isFull : observedFullDuringJudgeCapture)
        {
            EXPECT_TRUE(isFull);
        }
        EXPECT_EQ(doc.getPreviewRenderTarget().kind, PreviewRenderTarget::Kind::BuildItem);
        EXPECT_EQ(doc.getPreviewRenderTarget().buildItemIndex, 1u);
    }
} // namespace gladius::tests
