#include "compute/AmbientOcclusionConfig.h"
#include "compute/FieldConfig.h"
#include "compute/ShadowConfig.h"
#include "webgpu/WebGPUComputeRenderer.h"

#include "kernel/types.h"
#include "webgpu/WebGPUFrameBufferSet.h"
#include "webgpu/WebGPUFrameShaderComposer.h"

#include <atomic>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace gladius::webgpu
{
    namespace
    {
        [[nodiscard]] std::uint64_t hashWgsl(std::string_view const source) noexcept
        {
            std::uint64_t hash = 14695981039346656037ull;
            for (unsigned char const byte : source)
            {
                hash ^= static_cast<std::uint64_t>(byte);
                hash *= 1099511628211ull;
            }
            return hash == 0u ? 1u : hash;
        }

        class WebGPUAnalyticRenderScene final : public compute::IRenderScene
        {
          public:
            explicit WebGPUAnalyticRenderScene(
              std::shared_ptr<const compute::RenderSceneSnapshot> snapshot,
              std::shared_ptr<WebGPUScenePayloadBuffers const> scenePayloads)
                : m_snapshot{std::move(snapshot)}
                , m_scenePayloads{std::move(scenePayloads)}
            {
                                bool const hasMeshes = !m_snapshot->meshResources.empty();
                                bool const hasBeams = !m_snapshot->beamLatticeResources.empty();
                                bool const hasImages = !m_snapshot->imageResources.empty();
                                if (hasMeshes || hasBeams || hasImages)
                                {
                                        m_composedShader = WebGPUFrameShaderComposer::composeWithResourceSupport(
                                            m_snapshot->analyticEvaluatorWgsl,
                                            hasMeshes,
                                            hasBeams,
                                            hasImages,
                                            m_snapshot->translucencyEvaluatorWgsl);
                                }
                else
                {
                                        m_composedShader = WebGPUFrameShaderComposer::compose(
                                            m_snapshot->analyticEvaluatorWgsl, m_snapshot->translucencyEvaluatorWgsl);
                }
                                m_composedShaderHash = hashWgsl(m_composedShader);
                                m_parameterSnapshot = std::make_shared<const compute::RenderParameterSnapshot>(
                                    compute::RenderParameterSnapshot{.sceneGeneration = m_snapshot->sceneGeneration,
                                                                                                     .parameterGeneration = 0u,
                                                                                                     .values = m_snapshot->parameterValues});
            }

            [[nodiscard]] compute::ComputeBackendKind getBackendKind() const noexcept override
            {
                return compute::ComputeBackendKind::WebGPU;
            }

            [[nodiscard]] std::uint64_t getSceneGeneration() const noexcept override
            {
                return m_snapshot->sceneGeneration;
            }

            [[nodiscard]] compute::RendererCapability getCapabilities() const noexcept override
            {
                return m_snapshot->requiredCapabilities;
            }

            [[nodiscard]] bool updateParameterSnapshot(
              std::shared_ptr<const compute::RenderParameterSnapshot> snapshot) noexcept override
            {
                if (!snapshot || !snapshot->isValid() ||
                    snapshot->sceneGeneration != m_snapshot->sceneGeneration ||
                    snapshot->values.size() != m_snapshot->parameterValues.size())
                {
                    return false;
                }

                std::scoped_lock lock{m_parameterMutex};
                m_parameterSnapshot = std::move(snapshot);
                return true;
            }

            [[nodiscard]] compute::RenderSceneSnapshot const & getSnapshot() const noexcept
            {
                return *m_snapshot;
            }

            [[nodiscard]] std::shared_ptr<const compute::RenderSceneSnapshot>
            getSharedSnapshot() const noexcept
            {
                return m_snapshot;
            }

            [[nodiscard]] std::shared_ptr<const compute::RenderParameterSnapshot>
            getParameterSnapshot() const noexcept
            {
                std::scoped_lock lock{m_parameterMutex};
                return m_parameterSnapshot;
            }

            [[nodiscard]] std::string const & getComposedShader() const noexcept
            {
                return m_composedShader;
            }

            [[nodiscard]] std::uint64_t getComposedShaderHash() const noexcept
            {
                return m_composedShaderHash;
            }

            [[nodiscard]] std::shared_ptr<WebGPUScenePayloadBuffers const>
            getScenePayloads() const noexcept
            {
                return m_scenePayloads;
            }

            [[nodiscard]] std::pair<std::string, std::uint64_t> getPrebakeShader() const
            {
                std::scoped_lock lock{m_prebakeMutex};
                if (m_prebakeShader.empty())
                {
                    bool const hasMeshes = !m_snapshot->meshResources.empty();
                    bool const hasBeams = !m_snapshot->beamLatticeResources.empty();
                    bool const hasImages = !m_snapshot->imageResources.empty();
                    m_prebakeShader = WebGPUFrameShaderComposer::composeSdfPrebake(
                      m_snapshot->analyticEvaluatorWgsl, hasMeshes, hasBeams, hasImages);
                    m_prebakeShaderHash = hashWgsl(m_prebakeShader);
                }
                return {m_prebakeShader, m_prebakeShaderHash};
            }

          private:
            std::shared_ptr<const compute::RenderSceneSnapshot> m_snapshot;
            std::shared_ptr<WebGPUScenePayloadBuffers const> m_scenePayloads;
            mutable std::mutex m_parameterMutex;
            std::shared_ptr<const compute::RenderParameterSnapshot> m_parameterSnapshot;
            std::string m_composedShader;
            std::uint64_t m_composedShaderHash{0u};
            mutable std::mutex m_prebakeMutex;
            mutable std::string m_prebakeShader;
            mutable std::uint64_t m_prebakeShaderHash{0u};
        };

        class WebGPUFrameRenderSubmission final : public compute::IRenderSubmission
        {
          public:
            WebGPUFrameRenderSubmission(std::unique_ptr<compute::IFrameSubmission> submission,
                                        compute::RenderRequest request,
                                                                                std::shared_ptr<const compute::RenderSceneSnapshot> snapshot,
                                                                                std::shared_ptr<const compute::RenderParameterSnapshot>
                                                                                    parameterSnapshot)
                : m_submission{std::move(submission)}
                , m_request{std::move(request)}
                , m_snapshot{std::move(snapshot)}
                                , m_parameterSnapshot{std::move(parameterSnapshot)}
            {
            }

            [[nodiscard]] compute::RenderSubmissionStatus getStatus() const noexcept override
            {
                if (!m_submission)
                {
                    return compute::RenderSubmissionStatus::Failed;
                }
                if (m_cancelRequested.load(std::memory_order_acquire) &&
                    m_submission->getStatus() != compute::ComputeCompletionStatus::Pending)
                {
                    return compute::RenderSubmissionStatus::Cancelled;
                }

                switch (m_submission->getStatus())
                {
                case compute::ComputeCompletionStatus::Pending:
                    return compute::RenderSubmissionStatus::Pending;
                case compute::ComputeCompletionStatus::Succeeded:
                    return compute::RenderSubmissionStatus::Succeeded;
                case compute::ComputeCompletionStatus::Failed:
                default:
                    return compute::RenderSubmissionStatus::Failed;
                }
            }

            void progress() noexcept override
            {
                if (m_submission)
                {
                    m_submission->progress();
                }
            }

            void requestCancellation() noexcept override
            {
                m_cancelRequested.store(true, std::memory_order_release);
                if (m_submission)
                {
                    m_submission->requestCancellation();
                }
            }

            void wait() override
            {
                if (m_submission)
                {
                    m_submission->wait();
                }
            }

            [[nodiscard]] std::optional<compute::RenderFrame> takeFrame() override
            {
                if (getStatus() != compute::RenderSubmissionStatus::Succeeded)
                {
                    return std::nullopt;
                }

                auto result = m_submission->takeResult();
                if (!result.has_value())
                {
                    return std::nullopt;
                }

                return compute::RenderFrame{.width = result->width,
                                            .height = m_request.viewport.height,
                                            .firstRow = m_request.viewport.firstRow,
                                            .endRow = m_request.viewport.endRow,
                                            .freshness = m_request.freshness,
                                            .pixels = std::move(result->pixels),
                                            .gpuOutputHandle = std::move(result->gpuOutputHandle)};
            }

            [[nodiscard]] std::string getErrorMessage() const override
            {
                return m_submission ? m_submission->getErrorMessage() : "WebGPU frame submission is unavailable";
            }

            [[nodiscard]] std::optional<compute::FrameTiming> getFrameTiming() const override
            {
                return m_submission ? m_submission->getFrameTiming() : std::nullopt;
            }

            [[nodiscard]] std::optional<compute::FrameMetrics> getFrameMetrics() const override
            {
                return m_submission ? m_submission->getFrameMetrics() : std::nullopt;
            }

          private:
            std::unique_ptr<compute::IFrameSubmission> m_submission;
            compute::RenderRequest m_request;
            std::shared_ptr<const compute::RenderSceneSnapshot> m_snapshot;
            std::shared_ptr<const compute::RenderParameterSnapshot> m_parameterSnapshot;
            std::atomic_bool m_cancelRequested{false};
        };

        [[nodiscard]] compute::FrameRequest createFrameRequest(compute::RenderSceneSnapshot const & scene,
                                                               compute::RenderParameterSnapshot const & parameters,
                                                               std::string const & composedShader,
                                                               compute::RenderRequest const & request)
        {
            // A scene without a translucency channel must stay opaque even when the user
            // switched the feature on, so the flag is cleared for those snapshots.
            auto const translucencyActive = !scene.translucencyEvaluatorWgsl.empty();
            auto const renderingFlags = translucencyActive
                                            ? request.settings.flags
                                            : request.settings.flags & ~static_cast<std::uint32_t>(RF_ENABLE_TRANSLUCENCY);
            return {.width = request.viewport.width,
                    .height = request.viewport.height,
                    .firstRow = request.viewport.firstRow,
                    .endRow = request.viewport.endRow,
                    .eyePosition = request.camera.eyePosition,
                    .forwardDirection = request.camera.forwardDirection,
                    .rightDirection = request.camera.rightDirection,
                    .upDirection = request.camera.upDirection,
                    .projection = request.camera.projection,
                    .horizontalScale = request.frustum.horizontalScale,
                    .verticalScale = request.frustum.verticalScale,
                    .maxRaySteps = request.settings.maxRaySteps,
                    .maxTravelDistance = request.settings.maxTravelDistance,
                    .timeSeconds = request.settings.timeSeconds,
                    .sliceHeight = request.settings.sliceHeight,
                    .quality = request.settings.quality,
                    .normalOffset = request.settings.normalOffset,
                    .renderingFlags = renderingFlags,
                    .renderingMode = static_cast<std::uint32_t>(request.settings.mode),
                    .translucencyParams = {request.settings.translucencyReferenceThicknessMm,
                                           request.settings.translucencyInteriorStepSize,
                                           static_cast<float>(request.settings.translucencyMaxInteriorSteps),
                                           request.settings.translucencyFloor},
                    .ambientOcclusionParams = compute::packAmbientOcclusion(
                      compute::readAmbientOcclusion(request.settings),
                      (request.settings.flags & RF_FAST_AO) != 0u),
                    .shadowParams =
                      compute::packShadow(compute::readShadow(request.settings),
                                          (request.settings.flags & RF_FAST_SHADOW) != 0u),
                    .fieldParams = compute::packField(compute::readField(request.settings)),
                    .translucencyMaxSurfaces = translucencyActive ? request.settings.translucencyMaxSurfaces : 0u,
                    .planeIntersectionMode = request.settings.planeIntersectionMode,
                    .planeOriginMm = request.settings.planeOriginMm,
                    .planeNormal = request.settings.planeNormal,
                    .planeGridSpacingMm = request.settings.planeGridSpacingMm,
                    .modelBounds = request.modelBounds,
                    .boundsErrorBound = request.boundsErrorBound,
                    .collectGpuTiming = request.collectGpuTiming,
                    .collectMetrics = request.collectMetrics,
                    .skipCpuReadback = request.skipCpuReadback,
                    .maxPixelsPerDispatch = request.maxPixelsPerDispatch,
                    .workgroupShape = request.settings.workgroupShape,
                    .shaderSource = composedShader,
                    .parameterValues = parameters.values};
        }

        [[nodiscard]] std::shared_ptr<WebGPUScenePayloadBuffers>
        uploadScenePayloads(WebGPUComputeBackend & backend,
                            compute::RenderSceneSnapshot const & snapshot)
        {
            std::vector<std::vector<float>> meshTable;
            meshTable.reserve(snapshot.meshResources.size());
            for (auto const & mesh : snapshot.meshResources)
            {
                meshTable.push_back(mesh.data);
            }
            std::vector<std::vector<float>> beamTable;
            beamTable.reserve(snapshot.beamLatticeResources.size());
            for (auto const & beam : snapshot.beamLatticeResources)
            {
                beamTable.push_back(beam.data);
            }
            std::vector<std::vector<std::uint32_t>> imageTable;
            imageTable.reserve(snapshot.imageResources.size());
            for (auto const & image : snapshot.imageResources)
            {
                imageTable.push_back(image.data);
            }
            return backend.createScenePayloadBuffers(meshTable, beamTable, imageTable);
        }
    }

    WebGPUComputeRenderer::WebGPUComputeRenderer(std::shared_ptr<WebGPUComputeContext> context)
        : m_backend{std::make_shared<WebGPUComputeBackend>(std::move(context))}
    {
    }

    compute::ComputeBackendKind WebGPUComputeRenderer::getBackendKind() const noexcept
    {
        return compute::ComputeBackendKind::WebGPU;
    }

    compute::RendererCapability WebGPUComputeRenderer::getCapabilities() const noexcept
    {
        return compute::RendererCapability::AnalyticRendering |
               compute::RendererCapability::MeshSdf |
             compute::RendererCapability::BeamLattice |
               compute::RendererCapability::ImageSampling |
               compute::RendererCapability::ProgressiveRendering |
               compute::RendererCapability::LowResolutionPreview |
               compute::RendererCapability::FramePresentation |
               compute::RendererCapability::TranslucentRendering;
    }

    bool WebGPUComputeRenderer::isAvailable() const noexcept
    {
        return m_backend && m_backend->isAvailable();
    }

    compute::GpuDeviceProfile WebGPUComputeRenderer::getDeviceProfile() const noexcept
    {
        auto const context = getContext();
        if (!context)
        {
            return {};
        }

        auto const & capabilities = context->getDeviceCapabilities();
        compute::GpuDeviceProfile profile{};
        profile.available = capabilities.hasUsableLimits();
        profile.mobileClass = capabilities.isMobileClass();
        profile.subgroupMaxSize = capabilities.subgroupMaxSize;
        // Browser builds have no timestamp-query support, so GPU-pass duration cannot be measured
        // there and the tier policy must stay one tier conservative until calibrated.
        profile.gpuTimestampsAvailable = context->supportsTimestampQueries();
        return profile;
    }

    std::unique_ptr<compute::IRenderScene>
    WebGPUComputeRenderer::materializeScene(compute::RenderSceneSnapshot snapshot)
    {
        if (!isAvailable())
        {
            throw std::runtime_error("WebGPU renderer is unavailable");
        }
        if (!snapshot.isValid())
        {
            throw std::invalid_argument("WebGPU analytic scene snapshot is invalid");
        }
        if (!hasCapability(getCapabilities(), snapshot.requiredCapabilities))
        {
            throw std::invalid_argument("WebGPU renderer does not support the scene capabilities");
        }

        auto sharedSnapshot =
          std::make_shared<const compute::RenderSceneSnapshot>(std::move(snapshot));
        auto scenePayloads = uploadScenePayloads(*m_backend, *sharedSnapshot);
        return std::make_unique<WebGPUAnalyticRenderScene>(std::move(sharedSnapshot),
                                                           std::move(scenePayloads));
    }

    std::unique_ptr<compute::IRenderScene>
    WebGPUComputeRenderer::materializeScene(
      std::shared_ptr<const compute::RenderSceneSnapshot> snapshot)
    {
        if (!isAvailable())
        {
            throw std::runtime_error("WebGPU renderer is unavailable");
        }
        if (!snapshot || !snapshot->isValid())
        {
            throw std::invalid_argument("WebGPU analytic scene snapshot is invalid");
        }
        if (!hasCapability(getCapabilities(), snapshot->requiredCapabilities))
        {
            throw std::invalid_argument("WebGPU renderer does not support the scene capabilities");
        }

        auto scenePayloads = uploadScenePayloads(*m_backend, *snapshot);
        return std::make_unique<WebGPUAnalyticRenderScene>(std::move(snapshot),
                                                           std::move(scenePayloads));
    }

    std::unique_ptr<compute::IRenderSubmission>
    WebGPUComputeRenderer::submitFrame(compute::IRenderScene const & scene, compute::RenderRequest request)
    {
        if (!request.isValid())
        {
            throw std::invalid_argument("WebGPU render request is invalid");
        }
        auto const * analyticScene = dynamic_cast<WebGPUAnalyticRenderScene const *>(&scene);
        if (analyticScene == nullptr || analyticScene->getBackendKind() != getBackendKind())
        {
            throw std::invalid_argument("WebGPU renderer received a scene from another backend");
        }

        auto const parameterSnapshot = analyticScene->getParameterSnapshot();
        if (!parameterSnapshot || !parameterSnapshot->isValid() ||
            parameterSnapshot->sceneGeneration != analyticScene->getSceneGeneration())
        {
            throw std::invalid_argument("WebGPU scene has no valid runtime parameter snapshot");
        }

        auto frameRequest = createFrameRequest(analyticScene->getSnapshot(),
                                               *parameterSnapshot,
                                               analyticScene->getComposedShader(),
                                               request);
        auto scenePayloads = analyticScene->getScenePayloads();
        WebGPUFrameSubmissionOptions options{
          .scenePayloads = scenePayloads,
          .sceneResourceId = scenePayloads ? std::optional<std::uint64_t>{scenePayloads->resourceId}
                                           : std::nullopt,
          .parameterGeneration = parameterSnapshot->parameterGeneration,
          .shaderHash = analyticScene->getComposedShaderHash()};
        auto frameSubmission = m_backend->submitFrame(std::move(frameRequest), std::move(options));
        return std::make_unique<WebGPUFrameRenderSubmission>(std::move(frameSubmission),
                                                             std::move(request),
                                                             analyticScene->getSharedSnapshot(),
                                                             parameterSnapshot);
    }

    std::unique_ptr<compute::IRenderSubmission> WebGPUComputeRenderer::submitFrame(compute::RenderRequest)
    {
        throw std::runtime_error("WebGPU renderer requires a materialized scene");
    }

    std::unique_ptr<compute::IRenderSubmission> WebGPUComputeRenderer::submitSdfPrecomputation(
      compute::IRenderScene const & scene,
      compute::RenderBounds const & bounds,
      std::uint32_t const gridSize,
      std::uint64_t const parameterGeneration,
      std::uint32_t const voxelsPerSlab)
    {
        if (!m_backend || !m_backend->isAvailable() || !bounds.isValid())
        {
            return nullptr;
        }
        auto const * analyticScene = dynamic_cast<WebGPUAnalyticRenderScene const *>(&scene);
        if (analyticScene == nullptr || analyticScene->getBackendKind() != getBackendKind())
        {
            return nullptr;
        }
        auto const parameterSnapshot = analyticScene->getParameterSnapshot();
        if (!parameterSnapshot || !parameterSnapshot->isValid())
        {
            return nullptr;
        }
        auto const & snapshot = analyticScene->getSnapshot();
        auto [prebakeShader, prebakeShaderHash] = analyticScene->getPrebakeShader();

        SdfPrebakeRequest request{};
        request.shaderSource = std::move(prebakeShader);
        request.shaderHash = prebakeShaderHash;
        request.parameters = parameterSnapshot->values;
        request.scenePayloads = analyticScene->getScenePayloads();
        request.bounds = bounds;
        request.gridSize = gridSize;
        request.sceneGeneration = snapshot.sceneGeneration;
        request.parameterGeneration = parameterGeneration;
        request.voxelsPerSlab = voxelsPerSlab;
        return m_backend->submitSdfPrecomputation(std::move(request));
    }

    void WebGPUComputeRenderer::invalidatePrecomputedSdf() noexcept
    {
        if (m_backend)
        {
            m_backend->invalidatePrecomputedSdf();
        }
    }
}
