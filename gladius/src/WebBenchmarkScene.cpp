#if defined(__EMSCRIPTEN__) && defined(GLADIUS_ENABLE_WEBGPU)

#include "WebBenchmarkScene.h"

#include "Document.h"
#include "EventLogger.h"
#include "compute/ComputeRendererFactory.h"
#include "compute/IComputeBackend.h"
#include "kernel/types.h"
#include "nodes/Assembly.h"
#include "ui/OrbitalCamera.h"
#include "webgpu/WebGPUBoundsService.h"
#include "webgpu/WebGPUComputeContext.h"
#include "webgpu/WebGPUComputeRenderer.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace gladius
{
    compute::RenderSettingsSnapshot createWebBenchHqSettings()
    {
        return {.flags = RF_SHOW_BUILDPLATE | RF_SHOW_COORDINATE_SYSTEM | RF_ENABLE_TRANSLUCENCY,
                .normalOffset = 0.0001f,
                .maxRaySteps = compute::DEFAULT_RAY_STEPS,
                .previewMaxRaySteps = compute::DEFAULT_PREVIEW_RAY_STEPS,
                .maxTravelDistance = compute::DEFAULT_TRAVEL_DISTANCE_MM};
    }

    compute::RenderSettingsSnapshot createWebBenchLqSettings()
    {
        auto settings = createWebBenchHqSettings();
        settings.flags |= RF_FAST_SHADOW | RF_FAST_AO | RF_COARSE_REFINEMENT;
        settings.maxRaySteps = 300u;
        settings.previewMaxRaySteps = 300u;
        settings.normalOffset = 0.0005f;
        settings.quality = 0.5f;
        settings.translucencyInteriorStepSize = 4.0f;
        settings.translucencyMaxInteriorSteps = 512u;
        settings.translucencyMaxSurfaces = 2u;
        return settings;
    }

    WebBenchmarkScene::WebBenchmarkScene(std::shared_ptr<webgpu::WebGPUComputeContext> context)
        : m_context{std::move(context)}
    {
    }

    void WebBenchmarkScene::load(std::filesystem::path const & modelPath)
    {
        if (!m_context || !m_context->isValid())
        {
            throw std::runtime_error("WebGPU benchmark context is unavailable: " +
                                     (m_context ? m_context->getErrorMessage() : "no context"));
        }

        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        auto document = std::make_shared<Document>(logger);
        document->load(modelPath);
        // Document::load only rebuilds the flattened graph; authored values must be copied in
        // explicitly, otherwise every runtime parameter would evaluate as zero.
        document->updateFlatAssemblyParameterValues();

        auto assembly = document->getAssembly();
        auto flatAssembly = document->getFlatAssembly();
        if (assembly == nullptr || assembly->assemblyModel() == nullptr)
        {
            throw std::runtime_error("Benchmark model has no assembly: " + modelPath.string());
        }

        auto const generation = std::max<std::uint64_t>(document->structuralEditEpoch(), 1u);
        std::string materializationError;
        auto snapshot = flatAssembly != nullptr && flatAssembly->assemblyModel()
                          ? compute::ComputeRendererFactory::materializeRuntimeFlatScene(
                              *flatAssembly, generation, &document->getResourceManager(),
                              &materializationError)
                          : compute::ComputeRendererFactory::materializeRuntimeScene(
                              *assembly, generation, &document->getResourceManager(),
                              &materializationError);
        if (!snapshot.isValid() && flatAssembly != nullptr)
        {
            snapshot = compute::ComputeRendererFactory::materializeRuntimeScene(
              *assembly, generation, &document->getResourceManager(), &materializationError);
        }
        if (!snapshot.isValid())
        {
            throw std::runtime_error("Unable to materialize benchmark scene: " + materializationError);
        }

        auto session = std::make_unique<compute::RenderBackendSession>(
          std::make_unique<webgpu::WebGPUComputeRenderer>(m_context),
          std::make_shared<webgpu::WebGPUBoundsService>(m_context));
        {
            webgpu::WebGPUComputeContext::DeviceLock const deviceLock{*m_context};
            if (!session->replaceScene(std::move(snapshot), generation))
            {
                throw std::runtime_error("Unable to replace benchmark scene: " +
                                         session->getErrorMessage());
            }
            if (!session->updateParameterValues(*assembly, generation))
            {
                throw std::runtime_error("Unable to pack benchmark parameter values: " +
                                         session->getErrorMessage());
            }
        }

        m_document = std::move(document);
        m_session = std::move(session);
        m_modelBounds = {.min = {0.0f, 0.0f, 0.0f}, .max = {400.0f, 400.0f, 400.0f}};
        m_boundsErrorBound.reset();
        m_boundsFromProbe = false;
    }

    std::unique_ptr<compute::IBoundsSubmission> WebBenchmarkScene::submitBoundsProbe()
    {
        auto * const boundsService = m_session ? m_session->getBoundsService() : nullptr;
        if (boundsService == nullptr || !boundsService->isAvailable())
        {
            return nullptr;
        }

        // Deliberately identical to the native harness, including the request leaving
        // parameterGeneration at 0. The probe then reports "stale" and the framing falls back to the
        // 400 mm build volume, which is what every native corpus sample was measured with.
        // TODO: fix the generation stamp in WebGPURayMarchHarness.h and here together, otherwise a
        // browser run would measure a differently framed (and therefore not comparable) workload.
        // Parity with the native harness, including the stamp: because the published parameter
        // snapshot carries the scene generation as its parameter generation, this request is
        // reported stale and both sides frame the model with the 400 mm default bounds.
        // TODO: fix the stamp in WebGPURayMarchHarness.h and here in one change; probing bounds on
        // only one side would measure a differently framed, and therefore not comparable, workload.
        auto request = compute::BoundsRequest{};
        request.freshness.sceneGeneration = getSceneGeneration();
        request.probeSettings.resolution = {64u, 64u, 64u};
        request.probeSettings.tileSize = {32u, 32u, 32u};
        return boundsService->submit(std::move(request));
    }

    void WebBenchmarkScene::applyBoundsResult(compute::BoundsResult const & result)
    {
        if (!result.isUsable() || !result.modelBounds.has_value())
        {
            return;
        }
        m_modelBounds = *result.modelBounds;
        m_boundsErrorBound = result.errorBound;
        m_boundsFromProbe = true;
    }

    std::unique_ptr<compute::IRenderSubmission>
    WebBenchmarkScene::submitFrame(std::uint32_t const width,
                                   std::uint32_t const height,
                                   compute::RenderSettingsSnapshot const & settings,
                                   bool const collectGpuTiming,
                                   bool const collectMetrics)
    {
        if (!m_session)
        {
            throw std::runtime_error("Benchmark scene has no render session");
        }
        return m_session->submitFrame(
          buildRequest(width, height, settings, collectGpuTiming, collectMetrics));
    }

    compute::RenderRequest
    WebBenchmarkScene::buildRequest(std::uint32_t const width,
                                    std::uint32_t const height,
                                    compute::RenderSettingsSnapshot const & settings,
                                    bool const collectGpuTiming,
                                    bool const collectMetrics) const
    {
        // Identical camera framing to the native harness so both measure the same workload.
        BoundingBox const cameraBounds{
          {m_modelBounds.min[0], m_modelBounds.min[1], m_modelBounds.min[2], 0.0f},
          {m_modelBounds.max[0], m_modelBounds.max[1], m_modelBounds.max[2], 0.0f}};
        ui::OrbitalCamera orbitalCamera;
        orbitalCamera.setAngle(0.6f, -2.0f);
        orbitalCamera.setLookAt({(m_modelBounds.min[0] + m_modelBounds.max[0]) * 0.5f,
                                 (m_modelBounds.min[1] + m_modelBounds.max[1]) * 0.5f,
                                 (m_modelBounds.min[2] + m_modelBounds.max[2]) * 0.5f});
        orbitalCamera.snapToTarget();
        orbitalCamera.adjustDistanceToTarget(cameraBounds,
                                             static_cast<float>(width),
                                             static_cast<float>(height),
                                             ui::OrbitalCamera::NEUTRAL_PROJECTION_SCALE);
        orbitalCamera.snapToTarget();

        auto const eye = orbitalCamera.getEyePosition();
        auto const matrix = orbitalCamera.computeModelViewPerspectiveMatrix();
        return compute::RenderRequest{
          .camera = {.eyePosition = {eye.x, eye.y, eye.z},
                     .forwardDirection = {matrix.s8, matrix.s9, matrix.sa},
                     .rightDirection = {matrix.s0, matrix.s1, matrix.s2},
                     .upDirection = {matrix.s4, matrix.s5, matrix.s6}},
          .frustum = {.horizontalScale = 0.5f,
                      .verticalScale = 0.5f * static_cast<float>(height) / static_cast<float>(width)},
          .settings = settings,
          .modelBounds = m_modelBounds,
          .boundsErrorBound = m_boundsErrorBound,
          .viewport = {.width = width,
                       .height = height,
                       .firstRow = 0u,
                       .endRow = height},
          .freshness = {.sceneGeneration = getSceneGeneration()},
          .collectGpuTiming = collectGpuTiming,
          .collectMetrics = collectMetrics};
    }

    std::uint64_t WebBenchmarkScene::getSceneGeneration() const noexcept
    {
        return m_session ? m_session->getSceneGeneration() : 0u;
    }

    compute::RenderBounds const & WebBenchmarkScene::getModelBounds() const noexcept
    {
        return m_modelBounds;
    }

    std::string WebBenchmarkScene::describeModelBounds() const
    {
        return m_boundsFromProbe ? "probe" : "fallback";
    }
}

#endif
