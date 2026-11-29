#include "compute/RenderContracts.h"
#include "compute/IComputeRenderer.h"
#include "compute/ViewportFraming.h"

#include <gtest/gtest.h>

#include <limits>
#include <stdexcept>
#include <utility>

namespace gladius::compute::tests
{
    TEST(RenderCamera, IsValid_WithDefaultCamera_ReturnsTrue)
    {
        RenderCamera const camera;

        EXPECT_TRUE(camera.isValid());
    }

    TEST(RenderCamera, IsValid_WithZeroForwardDirection_ReturnsFalse)
    {
        RenderCamera camera;
        camera.forwardDirection = {0.0f, 0.0f, 0.0f};

        EXPECT_FALSE(camera.isValid());
    }

    TEST(RenderCamera, IsValid_WithUnknownProjection_ReturnsFalse)
    {
        RenderCamera camera;
        camera.projection = static_cast<ProjectionMode>(2u);

        EXPECT_FALSE(camera.isValid());
    }

    TEST(RenderSettingsSnapshot, IsValid_WithInfiniteMaxTravelDistance_ReturnsFalse)
    {
        RenderSettingsSnapshot settings;
        settings.maxTravelDistance = std::numeric_limits<float>::infinity();

        EXPECT_FALSE(settings.isValid());
    }

    TEST(RenderFrustum, IsValid_WithZeroVerticalScale_ReturnsFalse)
    {
        RenderFrustum frustum;
        frustum.verticalScale = 0.0f;

        EXPECT_FALSE(frustum.isValid());
    }

    TEST(RenderSettingsSnapshot, IsValid_WithDefaultSettings_ReturnsTrue)
    {
        RenderSettingsSnapshot const settings;

        EXPECT_TRUE(settings.isValid());
    }

    TEST(RenderSettingsSnapshot, IsValid_WithNegativeFwnBeta_ReturnsFalse)
    {
        RenderSettingsSnapshot settings;
        settings.meshFwnBeta = -1.0f;

        EXPECT_FALSE(settings.isValid());
    }

    TEST(RenderBounds, IsValid_WithOrderedFiniteBounds_ReturnsTrue)
    {
        RenderBounds const bounds{.min = {-1.0f, 2.0f, 3.0f}, .max = {4.0f, 5.0f, 6.0f}};

        EXPECT_TRUE(bounds.isValid());
    }

    TEST(RenderBounds, IsValid_WithCollapsedAxis_ReturnsFalse)
    {
        RenderBounds const bounds{.min = {0.0f, 0.0f, 0.0f}, .max = {4.0f, 0.0f, 6.0f}};

        EXPECT_FALSE(bounds.isValid());
    }

    TEST(ViewportFraming, FitOrthographicFrame_ProjectsBoundsWithMargin)
    {
        RenderCamera camera;
        camera.rightDirection = {1.0f, 0.0f, 0.0f};
        camera.upDirection = {0.0f, 1.0f, 0.0f};
        RenderBounds const bounds{.min = {-10.0f, -5.0f, -2.0f},
                                  .max = {10.0f, 5.0f, 2.0f}};

        auto const frame = fitOrthographicFrame(camera, bounds, 200u, 100u);

        EXPECT_EQ(frame.camera.projection, ProjectionMode::Orthographic);
        EXPECT_NEAR(frame.mmPerPixel, 0.12f, 1.0e-5f);
        EXPECT_NEAR(frame.widthMm, 24.0f, 1.0e-4f);
        EXPECT_NEAR(frame.heightMm, 12.0f, 1.0e-4f);
        EXPECT_FLOAT_EQ(frame.settings.orthoWidthMm, frame.widthMm);
        EXPECT_FLOAT_EQ(frame.settings.orthoHeightMm, frame.heightMm);
    }

    TEST(ViewportFraming, FitOrthographicFrame_WithInvalidCamera_Throws)
    {
        RenderCamera camera;
        camera.rightDirection = {0.0f, 0.0f, 0.0f};
        RenderBounds const bounds{.min = {-1.0f, -1.0f, -1.0f},
                                  .max = {1.0f, 1.0f, 1.0f}};

        EXPECT_THROW(static_cast<void>(fitOrthographicFrame(camera, bounds, 64u, 64u)),
                     std::invalid_argument);
    }

    TEST(RenderRequest, IsValid_WithInvalidModelBounds_ReturnsFalse)
    {
        RenderRequest request{.modelBounds = RenderBounds{.min = {0.0f, 0.0f, 0.0f},
                                                          .max = {4.0f, 0.0f, 6.0f}},
                              .viewport = {.width = 17u, .height = 33u, .firstRow = 0u, .endRow = 33u}};

        EXPECT_FALSE(request.isValid());
    }

    TEST(RenderSceneSnapshot, IsValid_WithAnalyticEvaluatorAndFiniteParameters_ReturnsTrue)
    {
        RenderSceneSnapshot const snapshot{.sceneGeneration = 1u,
                                           .analyticEvaluatorWgsl = "fn evaluateModel(position: vec3<f32>) -> vec4<f32> { return vec4<f32>(position, 0.0); }",
                                           .parameterValues = {0.0f, 1.0f}};

        EXPECT_TRUE(snapshot.isValid());
    }

    TEST(RenderSceneSnapshot, IsValid_WithZeroGeneration_ReturnsFalse)
    {
        RenderSceneSnapshot const snapshot{.analyticEvaluatorWgsl = "fn evaluateModel() {}"};

        EXPECT_FALSE(snapshot.isValid());
    }

    TEST(RenderViewport, PixelCount_WithProgressiveRows_ReturnsRowRangePixelCount)
    {
        RenderViewport const viewport{.width = 17u, .height = 33u, .firstRow = 10u, .endRow = 15u};

        ASSERT_TRUE(viewport.isValid());
        EXPECT_EQ(viewport.pixelCount(), 17u * 5u);
    }

    TEST(RenderViewport, IsValid_WithEmptyRowRange_ReturnsFalse)
    {
        RenderViewport const viewport{.width = 17u, .height = 33u, .firstRow = 10u, .endRow = 10u};

        EXPECT_FALSE(viewport.isValid());
        EXPECT_EQ(viewport.pixelCount(), 0u);
    }

    TEST(RenderRequest, IsValid_WithCompleteProgressiveRequest_ReturnsTrue)
    {
        RenderRequest const request{.viewport = {.width = 17u, .height = 33u, .firstRow = 0u, .endRow = 33u}};

        EXPECT_TRUE(request.isValid());
    }

    TEST(RenderFrame, IsValid_WithMatchingProgressivePixelCount_ReturnsTrue)
    {
        RenderFrame const frame{.width = 17u,
                                .height = 33u,
                                .firstRow = 10u,
                                .endRow = 15u,
                                .pixels = std::vector<std::uint32_t>(17u * 5u)};

        EXPECT_TRUE(frame.isValid());
    }

    TEST(RenderFrame, IsValid_WithMismatchedPixelCount_ReturnsFalse)
    {
        RenderFrame const frame{.width = 17u,
                                .height = 33u,
                                .firstRow = 10u,
                                .endRow = 15u,
                                .pixels = std::vector<std::uint32_t>(17u * 4u)};

        EXPECT_FALSE(frame.isValid());
    }

    TEST(RendererCapability, HasCapability_WithRequiredCombinedFlags_ReturnsTrue)
    {
        auto const capabilities = RendererCapability::AnalyticRendering | RendererCapability::ProgressiveRendering |
                                  RendererCapability::FramePresentation;

        EXPECT_TRUE(hasCapability(capabilities,
                                  RendererCapability::AnalyticRendering | RendererCapability::ProgressiveRendering));
        EXPECT_FALSE(hasCapability(capabilities, RendererCapability::MeshSdf));
    }

    class CompletedRenderSubmission final : public IRenderSubmission
    {
      public:
        explicit CompletedRenderSubmission(RenderFrame frame)
            : m_frame{std::move(frame)}
        {
        }

        [[nodiscard]] RenderSubmissionStatus getStatus() const noexcept override
        {
            return m_frame.has_value() ? RenderSubmissionStatus::Succeeded : RenderSubmissionStatus::Cancelled;
        }

        void requestCancellation() noexcept override
        {
            m_frame.reset();
        }

        void wait() override
        {
        }

        [[nodiscard]] std::optional<RenderFrame> takeFrame() override
        {
            return std::exchange(m_frame, std::nullopt);
        }

        [[nodiscard]] std::string getErrorMessage() const override
        {
            return {};
        }

      private:
        std::optional<RenderFrame> m_frame;
    };

    class TestComputeRenderer final : public IComputeRenderer
    {
      public:
        [[nodiscard]] ComputeBackendKind getBackendKind() const noexcept override
        {
            return ComputeBackendKind::OpenCL;
        }

        [[nodiscard]] RendererCapability getCapabilities() const noexcept override
        {
            return RendererCapability::AnalyticRendering | RendererCapability::FramePresentation;
        }

        [[nodiscard]] bool isAvailable() const noexcept override
        {
            return true;
        }

        [[nodiscard]] std::unique_ptr<IRenderSubmission> submitFrame(RenderRequest request) override
        {
            auto const & viewport = request.viewport;
            return std::make_unique<CompletedRenderSubmission>(
              RenderFrame{.width = viewport.width,
                          .height = viewport.height,
                          .firstRow = viewport.firstRow,
                          .endRow = viewport.endRow,
                          .freshness = request.freshness,
                          .pixels = std::vector<std::uint32_t>(viewport.pixelCount())});
        }
    };

    TEST(IComputeRenderer, SubmitFrame_WithValidRequest_TransfersFrameOwnershipOnce)
    {
        TestComputeRenderer renderer;
        RenderRequest const request{
          .viewport = {.width = 4u, .height = 3u, .firstRow = 1u, .endRow = 3u},
          .freshness = {.sceneGeneration = 1u, .viewGeneration = 2u, .parameterGeneration = 3u}};

        ASSERT_TRUE(request.isValid());
        EXPECT_EQ(renderer.getBackendKind(), ComputeBackendKind::OpenCL);
        EXPECT_TRUE(hasCapability(renderer.getCapabilities(), RendererCapability::AnalyticRendering));

        auto submission = renderer.submitFrame(request);
        ASSERT_NE(submission, nullptr);
        EXPECT_EQ(submission->getStatus(), RenderSubmissionStatus::Succeeded);

        auto frame = submission->takeFrame();
        ASSERT_TRUE(frame.has_value());
        EXPECT_TRUE(frame->isValid());
        EXPECT_EQ(frame->freshness, request.freshness);
        EXPECT_FALSE(submission->takeFrame().has_value());
    }
}
