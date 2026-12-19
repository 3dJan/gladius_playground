#include "Document.h"
#include "EventLogger.h"
#include "io/3mf/Importer3mf.h"
#include "nodes/Model.h"
#include "nodes/nodesfwd.h"
#include "nodes/types.h"

#include <gtest/gtest.h>

#include <cmath>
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
} // namespace gladius::tests
