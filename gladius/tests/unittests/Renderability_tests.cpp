/**
 * @file Renderability_tests.cpp
 * @brief Tests for the renderability probe: the facts that separate "the program compiles" from
 *        "something shows up in the viewport".
 */

#include "Document.h"
#include "EventLogger.h"
#include "Renderability.h"
#include "io/3mf/VolumetricScaffold.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <string>

namespace gladius::design::tests
{
    namespace
    {
        /**
         * @brief Locates the shipped volumetric template.
         * @details Tests and benchmarks run from the binary directory, where CMake copies
         *          examples/; the source tree is the fallback for an ad hoc run.
         */
        [[nodiscard]] std::filesystem::path findTemplate()
        {
            for (auto const & candidate :
                 {std::filesystem::path{"examples/template.3mf"},
                  std::filesystem::path{"../../../../../examples/template.3mf"}})
            {
                if (std::filesystem::exists(candidate))
                {
                    return candidate;
                }
            }
            return {};
        }

        [[nodiscard]] bool hasBlocker(RenderabilityFacts const & facts, std::string const & code)
        {
            return std::any_of(facts.blockers.begin(),
                               facts.blockers.end(),
                               [&code](RenderabilityBlocker const & blocker)
                               { return blocker.code == code; });
        }

        [[nodiscard]] Document makeDocument()
        {
            return Document{std::make_shared<events::Logger>(events::OutputMode::Silent)};
        }
    } // namespace

    TEST(Renderability, BlankDocument_ReportsMissingLevelSetAndBuildItem)
    {
        // Arrange
        auto document = makeDocument();
        document.newModel();

        // Act
        auto const facts = collectRenderabilityFacts(&document);

        // Assert: the program of a blank document compiles, but nothing of it is ever sampled
        EXPECT_FALSE(facts.isRenderable());
        EXPECT_EQ(facts.buildItemCount, 0);
        EXPECT_EQ(facts.levelSetCount, 0);
        EXPECT_TRUE(hasBlocker(facts, "no_build_items"));
        EXPECT_TRUE(hasBlocker(facts, "no_levelset"));
        EXPECT_NE(facts.blockersAsText().find("ensure_output_chain"), std::string::npos)
          << facts.blockersAsText();
    }

    TEST(Renderability, NoDocument_ReportsBlockerInsteadOfThrowing)
    {
        auto const facts = collectRenderabilityFacts(nullptr);

        EXPECT_FALSE(facts.isRenderable());
        EXPECT_TRUE(hasBlocker(facts, "no_document"));
    }

    TEST(Renderability, VolumetricTemplate_SceneIsRenderable)
    {
        // Arrange
        auto const path = findTemplate();
        if (path.empty())
        {
            GTEST_SKIP() << "Volumetric project template not found";
        }
        auto document = makeDocument();
        document.load(path);

        // Act
        auto const facts = collectRenderabilityFacts(&document);

        // Assert: what File > New gives the user is the reference case for a renderable document
        EXPECT_TRUE(facts.isRenderable()) << facts.blockersAsText();
        EXPECT_GE(facts.buildItemCount, 1);
        EXPECT_GE(facts.levelSetCount, 1);
        EXPECT_NE(facts.rootFunctionId, 0);
        EXPECT_TRUE(facts.rootFunctionHasShapeOutput);
        EXPECT_TRUE(facts.rootShapeConsumed);
    }

    TEST(Renderability, FunctionWithoutOutputChain_LevelSetAndBuildItemMakeItRenderable)
    {
        // Arrange
        auto document = makeDocument();
        document.newModel();
        ASSERT_FALSE(collectRenderabilityFacts(&document).isRenderable());

        auto const model = document.get3mfModel();
        ASSERT_NE(model, nullptr);
        auto function = model->AddImplicitFunction();
        function->SetDisplayName("main");
        function->AddOutput("shape", "shape", Lib3MF::eImplicitPortType::Scalar);

        // Act
        auto const scaffold = io::createVolumetricOutputChain(model,
                                                              function,
                                                              {-50.0f, -50.0f, -50.0f},
                                                              {50.0f, 50.0f, 50.0f});

        // Assert
        ASSERT_TRUE(scaffold.success) << scaffold.error;
        EXPECT_NE(scaffold.levelSetId, 0u);
        EXPECT_EQ(scaffold.channel, "shape");

        auto const facts = collectRenderabilityFacts(&document);
        EXPECT_TRUE(facts.isRenderable()) << facts.blockersAsText();
        EXPECT_EQ(facts.buildItemCount, 1);
        EXPECT_EQ(facts.levelSetCount, 1);
        EXPECT_EQ(facts.rootFunctionId, static_cast<ResourceId>(function->GetModelResourceID()));
    }

    TEST(Renderability, DegenerateDomain_IsRejected)
    {
        // Arrange
        auto document = makeDocument();
        document.newModel();
        auto const model = document.get3mfModel();
        ASSERT_NE(model, nullptr);
        auto function = model->AddImplicitFunction();

        // Act
        auto const scaffold = io::createVolumetricOutputChain(model,
                                                              function,
                                                              {10.0f, 10.0f, 10.0f},
                                                              {10.0f, 10.0f, 10.0f});

        // Assert
        EXPECT_FALSE(scaffold.success);
        EXPECT_NE(scaffold.error.find("empty"), std::string::npos) << scaffold.error;
    }

    TEST(Renderability, ReconciledRebound_WithExplicitDomain_ResizesTheDomainMesh)
    {
        // Arrange: a document whose level set already covers a large domain
        auto document = makeDocument();
        document.newModel();
        auto const model = document.get3mfModel();
        ASSERT_NE(model, nullptr);
        auto first = model->AddImplicitFunction();
        first->SetDisplayName("first");
        first->AddOutput("shape", "shape", Lib3MF::eImplicitPortType::Scalar);
        ASSERT_TRUE(io::createVolumetricOutputChain(
                      model, first, {-50.0f, -50.0f, -50.0f}, {50.0f, 50.0f, 50.0f})
                      .success);

        // A second function has no level set of its own, so the existing chain is rebound to it.
        auto second = model->AddImplicitFunction();
        second->SetDisplayName("second");
        second->AddOutput("shape", "shape", Lib3MF::eImplicitPortType::Scalar);

        // Act: rebind with an explicit, much smaller domain
        auto const rebound = io::reconcileVolumetricOutputChain(
          model, second, {-13.0f, -13.0f, -13.0f}, {13.0f, 13.0f, 13.0f}, nullptr,
          /*replaceDomain=*/true);

        // Assert: the existing domain mesh spans the requested box instead of the stale one
        ASSERT_TRUE(rebound.success) << rebound.error;
        EXPECT_EQ(rebound.action, io::VolumetricOutputChainAction::Rebound);
        auto levelSets = model->GetLevelSets();
        ASSERT_TRUE(levelSets->MoveNext());
        auto levelSet = std::dynamic_pointer_cast<Lib3MF::CLevelSet>(levelSets->GetCurrent());
        ASSERT_NE(levelSet, nullptr);
        auto mesh = levelSet->GetMesh();
        ASSERT_NE(mesh, nullptr);
        std::vector<Lib3MF::sPosition> vertices;
        mesh->GetVertices(vertices);
        ASSERT_EQ(vertices.size(), 8u);
        for (auto const & vertex : vertices)
        {
            for (int axis = 0; axis < 3; ++axis)
            {
                EXPECT_GE(vertex.m_Coordinates[axis], -13.0f);
                EXPECT_LE(vertex.m_Coordinates[axis], 13.0f);
            }
        }
    }

    TEST(Renderability, ReconciledAlreadyWired_WithExplicitDomain_ResizesTheDomainMesh)
    {
        // Arrange: a function already has the full output chain over a large domain
        auto document = makeDocument();
        document.newModel();
        auto const model = document.get3mfModel();
        ASSERT_NE(model, nullptr);
        auto function = model->AddImplicitFunction();
        function->SetDisplayName("main");
        function->AddOutput("shape", "shape", Lib3MF::eImplicitPortType::Scalar);
        ASSERT_TRUE(io::createVolumetricOutputChain(
                      model, function, {-50.0f, -50.0f, -50.0f}, {50.0f, 50.0f, 50.0f})
                      .success);

        // Act: reconcile the same function again with an explicit, smaller domain
        auto const reconciliation = io::reconcileVolumetricOutputChain(
          model, function, {-13.0f, -13.0f, -13.0f}, {13.0f, 13.0f, 13.0f}, nullptr,
          /*replaceDomain=*/true);

        // Assert: the existing chain is reused, and the domain mesh spans the requested box
        ASSERT_TRUE(reconciliation.success) << reconciliation.error;
        EXPECT_EQ(reconciliation.action, io::VolumetricOutputChainAction::AlreadyWired);
        auto levelSets = model->GetLevelSets();
        ASSERT_TRUE(levelSets->MoveNext());
        auto levelSet = std::dynamic_pointer_cast<Lib3MF::CLevelSet>(levelSets->GetCurrent());
        ASSERT_NE(levelSet, nullptr);
        auto mesh = levelSet->GetMesh();
        ASSERT_NE(mesh, nullptr);
        std::vector<Lib3MF::sPosition> vertices;
        mesh->GetVertices(vertices);
        ASSERT_EQ(vertices.size(), 8u);
        for (auto const & vertex : vertices)
        {
            for (int axis = 0; axis < 3; ++axis)
            {
                EXPECT_GE(vertex.m_Coordinates[axis], -13.0f);
                EXPECT_LE(vertex.m_Coordinates[axis], 13.0f);
            }
        }
    }

    TEST(ApplyBoundsWarning, DomainClipped_ReportsOutOfBoundsWarning)
    {
        // Arrange
        RenderabilityFacts facts;

        // Act
        applyBoundsWarning(facts,
                           compute::describeBoundsFailure(
                             compute::BoundsResult{
                               .status = compute::BoundsResultStatus::Failed,
                               .modelBounds = compute::RenderBounds{
                                 .min = {-400.0f, -400.0f, -400.0f},
                                 .max = {400.0f, 400.0f, 400.0f}},
                               .probeDomain = {.min = {-400.0f, -400.0f, -400.0f},
                                               .max = {800.0f, 800.0f, 800.0f}},
                               .errorCode = compute::BoundsErrorCode::DomainClipped,
                               .touchesProbeDomain = true}));

        // Assert: the scene renders, so this is a warning and never a blocker
        EXPECT_TRUE(facts.isRenderable());
        ASSERT_EQ(facts.warnings.size(), 1u);
        EXPECT_EQ(facts.warnings[0].code, "out_of_bounds");
        EXPECT_NE(facts.warningsAsText().find("evaluation domain"), std::string::npos)
          << facts.warningsAsText();
    }

    TEST(ApplyBoundsWarning, NoFailure_DiagnosticAddsNothing)
    {
        RenderabilityFacts facts;

        applyBoundsWarning(facts, compute::BoundsFailureDiagnostic{});

        EXPECT_TRUE(facts.warnings.empty());
    }
}
