#include "EventLogger.h"
#include "io/3mf/Importer3mf.h"
#include "io/3mf/SceneWiringHelpers.h"
#include "io/3mf/VolumeDataTranslucency.h"

#include <gtest/gtest.h>

#include <array>
#include <memory>
#include <vector>

namespace gladius::tests
{
    namespace
    {
        std::size_t countBuildItems(Lib3MF::PModel const & model)
        {
            std::size_t count = 0;
            auto iter = model->GetBuildItems();
            while (iter->MoveNext())
            {
                ++count;
            }
            return count;
        }

        Lib3MF::PMeshObject addTestCube(Lib3MF::PModel const & model, std::string const & name)
        {
            auto mesh = model->AddMeshObject();
            mesh->SetName(name);
            std::vector<Lib3MF::sPosition> const vertices = {
              {{0, 0, 0}}, {{1, 0, 0}}, {{1, 1, 0}}, {{0, 1, 0}},
              {{0, 0, 1}}, {{1, 0, 1}}, {{1, 1, 1}}, {{0, 1, 1}},
            };
            std::vector<Lib3MF::sTriangle> const triangles = {
              {{0, 2, 1}}, {{0, 3, 2}}, {{4, 5, 6}}, {{4, 6, 7}},
              {{0, 1, 5}}, {{0, 5, 4}}, {{2, 3, 7}}, {{2, 7, 6}},
              {{0, 4, 7}}, {{0, 7, 3}}, {{1, 2, 6}}, {{1, 6, 5}},
            };
            mesh->SetGeometry(vertices, triangles);
            return mesh;
        }

        Lib3MF::PImplicitFunction addScalarFunction(Lib3MF::PModel const & model,
                                                    std::string const & name,
                                                    std::string const & outputName)
        {
            auto func = model->AddImplicitFunction();
            func->SetDisplayName(name);
            func->AddInput("pos", "Position", Lib3MF::eImplicitPortType::Vector);
            func->AddOutput(outputName, outputName, Lib3MF::eImplicitPortType::Scalar);
            return func;
        }
    } // namespace

    TEST(SceneWiringHelpersTests, AddPartFromFunction_ValidFunction_CreatesLevelSetAndBuildItem)
    {
        auto logger = std::make_shared<events::Logger>();
        io::Importer3mf importer{logger};
        auto model = importer.get3mfWrapper()->CreateModel();
        auto func = addScalarFunction(model, "SphereFn", "shape");

        auto const result =
          io::addPartFromFunction(model, func, {-10.0f, -10.0f, -10.0f}, {10.0f, 10.0f, 10.0f});

        ASSERT_TRUE(result.success);
        EXPECT_NE(result.levelSetId, 0u);
        EXPECT_NE(result.domainMeshId, 0u);
        EXPECT_EQ(countBuildItems(model), 1u);
    }

    TEST(SceneWiringHelpersTests, AddPartFromMesh_AndSetPosition_UpdatesTranslation)
    {
        auto logger = std::make_shared<events::Logger>();
        io::Importer3mf importer{logger};
        auto model = importer.get3mfWrapper()->CreateModel();
        auto mesh = addTestCube(model, "Cube");

        auto item = io::addPartFromMesh(model, mesh, {1.0f, 2.0f, 3.0f});
        ASSERT_NE(item, nullptr);
        ASSERT_TRUE(io::setBuildItemPosition(model, 0, {10.0f, 20.0f, 30.0f}));

        auto const pos = io::getBuildItemPosition(model, 0);
        ASSERT_TRUE(pos.has_value());
        EXPECT_FLOAT_EQ((*pos)[0], 10.0f);
        EXPECT_FLOAT_EQ((*pos)[1], 20.0f);
        EXPECT_FLOAT_EQ((*pos)[2], 30.0f);
    }

    TEST(SceneWiringHelpersTests,
         GroupBuildItemsIntoAssembly_TwoItems_ReplacesWithSingleAssemblyBuildItem)
    {
        auto logger = std::make_shared<events::Logger>();
        io::Importer3mf importer{logger};
        auto model = importer.get3mfWrapper()->CreateModel();
        auto meshA = addTestCube(model, "A");
        auto meshB = addTestCube(model, "B");
        (void) io::addPartFromMesh(model, meshA, {0.0f, 0.0f, 0.0f});
        (void) io::addPartFromMesh(model, meshB, {25.0f, 0.0f, 0.0f});

        auto assembly = io::groupBuildItemsIntoAssembly(model, {0, 1}, "Pair");

        ASSERT_NE(assembly, nullptr);
        EXPECT_EQ(assembly->GetComponentCount(), 2u);
        EXPECT_EQ(countBuildItems(model), 1u);
        EXPECT_EQ(assembly->GetName(), "Pair");
    }

    TEST(SceneWiringHelpersTests,
         AttachColorAndTranslucency_MeshObject_CreatesVolumeDataAndRemovesCleanly)
    {
        auto logger = std::make_shared<events::Logger>();
        io::Importer3mf importer{logger};
        auto model = importer.get3mfWrapper()->CreateModel();
        auto mesh = addTestCube(model, "ColoredCube");

        auto colorFunc = model->AddImplicitFunction();
        colorFunc->SetDisplayName("ColorFn");
        colorFunc->AddInput("pos", "Position", Lib3MF::eImplicitPortType::Vector);
        colorFunc->AddOutput("color", "Color", Lib3MF::eImplicitPortType::Vector);

        auto transFunc = addScalarFunction(model, "TransFn", "translucency");

        ASSERT_TRUE(io::attachColorFunction(model, mesh, colorFunc, "color"));
        ASSERT_TRUE(io::attachTranslucencyFunction(model, mesh, transFunc, "translucency"));

        auto volumeData = io::getObjectVolumeData(model, mesh);
        ASSERT_NE(volumeData, nullptr);
        EXPECT_NE(volumeData->GetColor(), nullptr);
        EXPECT_NE(io::findTranslucencyProperty(volumeData), nullptr);

        EXPECT_TRUE(io::removeColorFunction(model, mesh));
        EXPECT_TRUE(io::removeTranslucencyFunction(model, mesh));
        EXPECT_EQ(io::findTranslucencyProperty(volumeData), nullptr);
    }
} // namespace gladius::tests
