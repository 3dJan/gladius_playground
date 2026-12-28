#include "Document.h"
#include <typeindex>

#include "io/3mf/Lib3mfLoader.h"
#include "io/CancellationToken.h"
#include "io/MeshExportJob.h"

#include "BackupManager.h"
#include "ContourExtractor.h"
#include "FileChooser.h"
#include "FileSystemUtils.h"
#include "MeshBVH.h"
#include "Profiling.h"
#include "ResourceManager.h"
#include "SpatialMeshResource.h"
#include "TimeMeasurement.h"
#if defined(GLADIUS_ENABLE_OPENCL)
#include "ComputeContext.h"
#include "compute/ComputeCore.h"
#include "io/DualContouringStlExporter.h"
#include "io/ManifoldDualContouringStlExporter.h"
#if defined(GLADIUS_ENABLE_OPENVDB)
#include "io/MeshExporter.h"
#include "io/MeshExporter3mf.h"
#endif
#include "io/ShellExporter.h"
#endif
#include "compute/ApplicationComputeRuntime.h"
#include "compute/BoundsFailure.h"
#include "compute/RayMarchConfig.h"
#include "compute/TranslucencyConfig.h"
#if defined(GLADIUS_ENABLE_WEBGPU)
#include "compute/AnalyticRenderSceneSnapshotFactory.h"
#include "compute/IBoundsService.h"
#include "compute/RenderBackendSession.h"
#include "io/3mf/ColorCompatibilityPlanner.h"
#include "io/3mf/ColorQuantizer.h"
#include "io/3mf/ColorRegionizer.h"
#include "io/3mf/FaceColorSampler.h"
#include "io/3mf/IndexedTriangleMesh3mfWriter.h"
#include "io/3mf/MmuSegmentationWriter.h"
#include "io/3mf/PreparedDiscreteColorExport.h"
#include "io/3mf/IndexedTriangleMeshWritePrecision.h"
#include "io/IndexedTriangleMeshRepair.h"
#include "io/IndexedTriangleMeshWriter.h"
#include "webgpu/WebGPUBrowserGuard.h"
#include "webgpu/WebGPUContourGenerator.h"
#include "webgpu/WebGPUDualContouringExporter.h"
#include "webgpu/WebGPULayeredMarchingCubesExporter.h"
#include "webgpu/WebGPUManifoldDualContouringExporter.h"
#include "webgpu/WebGPUMeshColorSampler.h"
#include "webgpu/WebGPUProgramValidator.h"
#include "webgpu/WebGPUSdfEvaluationRequest.h"
#include "webgpu/WebGPUThumbnailRenderer.h"
#endif
#include "compute/PlaneIntersection.h"
#include "exceptions.h"
#if defined(GLADIUS_ENABLE_WEBGPU)
#include "webgpu/WebGPUSdfEvaluator.h"
#endif
#include "imguinodeeditor.h"
#include "io/3mf/BeamLatticeExporter.h"
#include "io/3mf/ImageExtractor.h"
#include "io/3mf/ImageStackCreator.h"
#include "io/3mf/LibraryMetadata.h"
#include "io/3mf/ResourceDependencyGraph.h"
#include "io/3mf/ResourceIdUtil.h" // for resourceIdToUniqueResourceId
#include "io/3mf/Writer3mf.h"
#include "io/ImporterVdb.h"
#if defined(GLADIUS_ENABLE_OPENVDB)
#include "io/VdbImporter.h"
#endif
#include "nodes/GraphFlattener.h"
#include "nodes/LowerFunctionGradient.h"
#include "nodes/LowerNormalizeDistanceField.h"
#include "nodes/Model.h"
#include "nodes/OptimizeOutputs.h"
#include "nodes/Validator.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fmt/format.h>
#include <functional>
#include <iostream>
#include <map>
#include <thread>
#include <utility>

#include <cmrc/cmrc.hpp>

CMRC_DECLARE(gladius_resources);

namespace gladius
{
    namespace
    {
        constexpr double kNanoVdbBudgetUtilization = 0.5;

#if defined(GLADIUS_ENABLE_OPENCL)
        /**
         * @brief Renders an OpenCL thumbnail, optionally overriding the translucency and ray-march
         * parts of the core's rendering settings for this single render only.
         *
         * The OpenCL backend keeps its rendering settings in its resource context instead of
         * receiving them per dispatch, so a one-off request has to be pushed and popped.
         */
        [[nodiscard]] PlainImage
          renderOpenClThumbnailPng(ComputeCore & core,
                                   std::optional<compute::RenderSettingsSnapshot> const & settings)
        {
            if (!settings.has_value())
            {
                return core.createThumbnailPng();
            }

            auto & renderingSettings = core.getResourceContext()->getRenderingSettings();
            auto const translucencyBackup = compute::readTranslucency(renderingSettings);
            auto const rayMarchBackup = compute::readRayMarch(renderingSettings);
            auto const flagsBackup = renderingSettings.flags;
            compute::applyTranslucency(renderingSettings, compute::readTranslucency(*settings));
            compute::applyRayMarch(renderingSettings, compute::readRayMarch(*settings));
            renderingSettings.flags |= static_cast<int>(settings->flags);
            try
            {
                auto const image = core.createThumbnailPng();
                renderingSettings.flags = flagsBackup;
                compute::applyTranslucency(renderingSettings, translucencyBackup);
                compute::applyRayMarch(renderingSettings, rayMarchBackup);
                return image;
            }
            catch (...)
            {
                renderingSettings.flags = flagsBackup;
                compute::applyTranslucency(renderingSettings, translucencyBackup);
                compute::applyRayMarch(renderingSettings, rayMarchBackup);
                throw;
            }
        }

        [[nodiscard]] std::vector<Lib3MF_uint8> renderOpenClThumbnailFromSnapshot(
          Document const & sourceDocument,
          std::filesystem::path const & scratchFilename,
          events::SharedLogger const & logger)
        {
            auto snapshot = sourceDocument.createSaveSnapshot();
            auto thumbnailInput = scratchFilename;
            thumbnailInput.replace_extension(".thumbnail.3mf");
            struct TemporaryFileCleanup
            {
                std::filesystem::path filename;

                ~TemporaryFileCleanup()
                {
                    std::error_code error;
                    std::filesystem::remove(filename, error);
                }
            } cleanup{thumbnailInput};

            io::Writer3mf snapshotWriter(logger);
            if (!snapshotWriter.save(thumbnailInput, snapshot, false))
            {
                throw std::runtime_error("Could not serialize the model snapshot for thumbnail rendering");
            }

            auto thumbnailContext = std::make_shared<ComputeContext>(EnableGLOutput::disabled);
            if (!thumbnailContext->isValid())
            {
                throw std::runtime_error("No valid compute context is available for thumbnail generation");
            }

            auto thumbnailCore = std::make_shared<ComputeCore>(
              thumbnailContext, RequiredCapabilities::ComputeOnly, logger);
            auto thumbnailDocument = std::make_shared<Document>(thumbnailCore);
            thumbnailDocument->setUiMode(false);
            thumbnailDocument->load(thumbnailInput);
            if (!thumbnailCore->prepareImageRendering())
            {
                throw std::runtime_error("The isolated thumbnail renderer could not prepare the snapshot model");
            }

            auto thumbnail = thumbnailCore->createThumbnailPng();
            return std::move(thumbnail.data);
        }
#endif

#if defined(GLADIUS_ENABLE_OPENCL)
        [[nodiscard]] NanoVdbBuildPolicy
        makeNanoVdbBuildPolicy(SharedComputeContext const & computeContext,
                               NanoVdbFailurePolicy const failurePolicy) noexcept
        {
            NanoVdbBuildPolicy policy{};
            policy.failurePolicy = failurePolicy;

            if (!computeContext)
            {
                return policy;
            }

            size_t const deviceGlobalMemBytes = computeContext->getDeviceGlobalMemBytes();
            size_t const deviceMaxAllocBytes = computeContext->getDeviceMaxAllocBytes();

            if (deviceGlobalMemBytes == 0u && deviceMaxAllocBytes == 0u)
            {
                return policy;
            }

            size_t budgetFromGlobal = 0u;
            if (deviceGlobalMemBytes != 0u)
            {
                budgetFromGlobal = static_cast<size_t>(
                  static_cast<double>(deviceGlobalMemBytes) * kNanoVdbBudgetUtilization);
            }

            if (deviceMaxAllocBytes == 0u)
            {
                policy.budgetBytes = budgetFromGlobal;
                return policy;
            }

            if (budgetFromGlobal == 0u)
            {
                policy.budgetBytes = deviceMaxAllocBytes;
                return policy;
            }

            policy.budgetBytes = std::min(deviceMaxAllocBytes, budgetFromGlobal);
            return policy;
        }
#endif

        [[nodiscard]] MeshSdfEvaluationConfig makeInteractivePreviewMeshSdfConfig(
          MeshSdfEvaluationConfig cfg) noexcept
        {
            cfg.method = MeshSdfMethod::PureBVH;
            cfg.fwnUseSignCache = false;
            return cfg;
        }

        [[nodiscard]] bool needsMeshSdfResourceUpdate(SpatialMeshResource const & resource,
                                                      MeshSdfEvaluationConfig const & cfg) noexcept
        {
            auto const & current = resource.evaluationConfig();
            return requiresMeshRebuild(current, cfg) ||
                   current.fwnUseSignCache != cfg.fwnUseSignCache ||
                   (current.method == MeshSdfMethod::FastWindingNumber &&
                    cfg.method == MeshSdfMethod::FastWindingNumber &&
                    current.fwnBeta != cfg.fwnBeta);
        }

        class ScopedNanoVdbFailurePolicy
        {
          public:
            ScopedNanoVdbFailurePolicy(std::atomic<NanoVdbFailurePolicy> & policy,
                                       NanoVdbFailurePolicy const next) noexcept
                : m_policy(policy)
                , m_previous(policy.exchange(next, std::memory_order_relaxed))
            {
            }

            ~ScopedNanoVdbFailurePolicy() noexcept
            {
                m_policy.store(m_previous, std::memory_order_relaxed);
            }

          private:
            std::atomic<NanoVdbFailurePolicy> & m_policy;
            NanoVdbFailurePolicy m_previous;
        };

        class ScopedLoadingFlag
        {
          public:
            explicit ScopedLoadingFlag(std::atomic<bool> & loading) noexcept
                : m_loading(loading)
            {
                m_loading.store(true, std::memory_order_relaxed);
            }

            ~ScopedLoadingFlag() noexcept
            {
                m_loading.store(false, std::memory_order_relaxed);
            }

          private:
            std::atomic<bool> & m_loading;
        };

    #if defined(GLADIUS_ENABLE_OPENCL)
        class ScopedOptimizedRenderCompilationDeferral
        {
          public:
            ScopedOptimizedRenderCompilationDeferral(ComputeCore & core, bool const active)
                : m_core(&core)
                , m_active(active)
                , m_previousOptimizedDeferred(active ? core.isOptimizedRenderCompilationDeferred()
                                                     : false)
                , m_previousSlicerDeferred(active ? core.isSlicerCompilationDeferred() : false)
            {
                if (m_active)
                {
                    m_core->setOptimizedRenderCompilationDeferred(true);
                    m_core->setSlicerCompilationDeferred(true);
                }
            }

            ~ScopedOptimizedRenderCompilationDeferral()
            {
                (void) restore();
            }

            /// Restore the previous settings and report whether any deferred compilation
            /// is allowed afterwards.
            [[nodiscard]] bool restore()
            {
                if (!m_active || m_restored || m_core == nullptr)
                {
                    return false;
                }

                m_core->setOptimizedRenderCompilationDeferred(m_previousOptimizedDeferred);
                m_core->setSlicerCompilationDeferred(m_previousSlicerDeferred);
                m_restored = true;
                return !m_previousOptimizedDeferred || !m_previousSlicerDeferred;
            }

          private:
            ComputeCore * m_core = nullptr;
            bool m_active = false;
            bool m_previousOptimizedDeferred = false;
            bool m_previousSlicerDeferred = false;
            bool m_restored = false;
        };
    #endif

        class ScopedMeshSdfEvaluationConfigOverride
        {
          public:
            ScopedMeshSdfEvaluationConfigOverride(Document & document,
                                                  MeshSdfEvaluationConfig const & cfg,
                                                  bool const active)
                : m_document(&document)
                , m_active(active)
                , m_previousConfig(active ? document.getMeshSdfEvaluationConfig()
                                          : MeshSdfEvaluationConfig{})
            {
                if (m_active)
                {
                    m_document->setMeshSdfEvaluationConfig(cfg);
                }
            }

            ~ScopedMeshSdfEvaluationConfigOverride()
            {
                restore();
            }

            void restore()
            {
                if (!m_active || m_restored || m_document == nullptr)
                {
                    return;
                }
                m_document->setMeshSdfEvaluationConfig(m_previousConfig);
                m_restored = true;
            }

          private:
            Document * m_document = nullptr;
            bool m_active = false;
            MeshSdfEvaluationConfig m_previousConfig{};
            bool m_restored = false;
        };
    }

    using namespace std;

    AssemblyToken Document::waitForAssemblyToken() const
    {
        return AssemblyToken(m_assemblyMutex);
    }

    OptionalAssemblyToken Document::requestAssemblyToken() const
    {
        if (!m_assemblyMutex.try_lock())
        {
            return {};
        }
        // The mutex is already owned here, so the token must adopt that ownership.
        // Constructing a lock_guard over the mutex would lock it a second time and deadlock.
        return std::make_optional<AssemblyToken>(m_assemblyMutex, std::adopt_lock);
    }

    void Document::resetGeneratorContext()
    {

        if (!m_assembly)
        {
            throw std::runtime_error("No assembly");
        }

        auto resourceContextPtr =
    #if defined(GLADIUS_ENABLE_OPENCL)
          m_core ? m_core->getResourceContext() : SharedResources{};
    #else
          SharedResources{};
    #endif
        m_generatorContext = std::make_unique<nodes::GeneratorContext>(
          resourceContextPtr, m_assembly->getFilename().remove_filename());
#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core)
        {
            m_generatorContext->computeContext = m_core->getComputeContext();
        }
#endif
        m_primitiveDateNeedsUpdate = true;
    }

    Document::Document(std::shared_ptr<ComputeCore> core)
        : m_core(std::move(core))
        , m_logger(
    #if defined(GLADIUS_ENABLE_OPENCL)
            m_core ? m_core->getSharedLogger() : events::SharedLogger{}
    #else
            events::SharedLogger{}
    #endif
          )
    {
    #if defined(GLADIUS_ENABLE_OPENCL)
        m_channels.push_back(
          BitmapChannel{"DownSkin",
                                                [&](float z_mm, Vector2 pixelSize_mm)
                                                {
                                                        if (!m_core)
                                                        {
                                                                throw std::runtime_error(
                                                                    "Down-skin generation is unavailable for the selected backend");
                                                        }
                                                        return m_core->generateDownSkinMap(z_mm, std::move(pixelSize_mm));
                                                }});

        m_channels.push_back(
          BitmapChannel{"UpSkin",
                                                [&](float z_mm, Vector2 pixelSize_mm)
                                                {
                                                        if (!m_core)
                                                        {
                                                                throw std::runtime_error(
                                                                    "Up-skin generation is unavailable for the selected backend");
                                                        }
                                                        return m_core->generateUpSkinMap(z_mm, std::move(pixelSize_mm));
                                                }});
                            #endif

        newModel();
        resetGeneratorContext();

        // Initialize backup manager
        m_backupManager.initialize();
    }

    Document::Document(events::SharedLogger logger)
        : m_logger(std::move(logger))
    {
        newModel();
        resetGeneratorContext();
        m_backupManager.initialize();
    }

    Document::~Document()
    {
#if defined(GLADIUS_ENABLE_WEBGPU)
        // Destroy the generator before any other members it may reference.
        m_webGpuContourGenerator.reset();
#endif
        // Join in-flight async workers before any member is destroyed. The workers
        // (refreshWorker / file-load) capture `this` and touch members such as
        // m_isLoading, m_loadingError and m_buildItems that are declared after the
        // future members. Relying on the implicit std::future destructors to join
        // would do so only after those later-declared members are already gone,
        // producing a use-after-free during shutdown.
        try
        {
            if (m_futureModelRefresh.valid())
            {
                m_futureModelRefresh.wait();
            }
        }
        catch (...)
        {
            // Never throw from a destructor.
        }

        try
        {
            if (m_futureFileLoad.valid())
            {
                m_futureFileLoad.wait();
            }
        }
        catch (...)
        {
            // Never throw from a destructor.
        }
    }

    bool Document::refreshModelAsync()
    {
#if !defined(GLADIUS_ENABLE_OPENCL)
        return false;
#else
        if (!m_assembly || !m_core)
        {
            return false;
        }

        // Run a lightweight graph sync + validation pass before scheduling any
        // background refresh work. This keeps invalid graphs from entering the
        // expensive payload/compile path and avoids transient "compiling"
        // states while the user is still resolving graph issues.
        if (!prepareAssemblyForRefresh())
        {
            return false;
        }

        return schedulePreparedModelRefresh();
#endif
    }

    bool Document::schedulePreparedModelRefresh()
    {
#if !defined(GLADIUS_ENABLE_OPENCL)
        return false;
#else
        // Signal compilation started on the UI thread BEFORE launching the worker.
        // This ensures isRendererReady() returns false immediately, preventing
        // render() from rendering a frame with stale state (flicker).
        // The worker also calls signalCompilationStarted() after acquiring the
        // compute token — that call is redundant but harmless.
        m_core->getMeshResourceState()->signalCompilationStarted();

        // saveBackup();
        {
            m_futureModelRefresh = std::async(std::launch::async,
                                              [&]()
                                              {
                                                  try
                                                  {
                                                      refreshWorker();
                                                  }
                                                  catch (std::exception const & e)
                                                  {
                                                      auto logger = getSharedLogger();
                                                      if (logger)
                                                      {
                                                          logger->addEvent(
                                                            {std::string(
                                                               "Background compilation failed: ") +
                                                               e.what(),
                                                             events::Severity::Error});
                                                      }
                                                      m_core->getMeshResourceState()
                                                        ->signalCompilationFinished();
                                                  }
                                              });
        }
        return true;
#endif
    }

    bool Document::prepareAssemblyForRefresh(nodes::ValidationContext const context)
    {
        if (!m_assembly)
        {
            return false;
        }

        std::lock_guard<std::mutex> const lock(m_assemblyMutex);
        return prepareAssemblyForRefreshLocked(context);
    }

    bool Document::prepareAssemblyForRefreshLocked(nodes::ValidationContext const context)
    {
        // The caller must hold the assembly mutex; the assembly mutex is not recursive.
        std::optional<std::string> syncError;
        try
        {
            m_assembly->updateInputsAndOutputs();
        }
        catch (std::exception const & e)
        {
            syncError = e.what();
        }

        markValidationDirty();
        bool const graphValid = validateAssemblyIfDirty(context);

        if (!syncError.has_value())
        {
            return graphValid;
        }

        nodes::ValidationIssue issue{};
        issue.message = *syncError;
        issue.type = nodes::IssueType::GraphSyncError;
        if (syncError->find("function") != std::string::npos ||
            syncError->find("Function") != std::string::npos)
        {
            issue.type = nodes::IssueType::FunctionNotFound;
        }
        issue.severity = nodes::IssueSeverity::Error;
        issue.fixSuggestion = nodes::getFixSuggestion(issue.type);
        issue.modelId = 0u;
        issue.nodeId = {};
        m_issueList.add(std::move(issue));

        if (context != nodes::ValidationContext::Interactive)
        {
            auto logger = getSharedLogger();
            if (logger)
            {
                logger->addEvent({*syncError, events::Severity::Error});
            }
        }

        return false;
    }

    void Document::loadAllMeshResources()
    {
        io::Importer3mf importer{getSharedLogger()};
        importer.setMeshRepairConfig(m_meshRepairConfig);
        importer.setMeshSdfEvaluationConfig(m_meshSdfEvaluationConfig);
        importer.setNanoVdbBuildPolicy(getNanoVdbBuildPolicy());

        if (!m_3mfmodel)
        {
            return;
        }

                auto dependencyGraph = getResourceDependencyGraphSnapshot();
                if (dependencyGraph)
        {
            ZoneScopedN("Document::loadReachableMeshResources");
            importer.loadMeshes(
              m_3mfmodel,
              *this,
                            dependencyGraph->getAllRequiredResourceIdsForBuildItems());
            return;
        }

        // The normal load path builds this graph before mesh extraction so
        // unused mesh resources can be skipped. If this fallback path is used,
        // keep loading all meshes rather than risking missing geometry.
         assert(dependencyGraph &&
               "Resource dependency graph should be built before loading meshes");
        importer.loadMeshes(m_3mfmodel, *this);
    }

    void Document::refreshWorker(RefreshMode const refreshMode)
    {
#if !defined(GLADIUS_ENABLE_OPENCL)
        (void) refreshMode;
        return;
#else
        ProfileFunction;

        auto meshResourceState = m_core->getMeshResourceState();

        // Capture the structural edit epoch at the start of this worker run.
        // If a new structural edit arrives while we're working, the epoch will
        // differ and we can exit early instead of completing stale work.
        auto const startEpoch = m_structuralEditEpoch.load(std::memory_order_acquire);
        auto const isStale = [this, startEpoch]()
        {
            return m_structuralEditEpoch.load(std::memory_order_acquire) != startEpoch;
        };

        if (isStale())
        {
            meshResourceState->signalCompilationFinished();
            return;
        }

        // Validate before taking the compute token so invalid graphs can fail
        // fast without waiting on in-flight GPU work.
        if (!prepareAssemblyForRefresh())
        {
            meshResourceState->signalCompilationFinished();
            return;
        }

        if (isStale())
        {
            meshResourceState->signalCompilationFinished();
            return;
        }

        auto computeToken = m_core->waitForComputeToken();
        ScopedOptimizedRenderCompilationDeferral optimizedRenderDeferral{
          *m_core,
          refreshMode == RefreshMode::InteractiveFirst};

        meshResourceState->signalCompilationStarted();

        // Build the lightweight 3MF resource dependency graph before extracting
        // mesh geometry, so loadAllMeshResources() can skip meshes that are not
        // reachable from any build item. Large unused meshes then no longer
        // contribute BVH/repair/payload work on first frame.
        rebuildResourceDependencyGraph();
        loadAllMeshResources();

        if (auto pendingMeshSdfConfig = takePendingMeshSdfEvaluationConfig())
        {
            if (applyMeshSdfEvaluationConfigToResources(*pendingMeshSdfConfig) > 0u)
            {
                m_primitiveDateNeedsUpdate = true;
            }
        }

        {
            // These graph mutations are read by the UI traversal, so they need the assembly token.
            // We already hold the compute token, keeping the established compute -> assembly order.
            auto assemblyToken = waitForAssemblyToken();
            updateParameterRegistration();
            updateParameter();
            m_parameterDirty = true;
            m_contoursDirty = true;
        }

        if (isStale())
        {
            meshResourceState->signalCompilationFinished();
            return;
        }

        {
            // Snapshot the flat assembly under the same protection. The token is released before
            // refreshProgram()/recompileIfRequired() so the UI can keep reading while the GPU works.
            auto assemblyToken = waitForAssemblyToken();
            updateFlatAssembly();
        }

        m_core->refreshProgram(m_flatAssembly);

        // Use non-blocking compilation with polling
        m_core->recompileIfRequired();

        auto const shouldWaitForInitialCompilation = [this, refreshMode]()
        {
            if (refreshMode == RefreshMode::InteractiveFirst)
            {
                return !m_core->isRenderProgramReady() && m_core->isCompilationInProgress();
            }
            return m_core->isCompilationInProgress();
        };

        // Wait for the compilation needed by this refresh mode. Interactive-first only needs the
        // preview render program; slicer/optimized work can continue after the first frame.
        while (shouldWaitForInitialCompilation())
        {
            if (isStale())
            {
                // Wait for the in-flight GPU compile needed by this refresh mode to finish so
                // ModelState stays consistent. The GPU work is already submitted — waiting here
                // avoids signalling "finished" while required programs are still being compiled by
                // the driver.
                while (shouldWaitForInitialCompilation())
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                meshResourceState->signalCompilationFinished();
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        // One more pass ensures ProgramManager updates its internal ModelState flags
        // (signalCompilationFinished) so subsequent steps observe up-to-date slicer state.
        m_core->recompileIfRequired();

        if (refreshMode != RefreshMode::InteractiveFirst)
        {
            // Don't invalidate SDF - let it stay valid during recomputation to avoid flicker
            // The async computation will atomically replace it
            m_core->resetBoundingBox();

            // Launch async SDF precomputation with OpenCL events
            auto const & queue = m_core->getComputeContext()->GetQueue();
            cl::Event sdfEvent = m_core->precomputeSdfAsync(queue);
            bool const sdfEventValid = sdfEvent() != nullptr;

            bool sdfUpdated = false;
            bool sdfUpdatedViaAsync = false;

            // Wait for SDF computation to complete (non-blocking on CPU, async on GPU)
            if (sdfEventValid)
            {
                sdfEvent.wait();
                sdfUpdated = true;
                sdfUpdatedViaAsync = true;
            }
            else
            {
                // Fallback to synchronous computation if async launch failed
                if (m_core->precomputeSdfForWholeBuildPlatform())
                {
                    sdfUpdated = true;
                }
                else {}
            }

            if (sdfUpdated)
            {
                m_core->setSdfValid(true);
                if (sdfUpdatedViaAsync)
                {
                    // Now that the SDF exists, update the bounding box serially (still off the UI
                    // thread)
                    m_core->updateBBox();
                }
            }
            else
            {
                m_core->invalidatePreCompSdf("refreshWorkerFailure");
            }
        }
        else
        {
            m_core->invalidatePreCompSdf("interactiveFirstInitialPreview");
        }

        if (optimizedRenderDeferral.restore())
        {
            // Start the fully compiled render program only after the command-stream preview and
            // initial SDF work are ready. The first visible frame after loading a 3MF can then use
            // the interactive backend while optimized OpenCL compilation continues in the
            // background.
            m_core->recompileIfRequired();
        }

        meshResourceState->signalCompilationFinished();
#endif
    }

    nodes::SharedAssembly Document::flattenAssembly(nodes::Assembly const & source) const
    {
        nodes::Assembly assemblyToFlat{source};
        for (auto const & [modelId, model] : assemblyToFlat.getFunctions())
        {
            if (!model)
            {
                continue;
            }
            for (auto const & [parameterId, parameter] : model->getParameterRegistry())
            {
                if (parameter != nullptr && parameter->getId() == parameterId)
                {
                    parameter->setOrigin(nodes::ParameterOrigin{modelId, parameterId});
                }
            }
        }

        nodes::LowerFunctionGradient gradientLowering{assemblyToFlat, getSharedLogger()};
        gradientLowering.run();

        nodes::LowerNormalizeDistanceField normalizeLowering{assemblyToFlat,
                                                              getSharedLogger()};
        normalizeLowering.run();

        nodes::OptimizeOutputs optimizer{&assemblyToFlat};
        optimizer.optimize();

        // Pass a stable dependency graph snapshot to the flattener if available.
        auto dependencyGraph = getResourceDependencyGraphSnapshot();
        nodes::GraphFlattener flattener =
          dependencyGraph
            ? nodes::GraphFlattener(assemblyToFlat, dependencyGraph.get())
            : nodes::GraphFlattener(assemblyToFlat);

        return std::make_shared<nodes::Assembly>(flattener.flatten());
    }

    void Document::updateFlatAssembly()
    {
        ProfileFunction;
        using namespace gladius::events;

        if (!m_assembly)
        {
            return;
        }

        if (!validateAssembly())
        {
            return;
        }

        try
        {
            m_flatAssembly = flattenAssembly(*m_assembly);
            NanoVdbBuildPolicy policy{};
            policy.failurePolicy = m_nanovdbFailurePolicy.load(std::memory_order_relaxed);
            rebuildPreviewAssemblyLocked(policy);
        }
        catch (std::exception const & e)
        {
            auto logger = getSharedLogger();
            if (logger)
                logger->addEvent(
                  {std::string("Error flattening assembly: ") + e.what(), Severity::Error});
        }
    }

    void Document::updateFlatAssemblyParameterValues()
    {
        nodes::SharedAssembly previewFlatAssembly;
        {
            std::lock_guard<std::mutex> lock(m_previewTargetMutex);
            previewFlatAssembly = m_previewFlatAssembly;
        }

        if (!m_assembly || (!m_flatAssembly && !previewFlatAssembly))
        {
            return;
        }

        std::map<nodes::ParameterOrigin, nodes::VariantType> valuesByOrigin;
        for (auto const & [modelId, model] : m_assembly->getFunctions())
        {
            if (!model)
            {
                continue;
            }

            for (auto const & [parameterId, parameter] : model->getConstParameterRegistry())
            {
                if (parameter == nullptr || parameter->getId() != parameterId ||
                    parameter->getConstSource().has_value())
                {
                    continue;
                }

                auto const * variantParameter =
                  dynamic_cast<nodes::VariantParameter const *>(parameter);
                if (variantParameter == nullptr)
                {
                    continue;
                }

                auto const & value = variantParameter->getValue();
                if (std::holds_alternative<float>(value) ||
                    std::holds_alternative<nodes::float3>(value) ||
                    std::holds_alternative<nodes::Matrix4x4>(value))
                {
                    valuesByOrigin.insert_or_assign(
                      nodes::ParameterOrigin{modelId, parameterId}, value);
                }
            }
        }

        auto applyValues = [&](nodes::SharedAssembly const & targetAssembly)
        {
            if (!targetAssembly)
            {
                return;
            }

            for (auto const & [modelId, model] : targetAssembly->getFunctions())
            {
                (void) modelId;
                if (!model)
                {
                    continue;
                }

                for (auto const & [parameterId, parameter] : model->getParameterRegistry())
                {
                    (void) parameterId;
                    if (parameter == nullptr || parameter->getConstSource().has_value() ||
                        !parameter->getOrigin().has_value())
                    {
                        continue;
                    }

                    auto const sourceValue = valuesByOrigin.find(*parameter->getOrigin());
                    if (sourceValue == valuesByOrigin.end())
                    {
                        continue;
                    }

                    auto * variantParameter = dynamic_cast<nodes::VariantParameter *>(parameter);
                    if (variantParameter != nullptr &&
                        std::type_index(nodes::getVariantType(variantParameter->getValue())) ==
                          std::type_index(nodes::getVariantType(sourceValue->second)))
                    {
                        variantParameter->setValue(sourceValue->second);
                    }
                }
            }
        };

        applyValues(m_flatAssembly);
        applyValues(previewFlatAssembly);
    }

    void Document::updateMemoryOffsets()
    {
        if (!m_generatorContext)
        {
            throw std::runtime_error("No generator context");
        }

        for (auto & model : m_assembly->getFunctions())
        {
            if (!model.second)
            {
                continue;
            }
            for (auto & node : *model.second)
            {
                node.second->updateMemoryOffsets(*m_generatorContext);
            }
        }
    }

    void Document::saveBackup()
    {
        // Only create backups when UI mode is active
        if (!m_uiMode)
        {
            return;
        }

        // Use the new BackupManager for improved backup handling
        try
        {
            // Create a temporary file for the backup
            auto tempDir = std::filesystem::temp_directory_path();
            auto tempBackupFile = tempDir / "gladius_temp_backup.3mf";

            // Preserve the original filename before saving backup
            std::optional<std::filesystem::path> originalFilename;
            {
                auto assemblyToken = waitForAssemblyToken();
                originalFilename = m_currentAssemblyFileName;
            }

            // Save current model to temporary file
            saveAs(tempBackupFile, false);

            // Restore the original filename (backup shouldn't change current file)
            {
                auto assemblyToken = waitForAssemblyToken();
                m_currentAssemblyFileName = originalFilename;
            }

            // Get original filename for backup naming
            std::string originalName = "untitled";
            if (originalFilename.has_value() && !originalFilename->empty())
            {
                originalName = originalFilename->stem().string();
            }

            // Create backup using BackupManager
            m_backupManager.createBackup(tempBackupFile, originalName);

            // Clean up temporary file
            if (std::filesystem::exists(tempBackupFile))
            {
                std::filesystem::remove(tempBackupFile);
            }

            // Update backup time
            m_lastBackupTime = std::chrono::system_clock::now();
        }
        catch (const std::exception &)
        {
            // Backup failure shouldn't crash the application
            // Could log error here if logging is available
        }
    }

    bool Document::refreshModelIfNoCompilationIsRunning()
    {
        return canScheduleModelRefresh() && refreshModelAsync();
    }

    bool Document::canScheduleModelRefresh()
    {
#if !defined(GLADIUS_ENABLE_OPENCL)
        return false;
#else
        ProfileFunction;

        if (!m_core)
        {
            return false;
        }

        // This method is called from the UI frame loop. Only use non-blocking probes here;
        // the background load/refresh worker can hold the compute token for several seconds
        // while importing meshes and preparing GPU resources.
        if (m_core->isAnyCompilationInProgressNonBlocking())
        {
            return false;
        }

        auto const meshResourceState = m_core->getMeshResourceState();
        if (meshResourceState && !meshResourceState->isModelUpToDate())
        {
            return false;
        }

        {
            auto computeToken = m_core->requestComputeToken();
            if (!computeToken.has_value())
            {
                return false;
            }
        }

        return !m_core->isAnyCompilationInProgressNonBlocking();
#endif
    }

    void Document::newModel()
    {
        ProfileFunction;
        m_documentIdentity.fetch_add(1, std::memory_order_acq_rel);
        {
            auto assemblyToken = waitForAssemblyToken();
            m_assembly = std::make_shared<nodes::Assembly>();
            m_assembly->assemblyModel()->createValidVoid();
            m_modelFileName.clear();
            m_3mfmodel.reset();
        }
        setAgentSessionJson("");
        {
            std::lock_guard<std::mutex> lock(m_resourceDependencyGraphMutex);
            m_resourceDependencyGraph.reset();
        }

        io::Importer3mf importer{getSharedLogger()};
        importer.setMeshRepairConfig(m_meshRepairConfig);
        importer.setMeshSdfEvaluationConfig(m_meshSdfEvaluationConfig);
        m_3mfmodel = importer.get3mfWrapper()->CreateModel();

        if (m_core)
        {
#if defined(GLADIUS_ENABLE_OPENCL)
            m_core->getResourceContext()->clearImageStacks();
#endif
        }
        resetGeneratorContext();
        if (!m_core)
        {
            auto assemblyToken = waitForAssemblyToken();
            updateFlatAssembly();
        }
    }

    void Document::newEmptyModel()
    {
        ProfileFunction;
        m_documentIdentity.fetch_add(1, std::memory_order_acq_rel);
        {
            auto assemblyToken = waitForAssemblyToken();
            m_assembly = std::make_shared<nodes::Assembly>();
            m_assembly->assemblyModel()->createBeginEndWithDefaultInAndOuts();
            m_modelFileName.clear();
            m_3mfmodel.reset();
            {
                std::lock_guard<std::mutex> lock(m_previewTargetMutex);
                m_previewRenderTarget = PreviewRenderTarget{};
                m_previewRenderTargetOptions.clear();
                m_previewAssembly.reset();
                m_previewFlatAssembly.reset();
            }
        }
        setAgentSessionJson("");
        {
            std::lock_guard<std::mutex> lock(m_resourceDependencyGraphMutex);
            m_resourceDependencyGraph.reset();
        }

        io::Importer3mf importer{getSharedLogger()};
        importer.setMeshRepairConfig(m_meshRepairConfig);
        importer.setMeshSdfEvaluationConfig(m_meshSdfEvaluationConfig);
        m_3mfmodel = importer.get3mfWrapper()->CreateModel();

        if (m_core)
        {
#if defined(GLADIUS_ENABLE_OPENCL)
            m_core->getResourceContext()->clearImageStacks();
#endif
        }
        resetGeneratorContext();
        {
            auto assemblyToken = waitForAssemblyToken();
            refreshPreviewRenderTargetOptionsLocked();
            if (!m_core)
            {
                updateFlatAssembly();
            }
        }
    }

    void Document::newFromTemplate()
    {
        auto templateFiletName = getAppDir() / "examples/template.3mf";
        if (!std::filesystem::exists(templateFiletName))
        {
            newModel();
            return;
        }
        loadNonBlocking(templateFiletName);
    }

    bool Document::updateParameter()
    {
#if !defined(GLADIUS_ENABLE_OPENCL)
        // Analytic backends have no compiled parameter buffer: the flattened graph already
        // references the source parameters, so copying the runtime values is sufficient.
        if (!m_assembly || !m_flatAssembly)
        {
            return false;
        }
        updateFlatAssemblyParameterValues();
        m_parameterDirty = false;
        return true;
#else
        ProfileFunction;
        if (!m_assembly || !m_core)
        {
            return false;
        }

        updatePayload();

        // Check if we can use the fast path (parameter structure unchanged)
        bool const canUseFastPath = m_core->isParameterSignatureCompatible(*m_assembly);

        auto attemptParameterUpdate = [&]() -> bool
        {
            if (!m_core->tryToupdateParameter(*m_assembly))
            {
                return false;
            }
            return true;
        };

        bool updateSucceeded = false;

        if (canUseFastPath)
        {
            updateSucceeded = attemptParameterUpdate();
        }
        else
        {
            // Slow path: parameter structure changed
            // NOTE: We don't call refreshModelAsync() here because updateParameter()
            // is often called FROM WITHIN refreshWorker(), which would cause recursion.
            // Instead, we just update normally and let the signature be recaptured
            // on the next full refresh cycle.
            auto logger = getSharedLogger();
            if (logger)
            {
                logger->addEvent(
                  {"Parameter structure mismatch detected (will be updated on next refresh)",
                   events::Severity::Info});
            }

            updateSucceeded = attemptParameterUpdate();
        }

        m_parameterDirty = !updateSucceeded;
        return updateSucceeded;
#endif
    }

    void Document::updateParameterRegistration()
    {

        if (!m_assembly)
        {
            return;
        }

        for (auto & model : m_assembly->getFunctions())
        {
            if (!model.second)
            {
                continue;
            }
            for (auto & node : *model.second)
            {
                model.second->registerInputs(*node.second);
            }
        }
    }

    void Document::updatePayload()
    {
#if !defined(GLADIUS_ENABLE_OPENCL)
        return;
#else
        ProfileFunction;
        if (!m_generatorContext)
        {
            resetGeneratorContext();
        }
        if (!m_generatorContext)
        {
            throw std::runtime_error("No generator context");
        }
        try
        {
            if (!m_core)
            {
                return;
            }

            auto computeToken = m_core->requestComputeToken();
            if (!computeToken.has_value())
            {
                return; // Background worker holds the compute mutex; skip to avoid blocking
            }

            if (!m_generatorContext)
            {
                return;
            }
            // Get the primitives directly as a shared_ptr
            m_generatorContext->primitives = m_core->getPrimitives();
            if (!m_generatorContext->primitives)
            {
                return;
            }

            {

                if (!m_assembly)
                {
                    return;
                }

                m_generatorContext->basePath = m_assembly->getFilename().remove_filename();
            }
            // Get the compute context directly as a shared_ptr
            m_generatorContext->computeContext = m_core->getComputeContext();
            if (!m_generatorContext->computeContext)
            {
                return;
            }

            CL_ERROR(m_core->getComputeContext()->GetQueue().finish());

            updateMemoryOffsets(); // determines which resources are needed
            if (m_primitiveDateNeedsUpdate)
            {
                if (m_generatorContext->primitives)
                {
                    m_generatorContext->primitives->clear();
                }

                updateParameterRegistration();

                {

                    for (auto & model : m_assembly->getFunctions())
                    {
                        if (!model.second)
                        {
                            continue;
                        }
                        for (auto & node : *model.second)
                        {
                            if (node.second)
                            {
                                node.second->generate(*m_generatorContext);
                            }
                        }
                    }
                }

                m_generatorContext->resourceManager.loadResources();
                m_generatorContext->resourceManager.writeResources(*m_generatorContext->primitives);
                
                // Build voxel acceleration grids for spatial mesh resources on GPU
                auto buildParams = m_generatorContext->resourceManager.collectVoxelGridBuildParams();
                if (!buildParams.empty())
                {
                    size_t const builtCount = m_core->buildMeshVoxelGrids(buildParams);
                    if (builtCount == buildParams.size())
                    {
                        m_generatorContext->resourceManager.markVoxelGridsBuilt(
                          m_generatorContext->primitives->data.getData());
                    }
                }

                m_primitiveDateNeedsUpdate = false;
            }

            // Build FWN aggregate buffers on the GPU before any FWN render or
            // sign-cache kernel can consume them. This replaces the previous
            // CPU aggregate pre-pass while preserving in-order queue safety.
            auto fwnAggregateBuildParams = m_generatorContext->resourceManager.collectFwnAggregateBuildParams();
            if (!fwnAggregateBuildParams.empty())
            {
                GLADIUS_FWN_PREP_SCOPE("Document::updatePrimitiveData FWN aggregate stage");
                GLADIUS_FWN_PREP_LOG("Document::updatePrimitiveData FWN aggregate builds=" +
                                     std::to_string(fwnAggregateBuildParams.size()));
                size_t const builtCount = m_core->buildMeshFwnAggregates(fwnAggregateBuildParams);
                if (builtCount > 0u)
                {
                    m_generatorContext->resourceManager.markFwnAggregatesBuilt(
                      fwnAggregateBuildParams, builtCount,
                      m_generatorContext->primitives->data.getData());
                }
            }

            // Queue bounded coarse FWN sign-cache work. The cache becomes visible
            // to kernels only after the final queued ready-offset patch executes,
            // so FWN falls back to full winding traversal until the cache is ready.
            auto signCacheBuildParams = m_generatorContext->resourceManager.collectSignCacheBuildParams();
            if (!signCacheBuildParams.empty())
            {
                GLADIUS_FWN_PREP_SCOPE("Document::updatePrimitiveData FWN sign-cache stage");
                GLADIUS_FWN_PREP_LOG("Document::updatePrimitiveData FWN sign-cache steps=" +
                                     std::to_string(signCacheBuildParams.size()));
                size_t const queuedCount = m_core->buildMeshSignCaches(signCacheBuildParams);
                if (queuedCount > 0u)
                {
                    m_generatorContext->resourceManager.markSignCacheBuildProgress(
                      signCacheBuildParams, queuedCount,
                      m_generatorContext->primitives->data.getData());
                }
            }

            // update start and end indices
            updateMemoryOffsets();
        }
        catch (std::exception const & e)
        {
            auto logger = getSharedLogger();
            if (logger)
                logger->addEvent(
                  {std::string("unhandled exception: ") + e.what(), events::Severity::Error});
        }
    #endif
    }

    Document::ProgramCompileResult Document::compileModelProgramBlocking()
    {
        refreshModelBlocking();

        if (m_core)
        {
#if !defined(GLADIUS_ENABLE_OPENCL)
            return {.ok = false, .backend = "opencl", .message = "OpenCL support is not compiled in"};
#else
            auto const slicerProgram = m_core->getSlicerProgram();
            if (!slicerProgram || !slicerProgram->isValid())
            {
                return {.ok = false,
                        .backend = "opencl",
                        .message = "Compilation failed: the slicer program is invalid."};
            }
            if (!slicerProgram->compilationSucceeded())
            {
                return {.ok = false,
                        .backend = "opencl",
                        .message = "Compilation failed. The program contains errors."};
            }
            return {.ok = true, .backend = "opencl"};
#endif
        }

#if !defined(GLADIUS_ENABLE_WEBGPU)
        return {.ok = false,
                .backend = "unknown",
                .message = "No compute backend is available to compile the model."};
#else
        auto const context = m_backendRuntime ? m_backendRuntime->getWebGPUContext() : nullptr;
        webgpu::WebGPUProgramValidator validator{context};
        if (!validator.isAvailable())
        {
            return {.ok = false,
                    .backend = "webgpu",
                    .message = validator.getErrorMessage()};
        }

        auto assemblyToken = waitForAssemblyToken();
        updateFlatAssembly();
        auto const flatAssembly = getFlatAssembly();
        if (!flatAssembly || flatAssembly->assemblyModel() == nullptr)
        {
            return {.ok = false,
                    .backend = "webgpu",
                    .message = "The document has no flattened assembly to compile."};
        }

        auto const generation = std::max<std::uint64_t>(structuralEditEpoch(), 1u);
        auto const result =
          validator.validateModel(*flatAssembly->assemblyModel(), getResourceManager(), generation);
        return {.ok = result.ok, .backend = "webgpu", .message = result.message};
#endif
    }

    compute::RenderEvaluationDomain Document::getEvaluationDomain() const
    {
        if (m_core)
        {
#if defined(GLADIUS_ENABLE_OPENCL)
            auto const resourceContext = m_core->getResourceContext();
            if (resourceContext)
            {
                auto const & buildVolume = resourceContext->getBuildVolume();
                return compute::RenderEvaluationDomain{
                  .min = {buildVolume.min.x, buildVolume.min.y, buildVolume.min.z},
                  .max = {buildVolume.max.x, buildVolume.max.y, buildVolume.max.z}};
            }
#endif
        }

        // Analytic WebGPU scenes are evaluated on the default dispatch domain.
        return compute::RenderEvaluationDomain{};
    }

    void Document::refreshModelBlocking()
    {
        if (!m_core)
        {
            if (prepareAssemblyForRefresh())
            {
                updateFlatAssembly();
            }
            return;
        }

    #if !defined(GLADIUS_ENABLE_OPENCL)
        return;
    #else
        ProfileFunction;
        m_core->getSlicerProgram()->waitForCompilation();
        {

            refreshWorker();
        }
        try
        {
            if (m_futureModelRefresh.valid())
            {
                m_futureModelRefresh.get(); // wait for the future to finish
            }
        }
        catch (std::future_error const & e)
        {
            auto logger = getSharedLogger();
            if (logger)
                logger->addEvent(
                  {std::string("future error: ") + e.what(), events::Severity::Error});
        }
        m_core->compileSlicerProgramBlocking();
        updateParameter();

        saveBackup();
#endif
    }

#if defined(GLADIUS_ENABLE_WEBGPU)
    void Document::exportWebGpuMesh(io::MeshExportRequest const & request,
                                    io::MeshExportCancellationPredicate shouldCancel,
                                    io::MeshExportProgressCallback reportProgress)
    {
#ifdef __EMSCRIPTEN__
        (void)request;
        (void)shouldCancel;
        (void)reportProgress;
        throw webgpu::makeBrowserBlockingUnavailableError("WebGPU mesh export");
#else
        auto const pumpWebGpu = [this]
        {
            if (m_backendRuntime == nullptr)
            {
                return;
            }
            if (auto context = m_backendRuntime->getWebGPUContext())
            {
                context->processEvents();
            }
        };
        compute::runBlocking(
          exportWebGpuMeshAsync(request, std::move(shouldCancel), std::move(reportProgress)),
          pumpWebGpu);
#endif
    }

    compute::AsyncTask<void> Document::exportWebGpuMeshAsync(io::MeshExportRequest request,
                                                             io::MeshExportCancellationPredicate shouldCancel,
                                                             io::MeshExportProgressCallback reportProgress)
    {
        auto const isStl = request.format == io::MeshExportFormat::Stl;
        auto const formatName = isStl ? "STL" : "3MF";
        auto const report = [&reportProgress](double const progress, std::string_view const phase)
        {
            if (reportProgress)
            {
                reportProgress(progress, phase);
            }
        };
        auto const throwIfCancelled = [&shouldCancel]() {
            if (shouldCancel && shouldCancel())
            {
                throw io::MeshExportCancelled{};
            }
        };
        throwIfCancelled();
        if (m_backendRuntime == nullptr ||
            m_backendRuntime->getBackendKind() != compute::ComputeBackendKind::WebGPU)
        {
            throw std::runtime_error("Selected WebGPU runtime is unavailable for mesh export");
        }
        if (!m_backendRuntime->isAvailable())
        {
            throw std::runtime_error("Selected WebGPU runtime is unavailable: " +
                                     m_backendRuntime->getErrorMessage());
        }

        auto * const renderSession = m_backendRuntime->getRenderBackendSession();
        auto * const boundsService = m_backendRuntime->getBoundsService();
        auto const context = m_backendRuntime->getWebGPUContext();
        if (renderSession == nullptr || boundsService == nullptr || !context)
        {
            throw std::runtime_error("Selected WebGPU runtime does not expose mesh-export services");
        }
        if (!boundsService->isAvailable())
        {
            throw std::runtime_error(
              "Selected WebGPU runtime cannot determine authoritative model bounds");
        }
        if (request.shell.has_value())
        {
            throw std::runtime_error("WebGPU shell export is not implemented yet");
        }

        std::shared_ptr<const compute::RenderSceneSnapshot> exportSnapshot;
        bool hasVolumetricColor = false;
        {
            auto assemblyToken = waitForAssemblyToken();
            throwIfCancelled();
            auto const previousFlatAssembly = getFlatAssembly();
            updateFlatAssembly();
            throwIfCancelled();
            auto const flatAssembly = getFlatAssembly();
            if (!flatAssembly || flatAssembly == previousFlatAssembly ||
                flatAssembly->assemblyModel() == nullptr)
            {
                throw std::runtime_error("WebGPU mesh export requires a current flattened model");
            }

            auto const generation =
              m_webGpuExportSceneGeneration.fetch_add(1u, std::memory_order_relaxed);
            auto & assemblyModel = *flatAssembly->assemblyModel();
            hasVolumetricColor = io::FaceColorSampler::hasVolumetricColor(assemblyModel);
            auto snapshot = compute::AnalyticRenderSceneSnapshotFactory::create(assemblyModel, generation, getResourceManager());
            throwIfCancelled();
            if (!snapshot.isValid())
            {
                throw std::runtime_error(
                  "WebGPU mesh export could not create a valid analytic scene snapshot");
            }
            exportSnapshot =
              std::make_shared<const compute::RenderSceneSnapshot>(std::move(snapshot));
        }

        auto const previousSnapshot = renderSession->getSceneSnapshot();
        boundsService->setSceneSnapshot(exportSnapshot);
        try
        {
            report(0.05, "Calculating model bounds");
            compute::BoundsRequest boundsRequest;
            boundsRequest.freshness = {.sceneGeneration = exportSnapshot->sceneGeneration,
                                       .viewGeneration = 0u,
                                       .parameterGeneration = exportSnapshot->sceneGeneration,
                                       .resourceGeneration = exportSnapshot->sceneGeneration,
                                       .evaluationGeneration = exportSnapshot->sceneGeneration};
            boundsRequest.probeSettings.resolution = {256u, 256u, 256u};
            boundsRequest.probeSettings.tileSize = {64u, 64u, 64u};
            boundsRequest.probeSettings.allowMetadataFallback = false;

            bool const isManifold =
                request.extraction.method == io::SurfaceExtractionMethod::ManifoldDualContouring;
            if (isManifold)
            {
                boundsRequest.probeSettings.isoValue = request.extraction.manifoldDualContouring.isoValue;
            }
            struct ExportProbeOutcome
            {
                std::optional<compute::BoundsResult> result;
                std::string errorMessage;
            };
            auto runExportProbe = [&](compute::BoundsRequest request)
              -> compute::AsyncTask<ExportProbeOutcome>
            {
                ExportProbeOutcome outcome;
                auto submission = boundsService->submit(std::move(request));
                if (!submission)
                {
                    outcome.errorMessage = "WebGPU bounds service rejected the export request";
                    co_return outcome;
                }
                bool cancellationRequested = false;
                while (submission->getStatus() == compute::BoundsSubmissionStatus::Pending)
                {
                    submission->progress();
                    if (!cancellationRequested && shouldCancel && shouldCancel())
                    {
                        submission->requestCancellation();
                        cancellationRequested = true;
                    }
                    report(0.15, "Calculating model bounds");
                    co_await compute::AsyncYield{};
                }
                submission->wait();
                throwIfCancelled();
                outcome.errorMessage = submission->getErrorMessage();
                outcome.result = submission->takeResult();
                co_return outcome;
            };

            std::optional<compute::BoundsResult> bounds;
            // Resolve the global probe's uncertainty in a local probe before selecting the
            // Fine/UltraFine extraction domain; simply inflating it would reduce spatial quality.
            for (std::size_t pass = 0U; pass < (isManifold ? 2U : 1U); ++pass)
            {
                for (std::size_t expansion = 0U;; ++expansion)
                {
                    auto outcome = co_await runExportProbe(boundsRequest);
                    bounds = std::move(outcome.result);
                    if (!bounds.has_value())
                    {
                        throw std::runtime_error(fmt::format(
                          "WebGPU {} export could not determine the model size: {}",
                          formatName,
                          outcome.errorMessage.empty()
                            ? std::string{"the bounds service returned no result"}
                            : outcome.errorMessage));
                    }
                    if (bounds->isUsable())
                    {
                        break;
                    }
                    // A bounded model that merely reaches the edge of the sampled region is
                    // recoverable: grow the region past the touched faces and probe again.
                    if (expansion < compute::MAX_BOUNDS_PROBE_EXPANSIONS)
                    {
                        auto const expanded =
                          compute::expandedProbeDomain(*bounds, boundsRequest.probeDomain);
                        if (expanded.has_value())
                        {
                            boundsRequest.probeDomain = *expanded;
                            report(0.15, "Expanding model bounds");
                            continue;
                        }
                    }
                    throw std::runtime_error(fmt::format(
                      "WebGPU {} export could not determine the model size. {}",
                      formatName,
                      compute::formatBoundsFailureForUser(*bounds)));
                }
                if (isManifold && pass == 0U)
                {
                    auto const domain = bounds->modelBounds->expanded(2.0F * bounds->errorBound);
                    boundsRequest.probeDomain = {.min = domain.min, .max = domain.max};
                }
            }

            throwIfCancelled();
            report(0.3, "Generating mesh");
            io::IndexedTriangleMesh mesh;
            auto manifoldOptions = request.extraction.manifoldDualContouring;
            bool const coloredManifold = isManifold && !isStl && request.color.exportWithColors && hasVolumetricColor;
            if (coloredManifold)
            {
                manifoldOptions = io::makeUnsimplifiedColorExtractionOptions(manifoldOptions);
            }
            switch (request.extraction.method)
            {
            case io::SurfaceExtractionMethod::DualContouring:
                mesh = co_await webgpu::WebGPUDualContouringExporter::generateMeshAsync(
                  context, *exportSnapshot, *bounds, request.extraction.dualContouring, shouldCancel);
                break;
            case io::SurfaceExtractionMethod::ManifoldDualContouring:
#if defined(__EMSCRIPTEN__)
                throw std::runtime_error("Manifold Dual Contouring is not available in the browser build yet");
#else
                mesh = webgpu::WebGPUManifoldDualContouringExporter::generateMesh(
                  context,
                  *exportSnapshot,
                  *bounds,
                  manifoldOptions,
                  shouldCancel,
                  m_logger);
                break;
#endif
            case io::SurfaceExtractionMethod::LayeredMarchingCubes:
                mesh = co_await webgpu::WebGPULayeredMarchingCubesExporter::generateMeshAsync(
                  context,
                  *exportSnapshot,
                  *bounds,
                  request.extraction.marchingCubesQualityLevel,
                  shouldCancel,
                  report);
                break;
            default:
                throw std::runtime_error("Unsupported WebGPU surface extraction method");
            }

            throwIfCancelled();
            std::vector<Lib3MF_uint8> thumbnailPng;
            if (!isStl)
            {
                report(0.45, "Rendering 3MF thumbnail");
                try
                {
                    auto thumbnail = co_await webgpu::WebGPUThumbnailRenderer::renderPngAsync(
                      context,
                      exportSnapshot,
                      *bounds->modelBounds,
                      256u,
                      256u,
                      {},
                      [&shouldCancel]() { return shouldCancel && shouldCancel(); });
                    throwIfCancelled();
                    thumbnailPng.assign(thumbnail.data.begin(), thumbnail.data.end());
                }
                catch (std::exception const & error)
                {
                    throwIfCancelled();
                    if (m_logger)
                    {
                        m_logger->addEvent(
                          {fmt::format("Could not render WebGPU mesh-export thumbnail; "
                                       "continuing without one: {}",
                                       error.what()),
                           events::Severity::Warning});
                    }
                }
            }

            if (isStl)
            {
                report(0.9, "Writing STL");
                io::writeIndexedMeshToBinaryStl(request.filename, mesh);
            }
            else
            {
                io::IndexedTriangleMesh3mfWriter writer{getSharedLogger()};
                auto const meshName = request.filename.stem().string();
                if (!request.color.exportWithColors || !hasVolumetricColor)
                {
                    if (request.color.exportWithColors && !hasVolumetricColor && m_logger)
                    {
                        m_logger->addEvent(
                          {"Model has no volumetric color output; exporting geometry only",
                           events::Severity::Warning});
                    }
                    report(0.9, "Writing geometry-only 3MF");
                    writer.exportMesh(request.filename,
                                      mesh,
                                      meshName,
                                      io::IndexedTriangleMeshValidationPolicy::Strict,
                                      std::move(thumbnailPng));
                }
                else
                {
                    report(0.65, "Sampling model colors");
                    auto const wantsMmuSamples =
                                            request.color.targetApplication != io::TargetApplication::None ||
                                            (coloredManifold &&
                                             (request.extraction.manifoldDualContouring.simplificationMethod != io::SimplificationMethod::None ||
                                                request.extraction.manifoldDualContouring.enableSimplification));
                    std::vector<io::FaceColors> sampleSets;
                    io::FaceColors faceColors;
                    if (wantsMmuSamples)
                    {
                        sampleSets = co_await webgpu::WebGPUMeshColorSampler::sampleFaceColorsMultipointAsync(
                          context,
                          *exportSnapshot,
                          mesh,
                          request.color.convertToSrgb,
                          shouldCancel);
                        if (sampleSets.empty()) throw std::runtime_error("Color sampling produced no sample sets");
                        faceColors = sampleSets.front();
                    }
                    else
                    {
                        faceColors = co_await webgpu::WebGPUMeshColorSampler::sampleFaceColorsAsync(
                          context,
                          *exportSnapshot,
                          mesh,
                          request.color.convertToSrgb,
                          shouldCancel);
                    }

                    auto const uniqueColorCount =
                      io::ColorQuantizer::countUniqueOpaqueColors(faceColors);
                    bool const hasTransparency = io::ColorQuantizer::hasTransparency(faceColors);
                    auto const decision =
                      io::ColorCompatibilityPlanner::decide(request.color,
                                                            uniqueColorCount,
                                                            hasTransparency);
                    if (m_logger && !io::isDiscreteColorRepresentation(decision.finalRepresentation))
                    {
                        for (auto const & warning : decision.warnings)
                        {
                            m_logger->addEvent({warning, events::Severity::Warning});
                        }
                    }

                    if (decision.finalRepresentation == io::ExportRepresentation::StandardTriangleColor ||
                        decision.finalRepresentation == io::ExportRepresentation::StandardVertexColor)
                    {
                        writer.exportMeshWithColors(
                          request.filename, mesh, meshName, faceColors, std::move(thumbnailPng));
                    }
                    else
                    {
                        auto const mmu = decision.finalRepresentation ==
                                         io::ExportRepresentation::ProprietaryMmuSegmentation;
                        auto prepared = io::prepareDiscreteColorExport(request.color, faceColors, sampleSets);
                        if (m_logger)
                        {
                            for (auto const & warning : prepared.decision.warnings)
                            {
                                m_logger->addEvent({warning, events::Severity::Warning});
                            }
                        }
                        auto & palette = prepared.palette;
                        if (coloredManifold)
                        {
                            report(0.75, "Simplifying material interiors");
                            auto const warning = io::simplifyColoredMesh(
                                mesh, palette, request.extraction.manifoldDualContouring, throwIfCancelled,
                                [&report](int progress)
                                {
                                    report(0.75 + 0.1 * static_cast<double>(progress) / 100.0,
                                           "Simplifying material interiors");
                                });
                            if (warning && m_logger) m_logger->addEvent({*warning, events::Severity::Warning});
                        }
                        // Both steps below can leave the mesh invalid for strict consumers: QEM emits
                        // collinear slivers, and the 3MF writer quantises every coordinate to nine
                        // decimals, which can turn a thin triangle into a degenerate one after the fact.
                        // Snap to that precision first, then collapse what is left. The collapse only drops
                        // whole triangles and keeps the palette map in lockstep, so the material mapping
                        // and the face count stay consistent.
                        io::snapMeshTo3mfWritePrecision(mesh);
                        if (auto const repair = io::collapseGeometricallyDegenerateTriangles(
                              mesh, palette.sourceToPaletteMap);
                            repair.collapsedEdgeCount != 0U && m_logger)
                        {
                            m_logger->addEvent(
                              {fmt::format("3MF export: removed {} geometrically degenerate triangles from "
                                           "the colored mesh",
                                           repair.removedTriangleCount),
                               events::Severity::Warning});
                        }
                        io::validateDiscretePalette(palette, mesh.indices.size() / 3U);
                        throwIfCancelled();
                        report(0.9, "Writing colored 3MF");
                        if (mmu)
                        {
                            writer.exportMeshWithMmuSegmentation(request.filename, mesh, meshName, palette, std::move(thumbnailPng));
                        }
                        else
                        {
                            auto regionKind = io::PrintableRegionKind::Component;
                            if (decision.finalRepresentation ==
                                io::ExportRepresentation::StandardDiscreteObjects)
                            {
                                regionKind = io::PrintableRegionKind::Object;
                            }
                            else if (decision.finalRepresentation ==
                                     io::ExportRepresentation::StandardBuildItems)
                            {
                                regionKind = io::PrintableRegionKind::BuildItem;
                            }
                            auto const regions = io::ColorRegionizer::regionize(palette, regionKind);
                            writer.exportMeshWithRegions(request.filename, mesh, meshName, palette, regions, std::move(thumbnailPng));
                        }
                    }
                }
            }
            report(1.0, "Export complete");
        }
        catch (...)
        {
            boundsService->setSceneSnapshot(previousSnapshot);
            throw;
        }
        boundsService->setSceneSnapshot(previousSnapshot);

        if (m_logger)
        {
            m_logger->addEvent({fmt::format("WebGPU {} mesh export completed: {}",
                                            formatName,
                                            request.filename.string()),
                                events::Severity::Info});
        }
    }
#endif

    void Document::exportAsStl(std::filesystem::path const & filename)
    {
        exportAsStl(filename, io::StlExportOptions{});
    }

    void Document::exportAsStl(std::filesystem::path const & filename,
                               io::StlExportOptions const & options,
                               io::MeshExportCancellationPredicate shouldCancel)
    {
#if defined(GLADIUS_ENABLE_WEBGPU)
        if (m_backendRuntime != nullptr &&
            m_backendRuntime->getBackendKind() == compute::ComputeBackendKind::WebGPU)
        {
            io::MeshExportRequest request;
            request.filename = filename;
            request.format = io::MeshExportFormat::Stl;
            request.extraction = options;
            request.color.exportWithColors = false;
            exportWebGpuMesh(request, std::move(shouldCancel));
            return;
        }
#endif

#if !defined(GLADIUS_ENABLE_OPENCL)
        (void) filename;
        (void) options;
        (void) shouldCancel;
        throw std::runtime_error("STL export is unavailable for the selected backend");
#else
        auto throwIfCancelled = [&shouldCancel]() {
            if (shouldCancel && shouldCancel())
            {
                throw io::MeshExportCancelled{};
            }
        };
        io::CancellationToken cancellationToken;
        auto updateCancellation = [&]() {
            if (shouldCancel && shouldCancel())
            {
                cancellationToken.requestCancellation();
            }
        };
        throwIfCancelled();
        refreshModelBlocking();
        throwIfCancelled();

        auto logger = getSharedLogger();

        switch (options.method)
        {
        case io::SurfaceExtractionMethod::LayeredMarchingCubes:
        {
#if !defined(GLADIUS_ENABLE_OPENVDB)
            throw std::runtime_error(
              "Layered marching cubes STL export requires a build with "
              "GLADIUS_ENABLE_OPENVDB enabled");
#else
            vdb::MeshExporter exporter;
            exporter.setQualityLevel(options.marchingCubesQualityLevel);
            exporter.beginExport(filename, *m_core);
            while (exporter.advanceExport(*m_core))
            {
                updateCancellation();
                if (cancellationToken.isCancelled())
                {
                    break;
                }
                if (logger)
                {
                    logger->addEvent(
                      {fmt::format("Processing layer with z = {}", m_core->getSliceHeight()),
                       events::Severity::Info});
                }
            }
            updateCancellation();
            if (cancellationToken.isCancelled())
            {
                exporter.finalize();
                throw io::MeshExportCancelled{};
            }
            exporter.finalizeExportSTL(*m_core);
#endif
            break;
        }
        case io::SurfaceExtractionMethod::DualContouring:
        {
            io::DualContouringOptions dualOptions = options.dualContouring;
            io::DualContouringStlExporter exporter(logger);
            exporter.setOptions(std::move(dualOptions));
            exporter.setCancellationToken(&cancellationToken);
            exporter.beginExport(filename, *m_core);
            while (exporter.advanceExport(*m_core))
            {
                updateCancellation();
            }
            updateCancellation();
            bool const failed = exporter.hasError();
            bool const completed = exporter.getProgress() >= 1.0 && !failed;
            bool const wasCancelled = cancellationToken.isCancelled() && !completed && !failed;
            auto const errorText = exporter.errorMessage();
            exporter.finalize();
            if (wasCancelled)
            {
                throw io::MeshExportCancelled{};
            }
            if (failed)
            {
                throw std::runtime_error(errorText.empty() ? "Dual contouring STL export failed"
                                                           : errorText);
            }
            if (logger)
            {
                logger->addEvent(
                  {fmt::format("Dual contouring STL export completed: {}", filename.string()),
                   events::Severity::Info});
            }
            break;
        }
        case io::SurfaceExtractionMethod::ManifoldDualContouring:
        {
            io::ManifoldDualContouringOptions manifoldOptions = options.manifoldDualContouring;
            io::ManifoldDualContouringStlExporter exporter(logger);
            exporter.setOptions(std::move(manifoldOptions));
            exporter.setCancellationToken(&cancellationToken);
            exporter.beginExport(filename, *m_core);
            while (exporter.advanceExport(*m_core))
            {
                updateCancellation();
            }
            updateCancellation();
            bool const failed = exporter.hasError();
            bool const completed = exporter.getProgress() >= 1.0 && !failed;
            bool const wasCancelled = cancellationToken.isCancelled() && !completed && !failed;
            auto const errorText = exporter.errorMessage();
            exporter.finalize();
            if (wasCancelled)
            {
                throw io::MeshExportCancelled{};
            }
            if (failed)
            {
                throw std::runtime_error(
                  errorText.empty() ? "Manifold dual contouring STL export failed" : errorText);
            }
            if (logger)
            {
                logger->addEvent({fmt::format("Manifold dual contouring STL export completed: {}",
                                              filename.string()),
                                  events::Severity::Info});
            }
            break;
        }
        default:
            throw std::runtime_error("Unsupported surface extraction method");
        }
#endif
    }

    void Document::exportAs3mf(std::filesystem::path const & filename,
                               io::StlExportOptions const & options,
                               io::MeshExportCancellationPredicate shouldCancel)
    {
#if defined(GLADIUS_ENABLE_WEBGPU)
        if (m_backendRuntime != nullptr &&
            m_backendRuntime->getBackendKind() == compute::ComputeBackendKind::WebGPU)
        {
            io::MeshExportRequest request;
            request.filename = filename;
            request.format = io::MeshExportFormat::ThreeMf;
            request.extraction = options;
            request.color.exportWithColors = false;
            exportWebGpuMesh(request, std::move(shouldCancel));
            return;
        }
#endif
        (void) filename;
        (void) options;
        (void) shouldCancel;
        throw std::runtime_error(
          "Geometry-only 3MF mesh export through Document is currently available only for WebGPU");
    }

#if defined(GLADIUS_ENABLE_WEBGPU)
    compute::AsyncTask<void> Document::exportMeshAsync(io::MeshExportRequest request,
                                                       io::MeshExportCancellationPredicate shouldCancel,
                                                       io::MeshExportProgressCallback reportProgress)
    {
        if (request.filename.empty())
        {
            throw std::invalid_argument("Mesh export requires an output filename");
        }
        if (request.shell.has_value() && request.format != io::MeshExportFormat::ThreeMf)
        {
            throw std::invalid_argument("Shell export requires the 3MF output format");
        }

        co_await exportWebGpuMeshAsync(std::move(request), std::move(shouldCancel), std::move(reportProgress));
    }
#endif

    void Document::exportMesh(io::MeshExportRequest const & request,
                              io::MeshExportCancellationPredicate shouldCancel,
                              io::MeshExportProgressCallback reportProgress)
    {
        if (request.filename.empty())
        {
            throw std::invalid_argument("Mesh export requires an output filename");
        }
        if (request.shell.has_value() && request.format != io::MeshExportFormat::ThreeMf)
        {
            throw std::invalid_argument("Shell export requires the 3MF output format");
        }

        auto report = [&reportProgress](double progress, std::string_view phase) {
            if (reportProgress)
            {
                reportProgress(progress, phase);
            }
        };
        auto throwIfCancelled = [&shouldCancel]() {
            if (shouldCancel && shouldCancel())
            {
                throw io::MeshExportCancelled{};
            }
        };
        throwIfCancelled();
        report(0.0, "Preparing mesh export");

#if defined(GLADIUS_ENABLE_WEBGPU)
        if (m_backendRuntime != nullptr &&
            m_backendRuntime->getBackendKind() == compute::ComputeBackendKind::WebGPU)
        {
            exportWebGpuMesh(request, std::move(shouldCancel), std::move(reportProgress));
            return;
        }
#endif

#if !defined(GLADIUS_ENABLE_OPENCL)
        throw std::runtime_error("Mesh export is unavailable for the selected backend");
#else
        if (m_core == nullptr)
        {
            throw std::runtime_error("OpenCL mesh export requires an active compute core");
        }
        auto const isThreeMf = request.format == io::MeshExportFormat::ThreeMf;

        auto stagingFilename = request.filename;
        stagingFilename.replace_filename(
          request.filename.stem().string() + ".tmp." +
          std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
          request.filename.extension().string());
        struct StagingFileCleanup
        {
            std::filesystem::path filename;

            ~StagingFileCleanup()
            {
                if (!filename.empty())
                {
                    std::error_code error;
                    std::filesystem::remove(filename, error);
                }
            }
        } stagingCleanup{stagingFilename};
        auto publishOutput = [&]()
        {
            std::error_code error;
            std::filesystem::rename(stagingFilename, request.filename, error);
            if (error)
            {
                throw std::runtime_error("Could not finalize mesh export: " + error.message());
            }
            stagingCleanup.filename.clear();
        };
        refreshModelBlocking();
        throwIfCancelled();

        std::vector<Lib3MF_uint8> thumbnailPng;
        bool const supportsThreeMfThumbnail =
          request.shell.has_value() ||
          request.extraction.method == io::SurfaceExtractionMethod::LayeredMarchingCubes ||
          request.extraction.method == io::SurfaceExtractionMethod::ManifoldDualContouring;
        if (isThreeMf && supportsThreeMfThumbnail)
        {
            try
            {
                throwIfCancelled();
                thumbnailPng = renderOpenClThumbnailFromSnapshot(
                  *this, stagingFilename, getSharedLogger());
            }
            catch (io::MeshExportCancelled const &)
            {
                throw;
            }
            catch (std::exception const & error)
            {
                if (auto logger = getSharedLogger())
                {
                    logger->addEvent(
                      {fmt::format("Could not render OpenCL mesh-export thumbnail; "
                                   "continuing without one: {}",
                                   error.what()),
                       events::Severity::Warning});
                }
            }
            throwIfCancelled();
        }

        io::CancellationToken cancellationToken;
        auto requestCancellation = [&]() {
            if (shouldCancel && shouldCancel())
            {
                cancellationToken.requestCancellation();
            }
        };
        auto runExporter = [&](io::IExporter & exporter,
                               std::string_view phase,
                               std::function<void()> beginExport = {}) {
            exporter.setCancellationToken(&cancellationToken);
            if (beginExport)
            {
                beginExport();
            }
            else
            {
                exporter.beginExport(stagingFilename, *m_core);
            }
            bool hasMoreWork = true;
            while (hasMoreWork)
            {
                requestCancellation();
                hasMoreWork = exporter.advanceExport(*m_core);
                report(exporter.getProgress(), phase);
                if (hasMoreWork && cancellationToken.isCancelled())
                {
                    break;
                }
            }
            return cancellationToken.isCancelled() && exporter.getProgress() < 1.0;
        };
        if (request.shell.has_value())
        {
            io::ShellExporter exporter(getSharedLogger());
            exporter.setConfig(*request.shell);
            exporter.setDocument(this);
            exporter.setThumbnailPng(thumbnailPng);
            exporter.setCancellationToken(&cancellationToken);
            bool const cancelled = runExporter(exporter, "Generating colored shells");
            bool const failed = exporter.hasError();
            auto const errorMessage = exporter.errorMessage();
            auto const statusMessage = exporter.getStatusMessage();
            exporter.finalize();
            if (cancelled)
            {
                throw io::MeshExportCancelled{};
            }
            if (failed)
            {
                throw std::runtime_error(errorMessage.empty() ? statusMessage : errorMessage);
            }
            throwIfCancelled();
            publishOutput();
            report(1.0, "Export complete");
            return;
        }

        switch (request.extraction.method)
        {
        case io::SurfaceExtractionMethod::LayeredMarchingCubes:
        {
#if defined(GLADIUS_ENABLE_OPENVDB)
            if (isThreeMf)
            {
                vdb::MeshExporter3mf exporter(getSharedLogger());
                exporter.setQualityLevel(request.extraction.marchingCubesQualityLevel);
                exporter.setExportWithColors(request.color.exportWithColors);
                exporter.setConvertToSrgb(request.color.convertToSrgb);
                exporter.setColorMode(request.color.preferredColorMode);
                exporter.setQuantizationMode(request.color.quantizationMode);
                exporter.setMaxPaletteSize(request.color.maxPaletteSize);
                exporter.setTargetApplication(request.color.targetApplication);
                exporter.setThumbnailPng(thumbnailPng);
                bool const cancelled = runExporter(
                    exporter,
                    "Sampling layered mesh",
                    [&]() { exporter.beginExport(stagingFilename, *m_core, this); });
                if (cancelled)
                {
                    exporter.finalize();
                    throw io::MeshExportCancelled{};
                }
                report(0.95, "Writing 3MF and color data");
                exporter.finalize();
            }
            else
            {
                vdb::MeshExporter exporter;
                exporter.setQualityLevel(request.extraction.marchingCubesQualityLevel);
                bool const cancelled = runExporter(exporter, "Sampling layered mesh");
                if (cancelled)
                {
                    exporter.finalize();
                    throw io::MeshExportCancelled{};
                }
                report(0.95, "Building STL mesh");
                exporter.finalizeExportSTL(*m_core);
            }
#else
            throw std::runtime_error(
              "Layered marching cubes export requires a build with GLADIUS_ENABLE_OPENVDB");
#endif
            break;
        }
        case io::SurfaceExtractionMethod::DualContouring:
        {
            if (isThreeMf)
            {
                throw std::runtime_error("Dual contouring 3MF export is not supported");
            }
            io::DualContouringStlExporter exporter(getSharedLogger());
            exporter.setOptions(request.extraction.dualContouring);
            bool const cancelled = runExporter(exporter, "Generating dual-contouring mesh");
            bool const failed = exporter.hasError();
            auto const errorMessage = exporter.errorMessage();
            exporter.finalize();
            if (cancelled)
            {
                throw io::MeshExportCancelled{};
            }
            if (failed)
            {
                throw std::runtime_error(errorMessage.empty()
                                           ? "Dual contouring STL export failed"
                                           : errorMessage);
            }
            break;
        }
        case io::SurfaceExtractionMethod::ManifoldDualContouring:
        {
            io::ManifoldDualContouringStlExporter exporter(getSharedLogger());
            exporter.setOptions(request.extraction.manifoldDualContouring);
            exporter.setOutputFormat(isThreeMf ? io::MeshOutputFileFormat::ThreeMF
                                               : io::MeshOutputFileFormat::STL);
            exporter.setDocument(this);
            exporter.setThumbnailPng(thumbnailPng);
            bool const exportColors = isThreeMf && request.color.exportWithColors;
            exporter.setExportWithColors(exportColors);
            exporter.setConvertToSrgb(request.color.convertToSrgb);
            exporter.setColorMode(request.color.preferredColorMode);
            exporter.setQuantizationMode(request.color.quantizationMode);
            exporter.setMaxPaletteSize(request.color.maxPaletteSize);
            exporter.setTargetApplication(request.color.targetApplication);
            bool const cancelled = runExporter(exporter, "Generating manifold mesh");
            bool const failed = exporter.hasError();
            auto const errorMessage = exporter.errorMessage();
            exporter.finalize();
            if (cancelled)
            {
                throw io::MeshExportCancelled{};
            }
            if (failed)
            {
                throw std::runtime_error(errorMessage.empty()
                                           ? "Manifold dual contouring export failed"
                                           : errorMessage);
            }
            break;
        }
        default:
            throw std::runtime_error("Unsupported surface extraction method");
        }

        throwIfCancelled();
        publishOutput();
        report(1.0, "Export complete");
#endif
    }

    void Document::markFileAsChanged()
    {
        m_fileChanged = true;
        m_saveVersion.fetch_add(1, std::memory_order_release);
        m_validationDirty = true;
    }

    void Document::invalidatePrimitiveData()
    {
        m_primitiveDateNeedsUpdate = true;
    }

    void Document::load(std::filesystem::path filename)
    {
        ScopedNanoVdbFailurePolicy failurePolicyScope{m_nanovdbFailurePolicy,
                                                      NanoVdbFailurePolicy::Fail};

        try
        {
            loadImpl(filename);
            // reset back up time
            m_lastBackupTime = std::chrono::system_clock::now();

            // Initial validation with FileLoad context - logs errors once for file loading
            validateAssembly(nodes::ValidationContext::FileLoad);

            if (!m_core)
            {
                updateFlatAssembly();
                return;
            }

#if defined(GLADIUS_ENABLE_OPENCL)
            refreshModelBlocking();
            m_core->updateBBox();
#endif
        }
        catch (NanoVdbBuildRejectedError const &)
        {
            newModel();
            throw;
        }
    }

    void Document::loadNonBlocking(std::filesystem::path filename)
    {
        // Collect any finished previous load operation without blocking the caller. A still
        // running load owns document/compute state; waiting here would freeze the UI thread.
        if (m_futureFileLoad.valid())
        {
            if (m_futureFileLoad.wait_for(std::chrono::milliseconds(0)) !=
                std::future_status::ready)
            {
                auto logger = getSharedLogger();
                if (logger)
                {
                    logger->addEvent({"Ignored file load request: another file is still loading",
                                      events::Severity::Warning});
                }
                return;
            }

            try
            {
                m_futureFileLoad.get();
            }
            catch (const std::exception &)
            {
                // Previous load error already stored
            }
        }

        // Clear any previous error
        {
            std::lock_guard<std::mutex> lock(m_loadingErrorMutex);
            m_loadingError.clear();
        }

        // Browser builds do not enable Emscripten pthreads. Keep the same load body, but run it
        // synchronously on the browser thread instead of asking std::async to create a worker.
        m_isLoading.store(true, std::memory_order_relaxed);
        auto loadFile = [this, filename]()
        {
            ScopedLoadingFlag loadingScope{m_isLoading};
            ScopedNanoVdbFailurePolicy failurePolicyScope{m_nanovdbFailurePolicy,
                                                          NanoVdbFailurePolicy::Degrade};

            try
            {
                auto const refreshMode = filename.extension() == ".3mf"
                                           ? RefreshMode::InteractiveFirst
                                           : RefreshMode::Normal;
                auto const previewMeshSdfConfig =
                  makeInteractivePreviewMeshSdfConfig(m_meshSdfEvaluationConfig);
                ScopedMeshSdfEvaluationConfigOverride previewMeshConfigOverride{
                  *this, previewMeshSdfConfig, refreshMode == RefreshMode::InteractiveFirst};

                loadImpl(filename);
                // Initial validation with FileLoad context - logs errors once.
                validateAssembly(nodes::ValidationContext::FileLoad);
                if (!m_core)
                {
                    updateFlatAssembly();
                    return;
                }

                // Chain into async model refresh. 3MF loads publish a lightweight command-stream
                // preview first, then start the optimized renderer and slicer compilation in the
                // background.
                refreshWorker(refreshMode);
            }
            catch (std::exception const & e)
            {
                // Store error for UI to display.
                {
                    std::lock_guard<std::mutex> lock(m_loadingErrorMutex);
                    m_loadingError = e.what();
                }
                auto logger = getSharedLogger();
                if (logger)
                {
                    logger->addEvent({fmt::format("File load error: {}", e.what()),
                                      events::Severity::Error});
                }
            }
            catch (...)
            {
                std::lock_guard<std::mutex> lock(m_loadingErrorMutex);
                m_loadingError = "Unknown file load error";
            }
        };

#ifdef __EMSCRIPTEN__
        loadFile();
#else
        try
        {
            m_futureFileLoad = std::async(std::launch::async, std::move(loadFile));
        }
        catch (...)
        {
            m_isLoading.store(false, std::memory_order_relaxed);
            throw;
        }
#endif
    }

    bool Document::isLoadingInProgress() const
    {
        return m_isLoading.load();
    }

    std::string Document::getLoadingError() const
    {
        std::lock_guard<std::mutex> lock(m_loadingErrorMutex);
        return m_loadingError;
    }

    void Document::merge(std::filesystem::path filename)
    {
        mergeImpl(filename);
        if (!m_core)
        {
            signalStructuralEdit();
            return;
        }
        (void) refreshModelAsync(); // Result intentionally ignored for merge
    }

    void Document::mergeOnly(std::filesystem::path filename)
    {
        mergeImpl(filename);
    }

    nodes::FunctionMatch Document::mergeAndResolve(std::filesystem::path filename,
                                                   std::string const & targetFunctionName)
    {
        // Snapshot existing function IDs before the merge.
        std::set<nodes::ResourceId> existingIds;
        if (m_assembly)
        {
            for (auto const & [id, _] : m_assembly->getFunctions())
            {
                existingIds.insert(id);
            }
        }

        // Try selective import: prune the source to only the tagged function
        // and its transitive dependencies before merging.
        if (filename.extension() == ".3mf")
        {
            auto prunedModel = io::pruneSourceForImport(filename, getSharedLogger());
            if (prunedModel.has_value())
            {
                io::mergeModelInto3mfDoc(*prunedModel, filename, *this);
            }
            else
            {
                mergeImpl(filename);
            }
        }
        else
        {
            mergeImpl(filename);
        }
        m_primitiveDateNeedsUpdate = true;

        if (!m_assembly)
        {
            return {};
        }

        return m_assembly->findImportedFunction(targetFunctionName, existingIds, nullptr);
    }

    void Document::saveAs(std::filesystem::path filename, bool writeThumbnail)
    {
        std::vector<Lib3MF_uint8> thumbnailPng;
        if (filename.extension() == ".3mf")
        {
            bool const webGpuSelected =
              m_backendRuntime != nullptr &&
              m_backendRuntime->getBackendKind() == compute::ComputeBackendKind::WebGPU;
            if (writeThumbnail)
            {
                if (webGpuSelected)
                {
#if defined(GLADIUS_ENABLE_WEBGPU)
                    try
                    {
                        auto const image = createThumbnailPng(256u, 256u);
                        thumbnailPng.assign(image.data.begin(), image.data.end());
                    }
                    catch (...)
                    {
                        writeThumbnail = false;
                    }
#else
                    writeThumbnail = false;
#endif
                }
                else if (m_core)
                {
#if defined(GLADIUS_ENABLE_OPENCL)
                    {
                        auto computeToken = m_core->waitForComputeToken();

                        {
                            // Refresh the graph for the thumbnail under the assembly token. It is
                            // released before the GPU work below, which keeps the compute -> assembly
                            // order and never holds the assembly while the GPU renders.
                            auto assemblyToken = waitForAssemblyToken();
                            updateParameterRegistration();
                            updateParameter();
                            updateFlatAssembly();
                        }

                        m_core->tryRefreshProgramProtected(getFlatAssembly());

                        if (m_core->prepareImageRendering())
                        {
                            thumbnailPng = renderOpenClThumbnailPng(*m_core, std::nullopt).data;
                        }
                        else
                        {
                            writeThumbnail = false;
                        }
                    }
#else
                    writeThumbnail = false;
#endif
                }
            }

            // Serialize from an immutable snapshot: the live document stays readable for the UI
            // while the package is written, and no assembly token is held during the file IO.
            auto const snapshot = createSaveSnapshot();
            io::Writer3mf writer(getSharedLogger());
            if (!thumbnailPng.empty())
            {
                writer.attachThumbnail(snapshot.model, thumbnailPng);
            }
            if (!writer.save(filename, snapshot, false))
            {
                throw std::runtime_error("Failed to write 3MF file: " + filename.string());
            }

            if (!completeSave(filename, snapshot.documentIdentity, snapshot.version))
            {
                // The document was edited while the snapshot was written, so it remains changed.
                auto assemblyToken = waitForAssemblyToken();
                m_currentAssemblyFileName = filename;
                if (m_assembly)
                {
                    m_assembly->setFilename(filename);
                }
            }
            return;
        }

        auto assemblyToken = waitForAssemblyToken();
        m_fileChanged = false;
        m_currentAssemblyFileName = filename;
        if (m_assembly)
        {
            m_assembly->setFilename(filename);
        }
    }

    PlainImage Document::createThumbnailPng(std::uint32_t const size)
    {
        return createThumbnailPng(size, size);
    }

    std::optional<compute::ComputeBackendKind> Document::getBackendKind() const noexcept
    {
        if (m_backendRuntime != nullptr)
        {
            return m_backendRuntime->getBackendKind();
        }

#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core)
        {
            return compute::ComputeBackendKind::OpenCL;
        }
#endif
        return std::nullopt;
    }

    PlainImage Document::createThumbnailPng(
      std::uint32_t const width,
      std::uint32_t const height,
      std::optional<compute::RenderCamera> camera,
      std::optional<compute::RenderSettingsSnapshot> settings)
    {
        if (width == 0u || height == 0u)
        {
            throw std::invalid_argument("Thumbnail dimensions must be greater than zero");
        }

#if !defined(GLADIUS_ENABLE_WEBGPU)
        (void) camera;
#endif
#if !defined(GLADIUS_ENABLE_OPENCL)
        (void) settings;
#endif

        if (m_backendRuntime != nullptr)
        {
            switch (m_backendRuntime->getBackendKind())
            {
            case compute::ComputeBackendKind::WebGPU:
#if defined(GLADIUS_ENABLE_WEBGPU)
                if (!m_backendRuntime->isAvailable())
                {
                    throw std::runtime_error("WebGPU thumbnail runtime is unavailable: " +
                                             m_backendRuntime->getErrorMessage());
                }
#ifdef __EMSCRIPTEN__
                (void) camera;
                (void) settings;
                throw webgpu::makeBrowserBlockingUnavailableError("WebGPU thumbnail render");
#else
                {
                    auto const pumpWebGpu = [this]
                    {
                        if (auto context = m_backendRuntime->getWebGPUContext())
                        {
                            context->processEvents();
                        }
                    };
                    return compute::runBlocking(createThumbnailPngAsync(width,
                                                                        height,
                                                                        std::move(camera),
                                                                        std::move(settings)),
                                                pumpWebGpu);
                }
#endif
#else
                throw std::runtime_error("WebGPU thumbnail generation is unavailable in this build");
#endif
            case compute::ComputeBackendKind::OpenCL:
#if defined(GLADIUS_ENABLE_OPENCL)
                if (auto core = m_backendRuntime->getOpenCLCore())
                {
                    return renderOpenClThumbnailPng(*core, settings);
                }
                throw std::runtime_error("OpenCL thumbnail core is unavailable");
#else
                throw std::runtime_error("OpenCL thumbnail generation is unavailable in this build");
#endif
            }
            throw std::runtime_error("Thumbnail generation is unavailable for the selected backend");
        }

#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core)
        {
            return renderOpenClThumbnailPng(*m_core, settings);
        }
#endif

        throw std::runtime_error("Thumbnail generation is unavailable for the selected backend");
    }

#if defined(GLADIUS_ENABLE_WEBGPU)
    compute::AsyncTask<PlainImage> Document::createThumbnailPngAsync(
      std::uint32_t const width,
      std::uint32_t const height,
      std::optional<compute::RenderCamera> camera,
      std::optional<compute::RenderSettingsSnapshot> settings,
      bool const usePreviewTarget)
    {
        if (width == 0u || height == 0u)
        {
            throw std::invalid_argument("Thumbnail dimensions must be greater than zero");
        }
        if (m_backendRuntime == nullptr ||
            m_backendRuntime->getBackendKind() != compute::ComputeBackendKind::WebGPU)
        {
            throw std::runtime_error("Selected WebGPU runtime is unavailable for thumbnail render");
        }
        if (!m_backendRuntime->isAvailable())
        {
            throw std::runtime_error("WebGPU thumbnail runtime is unavailable: " +
                                     m_backendRuntime->getErrorMessage());
        }

        auto * const boundsService = m_backendRuntime->getBoundsService();
        auto const context = m_backendRuntime->getWebGPUContext();
        if (boundsService == nullptr || !context)
        {
            throw std::runtime_error("Selected WebGPU runtime does not expose thumbnail services");
        }

        std::shared_ptr<const compute::RenderSceneSnapshot> thumbnailSnapshot;
        std::uint64_t generation = 1u;
        {
            auto assemblyToken = waitForAssemblyToken();
            updateFlatAssembly();
            auto const flatAssembly = usePreviewTarget ? getPreviewFlatAssembly() : getFlatAssembly();
            if (!flatAssembly || !flatAssembly->assemblyModel())
            {
                throw std::runtime_error("WebGPU thumbnail requires a flattened assembly");
            }

            std::uint64_t const baseGeneration = std::max<std::uint64_t>(structuralEditEpoch(), 1u);
            generation = usePreviewTarget
                           ? ((std::uint64_t{1} << 62u)
                              | ((previewTargetRevision() & 0x3fffffffULL) << 32u)
                              | (baseGeneration & 0xffffffffULL))
                           : baseGeneration;
            auto snapshot = compute::AnalyticRenderSceneSnapshotFactory::create(
              *flatAssembly->assemblyModel(), generation, getResourceManager());
            if (!snapshot.isValid())
            {
                throw std::runtime_error("WebGPU thumbnail could not create a valid scene snapshot");
            }
            thumbnailSnapshot =
              std::make_shared<const compute::RenderSceneSnapshot>(std::move(snapshot));
        }

        auto const renderSettings = settings.value_or(compute::RenderSettingsSnapshot{});
        compute::RenderBounds modelBounds;
        {
            // Probe authoritative bounds so the frame fits the model regardless of camera.
            auto const previousSnapshot = m_backendRuntime->getRenderBackendSession() != nullptr
                                            ? m_backendRuntime->getRenderBackendSession()->getSceneSnapshot()
                                            : nullptr;
            boundsService->setSceneSnapshot(thumbnailSnapshot);
            struct SnapshotRestorer
            {
                compute::IBoundsService * service;
                std::shared_ptr<const compute::RenderSceneSnapshot> previous;

                ~SnapshotRestorer()
                {
                    service->setSceneSnapshot(previous);
                }
            } const restorer{boundsService, previousSnapshot};

            compute::BoundsRequest boundsRequest;
            boundsRequest.freshness = {.sceneGeneration = generation,
                                       .viewGeneration = 0u,
                                       .parameterGeneration = generation,
                                       .resourceGeneration = generation,
                                       .evaluationGeneration = generation};
            boundsRequest.probeSettings.resolution = {256u, 256u, 256u};
            boundsRequest.probeSettings.tileSize = {64u, 64u, 64u};
            boundsRequest.probeSettings.allowMetadataFallback = false;

            std::optional<compute::BoundsResult> result;
            for (std::size_t expansion = 0u;; ++expansion)
            {
                auto submission = boundsService->submit(boundsRequest);
                if (!submission)
                {
                    throw std::runtime_error("WebGPU bounds service rejected the thumbnail request");
                }
                while (submission->getStatus() == compute::BoundsSubmissionStatus::Pending)
                {
                    submission->progress();
                    if (submission->getStatus() == compute::BoundsSubmissionStatus::Pending)
                    {
                        co_await compute::AsyncYield{};
                    }
                }
                result = submission->takeResult();
                if (result.has_value() && result->isUsable())
                {
                    break;
                }
                if (result.has_value() && expansion < compute::MAX_BOUNDS_PROBE_EXPANSIONS)
                {
                    auto const expanded =
                      compute::expandedProbeDomain(*result, boundsRequest.probeDomain);
                    if (expanded.has_value())
                    {
                        boundsRequest.probeDomain = *expanded;
                        continue;
                    }
                }
                break;
            }
            // An implicit surface that runs past the probe domain has no authoritative extent, but
            // the box the probe did measure still frames the camera, so the capture shows geometry
            // escaping the edge of the frame rather than failing outright.
            modelBounds = compute::resolveCaptureBounds(
              result.value_or(compute::BoundsResult{}), compute::kDesignDomainCaptureBounds);
            rememberCaptureBoundsFailure(generation, result);
        }

        co_return co_await webgpu::WebGPUThumbnailRenderer::renderPngAsync(
          context, thumbnailSnapshot, modelBounds, width, height, renderSettings, {}, std::move(camera));
    }
#endif

    void Document::setAgentSessionJson(std::string json)
    {
        std::lock_guard<std::mutex> lock(m_agentSessionMutex);
        m_agentSessionJson = std::move(json);
    }

    std::string Document::getAgentSessionJson() const
    {
        std::lock_guard<std::mutex> lock(m_agentSessionMutex);
        return m_agentSessionJson;
    }

    io::SaveSnapshot Document::createSaveSnapshot() const
    {
        auto assemblyToken = waitForAssemblyToken();
        if (!m_assembly)
        {
            throw std::runtime_error("Cannot create save snapshot without an assembly");
        }
        if (!m_3mfmodel)
        {
            throw std::runtime_error("Cannot create save snapshot without a 3MF model");
        }

        auto const wrapper = io::loadLib3mfScoped();
        Lib3MF::PModel modelCopy;
        auto assemblyCopy = std::make_shared<nodes::Assembly>(*m_assembly);

        auto cloneLiveModel = [&](bool stripAgentMetadata) -> Lib3MF::PModel
        {
            std::vector<Lib3MF_uint8> buffer;
            if (stripAgentMetadata)
            {
                auto metaGroup = m_3mfmodel->GetMetaDataGroup();
                std::vector<std::string> removedValues;
                if (metaGroup)
                {
                    for (Lib3MF_uint32 i = metaGroup->GetMetaDataCount(); i > 0; --i)
                    {
                        auto meta = metaGroup->GetMetaData(i - 1);
                        if (meta && meta->GetNameSpace() == "gladius"
                            && meta->GetName() == "agent-session")
                        {
                            removedValues.push_back(meta->GetValue());
                            metaGroup->RemoveMetaDataByIndex(i - 1);
                        }
                    }
                }
                struct RestoreMetaGuard
                {
                    Lib3MF::PMetaDataGroup group;
                    std::vector<std::string> values;
                    ~RestoreMetaGuard()
                    {
                        if (!group)
                        {
                            return;
                        }
                        for (auto const & value : values)
                        {
                            try
                            {
                                group->AddMetaData("gladius", "agent-session", value, "xs:string", true);
                            }
                            catch (...)
                            {
                            }
                        }
                    }
                } restoreGuard{metaGroup, std::move(removedValues)};

                auto const writer = m_3mfmodel->QueryWriter("3mf");
                writer->WriteToBuffer(buffer);
            }
            else
            {
                auto const writer = m_3mfmodel->QueryWriter("3mf");
                writer->WriteToBuffer(buffer);
            }

            auto copy = wrapper->CreateModel();
            auto reader = copy->QueryReader("3mf");
            reader->ReadFromBuffer(buffer);
            return copy;
        };

        bool recoveredFromAssembly = false;
        try
        {
            modelCopy = cloneLiveModel(false);
        }
        catch (std::exception const & firstError)
        {
            try
            {
                modelCopy = cloneLiveModel(true);
                if (getSharedLogger())
                {
                    getSharedLogger()->addEvent(
                      {fmt::format("Live 3MF snapshot required stripping embedded agent-session "
                                   "metadata: {}",
                                   firstError.what()),
                       events::Severity::Warning});
                }
            }
            catch (std::exception const & secondError)
            {
                modelCopy = wrapper->CreateModel();
                io::Writer3mf recoveryWriter(getSharedLogger());
                if (!recoveryWriter.tryUpdateModel(modelCopy, *assemblyCopy))
                {
                    throw std::runtime_error(
                      fmt::format("Failed to clone live 3MF model ({}) and could not cleanly "
                                  "rebuild snapshot from assembly ({})",
                                  firstError.what(),
                                  secondError.what()));
                }
                recoveredFromAssembly = true;
                if (getSharedLogger())
                {
                    getSharedLogger()->addEvent(
                      {fmt::format("Recovered save snapshot by rebuilding implicit functions from "
                                   "the live assembly because the live 3MF model could not be "
                                   "serialized ({}). Non-implicit 3MF data may have been omitted.",
                                   secondError.what()),
                       events::Severity::Warning});
                }
            }
        }

        std::string const agentJson = recoveredFromAssembly ? std::string{} : getAgentSessionJson();
        if (!agentJson.empty())
        {
            auto metaGroup = modelCopy->GetMetaDataGroup();
            if (metaGroup)
            {
                bool updated = false;
                auto const metaCount = metaGroup->GetMetaDataCount();
                for (Lib3MF_uint32 i = 0; i < metaCount; ++i)
                {
                    auto meta = metaGroup->GetMetaData(i);
                    if (meta && meta->GetNameSpace() == "gladius"
                        && meta->GetName() == "agent-session")
                    {
                        meta->SetValue(agentJson);
                        updated = true;
                        break;
                    }
                }
                if (!updated)
                {
                    metaGroup->AddMetaData("gladius", "agent-session", agentJson, "xs:string", true);
                }
            }
        }

        io::SaveSnapshot snapshot;
        snapshot.assembly = std::move(assemblyCopy);
        snapshot.model = std::move(modelCopy);
        snapshot.documentIdentity = documentIdentity();
        snapshot.version = saveVersion();
        return snapshot;
    }

    uint64_t Document::saveVersion() const
    {
        return m_saveVersion.load(std::memory_order_acquire);
    }

    io::DocumentIdentity Document::documentIdentity() const
    {
        return m_documentIdentity.load(std::memory_order_acquire);
    }

    bool Document::completeSave(std::filesystem::path filename,
                                io::DocumentIdentity snapshotDocumentIdentity,
                                uint64_t snapshotVersion)
    {
        if (documentIdentity() != snapshotDocumentIdentity || saveVersion() != snapshotVersion)
        {
            return false;
        }

        auto assemblyToken = waitForAssemblyToken();
        m_currentAssemblyFileName = filename;
        m_fileChanged = false;
        if (m_assembly)
        {
            m_assembly->setFilename(filename);
        }
        return true;
    }

    nodes::SharedAssembly Document::getAssembly() const
    {

        return m_assembly;
    }

    nodes::SharedAssembly Document::getFlatAssembly() const
    {
        return m_flatAssembly;
    }

    nodes::SharedAssembly Document::getPreviewAssembly() const
    {
        std::lock_guard<std::mutex> lock(m_previewTargetMutex);
        if (m_previewAssembly &&
            (!m_previewRenderTarget.isFullDocument() || !m_previewHiddenTargets.empty()))
        {
            return m_previewAssembly;
        }
        return m_assembly;
    }

    nodes::SharedAssembly Document::getPreviewFlatAssembly() const
    {
        std::lock_guard<std::mutex> lock(m_previewTargetMutex);
        if (m_previewFlatAssembly &&
            (!m_previewRenderTarget.isFullDocument() || !m_previewHiddenTargets.empty()))
        {
            return m_previewFlatAssembly;
        }
        return m_flatAssembly;
    }

    bool Document::isPreviewTargetHidden(PreviewRenderTarget const & target) const
    {
        std::lock_guard<std::mutex> lock(m_previewTargetMutex);
        for (auto const & hidden : m_previewHiddenTargets)
        {
            if (hidden.matchesSelection(target))
            {
                return true;
            }
        }
        return false;
    }

    bool Document::hasHiddenPreviewTargets() const
    {
        std::lock_guard<std::mutex> lock(m_previewTargetMutex);
        return !m_previewHiddenTargets.empty();
    }

    std::vector<PreviewRenderTarget> Document::getHiddenPreviewTargets() const
    {
        std::lock_guard<std::mutex> lock(m_previewTargetMutex);
        return m_previewHiddenTargets;
    }

    void Document::setHiddenPreviewTargets(std::vector<PreviewRenderTarget> const & hiddenTargets)
    {
        {
            std::lock_guard<std::mutex> lock(m_previewTargetMutex);
            m_previewHiddenTargets = hiddenTargets;
            if (!m_previewHiddenTargets.empty())
            {
                m_previewRenderTarget = PreviewRenderTarget{};
            }
            m_previewTargetRevision.fetch_add(1u, std::memory_order_relaxed);
        }

        if (hiddenTargets.empty())
        {
            std::lock_guard<std::mutex> lock(m_previewTargetMutex);
            if (m_previewRenderTarget.isFullDocument())
            {
                m_previewAssembly.reset();
                m_previewFlatAssembly.reset();
#if defined(GLADIUS_ENABLE_OPENCL)
                if (m_core)
                {
                    m_core->setPreviewOnlyAssembly(nullptr);
                }
#endif
                return;
            }
        }

        auto const nanoVdbBuildPolicy = getNanoVdbBuildPolicy();
        {
            auto assemblyToken = waitForAssemblyToken();
            rebuildPreviewAssemblyLocked(nanoVdbBuildPolicy);
        }

#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core)
        {
            nodes::SharedAssembly previewFlat;
            bool isFull = true;
            {
                std::lock_guard<std::mutex> lock(m_previewTargetMutex);
                isFull = m_previewRenderTarget.isFullDocument() && m_previewHiddenTargets.empty();
                previewFlat = m_previewFlatAssembly;
            }
            m_core->setPreviewOnlyAssembly(isFull ? nullptr : previewFlat);
        }
#endif
    }

    void Document::showAllPreviewTargets()
    {
        {
            std::lock_guard<std::mutex> lock(m_previewTargetMutex);
            m_previewRenderTarget = PreviewRenderTarget{};
            m_previewHiddenTargets.clear();
            m_previewAssembly.reset();
            m_previewFlatAssembly.reset();
            m_previewTargetRevision.fetch_add(1u, std::memory_order_relaxed);
        }
#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core)
        {
            m_core->setPreviewOnlyAssembly(nullptr);
        }
#endif
    }

    std::uint64_t Document::previewTargetRevision() const noexcept
    {
        return m_previewTargetRevision.load(std::memory_order_relaxed);
    }

    void Document::setPreviewTargetHidden(PreviewRenderTarget const & target, bool hidden)
    {
        if (target.isFullDocument())
        {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(m_previewTargetMutex);
            auto it = std::find_if(m_previewHiddenTargets.begin(),
                                   m_previewHiddenTargets.end(),
                                   [&](PreviewRenderTarget const & entry)
                                   { return entry.matchesSelection(target); });
            if (hidden && it == m_previewHiddenTargets.end())
            {
                m_previewHiddenTargets.push_back(target);
            }
            else if (!hidden && it != m_previewHiddenTargets.end())
            {
                m_previewHiddenTargets.erase(it);
            }
            else
            {
                return;
            }
            m_previewTargetRevision.fetch_add(1u, std::memory_order_relaxed);
        }

        auto const nanoVdbBuildPolicy = getNanoVdbBuildPolicy();
        {
            auto assemblyToken = waitForAssemblyToken();
            rebuildPreviewAssemblyLocked(nanoVdbBuildPolicy);
        }

#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core)
        {
            nodes::SharedAssembly previewFlat;
            bool useFull = true;
            {
                std::lock_guard<std::mutex> lock(m_previewTargetMutex);
                useFull =
                  m_previewRenderTarget.isFullDocument() && m_previewHiddenTargets.empty();
                previewFlat = m_previewFlatAssembly;
            }
            m_core->setPreviewOnlyAssembly(useFull ? nullptr : previewFlat);
        }
#endif
    }

    std::vector<PreviewRenderTargetOption> Document::getPreviewRenderTargetOptions() const
    {
        std::lock_guard<std::mutex> lock(m_previewTargetMutex);
        return m_previewRenderTargetOptions;
    }

    PreviewRenderTarget Document::getPreviewRenderTarget() const
    {
        std::lock_guard<std::mutex> lock(m_previewTargetMutex);
        return m_previewRenderTarget;
    }

    void Document::refreshPreviewRenderTargetOptionsLocked()
    {
        auto options = io::Importer3mf::enumeratePreviewRenderTargets(m_3mfmodel);
        std::lock_guard<std::mutex> lock(m_previewTargetMutex);
        m_previewRenderTargetOptions = std::move(options);

        // Validate current selection against the refreshed options.
        bool found = m_previewRenderTarget.isFullDocument();
        if (!found)
        {
            for (auto const & option : m_previewRenderTargetOptions)
            {
                if (option.target.matchesSelection(m_previewRenderTarget) &&
                    option.target.resourceId == m_previewRenderTarget.resourceId)
                {
                    m_previewRenderTarget.label = option.target.label;
                    found = true;
                    break;
                }
            }
        }
        if (!found)
        {
            m_previewRenderTarget = PreviewRenderTarget{};
            m_previewAssembly.reset();
            m_previewFlatAssembly.reset();
        }
    }

    void Document::refreshPreviewRenderTargetOptions()
    {
        auto assemblyToken = waitForAssemblyToken();
        refreshPreviewRenderTargetOptionsLocked();
    }

    void Document::rebuildPreviewAssemblyLocked(NanoVdbBuildPolicy const & nanoVdbBuildPolicy)
    {
        PreviewRenderTarget activeTarget;
        std::vector<PreviewRenderTarget> hiddenTargets;
        {
            std::lock_guard<std::mutex> lock(m_previewTargetMutex);
            activeTarget = m_previewRenderTarget;
            hiddenTargets = m_previewHiddenTargets;
        }

        if ((activeTarget.isFullDocument() && hiddenTargets.empty()) || !m_3mfmodel || !m_assembly)
        {
            std::lock_guard<std::mutex> lock(m_previewTargetMutex);
            m_previewAssembly.reset();
            m_previewFlatAssembly.reset();
            return;
        }

        // Clone the canonical assembly so function models are available without mutating m_assembly.
        auto previewAssembly = std::make_shared<nodes::Assembly>(*m_assembly);
        auto const assemblyModelId = previewAssembly->getAssemblyModelId();
        auto newPreviewModel = std::make_shared<nodes::Model>();
        newPreviewModel->setResourceId(assemblyModelId);
        newPreviewModel->createBeginEndWithDefaultInAndOuts();

        io::Importer3mf importer{getSharedLogger()};
        importer.setMeshRepairConfig(m_meshRepairConfig);
        importer.setMeshSdfEvaluationConfig(m_meshSdfEvaluationConfig);
        importer.setNanoVdbBuildPolicy(nanoVdbBuildPolicy);

        bool const built = importer.buildPreviewAssembly(
          m_3mfmodel, *this, activeTarget, *newPreviewModel, hiddenTargets);
        if (!built)
        {
            if (!hiddenTargets.empty())
            {
                // All visible items are hidden: emit an empty SDF so the preview clears cleanly.
                auto emptySdf = newPreviewModel->create<nodes::ConstantScalar>();
                emptySdf->parameter().at(nodes::FieldNames::Value) = nodes::VariantParameter(1.0e6f);
                if (auto * shapeSink =
                      newPreviewModel->getEndNode()->getParameter(nodes::FieldNames::Shape))
                {
                    shapeSink->setInputFromPort(emptySdf->getValueOutputPort());
                }
            }
            else
            {
                std::lock_guard<std::mutex> lock(m_previewTargetMutex);
                m_previewRenderTarget = PreviewRenderTarget{};
                m_previewAssembly.reset();
                m_previewFlatAssembly.reset();
                return;
            }
        }

        previewAssembly->getFunctions()[assemblyModelId] = newPreviewModel;
        previewAssembly->updateInputsAndOutputs();

        auto previewFlat = flattenAssembly(*previewAssembly);
        {
            std::lock_guard<std::mutex> lock(m_previewTargetMutex);
            m_previewAssembly = std::move(previewAssembly);
            m_previewFlatAssembly = std::move(previewFlat);
        }
    }

    void Document::setPreviewRenderTarget(PreviewRenderTarget const & target)
    {
        PreviewRenderTarget resolvedTarget;
        {
            std::lock_guard<std::mutex> lock(m_previewTargetMutex);
            if (target.isFullDocument())
            {
                resolvedTarget = PreviewRenderTarget{};
            }
            else
            {
                bool found = false;
                for (auto const & option : m_previewRenderTargetOptions)
                {
                    if (option.target.matchesSelection(target))
                    {
                        resolvedTarget = option.target;
                        found = true;
                        break;
                    }
                }
                if (!found)
                {
                    resolvedTarget = PreviewRenderTarget{};
                }
            }

            if (m_previewRenderTarget.matchesSelection(resolvedTarget) &&
                m_previewHiddenTargets.empty())
            {
                return;
            }
            m_previewRenderTarget = resolvedTarget;
            m_previewHiddenTargets.clear();
            m_previewTargetRevision.fetch_add(1u, std::memory_order_relaxed);
        }

        auto const nanoVdbBuildPolicy = getNanoVdbBuildPolicy();
        {
            auto assemblyToken = waitForAssemblyToken();
            rebuildPreviewAssemblyLocked(nanoVdbBuildPolicy);
        }

#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core)
        {
            nodes::SharedAssembly previewFlat;
            bool isFull = true;
            {
                std::lock_guard<std::mutex> lock(m_previewTargetMutex);
                isFull = m_previewRenderTarget.isFullDocument();
                previewFlat = m_previewFlatAssembly;
            }
            m_core->setPreviewOnlyAssembly(isFull ? nullptr : previewFlat);
        }
#endif
    }

    std::optional<std::filesystem::path> Document::getCurrentAssemblyFilename() const
    {
        return m_currentAssemblyFileName;
    }

    float Document::getFloatParameter(ResourceId modelId,
                                      std::string const & nodeName,
                                      std::string const & parameterName)
    {

        auto const & parameter = findParameterOrThrow(modelId, nodeName, parameterName);
        auto val = parameter.getValue();
        if (auto * pval = std::get_if<float>(&val))
        {
            return *pval;
        }
        throw ParameterCouldNotBeConvertedToFloat();
    }

    void Document::setFloatParameter(ResourceId modelId,
                                     std::string const & nodeName,
                                     std::string const & parameterName,
                                     float value)
    {

        findParameterOrThrow(modelId, nodeName, parameterName).setValue(value);
    }

    std::string & Document::getStringParameter(ResourceId modelId,
                                               std::string const & nodeName,
                                               std::string const & parameterName)
    {

        auto const & parameter = findParameterOrThrow(modelId, nodeName, parameterName);
        auto val = parameter.getValue();
        if (auto * pval = std::get_if<std::string>(&val))
        {
            return *pval;
        }
        throw ParameterCouldNotBeConvertedToString();
    }

    void Document::setStringParameter(ResourceId modelId,
                                      std::string const & nodeName,
                                      std::string const & parameterName,
                                      std::string const & value)
    {

        findParameterOrThrow(modelId, nodeName, parameterName).setValue(value);
    }

    nodes::float3 & Document::getVector3fParameter(ResourceId modelId,
                                                   std::string const & nodeName,
                                                   std::string const & parameterName)
    {

        auto const & parameter = findParameterOrThrow(modelId, nodeName, parameterName);
        auto val = parameter.getValue();
        if (auto * pval = std::get_if<nodes::float3>(&val))
        {
            return *pval;
        }
        throw ParameterCouldNotBeConvertedToVector();
    }

    void Document::setVector3fParameter(ResourceId modelId,
                                        std::string const & nodeName,
                                        std::string const & parameterName,
                                        nodes::float3 const & value)
    {

        findParameterOrThrow(modelId, nodeName, parameterName).setValue(value);
    }

    PolyLines Document::generateContour(float z, nodes::SliceParameter const & sliceParameter)
    {
#if !defined(GLADIUS_ENABLE_OPENCL)
        return generateContourWebGpu(z, sliceParameter);
#else
        if (!m_core)
        {
            return generateContourWebGpu(z, sliceParameter);
        }

        if (z != m_core->getSliceHeight())
        {
            m_core->setSliceHeight(z);
            m_core->requestContourUpdate(sliceParameter);
        }

        auto contourExtractor = m_core->getContour();
        PolyLines contours = contourExtractor->getContour();
        if (sliceParameter.offset != 0.f)
        {
            return contourExtractor->generateOffsetContours(sliceParameter.offset, contours);
        }
        return contours;
    #endif
    }

        PolyLines Document::generateContourWebGpu(
            float z,
            nodes::SliceParameter const & sliceParameter,
            std::optional<compute::RenderBounds> modelBounds)
    {
#if !defined(GLADIUS_ENABLE_WEBGPU)
        (void) z;
        (void) sliceParameter;
        throw std::runtime_error("Contour generation is unavailable for the selected backend");
#else
        auto const flatAssembly = getFlatAssembly();
        if (!flatAssembly || flatAssembly->assemblyModel() == nullptr)
        {
            throw std::runtime_error("Contour generation requires a loaded model");
        }

        if (!m_webGpuContourGenerator)
        {
            m_webGpuContourGenerator = std::make_unique<webgpu::WebGPUContourGenerator>();
        }
        auto & generator = *m_webGpuContourGenerator;
        if (!generator.isAvailable())
        {
            throw std::runtime_error("WebGPU device is unavailable: " + generator.getErrorMessage());
        }

        // Lower the flattened model into a WGSL evaluator and compose it with the
        // resource modules referenced by the snapshot.
        auto snapshot = compute::AnalyticRenderSceneSnapshotFactory::create(
                    *flatAssembly->assemblyModel(), 1u, getResourceManager());
        if (!snapshot.isValid())
        {
            throw std::runtime_error("Failed to create analytic scene for contour generation");
        }

        auto baseRequest = webgpu::makeSdfEvaluationRequest(snapshot);

        webgpu::ContourGridRequest gridRequest;
        gridRequest.zHeight_mm = z;
        gridRequest.useAdaptiveContour = sliceParameter.useAdaptiveContour;
        gridRequest.minFeatureSize_mm = sliceParameter.minFeatureSize_mm;

        float4 contourBounds{};
        if (modelBounds.has_value() && modelBounds->isValid())
        {
            contourBounds = {modelBounds->min[0],
                             modelBounds->min[1],
                             modelBounds->max[0],
                             modelBounds->max[1]};
        }
        else
        {
            BoundingBox const bbox = computeBoundingBox();
            contourBounds = {bbox.min.x, bbox.min.y, bbox.max.x, bbox.max.y};
        }

        auto const gridDefinition = slicer::makeAdaptiveContourGrid(contourBounds);
        gridRequest.clippingArea = gridDefinition.clippingArea;
        gridRequest.width = gridDefinition.width;
        gridRequest.height = gridDefinition.height;

        auto contours =
          generator.generateAdaptiveContours(baseRequest, gridRequest, getSharedLogger());
        if (sliceParameter.offset == 0.0f)
        {
            return contours;
        }

        ContourExtractor offsetGenerator(getSharedLogger());
        return offsetGenerator.generateOffsetContours(sliceParameter.offset, contours);
#endif
    }

    std::optional<slicer::SdfGrid> Document::sampleSdfSlice(
      float z,
      float4 clippingArea,
      int width,
      int height)
    {
        if (width < 2 || height < 2)
        {
            return std::nullopt;
        }
#if defined(GLADIUS_ENABLE_WEBGPU)
        auto const flatAssembly = getFlatAssembly();
        if (flatAssembly && flatAssembly->assemblyModel() != nullptr)
        {
            if (!m_webGpuContourGenerator)
            {
                m_webGpuContourGenerator = std::make_unique<webgpu::WebGPUContourGenerator>();
            }
            if (m_webGpuContourGenerator->isAvailable())
            {
                auto snapshot = compute::AnalyticRenderSceneSnapshotFactory::create(
                  *flatAssembly->assemblyModel(), 1u, getResourceManager());
                if (snapshot.isValid())
                {
                    auto baseRequest = webgpu::makeSdfEvaluationRequest(snapshot);
                    webgpu::ContourGridRequest gridRequest;
                    gridRequest.zHeight_mm = z;
                    gridRequest.clippingArea = clippingArea;
                    gridRequest.width = width;
                    gridRequest.height = height;
                    gridRequest.useAdaptiveContour = false;
                    return m_webGpuContourGenerator->renderSdfGrid(baseRequest, gridRequest);
                }
            }
        }
#endif
        (void) z;
        (void) clippingArea;
        return std::nullopt;
    }

    std::vector<float> Document::sampleSdfPlane(
      compute::ResolvedPlaneIntersection const & plane,
      std::uint32_t const sampleWidth,
      std::uint32_t const sampleHeight,
      bool const usePreviewTarget)
    {
        if (sampleWidth < 2u || sampleHeight < 2u || plane.widthMm <= 0.0f || plane.heightMm <= 0.0f)
        {
            return {};
        }
#if defined(GLADIUS_ENABLE_WEBGPU)
        auto const flatAssembly = usePreviewTarget ? getPreviewFlatAssembly() : getFlatAssembly();
        if (flatAssembly && flatAssembly->assemblyModel() != nullptr)
        {
            webgpu::WebGPUSdfEvaluator evaluator(
              m_backendRuntime != nullptr ? m_backendRuntime->getWebGPUContext() : nullptr);
            if (evaluator.isAvailable())
            {
                auto snapshot = compute::AnalyticRenderSceneSnapshotFactory::create(
                  *flatAssembly->assemblyModel(), 1u, getResourceManager());
                if (snapshot.isValid())
                {
                    auto const baseRequest = webgpu::makeSdfEvaluationRequest(snapshot);
                    std::size_t const totalPoints =
                      static_cast<std::size_t>(sampleWidth) * sampleHeight;
                    std::vector<float> values(totalPoints, 0.0f);

                    auto positionSource = [&](std::size_t const offset,
                                              std::size_t const count,
                                              std::vector<std::array<float, 3>> & out) {
                        out.resize(count);
                        for (std::size_t i = 0; i < count; ++i)
                        {
                            std::size_t const idx = offset + i;
                            std::uint32_t const px = static_cast<std::uint32_t>(idx % sampleWidth);
                            std::uint32_t const py = static_cast<std::uint32_t>(idx / sampleWidth);
                            float const u =
                              (static_cast<float>(px) / static_cast<float>(sampleWidth - 1u) - 0.5f) *
                              plane.widthMm;
                            float const v =
                              (0.5f - static_cast<float>(py) / static_cast<float>(sampleHeight - 1u)) *
                              plane.heightMm;
                            out[i] = {
                              plane.originMm[0] + u * plane.right[0] + v * plane.up[0],
                              plane.originMm[1] + u * plane.right[1] + v * plane.up[1],
                              plane.originMm[2] + u * plane.right[2] + v * plane.up[2]};
                        }
                    };
                    auto valueSink = [&](std::size_t const offset, std::vector<float> && batch) {
                        std::copy(batch.begin(), batch.end(), values.begin() + offset);
                    };

                    if (evaluator.evaluateGenerated(
                          baseRequest, totalPoints, positionSource, valueSink))
                    {
                        return values;
                    }
                }
            }
        }
#endif
        (void) plane;
        (void) usePreviewTarget;
        return {};
    }

#if defined(GLADIUS_ENABLE_WEBGPU)
    compute::AsyncTask<std::vector<float>> Document::sampleSdfPlaneAsync(
      compute::ResolvedPlaneIntersection const & plane,
      std::uint32_t const sampleWidth,
      std::uint32_t const sampleHeight,
      bool const usePreviewTarget)
    {
        if (sampleWidth < 2u || sampleHeight < 2u || plane.widthMm <= 0.0f || plane.heightMm <= 0.0f)
        {
            co_return {};
        }

        auto const flatAssembly = usePreviewTarget ? getPreviewFlatAssembly() : getFlatAssembly();
        if (!flatAssembly || flatAssembly->assemblyModel() == nullptr)
        {
            co_return {};
        }

        webgpu::WebGPUSdfEvaluator evaluator(
          m_backendRuntime != nullptr ? m_backendRuntime->getWebGPUContext() : nullptr);
        if (!evaluator.isAvailable())
        {
            co_return {};
        }

        auto snapshot = compute::AnalyticRenderSceneSnapshotFactory::create(
          *flatAssembly->assemblyModel(), 1u, getResourceManager());
        if (!snapshot.isValid())
        {
            co_return {};
        }

        auto const baseRequest = webgpu::makeSdfEvaluationRequest(snapshot);
        std::size_t const totalPoints = static_cast<std::size_t>(sampleWidth) * sampleHeight;
        std::vector<float> values(totalPoints, 0.0f);

        auto positionSource = [plane, sampleWidth, sampleHeight](
                                std::size_t const offset,
                                std::size_t const count,
                                std::vector<std::array<float, 3>> & out) {
            out.resize(count);
            for (std::size_t i = 0; i < count; ++i)
            {
                std::size_t const idx = offset + i;
                std::uint32_t const px = static_cast<std::uint32_t>(idx % sampleWidth);
                std::uint32_t const py = static_cast<std::uint32_t>(idx / sampleWidth);
                float const u =
                  (static_cast<float>(px) / static_cast<float>(sampleWidth - 1u) - 0.5f) *
                  plane.widthMm;
                float const v =
                  (0.5f - static_cast<float>(py) / static_cast<float>(sampleHeight - 1u)) *
                  plane.heightMm;
                out[i] = {
                  plane.originMm[0] + u * plane.right[0] + v * plane.up[0],
                  plane.originMm[1] + u * plane.right[1] + v * plane.up[1],
                  plane.originMm[2] + u * plane.right[2] + v * plane.up[2]};
            }
        };
        auto valueSink = [&values](std::size_t const offset, std::vector<float> && batch) {
            std::copy(batch.begin(), batch.end(), values.begin() + offset);
        };

        if (co_await evaluator.evaluateGeneratedAsync(
              baseRequest, totalPoints, std::move(positionSource), std::move(valueSink)))
        {
            co_return values;
        }
        co_return {};
    }
#endif

#if defined(GLADIUS_ENABLE_WEBGPU)
    std::optional<compute::BoundsFailureDiagnostic> Document::getBoundsFailure() const
    {
        std::scoped_lock lock{m_boundsFailureMutex};
        if (!m_boundsFailure.has_value() || m_boundsFailure->epoch != structuralEditEpoch())
        {
            return std::nullopt;
        }
        return m_boundsFailure->failure;
    }

    std::optional<compute::BoundsFailureDiagnostic> Document::getCaptureBoundsFailure() const
    {
        std::scoped_lock lock{m_boundsFailureMutex};
        if (!m_captureBoundsFailure.has_value()
            || m_captureBoundsFailure->epoch != std::max<uint64_t>(structuralEditEpoch(), 1u))
        {
            return std::nullopt;
        }
        return m_captureBoundsFailure->failure;
    }

    void Document::rememberCaptureBoundsFailure(std::uint64_t const generation,
                                                std::optional<compute::BoundsResult> const & result) const
    {
        std::scoped_lock lock{m_boundsFailureMutex};
        if (result.has_value() && !result->isUsable())
        {
            m_captureBoundsFailure =
              CachedBoundsFailure{generation, compute::describeBoundsFailure(*result)};
        }
        else
        {
            m_captureBoundsFailure = std::nullopt;
        }
    }

    void Document::rememberBoundsFailure(std::optional<compute::BoundsResult> const & result) const
    {
        std::scoped_lock lock{m_boundsFailureMutex};
        if (result.has_value() && !result->isUsable())
        {
            m_boundsFailure =
              CachedBoundsFailure{structuralEditEpoch(), compute::describeBoundsFailure(*result)};
        }
        else
        {
            m_boundsFailure = result.has_value() ? std::nullopt : m_boundsFailure;
        }
    }

    compute::AsyncTask<std::optional<compute::BoundsResult>> Document::computeModelBoundsAsync(
      bool const usePreviewTarget)
    {
        if (m_backendRuntime == nullptr ||
            m_backendRuntime->getBackendKind() != compute::ComputeBackendKind::WebGPU ||
            !m_backendRuntime->isAvailable())
        {
            co_return std::nullopt;
        }

        auto * const renderSession = m_backendRuntime->getRenderBackendSession();
        auto * const boundsService = m_backendRuntime->getBoundsService();
        if (renderSession == nullptr || boundsService == nullptr || !boundsService->isAvailable())
        {
            co_return std::nullopt;
        }

        std::shared_ptr<const compute::RenderSceneSnapshot> boundsSnapshot;
        std::uint64_t generation = 1u;
        compute::RenderFreshnessStamp freshness{};
        {
            auto assemblyToken = waitForAssemblyToken();
            updateFlatAssembly();
            auto const flatAssembly = usePreviewTarget ? getPreviewFlatAssembly() : getFlatAssembly();
            if (!flatAssembly || flatAssembly->assemblyModel() == nullptr)
            {
                co_return std::nullopt;
            }

            std::uint64_t const baseGeneration = std::max<std::uint64_t>(structuralEditEpoch(), 1u);
            std::uint64_t const previewViewGen =
              usePreviewTarget ? (previewTargetRevision() + 1u) : 0u;
            generation = usePreviewTarget
                           ? ((std::uint64_t{1} << 62u)
                              | ((previewTargetRevision() & 0x3fffffffULL) << 32u)
                              | (baseGeneration & 0xffffffffULL))
                           : baseGeneration;
            freshness = compute::RenderFreshnessStamp{.sceneGeneration = generation,
                                                      .viewGeneration = previewViewGen,
                                                      .parameterGeneration = baseGeneration,
                                                      .resourceGeneration = baseGeneration,
                                                      .evaluationGeneration = baseGeneration};
            // A cached failure is returned as-is: an unbounded model would otherwise re-sample the
            // whole grid on every capture, and callers need the reason anyway.
            if (auto const cached = boundsService->getCachedResult(freshness); cached.has_value())
            {
                rememberBoundsFailure(cached);
                co_return cached;
            }

            auto snapshot = compute::AnalyticRenderSceneSnapshotFactory::create(
              *flatAssembly->assemblyModel(), generation, getResourceManager());
            if (!snapshot.isValid())
            {
                co_return std::nullopt;
            }
            boundsSnapshot =
              std::make_shared<const compute::RenderSceneSnapshot>(std::move(snapshot));
        }

        auto const previousSnapshot = renderSession->getSceneSnapshot();
        boundsService->setSceneSnapshot(boundsSnapshot);
        struct SnapshotRestorer
        {
            compute::IBoundsService * service;
            std::shared_ptr<const compute::RenderSceneSnapshot> previous;

            ~SnapshotRestorer()
            {
                service->setSceneSnapshot(previous);
            }
        } const restorer{boundsService, previousSnapshot};

        compute::BoundsRequest baseRequest;
        baseRequest.freshness = freshness;
        baseRequest.probeSettings.tileSize = {64u, 64u, 64u};
        baseRequest.probeSettings.allowMetadataFallback = false;

        auto runProbeAsync =
          [&](compute::BoundsRequest request) -> compute::AsyncTask<std::optional<compute::BoundsResult>>
        {
            auto submission = boundsService->submit(std::move(request));
            if (!submission)
            {
                co_return std::nullopt;
            }
            while (submission->getStatus() == compute::BoundsSubmissionStatus::Pending)
            {
                submission->progress();
                if (submission->getStatus() == compute::BoundsSubmissionStatus::Pending)
                {
                    co_await compute::AsyncYield{};
                }
            }
            co_return submission->takeResult();
        };

        compute::BoundsRequest coarseRequest = baseRequest;
        coarseRequest.density = compute::BoundsProbeDensity::InterimCoarse;
        coarseRequest.interimResolution = compute::MAX_INTERIM_BOUNDS_RESOLUTION;
        auto const coarse = co_await runProbeAsync(std::move(coarseRequest));

        compute::BoundsRequest boundsRequest = baseRequest;
        boundsRequest.probeSettings.resolution = {256u, 256u, 256u};
        bool tightenedDomain = false;
        if (coarse.has_value())
        {
            if (auto const tightened =
                  compute::tightenedProbeDomain(*coarse, boundsRequest.probeDomain);
                tightened.has_value())
            {
                boundsRequest.probeDomain = *tightened;
                tightenedDomain = true;
            }
        }

        auto result = co_await runProbeAsync(boundsRequest);
        if (tightenedDomain &&
            (!result.has_value() || !result->isNumeric() || result->touchesProbeDomain))
        {
            boundsRequest.probeDomain = baseRequest.probeDomain;
            result = co_await runProbeAsync(boundsRequest);
        }

        for (std::size_t expansion = 0u;
             expansion < compute::MAX_BOUNDS_PROBE_EXPANSIONS && result.has_value() &&
             !result->isUsable() && result->touchesProbeDomain;
             ++expansion)
        {
            auto const expanded =
              compute::expandedProbeDomain(*result, boundsRequest.probeDomain);
            if (!expanded.has_value())
            {
                break;
            }
            boundsRequest.probeDomain = *expanded;
            auto const next = co_await runProbeAsync(boundsRequest);
            if (!next.has_value())
            {
                break;
            }
            result = next;
        }

        for (int pass = 0; pass < 2 && result.has_value(); ++pass)
        {
            auto const refined =
              compute::refinedProbeDomain(*result, boundsRequest.probeDomain);
            if (!refined.has_value())
            {
                break;
            }
            boundsRequest.probeDomain = *refined;
            auto const next = co_await runProbeAsync(boundsRequest);
            if (!next.has_value() || !next->isNumeric() || next->touchesProbeDomain)
            {
                break;
            }
            result = next;
        }
        if (!result.has_value())
        {
            co_return std::nullopt;
        }
        // The terminal result is returned even when it is not usable: a clipped probe still knows
        // what it measured, and callers need the error code to tell "out of bounds" from "no
        // surface". Consumers that require authoritative bounds check isUsable() themselves.
        rememberBoundsFailure(*result);
        co_return result;
    }
#endif

    std::optional<compute::BoundsResult> Document::computeModelBoundsBlocking(
      bool const usePreviewTarget)
    {
#if !defined(GLADIUS_ENABLE_WEBGPU)
        (void) usePreviewTarget;
        return std::nullopt;
#else
        if (m_backendRuntime == nullptr ||
            m_backendRuntime->getBackendKind() != compute::ComputeBackendKind::WebGPU ||
            !m_backendRuntime->isAvailable())
        {
            return std::nullopt;
        }

        auto * const renderSession = m_backendRuntime->getRenderBackendSession();
        auto * const boundsService = m_backendRuntime->getBoundsService();
        auto const context = m_backendRuntime->getWebGPUContext();
        if (renderSession == nullptr || boundsService == nullptr || !context ||
            !boundsService->isAvailable())
        {
            return std::nullopt;
        }

        std::shared_ptr<const compute::RenderSceneSnapshot> boundsSnapshot;
        std::uint64_t generation = 1u;
        compute::RenderFreshnessStamp freshness{};
        {
            auto assemblyToken = waitForAssemblyToken();
            updateFlatAssembly();
            auto const flatAssembly = usePreviewTarget ? getPreviewFlatAssembly() : getFlatAssembly();
            if (!flatAssembly || flatAssembly->assemblyModel() == nullptr)
            {
                return std::nullopt;
            }

            std::uint64_t const baseGeneration = std::max<std::uint64_t>(structuralEditEpoch(), 1u);
            std::uint64_t const previewViewGen =
              usePreviewTarget ? (previewTargetRevision() + 1u) : 0u;
            generation = usePreviewTarget
                           ? ((std::uint64_t{1} << 62u)
                              | ((previewTargetRevision() & 0x3fffffffULL) << 32u)
                              | (baseGeneration & 0xffffffffULL))
                           : baseGeneration;
            freshness = compute::RenderFreshnessStamp{.sceneGeneration = generation,
                                                      .viewGeneration = previewViewGen,
                                                      .parameterGeneration = baseGeneration,
                                                      .resourceGeneration = baseGeneration,
                                                      .evaluationGeneration = baseGeneration};
            if (auto const cached = boundsService->getCachedResult(freshness); cached.has_value())
            {
                rememberBoundsFailure(cached);
                return cached;
            }

            auto snapshot = compute::AnalyticRenderSceneSnapshotFactory::create(
              *flatAssembly->assemblyModel(), generation, getResourceManager());
            if (!snapshot.isValid())
            {
                return std::nullopt;
            }
            boundsSnapshot =
              std::make_shared<const compute::RenderSceneSnapshot>(std::move(snapshot));
        }

        auto const previousSnapshot = renderSession->getSceneSnapshot();
        boundsService->setSceneSnapshot(boundsSnapshot);
        struct SnapshotRestorer
        {
            compute::IBoundsService * service;
            std::shared_ptr<const compute::RenderSceneSnapshot> previous;

            ~SnapshotRestorer()
            {
                service->setSceneSnapshot(previous);
            }
        } const restorer{boundsService, previousSnapshot};

        compute::BoundsRequest baseRequest;
        baseRequest.freshness = freshness;
        baseRequest.probeSettings.tileSize = {64u, 64u, 64u};
        baseRequest.probeSettings.allowMetadataFallback = false;

#ifdef __EMSCRIPTEN__
        // Single-threaded browser builds cannot block waiting for GPU readback callbacks;
        // asynchronous bounds are driven per-frame by RenderWindow::updateNeutralModelBounds().
        (void) baseRequest;
        return std::nullopt;
#else
        auto runProbe = [&](compute::BoundsRequest request) -> std::optional<compute::BoundsResult>
        {
            auto submission = boundsService->submit(std::move(request));
            if (!submission)
            {
                return std::nullopt;
            }
            while (submission->getStatus() == compute::BoundsSubmissionStatus::Pending)
            {
                submission->progress();
                context->processEvents();
            }
            submission->wait();
            return submission->takeResult();
        };

        // Stage 1: a coarse probe over the default domain. Its cell is ~9 mm at the highest
        // interim resolution, so the box is only a hint, but it is enough to shrink the region the
        // authoritative probe has to sample. That pass costs 1/8 of the authoritative probe.
        compute::BoundsRequest coarseRequest = baseRequest;
        coarseRequest.density = compute::BoundsProbeDensity::InterimCoarse;
        coarseRequest.interimResolution = compute::MAX_INTERIM_BOUNDS_RESOLUTION;
        auto const coarse = runProbe(std::move(coarseRequest));

        compute::BoundsRequest boundsRequest = baseRequest;
        boundsRequest.probeSettings.resolution = {256u, 256u, 256u};
        bool tightenedDomain = false;
        if (coarse.has_value())
        {
            // The coarse box can fall short of the true surface by up to its own error bound, so
            // it is padded by that before being trusted. A part is usually far smaller than the
            // 1200 mm default domain, and the sample error scales with the domain, so this is what
            // turns an 8 mm error bound into a sub-millimetre one.
            if (auto const tightened =
                  compute::tightenedProbeDomain(*coarse, boundsRequest.probeDomain);
                tightened.has_value())
            {
                boundsRequest.probeDomain = *tightened;
                tightenedDomain = true;
            }
        }

        auto result = runProbe(boundsRequest);
        // A tightened domain that clips (or measures nothing) means the coarse hint missed
        // geometry: retry on the default domain rather than reporting a clipped extent.
        if (tightenedDomain &&
            (!result.has_value() || !result->isNumeric() || result->touchesProbeDomain))
        {
            boundsRequest.probeDomain = baseRequest.probeDomain;
            result = runProbe(boundsRequest);
        }
        for (std::size_t expansion = 0u;
             expansion < compute::MAX_BOUNDS_PROBE_EXPANSIONS && result.has_value() &&
             !result->isUsable() && result->touchesProbeDomain;
             ++expansion)
        {
            auto const expanded =
              compute::expandedProbeDomain(*result, boundsRequest.probeDomain);
            if (!expanded.has_value())
            {
                break;
            }
            boundsRequest.probeDomain = *expanded;
            auto const next = runProbe(boundsRequest);
            if (!next.has_value())
            {
                break;
            }
            result = next;
        }
        // Stage 3: iteratively tighten when the domain still leaves a large error bound (e.g.
        // after a 1200 mm fallback), up to 2 local refinement passes for sub-0.25 mm accuracy.
        for (int pass = 0; pass < 2 && result.has_value(); ++pass)
        {
            auto const refined =
              compute::refinedProbeDomain(*result, boundsRequest.probeDomain);
            if (!refined.has_value())
            {
                break;
            }
            boundsRequest.probeDomain = *refined;
            auto const next = runProbe(boundsRequest);
            if (!next.has_value() || !next->isNumeric() || next->touchesProbeDomain)
            {
                break;
            }
            result = next;
        }
        if (!result.has_value())
        {
            return std::nullopt;
        }
        // See computeModelBoundsAsync: the clipped outcome is returned so callers can report why
        // the extent is not trustworthy instead of losing the measurement.
        rememberBoundsFailure(*result);
        return result;
#endif
#endif
    }

    namespace
    {
        [[nodiscard]] BoundingBox toBoundingBox(compute::RenderBounds const & bounds)
        {
            return BoundingBox{{bounds.min[0], bounds.min[1], bounds.min[2], 0.0f},
                               {bounds.max[0], bounds.max[1], bounds.max[2], 0.0f}};
        }

        /// @brief True when the probe result is a usable numeric extent (same contract as computeBoundingBox).
        [[nodiscard]] bool isUsableProbe(compute::BoundsResult const & bounds)
        {
            return bounds.isUsable() && bounds.modelBounds.has_value() &&
                   bounds.modelBounds->isFiniteOrdered();
        }
    }

    std::optional<compute::BoundsResult> Document::computeProbeBoundsIfUsable()
    {
        auto result = computeModelBoundsBlocking();
        if (!result.has_value() || !isUsableProbe(*result))
        {
            return std::nullopt;
        }
        return result;
    }

    BoundingBox Document::computeBoundingBox()
    {
        if (auto const bounds = computeProbeBoundsIfUsable(); bounds.has_value())
        {
            return toBoundingBox(*bounds->modelBounds);
        }

    #if !defined(GLADIUS_ENABLE_OPENCL)
        return toBoundingBox(compute::kPlaceholderBuildVolume);
    #else
        if (!m_core)
        {
            // Analytic WebGPU scenes do not have an OpenCL precomputed SDF from which to derive
            // a tight box. Keep the same build-volume contract used by ComputeCore's fallback so
            // camera framing and ray clipping remain deterministic until evaluator-level bounds
            // metadata is available.
            return toBoundingBox(compute::kPlaceholderBuildVolume);
        }

        if (!m_core->updateBBox())
        {
            return {};
        }
        m_core->getResourceContext()->releasePreComputedSdf(); // saving memory (api usage)
        return m_core->getBoundingBox().value_or(BoundingBox{});
    #endif
    }

    gladius::Mesh Document::generateMesh() const
    {
    #if !defined(GLADIUS_ENABLE_OPENCL)
        throw std::runtime_error("Mesh generation is unavailable for the selected backend");
    #elif !defined(GLADIUS_ENABLE_OPENVDB)
        throw std::runtime_error(
          "Mesh generation requires a build with GLADIUS_ENABLE_OPENVDB enabled");
    #else
        if (!m_core)
        {
            throw std::runtime_error("Mesh generation is unavailable for the selected backend");
        }

        return gladius::vdb::generatePreviewMesh(*m_core, *m_assembly);
#endif
    }

    BitmapChannels & Document::getBitmapChannels()
    {
        return m_channels;
    }

    nodes::GeneratorContext & Document::getGeneratorContext()
    {
        return *m_generatorContext;
    }

    SharedComputeContext Document::getComputeContext() const
    {
#if !defined(GLADIUS_ENABLE_OPENCL)
        throw std::runtime_error("No OpenCL compute context is available");
#else
        if (!m_core)
        {
            throw std::runtime_error("No core");
        }
        return m_core->getComputeContext();
    #endif
    }

    NanoVdbBuildPolicy Document::getNanoVdbBuildPolicy() const
    {
    #if !defined(GLADIUS_ENABLE_OPENCL)
        NanoVdbBuildPolicy policy{};
        policy.failurePolicy = m_nanovdbFailurePolicy.load(std::memory_order_relaxed);
        return policy;
    #else
        return makeNanoVdbBuildPolicy(
          m_core ? m_core->getComputeContext() : SharedComputeContext{},
          m_nanovdbFailurePolicy.load(std::memory_order_relaxed));
    #endif
    }

    NanoVdbBuildIssueSummary Document::getNanoVdbBuildIssueSummary() const
    {
        NanoVdbBuildIssueSummary summary{};
        std::string firstMessage;

        for (auto const & [key, resource] : getResourceManager().getResourceMap())
        {
            if (key.getResourceType() != ResourceType::Mesh)
            {
                continue;
            }

            auto const * spatialMesh = dynamic_cast<SpatialMeshResource const *>(resource.get());
            if (spatialMesh == nullptr ||
                spatialMesh->evaluationConfig().method != MeshSdfMethod::NanoVDB ||
                !spatialMesh->hasNanoVdbBuildIssue())
            {
                continue;
            }

            ++summary.affectedMeshCount;
            summary.hasIssue = true;
            auto const & buildInfo = spatialMesh->getNanoVdbBuildInfo();
            summary.suggestedVoxelSize_mm = std::max(summary.suggestedVoxelSize_mm,
                                                     buildInfo.suggestedVoxelSize_mm);

            if (firstMessage.empty())
            {
                firstMessage = spatialMesh->formatNanoVdbBuildMessage(key.getDisplayName());
            }
        }

        if (!summary.hasIssue)
        {
            return summary;
        }

        if (summary.affectedMeshCount == 1u)
        {
            summary.message = std::move(firstMessage);
            return summary;
        }

        summary.message = fmt::format(
          "NanoVDB is unavailable for {} mesh resources. First issue: {}",
          summary.affectedMeshCount,
          firstMessage);
        return summary;
    }

    MeshQualityIssueSummary Document::getMeshQualityIssueSummary() const
    {
        MeshQualityIssueSummary summary{};
        std::string firstMessage;

        for (auto const & [key, resource] : getResourceManager().getResourceMap())
        {
            if (key.getResourceType() != ResourceType::Mesh)
            {
                continue;
            }

            auto const * spatialMesh = dynamic_cast<SpatialMeshResource const *>(resource.get());
            if (spatialMesh == nullptr || !spatialMesh->hasMeshQualityIssues())
            {
                continue;
            }

            ++summary.affectedMeshCount;
            summary.hasIssue = true;

            auto const & quality = spatialMesh->getMeshQualityDiagnostics();
            summary.degenerateTriangleCount +=
              static_cast<std::size_t>(quality.degenerateTriangleCount);
            summary.boundaryEdgeCount += static_cast<std::size_t>(quality.boundaryEdgeCount);
            summary.nonManifoldEdgeCount +=
              static_cast<std::size_t>(quality.nonManifoldEdgeCount);

            if (firstMessage.empty())
            {
                firstMessage = spatialMesh->formatMeshQualityMessage(key.getDisplayName());
            }
        }

        if (!summary.hasIssue)
        {
            return summary;
        }

        if (summary.affectedMeshCount == 1u)
        {
            summary.message = std::move(firstMessage);
            return summary;
        }

        summary.message = fmt::format(
          "Mesh topology diagnostics affect {} mesh resources ({} boundary edges, {} "
          "non-manifold edges, {} degenerate triangles total). First issue: {}",
          summary.affectedMeshCount,
          summary.boundaryEdgeCount,
          summary.nonManifoldEdgeCount,
          summary.degenerateTriangleCount,
          firstMessage);
        return summary;
    }

    events::SharedLogger Document::getSharedLogger() const
    {
#if !defined(GLADIUS_ENABLE_OPENCL)
        return m_logger;
#else
        return m_core ? m_core->getSharedLogger() : m_logger;
#endif
    }

    std::shared_ptr<ComputeCore> Document::getCore()
    {
        return m_core;
    }

    void Document::set3mfModel(Lib3MF::PModel model)
    {
        m_3mfmodel = std::move(model);
        std::lock_guard<std::mutex> lock(m_resourceDependencyGraphMutex);
        m_resourceDependencyGraph.reset();
    }

    Lib3MF::PModel Document::get3mfModel() const
    {
        return m_3mfmodel;
    }

    nodes::Model & Document::createNewFunction()
    {
        std::lock_guard<std::mutex> lock(m_assemblyMutex);
        if (!m_3mfmodel)
        {
            throw std::runtime_error("No 3mf model loaded");
        }

        auto const new3mfFunc = m_3mfmodel->AddImplicitFunction();
        auto const modelId = new3mfFunc->GetModelResourceID();

        m_assembly->addModelIfNotExisting(modelId);
        auto & model = *m_assembly->getFunctions().at(modelId);
        model.createBeginEnd();
        return model;
    }

    nodes::Model & Document::createLevelsetFunction(std::string const & name)
    {
        std::lock_guard<std::mutex> lock(m_assemblyMutex);
        if (!m_3mfmodel)
        {
            throw std::runtime_error("No 3mf model loaded");
        }

        auto const new3mfFunc = m_3mfmodel->AddImplicitFunction();
        auto const modelId = new3mfFunc->GetModelResourceID();

        m_assembly->addModelIfNotExisting(modelId);
        auto & model = *m_assembly->getFunctions().at(modelId);

        // Create begin and end nodes
        model.createBeginEnd();
        model.setDisplayName(name);

        // Add pos vector input to begin node using addArgument so that both
        // the output port and parameter entry are created (consistent with
        // createBeginEndWithDefaultInAndOuts).
        model.addArgument(nodes::FieldNames::Pos,
                          nodes::VariantParameter(nodes::float3{0.0f, 0.0f, 0.0f}));

        // Add color vector output and shape scalar output to end node
        model.getEndNode()->parameter()[nodes::FieldNames::Color] =
          nodes::VariantParameter(nodes::float3{0.5f, 0.5f, 0.5f});
        model.getEndNode()->parameter()[nodes::FieldNames::Shape] =
          nodes::VariantParameter(float{-1.f});

        model.registerInputs(*model.getEndNode());
        model.getBeginNode()->updateNodeIds();
        model.getEndNode()->updateNodeIds();

        return model;
    }

    nodes::Model & Document::copyFunction(nodes::Model const & sourceModel,
                                          std::string const & name)
    {
        std::lock_guard<std::mutex> lock(m_assemblyMutex);
        if (!m_3mfmodel)
        {
            throw std::runtime_error("No 3mf model loaded");
        }

        auto const new3mfFunc = m_3mfmodel->AddImplicitFunction();
        auto const modelId = new3mfFunc->GetModelResourceID();

        m_assembly->addModelIfNotExisting(modelId);
        auto & model = *m_assembly->getFunctions().at(modelId);

        // Copy the source model
        model = sourceModel;
        model.setDisplayName(name);
        model.setResourceId(modelId);

        return model;
    }

    nodes::Model & Document::wrapExistingFunction(nodes::Model & sourceModel,
                                                  std::string const & name)
    {
        std::lock_guard<std::mutex> lock(m_assemblyMutex);
        if (!m_3mfmodel)
        {
            throw std::runtime_error("No 3mf model loaded");
        }

        auto const new3mfFunc = m_3mfmodel->AddImplicitFunction();
        auto const modelId = new3mfFunc->GetModelResourceID();

        m_assembly->addModelIfNotExisting(modelId);
        auto & model = *m_assembly->getFunctions().at(modelId);

        // Create begin and end nodes with same inputs and outputs as source
        model.createBeginEnd();
        model.setDisplayName(name);

        // Copy inputs from source model
        auto const & sourceInputs = sourceModel.getInputs();
        for (auto const & [inputName, inputPort] : sourceInputs)
        {
            model.getBeginNode()->addOutputPort(inputName, inputPort.getTypeIndex());
        }
        model.registerOutputs(*model.getBeginNode());

        // Copy outputs from source model
        auto const & sourceOutputs = sourceModel.getOutputs();
        for (auto const & [outputName, outputPort] : sourceOutputs)
        {
            model.getEndNode()->parameter()[outputName] =
              nodes::createVariantTypeFromTypeIndex(outputPort.getTypeIndex());
        }
        model.registerInputs(*model.getEndNode());

        // Create Resource node for the source function
        auto resourceNode = model.create<nodes::Resource>();
        resourceNode->parameter().at(nodes::FieldNames::ResourceId) =
          nodes::VariantParameter(sourceModel.getResourceId());

        // Create FunctionCall node
        auto functionCallNode = model.create<nodes::FunctionCall>();
        functionCallNode->parameter()
          .at(nodes::FieldNames::FunctionId)
          .setInputFromPort(resourceNode->getOutputs().at(nodes::FieldNames::Value));

        // Set display name to source function name
        auto sourceFunctionName = sourceModel.getDisplayName();
        if (sourceFunctionName.has_value())
        {
            functionCallNode->setDisplayName(sourceFunctionName.value());
        }

        // Update the function call node's inputs and outputs to match the source model
        functionCallNode->updateInputsAndOutputs(sourceModel);
        model.registerInputs(*functionCallNode);
        model.registerOutputs(*functionCallNode);

        // Connect begin node outputs to function call inputs
        for (auto const & [inputName, inputPort] : sourceInputs)
        {
            auto beginOutputIter = model.getBeginNode()->getOutputs().find(inputName);
            auto functionInputIter = functionCallNode->parameter().find(inputName);

            if (beginOutputIter != model.getBeginNode()->getOutputs().end() &&
                functionInputIter != functionCallNode->parameter().end())
            {
                functionInputIter->second.setInputFromPort(beginOutputIter->second);
            }
        }

        // Connect function call outputs to end node inputs
        for (auto const & [outputName, outputPort] : sourceOutputs)
        {
            auto functionOutputIter = functionCallNode->getOutputs().find(outputName);
            auto endInputIter = model.getEndNode()->parameter().find(outputName);

            if (functionOutputIter != functionCallNode->getOutputs().end() &&
                endInputIter != model.getEndNode()->parameter().end())
            {
                endInputIter->second.setInputFromPort(functionOutputIter->second);
            }
        }

        model.getBeginNode()->updateNodeIds();
        model.getEndNode()->updateNodeIds();

        return model;
    }

    nodes::VariantParameter & Document::findParameterOrThrow(ResourceId modelId,
                                                             std::string const & nodeName,
                                                             std::string const & parameterName)
    {

        auto const modelIter = m_assembly->getFunctions().find(modelId);
        if (modelIter == std::end(m_assembly->getFunctions()))
        {
            throw ParameterAndModelNotFound();
        }

        auto & model = modelIter->second;
        auto const node = model->findNode(nodeName);
        if (!node)
        {
            throw ParameterAndNodeNotFound();
        }

        auto const parameterIter = node->parameter().find(parameterName);
        if (parameterIter == std::end(node->parameter()))
        {
            throw ParameterNotFoundException();
        }
        return parameterIter->second;
    }

    void Document::loadImpl(const std::filesystem::path & filename)
    {
#if defined(GLADIUS_ENABLE_OPENCL)
        std::unique_ptr<ComputeToken> computeToken;
        if (m_core)
        {
            computeToken.reset(new ComputeToken(m_core->waitForComputeToken()));
        }
        m_buildItems.clear();
        // clear event logger
        auto logger = getSharedLogger();
        if (logger)
        {
            logger->clear();
        }

        // Check if file exists before attempting to load
        if (!fileExists(filename))
        {
            if (logger)
            {
                logger->addEvent(
                  {fmt::format("File not found: {}", filename.string()), events::Severity::Error});
            }
            newModel(); // Create empty model if file doesn't exist
            return;
        }

        resetGeneratorContext();
        if (m_core)
        {
            m_core->reset();
            m_core->getResourceContext()->clearImageStacks();
        }
#endif
        auto newFilename = filename;
        m_primitiveDateNeedsUpdate = true;

        {
            auto assemblyToken = waitForAssemblyToken();
            m_assembly->setFilename(filename);
        }

        if (filename.extension() == ".vdb")
        {
#if defined(GLADIUS_ENABLE_OPENCL)
            newEmptyModel();
            auto assemblyToken = waitForAssemblyToken();
            io::loadFromOpenVdbFile(filename, *this);
#else
            throw std::runtime_error("VDB loading is unavailable for the selected backend");
#endif
            return;
        }

        newFilename.replace_extension(".3mf");
        {
            auto assemblyToken = waitForAssemblyToken();
            m_currentAssemblyFileName = newFilename;
        }

        if (filename.extension() == ".3mf")
        {
            m_documentIdentity.fetch_add(1, std::memory_order_acq_rel);
            {
                auto assemblyToken = waitForAssemblyToken();
                m_assembly = {};
            }

            try
            {
                {
                    std::lock_guard<std::mutex> lock(m_previewTargetMutex);
                    m_previewRenderTarget = PreviewRenderTarget{};
                    m_previewAssembly.reset();
                    m_previewFlatAssembly.reset();
                }
                io::loadFrom3mfFile(filename, *this);
                refreshPreviewRenderTargetOptions();
            }
            catch (NanoVdbBuildRejectedError const &)
            {
                throw;
            }
            catch (std::exception const & e)
            {
                auto logger = getSharedLogger();
                if (logger)
                    logger->addEvent(
                      {std::string("unhandled exception: ") + e.what(), events::Severity::Error});
                newModel();
                return;
            }
        }
    }

    void Document::mergeImpl(const std::filesystem::path & filename)
    {
        if (filename.extension() == ".3mf")
        {
            io::mergeFrom3mfFile(filename, *this);
        }
        m_primitiveDateNeedsUpdate = true;
    }

    std::size_t Document::queueMeshSdfEvaluationConfigUpdate(MeshSdfEvaluationConfig const & cfg)
    {
        m_meshSdfEvaluationConfig = cfg;

        std::size_t affectedResources = 0u;
        for (auto const & [key, resource] : getResourceManager().getResourceMap())
        {
            if (key.getResourceType() != ResourceType::Mesh)
            {
                continue;
            }
            auto const * spatialMesh = dynamic_cast<SpatialMeshResource const *>(resource.get());
            if (spatialMesh != nullptr && needsMeshSdfResourceUpdate(*spatialMesh, cfg))
            {
                ++affectedResources;
            }
        }

        if (affectedResources == 0u)
        {
            return 0u;
        }

        {
            std::lock_guard<std::mutex> lock(m_pendingMeshSdfEvaluationConfigMutex);
            m_pendingMeshSdfEvaluationConfig = cfg;
        }
        m_primitiveDateNeedsUpdate = true;

        // Defer the heavy resource rebuild/upload to the existing structural-refresh debounce.
        // This gives the interactive preview at least one UI frame before voxel/FWN preparation
        // can compete for the compute device.
        signalStructuralEdit();
        return affectedResources;
    }

    std::optional<MeshSdfEvaluationConfig> Document::takePendingMeshSdfEvaluationConfig()
    {
        std::lock_guard<std::mutex> lock(m_pendingMeshSdfEvaluationConfigMutex);
        auto pending = m_pendingMeshSdfEvaluationConfig;
        m_pendingMeshSdfEvaluationConfig.reset();
        return pending;
    }

    std::size_t Document::applyMeshSdfEvaluationConfigToResources(
      MeshSdfEvaluationConfig const & cfg)
    {
        auto const nanovdbBuildPolicy = getNanoVdbBuildPolicy();
        std::size_t changedResources = 0u;
        for (auto const & [key, resource] : getResourceManager().getResourceMap())
        {
            if (key.getResourceType() != ResourceType::Mesh)
            {
                continue;
            }
            auto * spatialMesh = dynamic_cast<SpatialMeshResource *>(resource.get());
            if (spatialMesh != nullptr)
            {
                spatialMesh->setNanoVdbBuildPolicy(nanovdbBuildPolicy);
                bool const changed = spatialMesh->setEvaluationConfig(cfg);
                if (changed)
                {
                    ++changedResources;
                }

                if (spatialMesh->evaluationConfig().method == MeshSdfMethod::NanoVDB &&
                    spatialMesh->hasMeshQualityIssues())
                {
                    auto const message = spatialMesh->formatMeshQualityMessage(
                      key.getDisplayName());
                    auto logger = getSharedLogger();
                    if (logger)
                    {
                        logger->addEvent(
                          {message,
                           nanovdbBuildPolicy.failurePolicy == NanoVdbFailurePolicy::Fail
                             ? events::Severity::Error
                             : events::Severity::Warning});
                    }

                    if (nanovdbBuildPolicy.failurePolicy == NanoVdbFailurePolicy::Fail)
                    {
                        throw NanoVdbBuildRejectedError(message);
                    }
                }

                if (changed && spatialMesh->evaluationConfig().method == MeshSdfMethod::NanoVDB &&
                    spatialMesh->hasNanoVdbBuildIssue())
                {
                    auto const message = spatialMesh->formatNanoVdbBuildMessage(
                      key.getDisplayName());
                    auto logger = getSharedLogger();
                    if (logger)
                    {
                        logger->addEvent(
                          {message,
                           nanovdbBuildPolicy.failurePolicy == NanoVdbFailurePolicy::Fail
                             ? events::Severity::Error
                             : events::Severity::Warning});
                    }

                    if (nanovdbBuildPolicy.failurePolicy == NanoVdbFailurePolicy::Fail)
                    {
                        throw NanoVdbBuildRejectedError(message);
                    }
                }
            }
        }
        return changedResources;
    }

    void Document::injectSmoothingKernel(std::string const & kernel)
    {
#if !defined(GLADIUS_ENABLE_OPENCL)
        (void) kernel;
        throw std::runtime_error("Smoothing kernel injection is unavailable for the selected backend");
#else
        m_core->injectSmoothingKernel(kernel);
#endif
    }

    nodes::BuildItems::iterator Document::addBuildItem(nodes::BuildItem && item)
    {
        m_buildItems.emplace_back(std::move(item));
        return std::prev(m_buildItems.end());
    }

    nodes::BuildItems const & Document::getBuildItems() const
    {
        return m_buildItems;
    }

    void Document::clearBuildItems()
    {
        m_buildItems.clear();

        m_assembly->assemblyModel()->clear();
        m_assembly->assemblyModel()->createBeginEndWithDefaultInAndOuts();
        m_assembly->assemblyModel()->setManaged(true);
    }

    void Document::replaceMeshResource(ResourceKey const & key, SharedMesh mesh)
    {
        // auto * res = getGeneratorContext().resourceManager.getResourcePtr(key);
        // TODO: Implement
    }

    std::optional<ResourceKey> Document::addMeshResource(std::filesystem::path const & filename)
    {
#if !defined(GLADIUS_ENABLE_OPENCL)
        (void) filename;
        throw std::runtime_error("STL mesh import is unavailable for the selected backend");
#elif !defined(GLADIUS_ENABLE_OPENVDB)
    (void) filename;
    throw std::runtime_error(
        "STL mesh import requires a build with GLADIUS_ENABLE_OPENVDB enabled");
#else
    vdb::VdbImporter reader;
    auto logger = getSharedLogger();
        try
        {
            reader.loadStl(filename);
            /* code */
        }
        catch (const std::exception & e)
        {
            auto logger = getSharedLogger();
            if (logger)
                logger->addEvent(
                  {std::string("STL load error: ") + e.what(), events::Severity::Error});
            return {};
        }

        auto mesh = reader.getMesh();
        return addMeshResource(std::move(mesh), filename.filename().string());
    #endif
    }

#if defined(GLADIUS_ENABLE_OPENVDB)
    ResourceKey Document::addMeshResource(vdb::TriangleMesh && mesh, std::string const & name)
    {
        ResourceId meshResourceId = 0;
        {
            std::lock_guard<std::mutex> lock(m_assemblyMutex);
            if (!m_3mfmodel)
            {
                throw std::runtime_error("No 3mf model loaded");
            }

            auto const new3mfMesh = m_3mfmodel->AddMeshObject();
            new3mfMesh->SetName(name);

            for (auto & vertex : mesh.vertices)
            {
                new3mfMesh->AddVertex({vertex.x(), vertex.y(), vertex.z()});
            }

            for (auto & triangle : mesh.indices)
            {
                new3mfMesh->AddTriangle({triangle[0], triangle[1], triangle[2]});
            }

            meshResourceId = new3mfMesh->GetModelResourceID();
        }

        ResourceKey key(meshResourceId, ResourceType::Mesh);
        key.setDisplayName(name);

        auto & resourceManager = getGeneratorContext().resourceManager;

        // Build spatial mesh data using BVH for fast SDF queries
        std::vector<float4> vertices;
        std::vector<TriangleIndices> indices;
        vertices.reserve(mesh.vertices.size());
        indices.reserve(mesh.indices.size());

        for (auto const & v : mesh.vertices)
        {
            vertices.push_back(float4{static_cast<float>(v.x()), static_cast<float>(v.y()), 
                                      static_cast<float>(v.z()), 0.0f});
        }

        for (auto const & tri : mesh.indices)
        {
            indices.push_back(TriangleIndices{static_cast<int>(tri[0]), 
                                              static_cast<int>(tri[1]), 
                                              static_cast<int>(tri[2])});
        }

        MeshBVHBuilder builder;
        auto spatialData = builder.build(vertices, indices);
        resourceManager.addResource(key, std::move(spatialData));

        resourceManager.loadResources();

        return key;
    }
#endif

    void Document::deleteResource(ResourceId id)
    {
        auto assemblyToken = waitForAssemblyToken();
        m_assembly->deleteModel(id); // will just return if not a function

        if (m_3mfmodel)
        {
            // NOTE: Keep in mind that id is a ModelResourceID, no a UniqueResourceID
            auto resIter = m_3mfmodel->GetResources();
            while (resIter->MoveNext())
            {
                auto resource = resIter->GetCurrent();
                if (resource->GetModelResourceID() == id)
                {
                    m_3mfmodel->RemoveResource(resource);
                    break;
                }
            }
        }
    }

    void Document::deleteResource(ResourceKey key)
    {
        auto id = key.getResourceId();
        if (!id)
        {
            return;
        }
        deleteResource(id.value());

        auto & resourceManager = getGeneratorContext().resourceManager;
        resourceManager.deleteResource(key);
    }

    void Document::deleteFunction(ResourceId id)
    {
        auto assemblyToken = waitForAssemblyToken();
        m_assembly->deleteModel(id);

        if (m_3mfmodel)
        {
            // NOTE: Keep in mind that id is a ModelResourceID, no a UniqueResourceID
            auto resIter = m_3mfmodel->GetResources();
            while (resIter->MoveNext())
            {
                auto resource = resIter->GetCurrent();
                if (resource->GetModelResourceID() == id)
                {
                    m_3mfmodel->RemoveResource(resource);
                    break;
                }
            }
        }
    }
    ResourceManager & Document::getResourceManager()
    {
        return getGeneratorContext().resourceManager;
    }

    ResourceManager const & Document::getResourceManager() const
    {
        return m_generatorContext->resourceManager;
    }

    void Document::addBoundingBoxAsMesh()
    {
#if !defined(GLADIUS_ENABLE_OPENVDB)
        throw std::runtime_error(
          "Adding a bounding box mesh requires a build with GLADIUS_ENABLE_OPENVDB enabled");
#else
        auto const bbox = computeBoundingBox();

        // create mesh from bounding box
        vdb::TriangleMesh mesh;

        // Top
        mesh.addTriangle({bbox.min.x, bbox.min.y, bbox.max.z},
                         {bbox.max.x, bbox.min.y, bbox.max.z},
                         {bbox.max.x, bbox.max.y, bbox.max.z});

        mesh.addTriangle({bbox.min.x, bbox.min.y, bbox.max.z},
                         {bbox.max.x, bbox.max.y, bbox.max.z},
                         {bbox.min.x, bbox.max.y, bbox.max.z});

        // Bottom
        mesh.addTriangle({bbox.min.x, bbox.min.y, bbox.min.z},
                         {bbox.max.x, bbox.min.y, bbox.min.z},
                         {bbox.max.x, bbox.max.y, bbox.min.z});

        mesh.addTriangle({bbox.min.x, bbox.min.y, bbox.min.z},
                         {bbox.max.x, bbox.max.y, bbox.min.z},
                         {bbox.min.x, bbox.max.y, bbox.min.z});

        // Front
        mesh.addTriangle({bbox.min.x, bbox.min.y, bbox.min.z},
                         {bbox.max.x, bbox.min.y, bbox.min.z},
                         {bbox.max.x, bbox.min.y, bbox.max.z});

        mesh.addTriangle({bbox.min.x, bbox.min.y, bbox.min.z},
                         {bbox.max.x, bbox.min.y, bbox.max.z},
                         {bbox.min.x, bbox.min.y, bbox.max.z});

        // Back
        mesh.addTriangle({bbox.min.x, bbox.max.y, bbox.min.z},
                         {bbox.max.x, bbox.max.y, bbox.min.z},
                         {bbox.max.x, bbox.max.y, bbox.max.z});

        mesh.addTriangle({bbox.min.x, bbox.max.y, bbox.min.z},
                         {bbox.max.x, bbox.max.y, bbox.max.z},
                         {bbox.min.x, bbox.max.y, bbox.max.z});

        // Left
        mesh.addTriangle({bbox.min.x, bbox.min.y, bbox.min.z},
                         {bbox.min.x, bbox.min.y, bbox.max.z},
                         {bbox.min.x, bbox.max.y, bbox.max.z});

        mesh.addTriangle({bbox.min.x, bbox.min.y, bbox.min.z},
                         {bbox.min.x, bbox.max.y, bbox.max.z},
                         {bbox.min.x, bbox.max.y, bbox.min.z});

        // Right
        mesh.addTriangle({bbox.max.x, bbox.min.y, bbox.min.z},
                         {bbox.max.x, bbox.min.y, bbox.max.z},
                         {bbox.max.x, bbox.max.y, bbox.max.z});

        mesh.addTriangle({bbox.max.x, bbox.min.y, bbox.min.z},
                         {bbox.max.x, bbox.max.y, bbox.max.z},
                         {bbox.max.x, bbox.max.y, bbox.min.z});

        addMeshResource(std::move(mesh), "bounding box");
#endif
    }

    void Document::addCustomBoxMesh(float width,
                                    float height,
                                    float depth,
                                    float startX,
                                    float startY,
                                    float startZ)
    {
#if !defined(GLADIUS_ENABLE_OPENVDB)
        (void) width;
        (void) height;
        (void) depth;
        (void) startX;
        (void) startY;
        (void) startZ;
        throw std::runtime_error(
          "Adding a custom box mesh requires a build with GLADIUS_ENABLE_OPENVDB enabled");
#else
        // Create a custom box mesh with user-defined dimensions
        vdb::TriangleMesh mesh;

        float minX = startX;
        float minY = startY;
        float minZ = startZ;
        float maxX = startX + width;
        float maxY = startY + height;
        float maxZ = startZ + depth;

        // Top (z = maxZ)
        mesh.addTriangle({minX, minY, maxZ}, {maxX, minY, maxZ}, {maxX, maxY, maxZ});

        mesh.addTriangle({minX, minY, maxZ}, {maxX, maxY, maxZ}, {minX, maxY, maxZ});

        // Bottom (z = minZ)
        mesh.addTriangle({minX, minY, minZ}, {maxX, minY, minZ}, {maxX, maxY, minZ});

        mesh.addTriangle({minX, minY, minZ}, {maxX, maxY, minZ}, {minX, maxY, minZ});

        // Front (y = minY)
        mesh.addTriangle({minX, minY, minZ}, {maxX, minY, minZ}, {maxX, minY, maxZ});

        mesh.addTriangle({minX, minY, minZ}, {maxX, minY, maxZ}, {minX, minY, maxZ});

        // Back (y = maxY)
        mesh.addTriangle({minX, maxY, minZ}, {maxX, maxY, minZ}, {maxX, maxY, maxZ});

        mesh.addTriangle({minX, maxY, minZ}, {maxX, maxY, maxZ}, {minX, maxY, maxZ});

        // Left (x = minX)
        mesh.addTriangle({minX, minY, minZ}, {minX, minY, maxZ}, {minX, maxY, maxZ});

        mesh.addTriangle({minX, minY, minZ}, {minX, maxY, maxZ}, {minX, maxY, minZ});

        // Right (x = maxX)
        mesh.addTriangle({maxX, minY, minZ}, {maxX, minY, maxZ}, {maxX, maxY, maxZ});

        mesh.addTriangle({maxX, minY, minZ}, {maxX, maxY, maxZ}, {maxX, maxY, minZ});

        std::string name = fmt::format("{}x{}x{} box", width, height, depth);
        addMeshResource(std::move(mesh), name);
#endif
    }

    void Document::addMeshAsBeamLattice(std::filesystem::path const & stlFilename, float beamRadius)
    {
#if !defined(GLADIUS_ENABLE_OPENCL)
        (void) stlFilename;
        (void) beamRadius;
        throw std::runtime_error("Beam lattice import is unavailable for the selected backend");
#elif !defined(GLADIUS_ENABLE_OPENVDB)
        (void) stlFilename;
        (void) beamRadius;
        throw std::runtime_error(
          "Beam lattice import requires a build with GLADIUS_ENABLE_OPENVDB enabled");
#else
        // Load the STL file
        vdb::VdbImporter reader;
        auto logger = getSharedLogger();

        try
        {
            reader.loadStl(stlFilename);
        }
        catch (const std::exception & e)
        {
            if (logger)
            {
                logger->addEvent({std::string("STL load error for beam lattice: ") + e.what(),
                                  events::Severity::Error});
            }
            return;
        }

        auto const & mesh = reader.getMesh();

        // Extract unique edges from the mesh triangles
        // Use a map to store unique edges (always store with smaller vertex index first)
        std::map<std::pair<size_t, size_t>, std::pair<openvdb::Vec3s, openvdb::Vec3s>> uniqueEdges;

        for (auto const & triangle : mesh.indices)
        {
            // Get the three vertices of the triangle
            auto const & v0 = mesh.vertices[triangle.x()];
            auto const & v1 = mesh.vertices[triangle.y()];
            auto const & v2 = mesh.vertices[triangle.z()];

            // Add the three edges of the triangle
            auto addEdge =
              [&](size_t idx1, size_t idx2, openvdb::Vec3s const & p1, openvdb::Vec3s const & p2)
            {
                // Always store edge with smaller index first to ensure uniqueness
                if (idx1 > idx2)
                {
                    std::swap(idx1, idx2);
                }
                uniqueEdges[{idx1, idx2}] = {p1, p2};
            };

            addEdge(triangle.x(), triangle.y(), v0, v1);
            addEdge(triangle.y(), triangle.z(), v1, v2);
            addEdge(triangle.z(), triangle.x(), v2, v0);
        }

        // Create beam data from unique edges
        std::vector<BeamData> beams;
        beams.reserve(uniqueEdges.size());

        for (auto const & [edgeIndices, edgePoints] : uniqueEdges)
        {
            BeamData beam{};

            // Set start and end positions
            beam.startPos =
              float4{{edgePoints.first.x(), edgePoints.first.y(), edgePoints.first.z(), 0.0f}};
            beam.endPos =
              float4{{edgePoints.second.x(), edgePoints.second.y(), edgePoints.second.z(), 0.0f}};

            // Set uniform radius for both ends
            beam.startRadius = beamRadius;
            beam.endRadius = beamRadius;

            // Set default cap styles (hemisphere = 0)
            beam.startCapStyle = 0;
            beam.endCapStyle = 0;

            // Default material ID
            beam.materialId = 0;
            beam.padding = 0;

            beams.push_back(beam);
        }

        // Create empty ball vector (no balls at vertices)
        std::vector<BallData> balls;

        // Configure ball mode as None
        BeamLatticeBallConfig ballConfig;
        ballConfig.mode = BallMode::None;
        ballConfig.defaultRadius = 0.0f;

        // Create a 3MF mesh object to hold the beam lattice
        if (!m_3mfmodel)
        {
            if (logger)
            {
                logger->addEvent({"No 3mf model loaded", events::Severity::Error});
            }
            return;
        }

        auto const new3mfMesh = m_3mfmodel->AddMeshObject();
        std::string resourceName =
          fmt::format("{} (beam lattice)", stlFilename.filename().string());
        new3mfMesh->SetName(resourceName);

        // Use the BeamLatticeExporter to properly export beam data to 3MF format
        io::BeamLatticeExporter exporter(logger);
        if (!exporter.exportToMeshObject(new3mfMesh, beams, balls, ballConfig))
        {
            if (logger)
            {
                logger->addEvent(
                  {"Failed to export beam lattice to 3MF format", events::Severity::Error});
            }
            return;
        }

        // Create resource key using the 3MF object's ID
        auto & resourceManager = getGeneratorContext().resourceManager;
        auto key = ResourceKey{new3mfMesh->GetModelResourceID(), ResourceType::BeamLattice};
        key.setDisplayName(resourceName);

        // Create beam lattice resource with BVH acceleration
        auto beamLatticeResource = std::make_unique<BeamLatticeResource>(
          key, std::move(beams), std::move(balls), ballConfig, BeamLatticeAcceleration::BVH);

        resourceManager.addResource(key, std::move(beamLatticeResource));
        resourceManager.loadResources();

        if (logger)
        {
            logger->addEvent({fmt::format("Created beam lattice with {} beams from {}",
                                          uniqueEdges.size(),
                                          stlFilename.filename().string()),
                              events::Severity::Info});
        }
#endif
    }

    ResourceKey Document::addImageStackResource(std::filesystem::path const & path)
    {
        auto result = addImageStackResourceWithPadding(path);
        return result.imageStack
                   ? ResourceKey{result.imageStack->GetModelResourceID(), ResourceType::ImageStack}
                   : ResourceKey{0, ResourceType::Unknown};
    }

    io::ImportResult Document::addImageStackResourceWithPadding(std::filesystem::path const & path)
    {
        io::ImageStackCreator creator;
        auto importResult = creator.importDirectoryWithPadding(get3mfModel(), path);

        if (!importResult.imageStack)
        {
            auto logger = getSharedLogger();
            if (logger)
            {
                logger->addEvent(
                    {fmt::format("Failed to import image stack from directory: {}", path.string()),
                     events::Severity::Error});
            }
            return importResult;
        }

        auto & resourceManager = getGeneratorContext().resourceManager;
        auto const key =
            ResourceKey{importResult.imageStack->GetModelResourceID(), ResourceType::ImageStack};

        io::ImageExtractor extractor;
        auto const files = creator.getFiles(path);

        // Detect pixel format from first file to choose import method
        io::PixelFormat pixelFormat = io::PixelFormat::GRAYSCALE_8BIT;
        if (!files.empty())
        {
            pixelFormat = extractor.determinePixelFormatFromFile(files.front());
        }

        if (pixelFormat == io::PixelFormat::GRAYSCALE_8BIT)
        {
#if defined(GLADIUS_ENABLE_OPENVDB)
            // Use VDB grid for grayscale 8-bit images
            auto grid = extractor.loadAsVdbGrid(files, io::FileLoaderType::Filesystem);
            resourceManager.addResource(key, std::move(grid));
#else
            // Without OpenVDB, fall back to the generic image stack representation
            auto stack = extractor.loadImageStack(files, io::FileLoaderType::Filesystem);
            resourceManager.addResource(key, std::move(stack));
#endif
        }
        else
        {
            // Use 3D texture for other formats (RGBA, RGB, etc.)
            auto stack = extractor.loadImageStack(files, io::FileLoaderType::Filesystem);
            resourceManager.addResource(key, std::move(stack));
        }

        resourceManager.loadResources();
        return importResult;
    }

    void Document::update3mfModel()
    {
        auto assemblyToken = waitForAssemblyToken();
        if (!m_3mfmodel || !m_assembly)
        {
            return;
        }

        auto const logger = getSharedLogger();
        Lib3MF::PModel stagedModel;
        try
        {
            auto const wrapper = io::loadLib3mfScoped();
            auto const writer3mf = m_3mfmodel->QueryWriter("3mf");
            std::vector<Lib3MF_uint8> buffer;
            writer3mf->WriteToBuffer(buffer);

            stagedModel = wrapper->CreateModel();
            auto const reader3mf = stagedModel->QueryReader("3mf");
            reader3mf->ReadFromBuffer(buffer);
        }
        catch (std::exception const & error)
        {
            if (logger)
            {
                logger->addEvent(
                  {fmt::format("Could not stage live 3MF model for update; leaving current 3MF "
                               "model unchanged: {}",
                               error.what()),
                   events::Severity::Error});
            }
            return;
        }

        io::Writer3mf writer(logger);
        if (!writer.tryUpdateModel(stagedModel, *m_assembly))
        {
            if (logger)
            {
                logger->addEvent(
                  {"Skipped updating live 3MF model because one or more functions failed to "
                   "serialize; keeping the previous valid 3MF model.",
                   events::Severity::Warning});
            }
            return;
        }

        m_3mfmodel = std::move(stagedModel);
        std::lock_guard<std::mutex> lock(m_resourceDependencyGraphMutex);
        m_resourceDependencyGraph.reset();
    }

    void Document::updateDocumentFrom3mfModel(bool skipImplicitFunctions)
    {
        if (!m_3mfmodel)
        {
            throw std::runtime_error("No 3MF model available to update the document.");
        }

        // Resolved before the token: this helper locks the compute mutex internally, and an
        // assembly token must never be held while acquiring it (see the compute -> assembly rule).
        auto const nanoVdbBuildPolicy = getNanoVdbBuildPolicy();

        io::Importer3mf importer{getSharedLogger()};
        importer.setMeshRepairConfig(m_meshRepairConfig);
        importer.setMeshSdfEvaluationConfig(m_meshSdfEvaluationConfig);
        importer.setNanoVdbBuildPolicy(nanoVdbBuildPolicy);

        auto assemblyToken = waitForAssemblyToken();

        // Reset the top-level assembly model so edits or deletions of build items do not leave
        // stale geometry unioned onto the previous graph.
        if (m_assembly)
        {
            auto const assemblyModelId = m_assembly->getAssemblyModelId();
            auto freshAssemblyModel = std::make_shared<nodes::Model>();
            freshAssemblyModel->setResourceId(assemblyModelId);
            freshAssemblyModel->createBeginEndWithDefaultInAndOuts();
            m_assembly->getFunctions()[assemblyModelId] = std::move(freshAssemblyModel);
        }

        // Load build items from the 3MF model
        clearBuildItems();
        importer.loadBuildItems(m_3mfmodel, *this);

        // Load implicit functions from the 3MF model
        if (!skipImplicitFunctions)
        {
            importer.loadImplicitFunctions(m_3mfmodel, *this);

            m_assembly->updateInputsAndOutputs();
        }

        refreshPreviewRenderTargetOptionsLocked();
        rebuildPreviewAssemblyLocked(nanoVdbBuildPolicy);
    }

    void Document::rebuildResourceDependencyGraph()
    {
        if (!m_3mfmodel)
        {
            return;
        }

                auto dependencyGraph =
                    std::make_shared<io::ResourceDependencyGraph>(m_3mfmodel, getSharedLogger());
                dependencyGraph->buildGraph();

                std::lock_guard<std::mutex> lock(m_resourceDependencyGraphMutex);
                m_resourceDependencyGraph = std::move(dependencyGraph);
    }

    io::CanResourceBeRemovedResult Document::isItSafeToDeleteResource(ResourceKey key)
    {
        io::CanResourceBeRemovedResult result;
        result.canBeRemoved = true;

        if (!m_3mfmodel)
        {
            return result;
        }

        auto modelResIdOpt = key.getResourceId();
        if (!modelResIdOpt)
        {
            return result;
        }

        auto dependencyGraph = getResourceDependencyGraphSnapshot();
        if (!dependencyGraph)
        {
            rebuildResourceDependencyGraph();
            dependencyGraph = getResourceDependencyGraphSnapshot();
        }
        if (!dependencyGraph)
        {
            result.canBeRemoved = false;
            return result;
        }

        // map model ResourceId to UniqueResourceID for graph lookup
        Lib3MF_uint32 uniqueResId =
          io::resourceIdToUniqueResourceId(m_3mfmodel, modelResIdOpt.value());
        try
        {
            auto resource = m_3mfmodel->GetResourceByID(uniqueResId);
            result = dependencyGraph->checkResourceRemoval(resource);
            return result;
        }
        catch (const Lib3MF::ELib3MFException & e)
        {
            // Resource not found, return empty result
            auto logger = getSharedLogger();
            if (logger)
            {
                logger->addEvent(
                  {fmt::format("Resource not found: {}", e.what()), events::Severity::Error});
            }
        }
        catch (const std::exception & e)
        {

            // Resource not found, return empty result
            auto logger = getSharedLogger();
            if (logger)
            {
                logger->addEvent(
                  {fmt::format("Exception occurred: {}", e.what()), events::Severity::Error});
            }
            return result;
        }

        return result;
    }

    std::size_t Document::removeUnusedResources()
    {
        if (!m_3mfmodel || !getResourceDependencyGraphSnapshot())
        {
            auto logger = getSharedLogger();
            if (logger)
            {
                logger->addEvent({"Cannot remove unused resources: Model or resource dependency "
                                  "graph not available",
                                  events::Severity::Warning});
            }
            return 0;
        }

        // Sync internal node graph → 3MF model so the dependency graph reflects
        // any recent edits (e.g. new FunctionCall nodes created via MCP tools).
        update3mfModel();

        // Ensure the resource dependency graph is up-to-date
        rebuildResourceDependencyGraph();

        // Find all unused resources
                auto dependencyGraph = getResourceDependencyGraphSnapshot();
                if (!dependencyGraph)
                {
                        return 0;
                }
                std::vector<Lib3MF::PResource> unusedResources = dependencyGraph->findUnusedResources();

        if (unusedResources.empty())
        {
            auto logger = getSharedLogger();
            if (logger)
            {
                logger->addEvent(
                  {"No unused resources found in the model", events::Severity::Info});
            }
            return 0;
        }

        std::size_t removedCount = 0;
        auto & resourceManager = getGeneratorContext().resourceManager;

        // Remove each unused resource
        for (auto const & resource : unusedResources)
        {
            try
            {
                // Get the model resource ID for this resource
                Lib3MF_uint32 modelResourceId = resource->GetModelResourceID();
                ResourceKey key{modelResourceId, ResourceType::Unknown};

                // Check if this is actually a function (need to handle differently)
                bool isFunction = false;
                try
                {
                    auto function = std::dynamic_pointer_cast<Lib3MF::CFunction>(resource);
                    if (function)
                    {
                        isFunction = true;
                        deleteFunction(modelResourceId);
                    }
                }
                catch (const std::exception &)
                {
                    // Not a function, continue with normal resource deletion
                }

                if (!isFunction)
                {
                    // Delete from resource manager if it exists there
                    if (resourceManager.hasResource(key))
                    {
                        resourceManager.deleteResource(key);
                    }

                    // Delete the resource from the 3MF model
                    m_3mfmodel->RemoveResource(resource);
                }

                removedCount++;
            }
            catch (const std::exception & e)
            {
                auto logger = getSharedLogger();
                if (logger)
                {
                    logger->addEvent({fmt::format("Failed to remove unused resource: {}", e.what()),
                                      events::Severity::Error});
                }
            }
        }

        if (removedCount > 0)
        {
            auto logger = getSharedLogger();
            if (logger)
            {
                logger->addEvent(
                  {fmt::format("Successfully removed {} unused resources", removedCount),
                   events::Severity::Info});
            }
            markFileAsChanged();

            // Rebuild the dependency graph now that resources have been removed
            rebuildResourceDependencyGraph();
        }

        return removedCount;
    }

    std::vector<Lib3MF::PResource> Document::findUnusedResources()
    {
        if (!m_3mfmodel || !getResourceDependencyGraphSnapshot())
        {
            auto logger = getSharedLogger();
            if (logger)
            {
                logger->addEvent(
                  {"Cannot find unused resources: Model or resource dependency graph not available",
                   events::Severity::Warning});
            }
            return {};
        }

        // Ensure the resource dependency graph is up-to-date
        rebuildResourceDependencyGraph();

        // Find all unused resources
        auto dependencyGraph = getResourceDependencyGraphSnapshot();
        return dependencyGraph ? dependencyGraph->findUnusedResources()
                               : std::vector<Lib3MF::PResource>{};
    }

    std::shared_ptr<const gladius::io::ResourceDependencyGraph>
    Document::getResourceDependencyGraphSnapshot() const
    {
        std::lock_guard<std::mutex> lock(m_resourceDependencyGraphMutex);
        return m_resourceDependencyGraph;
    }

    const gladius::io::ResourceDependencyGraph *
    Document::getResourceDependencyGraph() const
    {
        return getResourceDependencyGraphSnapshot().get();
    }

    void Document::markValidationDirty()
    {
        m_validationDirty = true;
    }

    bool Document::validateAssemblyIfDirty(nodes::ValidationContext context)
    {
        if (!m_validationDirty)
        {
            return !m_issueList.hasErrors();
        }
        ZoneScopedN("ValidateAssemblyIfDirty");
        m_validationDirty = false;
        return validateAssembly(context);
    }

    bool Document::validateAssembly(nodes::ValidationContext context)
    {
        nodes::Validator validator;
        auto logger = getSharedLogger();

        m_issueList.clear();

        if (!validator.validate(*m_assembly, m_issueList))
        {
            // Only log events for non-interactive contexts (API usage, file loading)
            if (context != nodes::ValidationContext::Interactive && logger)
            {
                for (auto const & issue : m_issueList.getAll())
                {
                    logger->addEvent({fmt::format("{}: Review parameter {} of node {} in model {}",
                                                  issue.message,
                                                  issue.parameter,
                                                  issue.node,
                                                  issue.model),
                                      events::Severity::Error});
                }
            }
            return false;
        }

        return true;
    }

    nodes::IssueList& Document::getIssueList()
    {
        return m_issueList;
    }

    nodes::IssueList const& Document::getIssueList() const
    {
        return m_issueList;
    }

    BackupManager & Document::getBackupManager()
    {
        return m_backupManager;
    }

    const BackupManager & Document::getBackupManager() const
    {
        return m_backupManager;
    }

    void Document::setUiMode(bool uiMode)
    {
        m_uiMode = uiMode;
    }

    bool Document::isUiMode() const
    {
        return m_uiMode;
    }

    void Document::signalStructuralEdit()
    {
        m_structuralEditEpoch.fetch_add(1, std::memory_order_release);
        m_structuralDebouncer.lastEditTime.store(std::chrono::steady_clock::now(),
                                               std::memory_order_relaxed);
        m_structuralDebouncer.pending.store(true, std::memory_order_release);
    }

    bool Document::hasStructuralEditPending() const
    {
        return m_structuralDebouncer.pending.load(std::memory_order_acquire);
    }

    uint64_t Document::structuralEditEpoch() const
    {
        return m_structuralEditEpoch.load(std::memory_order_acquire);
    }

    bool Document::dispatchStructuralUpdateIfReady()
    {
        if (!m_structuralDebouncer.pending.load(std::memory_order_acquire))
        {
            return false;
        }

        auto const now = std::chrono::steady_clock::now();
        auto const elapsed = now - m_structuralDebouncer.lastEditTime.load(std::memory_order_relaxed);
        if (elapsed < m_structuralDebouncer.debounceDelay)
        {
            return false;
        }

        // This runs on the UI frame loop, so it must never block on the assembly mutex:
        // background threads (design tools, importers, save snapshots) hold it for the whole
        // duration of their graph work. A failed acquire leaves the edit pending so the next
        // frame retries, matching the re-arm behaviour when a compilation is in progress.
        auto assemblyToken = requestAssemblyToken();
        if (!assemblyToken.has_value())
        {
            m_structuralDebouncer.pending.store(true, std::memory_order_relaxed);
            m_structuralDebouncer.lastEditTime = std::chrono::steady_clock::now();
            return false;
        }

        m_structuralDebouncer.pending.store(false, std::memory_order_relaxed);
        return dispatchStructuralUpdateWithAssemblyToken(std::move(assemblyToken));
    }

    bool Document::dispatchStructuralUpdate()
    {
        auto assemblyToken = requestAssemblyToken();
        if (!assemblyToken.has_value())
        {
            // Another thread holds the assembly mutex; keep the edit pending and retry later.
            m_structuralDebouncer.pending.store(true, std::memory_order_relaxed);
            m_structuralDebouncer.lastEditTime = std::chrono::steady_clock::now();
            return false;
        }
        return dispatchStructuralUpdateWithAssemblyToken(std::move(assemblyToken));
    }

    bool Document::dispatchStructuralUpdateWithAssemblyToken(std::optional<AssemblyToken> && assemblyToken)
    {
        // The token is already held here; prepareAssemblyForRefresh() must not re-lock it.
        if (!m_assembly || !prepareAssemblyForRefreshLocked(nodes::ValidationContext::Interactive))
        {
            return false;
        }

        if (!m_core)
        {
            updateFlatAssembly();
            return true;
        }

        if (canScheduleModelRefresh())
        {
            assemblyToken.reset();
            return schedulePreparedModelRefresh();
        }
        // A compilation is already in progress — re-arm the debouncer so we
        // retry on the next frame once the current run finishes.
        m_structuralDebouncer.pending.store(true, std::memory_order_relaxed);
        m_structuralDebouncer.lastEditTime = std::chrono::steady_clock::now();
        return false;
    }
}
