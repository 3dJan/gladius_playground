#if defined(GLADIUS_ENABLE_WEBGPU)

#include "Document.h"
#include "EventLogger.h"
#include "compute/AnalyticRenderSceneSnapshotFactory.h"
#include "compute/ApplicationComputeRuntime.h"
#include "compute/BoundingBoxContracts.h"
#include "nodes/BuildParameter.h"
#include "webgpu/WebGPUBoundsService.h"
#include "webgpu/WebGPUComputeContext.h"

#include <BeamLatticeResource.h>
#include <ResourceManager.h>
#include <nodes/Builder.h>

#include <gtest/gtest.h>

#include <cstdlib>
#include <exception>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>

namespace gladius::tests
{
    namespace
    {
        [[nodiscard]] bool areWebGpuTestsEnabled()
        {
            if (std::getenv("GLADIUS_RUN_WEBGPU_TESTS") == nullptr)
            {
                return false;
            }
            return true;
        }

        [[nodiscard]] std::shared_ptr<const compute::RenderSceneSnapshot> makeSphereSnapshot(
          float const radius)
        {
            return std::make_shared<const compute::RenderSceneSnapshot>(compute::RenderSceneSnapshot{
              .sceneGeneration = 7u,
              .requiredCapabilities = compute::RendererCapability::AnalyticRendering,
              .analyticEvaluatorWgsl =
                "fn evaluateModel(position: vec3<f32>) -> vec4<f32> { "
                "let distance = length(position) - " + std::to_string(radius) + "f; "
                "return vec4<f32>(vec3<f32>(1.0f), distance); }"});
        }

        [[nodiscard]] compute::BoundsRequest makeRequest()
        {
            compute::BoundsRequest request;
            request.freshness = {.sceneGeneration = 7u,
                                 .viewGeneration = 3u,
                                 .parameterGeneration = 5u,
                                 .resourceGeneration = 11u,
                                 .evaluationGeneration = 13u};
            request.probeDomain = {.min = {-2.0f, -2.0f, -2.0f}, .max = {2.0f, 2.0f, 2.0f}};
            request.probeSettings.resolution = {16u, 16u, 16u};
            request.probeSettings.tileSize = {8u, 8u, 8u};
            return request;
        }

                [[nodiscard]] std::shared_ptr<const compute::RenderSceneSnapshot> makeBeamSnapshot()
                {
                        constexpr ResourceId BEAM_RESOURCE_ID = 7u;
                        ResourceManager resourceManager(nullptr, {});
                        auto const resourceKey = ResourceKey{BEAM_RESOURCE_ID, ResourceType::BeamLattice};
                        std::vector<BeamData> beams{{.startPos = {0.0f, 0.0f, 0.0f, 0.0f},
                                                                                 .endPos = {10.0f, 0.0f, 0.0f, 0.0f},
                                                                                 .startRadius = 0.5f,
                                                                                 .endRadius = 0.5f}};
                        resourceManager.addResource(
                            resourceKey,
                            std::make_unique<BeamLatticeResource>(resourceKey,
                                                                                                        std::move(beams),
                                                                                                        std::vector<BallData>{},
                                                                                                        BeamLatticeBallConfig{}));

                        nodes::Model model;
                        model.createBeginEndWithDefaultInAndOuts();
                        nodes::Builder builder;
                        builder.addBeamLatticeRef(
                            model, resourceKey, model.getBeginNode()->getOutputs().at(nodes::FieldNames::Pos));
                        return std::make_shared<const compute::RenderSceneSnapshot>(
                            compute::AnalyticRenderSceneSnapshotFactory::create(
                                model, 7u, resourceManager));
                }

        [[nodiscard]] std::unique_ptr<webgpu::WebGPUBoundsService> makeService()
        {
            try
            {
                auto context = std::make_shared<webgpu::WebGPUComputeContext>();
                if (!context->isValid())
                {
                    return nullptr;
                }
                return std::make_unique<webgpu::WebGPUBoundsService>(std::move(context));
            }
            catch (std::exception const &)
            {
                return nullptr;
            }
        }
    }

    TEST(WebGPUBoundsService, SphereSnapshot_ReturnsAuthoritativeModelBounds)
    {
        if (!areWebGpuTestsEnabled())
        {
            GTEST_SKIP() << "WebGPU tests disabled; set GLADIUS_RUN_WEBGPU_TESTS=1 to enable";
        }
        auto service = makeService();
        if (!service)
        {
            GTEST_SKIP() << "WebGPU device unavailable";
        }

        auto const snapshot = makeSphereSnapshot(1.0f);
        service->setSceneSnapshot(snapshot);
        auto const request = makeRequest();
        auto submission = service->submit(request);

        ASSERT_NE(submission, nullptr);
        submission->wait();
        ASSERT_EQ(submission->getStatus(), compute::BoundsSubmissionStatus::Succeeded)
          << submission->getErrorMessage();
        auto result = submission->takeResult();
        ASSERT_TRUE(result.has_value());
        ASSERT_EQ(result->status, compute::BoundsResultStatus::Ready);
        ASSERT_TRUE(result->isUsable());
        ASSERT_TRUE(result->modelBounds.has_value());
        EXPECT_NEAR(result->modelBounds->min[0], -1.0f, 0.05f);
        EXPECT_NEAR(result->modelBounds->min[1], -1.0f, 0.05f);
        EXPECT_NEAR(result->modelBounds->min[2], -1.0f, 0.05f);
        EXPECT_NEAR(result->modelBounds->max[0], 1.0f, 0.05f);
        EXPECT_NEAR(result->modelBounds->max[1], 1.0f, 0.05f);
        EXPECT_NEAR(result->modelBounds->max[2], 1.0f, 0.05f);
        EXPECT_GT(result->diagnostics.probeCount, 0u);
        EXPECT_GT(result->diagnostics.projectedCount, 0u);
    }

    TEST(WebGPUBoundsService, BeamResourceSnapshot_ReturnsAuthoritativeModelBounds)
    {
        if (!areWebGpuTestsEnabled())
        {
            GTEST_SKIP() << "WebGPU tests disabled; set GLADIUS_RUN_WEBGPU_TESTS=1 to enable";
        }
        auto service = makeService();
        if (!service)
        {
            GTEST_SKIP() << "WebGPU device unavailable";
        }

        service->setSceneSnapshot(makeBeamSnapshot());
        auto request = makeRequest();
        request.probeDomain = {.min = {-2.0f, -2.0f, -2.0f}, .max = {12.0f, 2.0f, 2.0f}};
        request.probeSettings.resolution = {28u, 8u, 8u};
        auto submission = service->submit(request);

        ASSERT_NE(submission, nullptr);
        submission->wait();
        ASSERT_EQ(submission->getStatus(), compute::BoundsSubmissionStatus::Succeeded)
          << submission->getErrorMessage();
        auto result = submission->takeResult();
        ASSERT_TRUE(result.has_value());
        ASSERT_EQ(result->status, compute::BoundsResultStatus::Ready)
          << result->diagnostics.message;
        ASSERT_TRUE(result->isUsable());
        ASSERT_TRUE(result->modelBounds.has_value());
        EXPECT_NEAR(result->modelBounds->min[0], -0.5f, 0.1f);
        EXPECT_NEAR(result->modelBounds->max[0], 10.5f, 0.1f);
        EXPECT_NEAR(result->modelBounds->min[1], -0.5f, 0.1f);
        EXPECT_NEAR(result->modelBounds->max[1], 0.5f, 0.1f);
        EXPECT_NEAR(result->modelBounds->min[2], -0.5f, 0.1f);
        EXPECT_NEAR(result->modelBounds->max[2], 0.5f, 0.1f);
    }

    TEST(WebGPUBoundsService, CompletedResult_IsCachedOnlyForMatchingModelGeneration)
    {
        if (!areWebGpuTestsEnabled())
        {
            GTEST_SKIP() << "WebGPU tests disabled; set GLADIUS_RUN_WEBGPU_TESTS=1 to enable";
        }
        auto service = makeService();
        if (!service)
        {
            GTEST_SKIP() << "WebGPU device unavailable";
        }

        service->setSceneSnapshot(makeSphereSnapshot(1.0f));
        auto const request = makeRequest();
        auto submission = service->submit(request);
        ASSERT_NE(submission, nullptr);
        submission->wait();
        ASSERT_EQ(submission->getStatus(), compute::BoundsSubmissionStatus::Succeeded);
        ASSERT_TRUE(submission->takeResult().has_value());

        EXPECT_TRUE(service->getCachedResult(request.freshness).has_value());

        auto viewChanged = request.freshness;
        viewChanged.viewGeneration++;
        EXPECT_TRUE(service->getCachedResult(viewChanged).has_value());

        auto parametersChanged = request.freshness;
        parametersChanged.parameterGeneration++;
        EXPECT_FALSE(service->getCachedResult(parametersChanged).has_value());
    }

    TEST(WebGPUBoundsService, PositiveDistanceField_ReturnsEmptyWithoutBuildVolumeFallback)
    {
        if (!areWebGpuTestsEnabled())
        {
            GTEST_SKIP() << "WebGPU tests disabled; set GLADIUS_RUN_WEBGPU_TESTS=1 to enable";
        }
        auto service = makeService();
        if (!service)
        {
            GTEST_SKIP() << "WebGPU device unavailable";
        }

        auto const snapshot = std::make_shared<const compute::RenderSceneSnapshot>(
          compute::RenderSceneSnapshot{
            .sceneGeneration = 7u,
            .requiredCapabilities = compute::RendererCapability::AnalyticRendering,
            .analyticEvaluatorWgsl =
              "fn evaluateModel(position: vec3<f32>) -> vec4<f32> { "
              "return vec4<f32>(vec3<f32>(1.0f), 10.0f); }"});
        service->setSceneSnapshot(snapshot);
        auto request = makeRequest();
        request.probeDomain = {.min = {-1.0f, -1.0f, -1.0f}, .max = {1.0f, 1.0f, 1.0f}};

        auto submission = service->submit(request);
        ASSERT_NE(submission, nullptr);
        submission->wait();
        ASSERT_EQ(submission->getStatus(), compute::BoundsSubmissionStatus::Succeeded);
        auto result = submission->takeResult();
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result->status, compute::BoundsResultStatus::Empty);
        EXPECT_EQ(result->errorCode, compute::BoundsErrorCode::NoSurface);
        EXPECT_FALSE(result->modelBounds.has_value());
        EXPECT_FALSE(result->isUsable());
    }

    TEST(WebGPUBoundsService, SurfaceOutsideProbeDomain_ReturnsDomainClipped)
    {
        if (!areWebGpuTestsEnabled())
        {
            GTEST_SKIP() << "WebGPU tests disabled; set GLADIUS_RUN_WEBGPU_TESTS=1 to enable";
        }
        auto service = makeService();
        if (!service)
        {
            GTEST_SKIP() << "WebGPU device unavailable";
        }

        service->setSceneSnapshot(makeSphereSnapshot(2.0f));
        auto request = makeRequest();
        request.probeDomain = {.min = {-1.0f, -1.0f, -1.0f}, .max = {1.0f, 1.0f, 1.0f}};

        auto submission = service->submit(request);
        ASSERT_NE(submission, nullptr);
        submission->wait();
        ASSERT_EQ(submission->getStatus(), compute::BoundsSubmissionStatus::Succeeded);
        auto result = submission->takeResult();
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result->status, compute::BoundsResultStatus::Failed);
        EXPECT_EQ(result->errorCode, compute::BoundsErrorCode::DomainClipped);
        EXPECT_TRUE(result->touchesProbeDomain);
        EXPECT_FALSE(result->isUsable());
        // The clipped box is still what the probe measured, and an inspection capture frames
        // itself with it so the model can see the geometry escape the sampled region.
        ASSERT_TRUE(result->modelBounds.has_value());
        EXPECT_TRUE(result->modelBounds->isValid());
        EXPECT_NEAR(result->modelBounds->min[0], -1.0f, 0.25f);
        EXPECT_NEAR(result->modelBounds->max[0], 1.0f, 0.25f);

        auto const diagnostic = compute::describeBoundsFailure(*result);
        EXPECT_EQ(diagnostic.errorCode, "domain_clipped");
        EXPECT_TRUE(diagnostic.hasClippedBounds);
        EXPECT_FALSE(diagnostic.fix.empty());
    }

    TEST(WebGPUBoundsService, ClippedResult_IsCachedForTheSameModel)
    {
        if (!areWebGpuTestsEnabled())
        {
            GTEST_SKIP() << "WebGPU tests disabled; set GLADIUS_RUN_WEBGPU_TESTS=1 to enable";
        }
        auto service = makeService();
        if (!service)
        {
            GTEST_SKIP() << "WebGPU device unavailable";
        }

        service->setSceneSnapshot(makeSphereSnapshot(2.0f));
        auto const request = []
        {
            auto request = makeRequest();
            request.probeDomain = {.min = {-1.0f, -1.0f, -1.0f}, .max = {1.0f, 1.0f, 1.0f}};
            return request;
        }();
        auto submission = service->submit(request);
        ASSERT_NE(submission, nullptr);
        submission->wait();
        ASSERT_EQ(submission->getStatus(), compute::BoundsSubmissionStatus::Succeeded);

        // Otherwise every capture of an unbounded model pays for another full probe.
        auto const cached = service->getCachedResult(request.freshness);
        ASSERT_TRUE(cached.has_value());
        EXPECT_EQ(cached->errorCode, compute::BoundsErrorCode::DomainClipped);
        EXPECT_FALSE(cached->isUsable());
        EXPECT_FALSE(service->getCachedResult([]
        {
            auto stamp = makeRequest().freshness;
            stamp.sceneGeneration++;
            return stamp;
        }()).has_value());
    }

    TEST(WebGPUContourFallback, Planter3mfAtZ100_UsesFallbackBounds)
    {
        if (std::getenv("GLADIUS_RUN_GPU_TESTS") == nullptr || !areWebGpuTestsEnabled())
        {
            GTEST_SKIP() << "Set GLADIUS_RUN_GPU_TESTS=1 and GLADIUS_RUN_WEBGPU_TESTS=1 to enable";
        }

        auto const * const planterFile = std::getenv("GLADIUS_PLANTER_3MF");
        if (planterFile == nullptr || !std::filesystem::is_regular_file(planterFile))
        {
            GTEST_SKIP() << "Set GLADIUS_PLANTER_3MF to run this test with planter_plate.3mf";
        }

        try
        {
            webgpu::WebGPUComputeContext context;
            if (!context.isValid())
            {
                GTEST_SKIP() << "WebGPU device unavailable";
            }
        }
        catch (std::exception const &)
        {
            GTEST_SKIP() << "WebGPU device unavailable";
        }

        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document document(logger);
        ASSERT_NO_THROW(document.load(planterFile));

        nodes::SliceParameter sliceParameter;
        sliceParameter.zHeight_mm = 100.0f;
        sliceParameter.useAdaptiveContour = true;
        sliceParameter.minFeatureSize_mm = 0.2f;
        // No bounds are supplied: this is the fallback path the SliceView must use
        // when the authoritative bounds probe cannot resolve the thin model shell.
        auto const contours = document.generateContourWebGpu(100.0f, sliceParameter);

        EXPECT_FALSE(contours.empty())
          << "No contour was generated for planter_plate.3mf at z=100 mm";
    }

    TEST(WebGPUBoundsService, Cancellation_StopsBetweenProbeTiles)
    {
        if (!areWebGpuTestsEnabled())
        {
            GTEST_SKIP() << "WebGPU tests disabled; set GLADIUS_RUN_WEBGPU_TESTS=1 to enable";
        }
        auto service = makeService();
        if (!service)
        {
            GTEST_SKIP() << "WebGPU device unavailable";
        }

        service->setSceneSnapshot(makeSphereSnapshot(1.0f));
        auto request = makeRequest();
        request.probeSettings.resolution = {64u, 64u, 64u};
        request.probeSettings.tileSize = {4u, 4u, 4u};

        auto submission = service->submit(request);
        ASSERT_NE(submission, nullptr);
        submission->requestCancellation();
        submission->wait();

        ASSERT_EQ(submission->getStatus(), compute::BoundsSubmissionStatus::Cancelled);
        auto result = submission->takeResult();
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result->status, compute::BoundsResultStatus::Cancelled);
        EXPECT_EQ(result->errorCode, compute::BoundsErrorCode::Cancelled);
        EXPECT_FALSE(result->isUsable());
    }

    TEST(DocumentModelBounds, NoBackendRuntime_ReturnsNoBounds)
    {
        events::SharedLogger logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document document{std::move(logger)};
        document.newModel();

        EXPECT_FALSE(document.computeModelBoundsBlocking().has_value());
    }

    TEST(DocumentModelBounds, WebGpuRuntimePlanter3mf_ReturnsTightBoundingBox)
    {
        if (std::getenv("GLADIUS_RUN_GPU_TESTS") == nullptr || !areWebGpuTestsEnabled())
        {
            GTEST_SKIP() << "Set GLADIUS_RUN_GPU_TESTS=1 and GLADIUS_RUN_WEBGPU_TESTS=1 to enable";
        }

        auto const * const planterFile = std::getenv("GLADIUS_PLANTER_3MF");
        if (planterFile == nullptr || !std::filesystem::is_regular_file(planterFile))
        {
            GTEST_SKIP() << "Set GLADIUS_PLANTER_3MF to run this test with planter_plate.3mf";
        }

        auto runtime = compute::ApplicationComputeRuntime::createWebGPU();
        ASSERT_NE(runtime, nullptr);
        if (!runtime->isAvailable() || runtime->getBoundsService() == nullptr)
        {
            GTEST_SKIP() << "WebGPU device unavailable: " << runtime->getErrorMessage();
        }

        events::SharedLogger logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document document{std::move(logger)};
        document.setBackendRuntime(runtime.get());
        ASSERT_NO_THROW(document.load(planterFile));

        auto const bounds = document.computeModelBoundsBlocking();
        ASSERT_TRUE(bounds.has_value());
        ASSERT_TRUE(bounds->isUsable());

        auto const bbox = document.computeBoundingBox();
        EXPECT_GT(bbox.max.x, bbox.min.x);
        EXPECT_GT(bbox.max.y, bbox.min.y);
        EXPECT_GT(bbox.max.z, bbox.min.z);
        // The placeholder build volume is 0..400; a tight probe must be smaller.
        bool const isPlaceholder = bbox.min.x == 0.0f && bbox.min.y == 0.0f &&
                                   bbox.min.z == 0.0f && bbox.max.x == 400.0f &&
                                   bbox.max.y == 400.0f && bbox.max.z == 400.0f;
        EXPECT_FALSE(isPlaceholder) << "computeBoundingBox returned the placeholder build volume";
        EXPECT_LT(bbox.max.x - bbox.min.x, 400.0f);
        EXPECT_LT(bbox.max.y - bbox.min.y, 400.0f);
        EXPECT_LT(bbox.max.z - bbox.min.z, 400.0f);
    }
}

#endif
