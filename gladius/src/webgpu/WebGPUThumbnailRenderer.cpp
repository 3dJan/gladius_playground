#include "webgpu/WebGPUThumbnailRenderer.h"

#include "compute/ComputeRendererFactory.h"
#include "compute/IBoundsService.h"
#include "compute/RenderBackendSession.h"
#include "kernel/types.h"
#include "nodes/Assembly.h"
#include "webgpu/WebGPUBrowserGuard.h"
#include "ui/OrbitalCamera.h"
#include "webgpu/WebGPUComputeContext.h"
#include "webgpu/WebGPUComputeRenderer.h"
#include "webgpu/WebGPUBoundsService.h"

#include <algorithm>
#include <limits>
#include <lodepng.h>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace gladius::webgpu
{
    namespace
    {
        constexpr std::uint32_t BOUNDS_RESOLUTION = 64u;
        constexpr std::uint32_t BOUNDS_TILE_SIZE = 32u;

        /// @brief Probed model bounds together with the probe's conservative error bound.
        struct ThumbnailBounds
        {
            compute::RenderBounds bounds;
            std::optional<float> errorBound{};
        };

        [[nodiscard]] ThumbnailBounds determineBounds(
          compute::RenderBackendSession & session,
          std::uint64_t const sceneGeneration)
        {
            ThumbnailBounds fallback{.bounds = {.min = {0.0f, 0.0f, 0.0f},
                                                .max = {400.0f, 400.0f, 400.0f}}};
            auto * const boundsService = session.getBoundsService();
            if (boundsService == nullptr || !boundsService->isAvailable())
            {
                return fallback;
            }

            compute::BoundsRequest request;
            request.freshness.sceneGeneration = sceneGeneration;
            request.probeSettings.resolution = {BOUNDS_RESOLUTION,
                                                 BOUNDS_RESOLUTION,
                                                 BOUNDS_RESOLUTION};
            request.probeSettings.tileSize = {BOUNDS_TILE_SIZE,
                                              BOUNDS_TILE_SIZE,
                                              BOUNDS_TILE_SIZE};

            auto submission = boundsService->submit(std::move(request));
            submission->wait();
            auto result = submission->takeResult();
            if (result.has_value() && result->isUsable())
            {
                return {.bounds = *result->modelBounds, .errorBound = result->errorBound};
            }
            return fallback;
        }

        [[nodiscard]] compute::RenderRequest createRequest(
          ThumbnailBounds const & bounds,
          std::uint32_t const width,
          std::uint32_t const height,
          std::uint64_t const sceneGeneration,
          std::optional<compute::RenderCamera> camera,
          compute::RenderSettingsSnapshot const & settings)
        {
            BoundingBox const cameraBounds{{bounds.bounds.min[0], bounds.bounds.min[1], bounds.bounds.min[2], 0.0f},
                                           {bounds.bounds.max[0], bounds.bounds.max[1], bounds.bounds.max[2], 0.0f}};
            if (!camera.has_value())
            {
                ui::OrbitalCamera orbitalCamera;
                orbitalCamera.setAngle(0.6f, -2.0f);
                orbitalCamera.setLookAt({(bounds.bounds.min[0] + bounds.bounds.max[0]) * 0.5f,
                                         (bounds.bounds.min[1] + bounds.bounds.max[1]) * 0.5f,
                                         (bounds.bounds.min[2] + bounds.bounds.max[2]) * 0.5f});
                orbitalCamera.snapToTarget();
                orbitalCamera.adjustDistanceToTarget(cameraBounds,
                                                     static_cast<float>(width),
                                                     static_cast<float>(height),
                                                     ui::OrbitalCamera::NEUTRAL_PROJECTION_SCALE);
                orbitalCamera.snapToTarget();

                auto const eye = orbitalCamera.getEyePosition();
                auto const matrix = orbitalCamera.computeModelViewPerspectiveMatrix();
                camera = compute::RenderCamera{
                  .eyePosition = {eye.x, eye.y, eye.z},
                  .forwardDirection = {matrix.s8, matrix.s9, matrix.sa},
                  .rightDirection = {matrix.s0, matrix.s1, matrix.s2},
                  .upDirection = {matrix.s4, matrix.s5, matrix.s6}};
            }

            compute::RenderFrustum frustum{
              .horizontalScale = 0.5f,
              .verticalScale = 0.5f * static_cast<float>(height) / static_cast<float>(width)};
            if (camera->projection == compute::ProjectionMode::Orthographic)
            {
                float const aspect = static_cast<float>(height) / static_cast<float>(width);
                if (settings.orthoWidthMm > 0.0f)
                {
                    frustum.horizontalScale = settings.orthoWidthMm;
                    frustum.verticalScale = settings.orthoHeightMm > 0.0f
                                              ? settings.orthoHeightMm
                                              : settings.orthoWidthMm * aspect;
                }
                else
                {
                    float minR = std::numeric_limits<float>::max();
                    float maxR = std::numeric_limits<float>::lowest();
                    float minU = std::numeric_limits<float>::max();
                    float maxU = std::numeric_limits<float>::lowest();
                    for (int ix = 0; ix < 2; ++ix)
                    {
                        float const cx = (ix == 0) ? bounds.bounds.min[0] : bounds.bounds.max[0];
                        for (int iy = 0; iy < 2; ++iy)
                        {
                            float const cy = (iy == 0) ? bounds.bounds.min[1] : bounds.bounds.max[1];
                            for (int iz = 0; iz < 2; ++iz)
                            {
                                float const cz =
                                  (iz == 0) ? bounds.bounds.min[2] : bounds.bounds.max[2];
                                float const r = cx * camera->rightDirection[0] +
                                                cy * camera->rightDirection[1] +
                                                cz * camera->rightDirection[2];
                                float const u = cx * camera->upDirection[0] +
                                                cy * camera->upDirection[1] +
                                                cz * camera->upDirection[2];
                                minR = std::min(minR, r);
                                maxR = std::max(maxR, r);
                                minU = std::min(minU, u);
                                maxU = std::max(maxU, u);
                            }
                        }
                    }
                    constexpr float kOrthoPadding = 1.15f;
                    float spanR = std::max(maxR - minR, 1.0f) * kOrthoPadding;
                    float spanU = std::max(maxU - minU, 1.0f) * kOrthoPadding;
                    if (spanU < spanR * aspect)
                    {
                        spanU = spanR * aspect;
                    }
                    else
                    {
                        spanR = spanU / aspect;
                    }
                    frustum.horizontalScale = spanR;
                    frustum.verticalScale = spanU;
                }
            }

            return {.camera = *camera,
                    .frustum = frustum,
                    .settings = settings,
                    .modelBounds = bounds.bounds,
                    .boundsErrorBound = bounds.errorBound,
                    .viewport = {.width = width,
                                 .height = height,
                                 .firstRow = 0u,
                                 .endRow = height},
                    .freshness = {.sceneGeneration = sceneGeneration}};
        }

        [[nodiscard]] PlainImage encodeFrameToPng(compute::RenderFrame const & frame,
                                                  std::uint32_t const width,
                                                  std::uint32_t const height)
        {
            if (!frame.isValid() || frame.firstRow != 0u || frame.endRow != height ||
                frame.width != width || frame.height != height)
            {
                throw std::runtime_error("WebGPU thumbnail render returned an invalid frame");
            }

            std::vector<unsigned char> rgba;
            rgba.reserve(frame.pixels.size() * 4u);
            for (auto const pixel : frame.pixels)
            {
                rgba.push_back(static_cast<unsigned char>(pixel & 0xffu));
                rgba.push_back(static_cast<unsigned char>((pixel >> 8u) & 0xffu));
                rgba.push_back(static_cast<unsigned char>((pixel >> 16u) & 0xffu));
                rgba.push_back(static_cast<unsigned char>((pixel >> 24u) & 0xffu));
            }

            PlainImage image;
            image.width = width;
            image.height = height;
            auto const error = lodepng::encode(image.data, rgba, width, height);
            if (error != 0u)
            {
                throw std::runtime_error("Unable to encode WebGPU thumbnail PNG: " +
                                         std::string{lodepng_error_text(error)});
            }
            return image;
        }
    } // namespace

    PlainImage WebGPUThumbnailRenderer::renderPng(
      std::shared_ptr<WebGPUComputeContext> context,
      nodes::Assembly & assembly,
      ResourceManager const & resourceManager,
      std::uint32_t const width,
      std::uint32_t const height,
      std::uint64_t const sceneGeneration,
      std::optional<compute::RenderCamera> camera,
      compute::RenderSettingsSnapshot settings)
    {
        if (width == 0u || height == 0u)
        {
            throw std::invalid_argument("WebGPU thumbnail dimensions must be greater than zero");
        }
        if (!context || !context->isValid())
        {
            throw std::runtime_error("WebGPU thumbnail context is unavailable");
        }
        if (!assembly.assemblyModel())
        {
            throw std::runtime_error("WebGPU thumbnail requires an assembly model");
        }

        auto boundsService = std::make_shared<WebGPUBoundsService>(context);
        compute::RenderBackendSession session{
          std::make_unique<WebGPUComputeRenderer>(context), std::move(boundsService)};
        auto snapshot = compute::ComputeRendererFactory::materializeScene(
          &assembly,
          *assembly.assemblyModel(),
          std::max<std::uint64_t>(sceneGeneration, 1u),
          &resourceManager);
        {
            WebGPUComputeContext::DeviceLock const deviceLock(*context);
            if (!session.replaceScene(std::move(snapshot)))
            {
                throw std::runtime_error("Unable to materialize WebGPU thumbnail scene: " +
                                         session.getErrorMessage());
            }
        }

        auto const generation = session.getSceneGeneration();
        auto const bounds = determineBounds(session, generation);
        auto submission = session.submitFrame(
          createRequest(bounds, width, height, generation, std::move(camera), settings));
        submission->wait();
        if (submission->getStatus() != compute::RenderSubmissionStatus::Succeeded)
        {
            throw std::runtime_error("WebGPU thumbnail render failed: " +
                                     submission->getErrorMessage());
        }

        auto frame = submission->takeFrame();
        if (!frame.has_value())
        {
            throw std::runtime_error("WebGPU thumbnail render returned an invalid frame");
        }

        return encodeFrameToPng(*frame, width, height);
    }

    PlainImage WebGPUThumbnailRenderer::renderPng(
      std::shared_ptr<WebGPUComputeContext> context,
      std::shared_ptr<const compute::RenderSceneSnapshot> sceneSnapshot,
      compute::RenderBounds modelBounds,
      std::uint32_t const width,
      std::uint32_t const height,
      std::function<bool()> shouldCancel)
    {
#ifdef __EMSCRIPTEN__
        (void)context;
        (void)sceneSnapshot;
        (void)modelBounds;
        (void)width;
        (void)height;
        (void)shouldCancel;
        throw makeBrowserBlockingUnavailableError("WebGPU thumbnail rendering");
#else
        auto const pumpEvents = [&context]()
        {
            if (context && context->isValid())
            {
                context->processEvents();
            }
        };
        auto task = renderPngAsync(context,
                                   std::move(sceneSnapshot),
                                   modelBounds,
                                   width,
                                   height,
                                   {},
                                   std::move(shouldCancel));
        return compute::runBlocking(std::move(task), pumpEvents);
#endif
    }

    compute::AsyncTask<PlainImage> WebGPUThumbnailRenderer::renderPngAsync(
      std::shared_ptr<WebGPUComputeContext> context,
      std::shared_ptr<const compute::RenderSceneSnapshot> sceneSnapshot,
      compute::RenderBounds modelBounds,
      std::uint32_t const width,
      std::uint32_t const height,
      compute::RenderSettingsSnapshot settings,
      std::function<bool()> shouldCancel,
      std::optional<compute::RenderCamera> camera)
    {
        if (width == 0u || height == 0u)
        {
            throw std::invalid_argument("WebGPU thumbnail dimensions must be greater than zero");
        }
        if (!context || !context->isValid())
        {
            throw std::runtime_error("WebGPU thumbnail context is unavailable");
        }
        if (!sceneSnapshot || !sceneSnapshot->isValid())
        {
            throw std::invalid_argument("WebGPU thumbnail scene snapshot is invalid");
        }
        if (!modelBounds.isValid())
        {
            throw std::invalid_argument("WebGPU thumbnail model bounds are invalid");
        }
        if (shouldCancel && shouldCancel())
        {
            throw std::runtime_error("WebGPU thumbnail render was cancelled");
        }

        auto const sceneGeneration = sceneSnapshot->sceneGeneration;
        WebGPUComputeRenderer renderer(context);
        std::unique_ptr<compute::IRenderScene> scene;
        {
            WebGPUComputeContext::DeviceLock const deviceLock(*context);
            scene = renderer.materializeScene(std::move(sceneSnapshot));
        }

        auto const request = createRequest(ThumbnailBounds{.bounds = modelBounds},
                                           width,
                                           height,
                                           sceneGeneration,
                                           std::move(camera),
                                           settings);
        auto submission = renderer.submitFrame(*scene, request);
        bool cancellationRequested = false;
        while (submission->getStatus() == compute::RenderSubmissionStatus::Pending)
        {
            if (shouldCancel && shouldCancel())
            {
                cancellationRequested = true;
                submission->requestCancellation();
            }
            submission->progress();
            if (submission->getStatus() == compute::RenderSubmissionStatus::Pending)
            {
                co_await compute::AsyncYield{};
            }
        }

        auto const status = submission->getStatus();
        if (cancellationRequested || status == compute::RenderSubmissionStatus::Cancelled)
        {
            throw std::runtime_error("WebGPU thumbnail render was cancelled");
        }
        if (status != compute::RenderSubmissionStatus::Succeeded)
        {
            throw std::runtime_error("WebGPU thumbnail render failed: " +
                                     submission->getErrorMessage());
        }

        auto frame = submission->takeFrame();
        if (!frame.has_value())
        {
            throw std::runtime_error("WebGPU thumbnail render returned an invalid frame");
        }
        co_return encodeFrameToPng(*frame, width, height);
    }
} // namespace gladius::webgpu