#ifndef _USE_MATH_DEFINES
#define _USE_MATH_DEFINES
#endif

#include <algorithm>
#include <array>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <fmt/core.h>
#include <fmt/format.h>
#include <lodepng.h>

#include "CliReader.h"
#include "ComputeCore.h"
#include "Contour.h"
#include "Mesh.h"
#include "ParameterSignature.h"
#include "Profiling.h"
#include "RenderProgram.h"
#include "ResourceContext.h"
#include "SlicerProgram.h"
#include "ToCommandStreamVisitor.h"
#include "ToOCLVisitor.h"
#include "compute/ComputeCore.h"
#include "compute/ManifoldDualContouringProgram.h"
#include "compute/RayMarchConfig.h"
#include "gpgpu.h"
#include "nodes/GraphOptimizer.h"
#include "nodes/OptimizeOutputs.h"
#include "nodes/TranslucencyCodeGenerator.h"
#include "nodes/Validator.h"
#include "slicer/GridContourBuilder.h"

namespace gladius
{
    ComputeCore::ComputeCore(SharedComputeContext context,
                             RequiredCapabilities requiredCapabilities,
                             events::SharedLogger logger)
        : m_ComputeContext(context)
        , m_sceneState(
            std::make_shared<RenderSceneGeneration>(context, requiredCapabilities, logger))
        , m_contour(std::make_shared<ContourExtractor>(logger))
        , m_resources(m_sceneState->getResources())
        , m_primitives(m_sceneState->getPrimitives())
        , m_capabilities(requiredCapabilities)
        , m_eventLogger(logger)
        , m_programs(&m_sceneState->getProgramManager())
        , m_meshResourceState(std::make_shared<ModelState>())
    { init(); }

    void ComputeCore::init()
    {
        LOG_LOCATION
        ProfileFunction std::lock_guard<std::recursive_mutex> lock(m_computeMutex);
        createBuffer();
    }

    void ComputeCore::reset()
    {
        ProfileFunction std::lock_guard<std::recursive_mutex> lock(m_computeMutex);

        (void) beginOptimizedSourceGeneration();
        m_boundingBox.reset();
        m_boundingBoxSource.store(BoundingBoxComputationSource::None, std::memory_order_release);
        m_boundingBoxStale.store(false, std::memory_order_release);
        m_programs->reset();
        setSliceHeight(0.f);
    }

    ComputeToken ComputeCore::waitForComputeToken()
    { return ComputeToken(m_computeMutex); }

    OptionalComputeToken ComputeCore::requestComputeToken()
    {
        if (!m_computeMutex.try_lock())
        {
            return {};
        }
        std::lock_guard<std::recursive_mutex> lock(m_computeMutex, std::adopt_lock);
        return OptionalComputeToken(m_computeMutex);
    }

    void ComputeCore::createBuffer()
    {
        ProfileFunction

          std::lock_guard<std::recursive_mutex>
            lock(m_computeMutex);
        const auto width = size_t{256};
        const auto height = size_t{256};

        LOG_LOCATION

        if (m_capabilities == RequiredCapabilities::OpenGLInterop)
        {
            LOG_LOCATION
            auto resultImage = std::make_shared<GLImageBuffer>(*m_ComputeContext, width, height);
            resultImage->allocateOnDevice();
            m_resultImage.store(resultImage, std::memory_order_release);

            auto lowResPreviewImage =
              std::make_shared<GLImageBuffer>(*m_ComputeContext, width / 2, height / 2);
            lowResPreviewImage->allocateOnDevice();
            m_lowResPreviewImage.store(lowResPreviewImage, std::memory_order_release);
        }

        const auto thumbnailSize = size_t{256};
        m_thumbnailImage =
          std::make_shared<ImageRGBA>(*m_ComputeContext, thumbnailSize, thumbnailSize);
        m_thumbnailImage->allocateOnDevice();

        m_thumbnailImageHighRes =
          std::make_shared<ImageRGBA>(*m_ComputeContext, thumbnailSize * 2, thumbnailSize * 2);
        m_thumbnailImageHighRes->allocateOnDevice();

        m_resources->allocatePreComputedSdf();
    }
    void ComputeCore::generateContourInternal(nodes::SliceParameter const & sliceParameter)
    {
        ProfileFunction

          m_resources->getRenderingSettings()
            .approximation = AM_FULL_MODEL;
        m_contour->clear();

        if (sliceParameter.useAdaptiveContour)
        {
            generateContourQuadtree(sliceParameter);
        }
        else
        {
            generateContourMarchingSquare(sliceParameter);
        }
    }

    void ComputeCore::generateContourMarchingSquare(nodes::SliceParameter const & sliceParameter)
    {
        ProfileFunction std::lock_guard<std::recursive_mutex> lock(m_computeMutex);
        m_resources->requestSliceBuffer();
        m_primitives->write();
        m_programs->getSlicerProgram()->computeMarchingSquareState(*m_primitives,
                                                                   sliceParameter.zHeight_mm);
        m_contour->addIsoLineFromMarchingSquare(m_resources->getMarchingSquareStates(),
                                                m_resources->getClippingArea());

        if (sliceParameter.adoptGradientBased)
        {
            for (auto & contour : m_contour->getContour())
            {
                if (contour.vertices.empty())
                {
                    continue;
                }
                Vertex2dBuffer verticesIn(*m_ComputeContext);

                for (auto & vertex : contour.vertices)
                {
                    verticesIn.getData().push_back({vertex.x(), vertex.y()});
                }

                auto verticesOut = verticesIn;

                m_programs->getSlicerProgram()->adoptVertexPositions2d(
                  *m_primitives, verticesIn, verticesOut, sliceParameter.zHeight_mm);
                int i = 0;
                for (auto & vertex : contour.vertices)
                {
                    cl_float2 const adoptedVertex = verticesOut.getData().at(i);
                    vertex.x() = adoptedVertex.x;
                    vertex.y() = adoptedVertex.y;
                    ++i;
                }
            }
        }
        m_contour->runPostProcessing();
        m_lastContourSliceHeight_mm.store(sliceParameter.zHeight_mm, std::memory_order_release);
        m_lastContourUseAdaptive.store(false, std::memory_order_release);
        m_lastContourMinFeatureSize_mm.store(sliceParameter.minFeatureSize_mm,
                                             std::memory_order_release);
    }

    void ComputeCore::generateContourQuadtree(nodes::SliceParameter const & sliceParameter)
    {
        ProfileFunction;

        if (!m_boundingBox.has_value())
        {
            throw std::runtime_error("Adaptive contour extraction requires model bounds");
        }

        auto const gridDefinition = slicer::makeAdaptiveContourGrid({m_boundingBox->min.x,
                                                                     m_boundingBox->min.y,
                                                                     m_boundingBox->max.x,
                                                                     m_boundingBox->max.y});

        auto const cellSizeX =
          (gridDefinition.clippingArea.z - gridDefinition.clippingArea.x) /
          static_cast<float>(gridDefinition.width - 1);
        auto const cellSizeY =
          (gridDefinition.clippingArea.w - gridDefinition.clippingArea.y) /
          static_cast<float>(gridDefinition.height - 1);

        std::vector<Eigen::Vector3f> positions;
        positions.reserve(static_cast<std::size_t>(gridDefinition.width) *
                          static_cast<std::size_t>(gridDefinition.height));
        for (int y = 0; y < gridDefinition.height; ++y)
        {
            for (int x = 0; x < gridDefinition.width; ++x)
            {
                positions.emplace_back(
                  gridDefinition.clippingArea.x + cellSizeX * static_cast<float>(x),
                  gridDefinition.clippingArea.y + cellSizeY * static_cast<float>(y),
                  sliceParameter.zHeight_mm);
            }
        }

        std::vector<float> sdfValues;
        {
            std::lock_guard<std::recursive_mutex> lock(m_computeMutex);
            m_primitives->write();
            auto * const sampler = m_programs->getManifoldDualContouringProgram();
            if (sampler == nullptr)
            {
                throw std::runtime_error("OpenCL SDF batch evaluator is unavailable");
            }
            sdfValues = sampler->evaluateSdfBatch(positions, *m_primitives, 0.0f);
        }

        slicer::SdfGrid grid;
        grid.width = gridDefinition.width;
        grid.height = gridDefinition.height;
        grid.clippingArea = gridDefinition.clippingArea;
        grid.values = std::move(sdfValues);

        slicer::GridContourBuilder::extractAdaptiveContours(
          grid, sliceParameter.minFeatureSize_mm, *m_contour);
        m_lastContourSliceHeight_mm.store(sliceParameter.zHeight_mm, std::memory_order_release);
        m_lastContourUseAdaptive.store(true, std::memory_order_release);
        m_lastContourMinFeatureSize_mm.store(sliceParameter.minFeatureSize_mm,
                                             std::memory_order_release);
    }

    bool ComputeCore::tryToupdateParameter(nodes::Assembly & assembly)
    {
        ProfileFunction

          if (!m_computeMutex.try_lock())
        {
            LOG_LOCATION
            return false;
        }

        return updateParameterBlocking(assembly);
    }

    bool ComputeCore::updateParameterBlocking(nodes::Assembly & assembly)
    {
        ProfileFunction

          std::lock_guard<std::recursive_mutex>
            lock(m_computeMutex, std::adopt_lock);

        auto & paramBuf = getResourceContext()->getParameterBuffer();
        auto & parameter = paramBuf.getData();
        std::vector<float> updatedParameter;
        updatedParameter.reserve(parameter.size());

        int currentIndex = 0;
        for (auto & model : assembly.getFunctions())
        {
            if (!model.second)
            {
                continue;
            }
            for (auto [id, param] : model.second->getParameterRegistry())
            {
                if (param == nullptr || param->getId() != id)
                {
                    continue;
                }

                auto const varParam = dynamic_cast<nodes::VariantParameter *>(param);

                if (varParam == nullptr)
                {
                    return false;
                }

                if (varParam && !varParam->getSource().has_value())
                {
                    auto & variant = varParam->Value();
                    if (auto const typedValuePtr = std::get_if<float>(&variant))
                    {
                        param->setLookUpIndex(currentIndex);
                        updatedParameter.push_back(*typedValuePtr);
                        ++currentIndex;
                    }
                    if (auto const typedValuePtr = std::get_if<int>(&variant))
                    {
                        param->setLookUpIndex(currentIndex);
                        updatedParameter.push_back(static_cast<float>(*typedValuePtr));
                        ++currentIndex;
                    }
                    if (auto const typedValuePtr = std::get_if<nodes::float3>(&variant))
                    {
                        param->setLookUpIndex(currentIndex);
                        updatedParameter.push_back(typedValuePtr->x);
                        updatedParameter.push_back(typedValuePtr->y);
                        updatedParameter.push_back(typedValuePtr->z);
                        currentIndex += 3;
                    }

                    if (nodes::Matrix4x4 * const mat = std::get_if<nodes::Matrix4x4>(&variant))
                    {
                        nodes::Matrix4x4 const & matrix = *mat;
                        param->setLookUpIndex(currentIndex);

                        for (int row = 0; row < 4; ++row)
                        {
                            for (int col = 0; col < 4; ++col)
                            {
                                float const value = matrix[row][col];
                                updatedParameter.push_back(value);
                                ++currentIndex;
                            }
                        }
                    }
                }
            }
        }

        bool const parameterChanged = updatedParameter != parameter;
        if (parameterChanged)
        {
            if (isAutoUpdateBoundingBoxEnabled())
            {
                markBoundingBoxStale();
            }
        }
        parameter = std::move(updatedParameter);
        paramBuf.write();
        if (parameterChanged)
        {
            // The GPU parameter buffer now holds new values. Advancing the generation lets
            // progressive HQ rendering detect a parameter upload that landed mid-fill and restart,
            // instead of presenting a frame whose upper band used the previous parameters.
            m_parameterGeneration.fetch_add(1u, std::memory_order_acq_rel);
        }
        // NOTE: Do NOT call invalidatePreCompSdf() here!
        // We want to keep the old SDF valid for preview rendering during interactive
        // parameter editing. The UI-side m_preComputedSdfDirty flag will trigger new
        // SDF computation, and the preview will continue using the old (now slightly
        // outdated) SDF until the new one is ready. This gives smooth preview updates
        // instead of a black screen during parameter changes.
        LOG_LOCATION
        return true;
    }

    bool ComputeCore::isParameterSignatureCompatible(nodes::Assembly const & assembly) const
    { return m_programs->isParameterSignatureCompatible(assembly); }

    ParameterSignature const & ComputeCore::getCompiledParameterSignature() const
    { return m_programs->getCompiledParameterSignature(); }

    void ComputeCore::setPreCompSdfSize(size_t size)
    { m_preCompSdfSize = size; }

    size_t
    ComputeCore::buildMeshVoxelGrids(std::vector<MeshVoxelGridBuildParams> const & buildParams)
    {
        ProfileFunction

          if (buildParams.empty())
        { return 0; }

        std::lock_guard<std::recursive_mutex> lock(m_computeMutex);

        // Ensure primitives are uploaded to GPU
        m_primitives->write();

        auto meshPreparationProgram = m_programs->getMeshPreparationProgram();
        if (!meshPreparationProgram)
        {
            logMsg("Cannot build voxel grids: mesh preparation program not available");
            return 0;
        }

        size_t successCount = 0;
        for (auto const & params : buildParams)
        {
            if (meshPreparationProgram->buildMeshVoxelGrid(*m_primitives, params))
            {
                ++successCount;
            }
        }

        // Wait for all builds to complete
        CL_ERROR(m_ComputeContext->GetQueue().finish());

        if (successCount > 0u)
        {
            // buildMeshVoxelGrid writes the voxel cache in-place on the device. Keep the host
            // shadow buffer in sync so later m_primitives->write() calls from slicing/export do
            // not upload the original zero-filled cache again.
            m_primitives->data.read();
        }

        logMsg(fmt::format("Built {} voxel grids", successCount));

        return successCount;
    }

    size_t ComputeCore::buildMeshFwnAggregates(
      std::vector<MeshFwnAggregateBuildParams> const & buildParams)
    {
        ProfileFunction GLADIUS_FWN_PREP_SCOPE_IF("ComputeCore::buildMeshFwnAggregates total",
                                                  !buildParams.empty());

        if (buildParams.empty())
        {
            return 0;
        }

        GLADIUS_FWN_PREP_LOG("ComputeCore::buildMeshFwnAggregates resources=" +
                             std::to_string(buildParams.size()));

        std::lock_guard<std::recursive_mutex> lock(m_computeMutex);

        auto meshPreparationProgram = m_programs->getMeshPreparationProgram();
        if (!meshPreparationProgram)
        {
            logMsg("Cannot build mesh FWN aggregates: mesh preparation program not available");
            return 0;
        }

        size_t successCount = 0;
        {
            GLADIUS_FWN_PREP_SCOPE("ComputeCore::buildMeshFwnAggregates queue kernels");
            for (auto const & params : buildParams)
            {
                if (meshPreparationProgram->buildMeshFwnAggregates(*m_primitives, params))
                {
                    ++successCount;
                }
            }
        }

        {
            GLADIUS_FWN_PREP_SCOPE("ComputeCore::buildMeshFwnAggregates wait for GPU");
            CL_ERROR(m_ComputeContext->GetQueue().finish());
        }

        if (successCount > 0u)
        {
            // FWN aggregates are also written in-place on the GPU. Export/slicing code frequently
            // re-uploads the primitive buffer before sampling; without this read-back that upload
            // wipes the aggregate table while the resource manager still thinks it is built.
            m_primitives->data.read();
        }

        logMsg(fmt::format("Built {} mesh FWN aggregate buffers", successCount));
        GLADIUS_FWN_PREP_LOG("ComputeCore::buildMeshFwnAggregates built=" +
                             std::to_string(successCount));

        return successCount;
    }

    size_t
    ComputeCore::buildMeshSignCaches(std::vector<MeshSignCacheBuildParams> const & buildParams)
    {
        ProfileFunction GLADIUS_FWN_PREP_SCOPE_IF("ComputeCore::buildMeshSignCaches queue steps",
                                                  !buildParams.empty());

        if (buildParams.empty())
        {
            return 0;
        }

        GLADIUS_FWN_PREP_LOG("ComputeCore::buildMeshSignCaches steps=" +
                             std::to_string(buildParams.size()));

        std::lock_guard<std::recursive_mutex> lock(m_computeMutex);

        auto meshPreparationProgram = m_programs->getMeshPreparationProgram();
        if (!meshPreparationProgram)
        {
            logMsg("Cannot build mesh sign caches: mesh preparation program not available");
            return 0;
        }

        size_t successCount = 0;
        bool completesBuild = false;
        for (auto const & params : buildParams)
        {
            if (!meshPreparationProgram->buildMeshSignCache(*m_primitives, params))
            {
                break;
            }
            completesBuild = completesBuild || params.completesBuild;
            ++successCount;
        }
        if (completesBuild && successCount > 0u)
        {
            CL_ERROR(m_ComputeContext->GetQueue().finish());
            m_primitives->data.read();
        }

        logMsg(fmt::format("Queued {} mesh sign-cache build steps", successCount));
        GLADIUS_FWN_PREP_LOG("ComputeCore::buildMeshSignCaches queued=" +
                             std::to_string(successCount));

        return successCount;
    }

    void ComputeCore::adoptVertexOfMeshToSurface(VertexBuffer & vertices, float isoValue)
    {
        ProfileFunction

          std::lock_guard<std::recursive_mutex>
            lock(m_computeMutex);
        m_primitives->write();

        auto inputVertices = vertices;
        m_programs->getSlicerProgram()->adoptVertexOfMeshToSurface(
                    *m_primitives, inputVertices, vertices, isoValue);
    }

    void ComputeCore::setAutoUpdateBoundingBox(bool autoUpdateBoundingBox)
    { m_autoUpdateBoundingBox = autoUpdateBoundingBox; }

    bool ComputeCore::isAutoUpdateBoundingBoxEnabled() const
    { return m_autoUpdateBoundingBox; }

    bool ComputeCore::isSdfComputationInProgress() const noexcept
    { return m_sdfComputationInProgress.load(); }

    bool ComputeCore::isBoundingBoxComputationInProgress() const noexcept
    { return m_boundingBoxComputationInProgress.load(); }

    ProgramManager & ComputeCore::getProgramManager()
    { return *m_programs; }

    ProgramManager const & ComputeCore::getProgramManager() const
    { return *m_programs; }

    void ComputeCore::generateContours(nodes::SliceParameter sliceParameter)
    {
        ProfileFunction;

        if (!ensureSlicerProgramReady())
        {
            logMsg("Slicer program is not ready for contour generation");
            return;
        }

        if (!updateBBox())
        {
            logMsg("Bounding box computation failed");
            return;
        }

        updateClippingAreaWithPadding();
        generateContourInternal(sliceParameter);
    }

    void ComputeCore::generateSdfSlice() const
    {
        ProfileFunction

          std::lock_guard<std::recursive_mutex>
            lock(m_computeMutex);

        m_primitives->write();
        m_programs->getSlicerProgram()->renderLayers(*m_primitives, 0.0f, m_sliceHeight_mm);
    }

    std::optional<BoundingBox> ComputeCore::getBoundingBox() const
    {
        return m_boundingBox; // Return a copy instead of a reference
    }

    BoundingBoxComputationSource ComputeCore::getBoundingBoxComputationSource() const noexcept
    {
        return m_boundingBoxSource.load(std::memory_order_acquire);
    }

    bool ComputeCore::isBoundingBoxMeaningful(BoundingBox const & box)
    {
        auto const values =
          std::array<float, 6>{box.min.x, box.min.y, box.min.z, box.max.x, box.max.y, box.max.z};

        auto const finite = std::all_of(
          values.begin(), values.end(), [](float value) { return std::isfinite(value); });

        if (!finite)
        {
            return false;
        }

        bool const ordered =
          (box.min.x <= box.max.x) && (box.min.y <= box.max.y) && (box.min.z <= box.max.z);

        return ordered;
    }

    std::optional<BoundingBox> ComputeCore::computeBoundingBoxFromPrimitives() const
    {
        if (!m_primitives)
        {
            return std::nullopt;
        }

        auto const & primitiveMeta = m_primitives->primitives.getData();
        if (primitiveMeta.empty())
        {
            return std::nullopt;
        }

        BoundingBox aggregated{};
        bool anyValid = false;

        for (auto const & meta : primitiveMeta)
        {
            BoundingBox const & candidate = meta.boundingBox;
            if (!isBoundingBoxMeaningful(candidate))
            {
                continue;
            }

            aggregated.min.x = std::min(aggregated.min.x, candidate.min.x);
            aggregated.min.y = std::min(aggregated.min.y, candidate.min.y);
            aggregated.min.z = std::min(aggregated.min.z, candidate.min.z);
            aggregated.min.w = std::min(aggregated.min.w, candidate.min.w);

            aggregated.max.x = std::max(aggregated.max.x, candidate.max.x);
            aggregated.max.y = std::max(aggregated.max.y, candidate.max.y);
            aggregated.max.z = std::max(aggregated.max.z, candidate.max.z);
            aggregated.max.w = std::max(aggregated.max.w, candidate.max.w);

            anyValid = true;
        }

        if (!anyValid)
        {
            return std::nullopt;
        }

        return aggregated;
    }

    void ComputeCore::updateClippingAreaWithPadding() const
    {
        ProfileFunction auto constexpr padding = 10.f;
        cl_float4 const newClippingArea{m_boundingBox->min.x - padding,
                                        m_boundingBox->min.y - padding,
                                        m_boundingBox->max.x + padding,
                                        m_boundingBox->max.y + padding};

        if (isValidClippingArea(newClippingArea))
        {
            m_resources->setClippingArea(newClippingArea, padding);
        }
    }

    void ComputeCore::updateClippingAreaToBoundingBox() const
    {
        ProfileFunction

          if (!m_boundingBox)
        { throw std::runtime_error("Bounding box is not available"); }

        cl_float4 const newClippingArea{
          {m_boundingBox->min.x, m_boundingBox->min.y, m_boundingBox->max.x, m_boundingBox->max.y}};

        if (isValidClippingArea(newClippingArea))
        {
            m_resources->setClippingArea(newClippingArea);
        }
    }

    bool ComputeCore::isBusy() const
    {
        return !(m_precompSdfIsValid.load(std::memory_order_acquire) &&
                 isAnyCompilationInProgress() && isRendererReady());
    }

    bool ComputeCore::updateBoundingBoxFast()
    {
        ProfileFunction

          std::lock_guard<std::recursive_mutex>
            lock(m_computeMutex);

        m_boundingBoxComputationInProgress.store(true);

        if (m_boundingBox && isBoundingBoxMeaningful(*m_boundingBox))
        {
            if (m_boundingBoxSource.load(std::memory_order_acquire) == BoundingBoxComputationSource::None)
            {
                m_boundingBoxSource.store(BoundingBoxComputationSource::NumericalProbe,
                                          std::memory_order_release);
            }
            m_boundingBoxComputationInProgress.store(false);
            return true;
        }

        if (!m_programs->getSlicerState().isModelUpToDate())
        {
            try
            {
                logMsg("updateBoundingBoxFast: slicer state not up to date, requesting recompile");
                recompileIfRequired();
                logMsg("updateBoundingBoxFast: after recompileIfRequired: " +
                       m_programs->getDebugStateSummary());
            }
            catch (...)
            {
            }
            LOG_LOCATION
            m_boundingBoxComputationInProgress.store(false);
            return false;
        }

        m_resources->initConvexHullVertices();
        auto const & vertices = m_resources->getConvexHullVertices().getData();

        m_boundingBox = BoundingBox{};
        m_boundingBoxSource.store(BoundingBoxComputationSource::None,
                      std::memory_order_release);

        if (!m_programs->getSlicerProgram()->isValid())
        {
            try
            {
                logMsg("updateBoundingBoxFast: slicer program invalid");
            }
            catch (...)
            {
            }
            LOG_LOCATION
            m_boundingBoxComputationInProgress.store(false);
            return false;
        }

        try
        {
            m_programs->getSlicerProgram()->movePointsToSurface(
              *m_primitives,
              m_resources->getConvexHullInitialVertices(),
              m_resources->getConvexHullVertices());
        }
        catch (std::exception const & e)
        {
            logMsg(std::string("updateBoundingBoxFast: movePointsToSurface exception: ") +
                   e.what());

            // Add additional diagnostic information
            try
            {
                auto diagInfo = m_ComputeContext->getDiagnosticInfo();
                logMsg("updateBoundingBoxFast: ComputeContext diagnostics:\n" + diagInfo);
            }
            catch (...)
            {
                logMsg("updateBoundingBoxFast: Failed to get ComputeContext diagnostics");
            }

            m_boundingBoxComputationInProgress.store(false);
            return false;
        }

        // Enhanced error handling for queue finish
        try
        {
            CL_ERROR(m_ComputeContext->GetQueue().finish());
        }
        catch (std::exception const & e)
        {
            logMsg(std::string("updateBoundingBoxFast: queue.finish() failed: ") + e.what());

            // Add diagnostic information
            try
            {
                auto diagInfo = m_ComputeContext->getDiagnosticInfo();
                logMsg("updateBoundingBoxFast: ComputeContext diagnostics after queue.finish() "
                       "failure:\n" +
                       diagInfo);
            }
            catch (...)
            {
                logMsg("updateBoundingBoxFast: Failed to get ComputeContext diagnostics after "
                       "queue.finish() failure");
            }

            m_boundingBoxComputationInProgress.store(false);
            return false;
        }
        m_resources->getConvexHullVertices().read();
        for (auto const & vertex : vertices)
        {
            if (fabs(vertex.w) > 0.01f)
            {
                continue;
            }

            m_boundingBox->min.x = (!isnan(vertex.x) && !isinf(vertex.x))
                                     ? std::min(m_boundingBox->min.x, vertex.x)
                                     : m_boundingBox->min.x;
            m_boundingBox->min.y = (!isnan(vertex.y) && !isinf(vertex.y))
                                     ? std::min(m_boundingBox->min.y, vertex.y)
                                     : m_boundingBox->min.y;
            m_boundingBox->min.z = (!isnan(vertex.z) && !isinf(vertex.z))
                                     ? std::min(m_boundingBox->min.z, vertex.z)
                                     : m_boundingBox->min.z;

            m_boundingBox->max.x = (!isnan(vertex.x) && !isinf(vertex.x))
                                     ? std::max(m_boundingBox->max.x, vertex.x)
                                     : m_boundingBox->max.x;
            m_boundingBox->max.y = (!isnan(vertex.y) && !isinf(vertex.y))
                                     ? std::max(m_boundingBox->max.y, vertex.y)
                                     : m_boundingBox->max.y;
            m_boundingBox->max.z = (!isnan(vertex.z) && !isinf(vertex.z))
                                     ? std::max(m_boundingBox->max.z, vertex.z)
                                     : m_boundingBox->max.z;
        }

        bool boundingBoxValid = isBoundingBoxMeaningful(*m_boundingBox);

        if (!boundingBoxValid)
        {
            if (auto primitiveBox = computeBoundingBoxFromPrimitives())
            {
                logMsg("updateBoundingBoxFast: using primitive metadata bounding box fallback");
                m_boundingBox = std::move(*primitiveBox);
                boundingBoxValid = isBoundingBoxMeaningful(*m_boundingBox);
                if (boundingBoxValid)
                {
                    m_boundingBoxSource.store(BoundingBoxComputationSource::PrimitiveMetadata,
                                              std::memory_order_release);
                }
            }
        }

        if (boundingBoxValid &&
            m_boundingBoxSource.load(std::memory_order_acquire) == BoundingBoxComputationSource::None)
        {
            m_boundingBoxSource.store(BoundingBoxComputationSource::NumericalProbe,
                                      std::memory_order_release);
        }

        if (!boundingBoxValid)
        {
            logMsg("updateBoundingBoxFast: falling back to default build volume bounding box");
            m_boundingBox = BoundingBox{{0.f, 0.f, 0.f, 0.f}, {400.f, 400.f, 400.f, 0.f}};
            m_boundingBoxSource.store(BoundingBoxComputationSource::BuildVolumeFallback,
                                      std::memory_order_release);
        }
        LOG_LOCATION;
        m_boundingBoxComputationInProgress.store(false);
        return true;
    }

    void ComputeCore::recompileIfRequired()
    {
        ProfileFunction

        pollOptimizedSourceGeneration();

        std::lock_guard<std::recursive_mutex> lock(m_computeMutex);
        m_programs->setVdbRequired(requiresNanoVdbLocked());
        m_programs->recompileIfRequired();
        LOG_LOCATION;
    }

    bool ComputeCore::isCompilationInProgress() const
    { return m_programs->isBlockingCompilationInProgress(); }

    void ComputeCore::recompileBlockingNoLock()
    {
        bool const requiresVdb = [&]()
        {
            std::lock_guard<std::recursive_mutex> lock(m_computeMutex);
            return requiresNanoVdbLocked();
        }();

        m_programs->setVdbRequired(requiresVdb);
        m_programs->recompileBlockingNoLock();
    }

    void ComputeCore::resetBoundingBox()
    {
        m_boundingBox.reset();
        m_boundingBoxSource.store(BoundingBoxComputationSource::None, std::memory_order_release);
        m_boundingBoxStale.store(false, std::memory_order_release);
    }

    void ComputeCore::markBoundingBoxStale()
    { m_boundingBoxStale.store(true, std::memory_order_release); }

    bool ComputeCore::isBoundingBoxStale() const
    { return m_boundingBoxStale.load(std::memory_order_acquire); }

    void ComputeCore::recomputeStaleBoundingBox()
    {
        if (!m_boundingBoxStale.load(std::memory_order_acquire))
        {
            return;
        }
        m_boundingBox.reset();
        m_boundingBoxSource.store(BoundingBoxComputationSource::None, std::memory_order_release);
        m_boundingBoxStale.store(false, std::memory_order_release);
    }

    BitmapLayer ComputeCore::generateDownSkinMap(float z_mm, Vector2 pixelSize_mm)
    {
        ProfileFunction

          std::lock_guard<std::recursive_mutex>
            lock(m_computeMutex);
        setSliceHeight(z_mm);
        float2 const pixelSize{pixelSize_mm.x(), pixelSize_mm.y()};

        updateBoundingBoxFast();
        updateClippingAreaWithPadding();

        auto const area = m_resources->getClippingArea();

        BitmapLayer downSkinMap;
        downSkinMap.position = Vector2{area.x, area.y};

        DepthBuffer downSkinBuffer{*m_ComputeContext};
        auto const size = determineBufferSize(pixelSize);
        downSkinBuffer.setWidth(size.x);
        downSkinBuffer.setHeight(size.y);
        downSkinBuffer.allocateOnDevice();
        m_programs->getSlicerProgram()->renderDownSkinDistance(
          downSkinBuffer, *m_primitives, m_sliceHeight_mm);

        downSkinMap.pixelSize = pixelSize_mm;
        downSkinMap.bitmapData = std::move(downSkinBuffer.getData());
        downSkinMap.width_px = downSkinBuffer.getWidth();
        downSkinMap.height_px = downSkinBuffer.getHeight();
        return downSkinMap;
    }

    BitmapLayer ComputeCore::generateUpSkinMap(float z_mm, Vector2 pixelSize_mm)
    {
        ProfileFunction

          std::lock_guard<std::recursive_mutex>
            lock(m_computeMutex);
        setSliceHeight(z_mm);
        float2 const pixelSize{pixelSize_mm.x(), pixelSize_mm.y()};

        updateBoundingBoxFast();
        updateClippingAreaWithPadding();

        auto const area = m_resources->getClippingArea();

        BitmapLayer upSkinMap;
        upSkinMap.position = Vector2{area.x, area.y};

        DepthBuffer upSkinBuffer{*m_ComputeContext};
        auto const size = determineBufferSize(pixelSize);
        upSkinBuffer.setWidth(size.x);
        upSkinBuffer.setHeight(size.y);
        upSkinBuffer.allocateOnDevice();
        m_programs->getSlicerProgram()->renderUpSkinDistance(
          upSkinBuffer, *m_primitives, m_sliceHeight_mm);

        upSkinMap.pixelSize = pixelSize_mm;
        upSkinMap.bitmapData = std::move(upSkinBuffer.getData());
        upSkinMap.width_px = upSkinBuffer.getWidth();
        upSkinMap.height_px = upSkinBuffer.getHeight();
        return upSkinMap;
    }

    SharedComputeContext ComputeCore::getComputeContext() const
    {
        std::lock_guard<std::recursive_mutex> lock(m_computeMutex);
        return m_ComputeContext;
    }

    SharedRenderSession ComputeCore::createRenderSession() const
    {
        std::lock_guard<std::recursive_mutex> lock(m_computeMutex);

        auto inputs = m_resources->createRenderSessionInputs(m_resources->getRenderingSettings());
        inputs.settings.time_s = m_resources->getTime_s();
        applyTranslucencyAvailability(inputs.settings);
        return std::make_shared<RenderSession>(m_sceneState, std::move(inputs));
    }

    std::optional<SharedRenderSession>
    ComputeCore::createRenderSession(RenderSceneRevision revision) const
    {
        std::lock_guard<std::recursive_mutex> lock(m_computeMutex);

        if (!revision.isSpecified() || !m_sceneState || m_sceneState->getRevision() != revision)
        {
            return std::nullopt;
        }

        auto inputs = m_resources->createRenderSessionInputs(m_resources->getRenderingSettings());
        inputs.settings.time_s = m_resources->getTime_s();
        applyTranslucencyAvailability(inputs.settings);
        return std::make_shared<RenderSession>(m_sceneState, std::move(inputs));
    }

    void ComputeCore::publishRenderSceneGeneration(SharedRenderSceneGeneration generation)
    {
        if (!generation)
        {
            throw std::invalid_argument("Cannot publish an empty render scene generation");
        }

        std::lock_guard<std::recursive_mutex> lock(m_computeMutex);

        auto generationContext = generation->getComputeContext();
        if (!generationContext)
        {
            throw std::invalid_argument("Cannot publish a render scene without a compute context");
        }

        m_sceneState = std::move(generation);
        m_ComputeContext = std::move(generationContext);
        m_resources = m_sceneState->getResources();
        m_primitives = m_sceneState->getPrimitives();
        m_programs = &m_sceneState->getProgramManager();

        // Availability belongs to the published source, so it travels with the generation's
        // resources: a fresh generation starts out without a translucency entry point.
        m_translucencyActive.store(m_resources->isTranslucencyEntryPointActive(),
                                   std::memory_order_release);
    }

    void ComputeCore::setComputeContext(std::shared_ptr<ComputeContext> context)
    {
        ProfileFunction std::lock_guard<std::recursive_mutex> lock(m_computeMutex);

        auto newSceneState =
          std::make_shared<RenderSceneGeneration>(context, m_capabilities, m_eventLogger);
        publishRenderSceneGeneration(std::move(newSceneState));
        reset();
        init();
    }

    bool ComputeCore::requestContourUpdate(nodes::SliceParameter sliceParameter)
    {
        ProfileFunction

          std::lock_guard<std::mutex>
            lockSliceFuture(m_sliceFutureMutex);

        if (m_slicingInProgress.load(std::memory_order_acquire))
        {
            return false;
        }

        if (m_sliceFuture.valid())
        {
            if (m_sliceFuture.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            {
                m_slicingInProgress.store(true, std::memory_order_release);
                return false;
            }
            m_sliceFuture.get();
        }

        if (!m_computeMutex.try_lock())
        {
            return false;
        }
        std::lock_guard<std::recursive_mutex> lock(m_computeMutex, std::adopt_lock);

        bool const sameHeight =
          fabs(m_lastContourSliceHeight_mm.load(std::memory_order_acquire) -
               sliceParameter.zHeight_mm) < FLT_EPSILON;
        bool const sameMode = m_lastContourUseAdaptive.load(std::memory_order_acquire) ==
                              sliceParameter.useAdaptiveContour;
        bool const sameFeatureSize =
          fabs(m_lastContourMinFeatureSize_mm.load(std::memory_order_acquire) -
               sliceParameter.minFeatureSize_mm) < FLT_EPSILON;
        if (sameHeight && sameMode &&
            (!sliceParameter.useAdaptiveContour || sameFeatureSize))
        {
            return false;
        }

        m_slicingInProgress.store(true, std::memory_order_release);
        m_sliceFuture = std::async(
          std::launch::async,
          [&, sliceParameter]()
          {
              struct SlicingGuard
              {
                  ComputeCore & core;
                  ~SlicingGuard()
                  { core.m_slicingInProgress.store(false, std::memory_order_release); }
              } slicingGuard{*this};

              FrameMarkEnd("Slicing");
              try
              {
                  std::lock_guard<std::mutex> lockContourExtractor(m_contourExtractorMutex);
                  generateContours(sliceParameter);
              }
              catch (std::exception const & e)
              {
                  logMsg(std::string("Contour generation failed: ") + e.what());
              }
              catch (...)
              {
                  logMsg("Contour generation failed with an unknown error");
              }
              FrameMarkEnd("Slicing");
          });
        return true;
    }

    void ComputeCore::invalidateContourCache()
    {
        m_lastContourSliceHeight_mm.store(std::numeric_limits<cl_float>::quiet_NaN(),
                                          std::memory_order_release);
    }

    bool ComputeCore::isSlicingInProgress() const
    { ProfileFunction return m_slicingInProgress.load(std::memory_order_acquire); }

    std::mutex & ComputeCore::getContourExtractorMutex()
    { return m_contourExtractorMutex; }

    void ComputeCore::throwIfNoOpenGL() const
    {
        if (m_capabilities == RequiredCapabilities::ComputeOnly)
        {
            throw std::runtime_error("Operation requires OpenGL which is not available");
        }
    }

    bool ComputeCore::requiresNanoVdbLocked() const
    {
        if (!m_primitives)
        {
            return false;
        }

        auto const & metadataBuffer = m_primitives->primitives.getData();
        return std::any_of(std::begin(metadataBuffer),
                           std::end(metadataBuffer),
                           [](auto const & metadata)
                           {
                               return (metadata.primitiveType == SDF_VDB) ||
                                      (metadata.primitiveType == SDF_VDB_FACE_INDICES);
                           });
    }

    bool ComputeCore::isVdbRequired() const
    {
        ProfileFunction std::lock_guard<std::recursive_mutex> lock(m_computeMutex);
        return requiresNanoVdbLocked();
    }

    [[nodiscard]] bool ComputeCore::isAnyCompilationInProgress() const
    { return m_programs->isAnyCompilationInProgress(); }

    [[nodiscard]] bool ComputeCore::isAnyCompilationInProgressNonBlocking() const noexcept
    { return m_programs->isAnyCompilationInProgressNonBlocking(); }

    bool ComputeCore::ensureSlicerProgramReady()
    {
        ProfileFunction;

        try
        {
            std::lock_guard<std::recursive_mutex> lock(m_computeMutex);
            m_programs->setVdbRequired(requiresNanoVdbLocked());
            return m_programs->ensureSlicerProgramCompiled();
        }
        catch (std::exception const & e)
        {
            logMsg(std::string("Could not prepare slicer program: ") + e.what());
            return false;
        }
    }

    bool ComputeCore::updateBBox()
    { return updateBoundingBoxFast(); }

    void ComputeCore::updateBBoxOrThrow()
    {
        ProfileFunction if (!updateBBox())
        { throw std::runtime_error("Bounding box computation failed"); }
    }

    std::uint64_t ComputeCore::beginOptimizedSourceGeneration()
    { return m_optimizedSourceGenerationEpoch.fetch_add(1u, std::memory_order_acq_rel) + 1u; }

    bool ComputeCore::isOptimizedSourceGenerationCurrent(std::uint64_t const generation) const
    { return m_optimizedSourceGenerationEpoch.load(std::memory_order_acquire) == generation; }

    void ComputeCore::startOptimizedSourceGeneration(nodes::SharedAssembly assembly,
                                                     ParameterSignature parameterSignature,
                                                     std::uint64_t const generation)
    {
        if (!assembly)
        {
            return;
        }

        logMsg(fmt::format("Starting optimized source generation job {}", generation));

        auto job = std::async(std::launch::async,
                              [assembly = std::move(assembly),
                               parameterSignature = std::move(parameterSignature),
                               generation]() mutable
                              {
                                  OptimizedSourceGenerationResult result;
                                  result.generation = generation;
                                  result.parameterSignature = std::move(parameterSignature);

                                  try
                                  {
                                      std::stringstream optimizedKernelStream;
                                      nodes::ToOclVisitor visitor;
                                      assembly->visitNodes(visitor);
                                      visitor.write(optimizedKernelStream);
                                      auto const translucency =
                                        nodes::createTranslucencyKernelSource(*assembly);
                                      auto source = optimizedKernelStream.str();
                                      source += translucency.source;
                                      result.source = std::move(source);
                                      result.translucencyActive = translucency.active;
                                  }
                                  catch (std::exception const & e)
                                  {
                                      result.errorMessage = e.what();
                                  }
                                  catch (...)
                                  {
                                      result.errorMessage =
                                        "Unknown error during optimized source generation";
                                  }

                                  return result;
                              });

        std::lock_guard<std::mutex> lock(m_optimizedSourceGenerationMutex);
        m_optimizedSourceGenerationJobs.emplace_back(std::move(job));
    }

    void ComputeCore::pollOptimizedSourceGeneration()
    {
        std::vector<OptimizedSourceGenerationResult> completedResults;
        {
            std::lock_guard<std::mutex> lock(m_optimizedSourceGenerationMutex);
            auto jobIt = m_optimizedSourceGenerationJobs.begin();
            while (jobIt != m_optimizedSourceGenerationJobs.end())
            {
                if (jobIt->wait_for(std::chrono::seconds(0)) == std::future_status::ready)
                {
                    completedResults.emplace_back(jobIt->get());
                    jobIt = m_optimizedSourceGenerationJobs.erase(jobIt);
                    continue;
                }
                ++jobIt;
            }
        }

        for (auto & result : completedResults)
        {
            if (!isOptimizedSourceGenerationCurrent(result.generation))
            {
                logMsg(fmt::format("Discarding stale optimized source generation job {}",
                                   result.generation));
                continue;
            }

            if (!result.errorMessage.empty())
            {
                logMsg(fmt::format("Optimized source generation failed: {}", result.errorMessage));
                continue;
            }

            if (result.source.empty())
            {
                logMsg("Optimized source generation produced an empty source");
                continue;
            }

            logMsg(fmt::format("Optimized source generation job {} finished: {} bytes",
                               result.generation,
                               result.source.size()));
            setTranslucencyAvailability(result.translucencyActive);
            m_programs->setOptimizedModelSource(std::move(result.source), true, true);
            m_programs->setCompiledParameterSignature(std::move(result.parameterSignature));
        }
    }

    void ComputeCore::setTranslucencyAvailability(bool const active)
    {
        m_translucencyActive.store(active, std::memory_order_release);
        m_resources->setTranslucencyEntryPointActive(active);
    }

    void ComputeCore::applyTranslucencyAvailability(RenderingSettings & settings) const
    {
        if (m_translucencyActive.load(std::memory_order_acquire))
        {
            return;
        }
        settings.flags &= ~RF_ENABLE_TRANSLUCENCY;
    }

    void ComputeCore::refreshProgram(nodes::SharedAssembly assembly)
    {
        ProfileFunction;

        if (!assembly)
        {
            return;
        }

        if (!assembly->assemblyModel())
        {
            return;
        }

        if (assembly->assemblyModel()->getSize() == 0u)
        {
            return;
        }

        auto const optimizedSourceGeneration = beginOptimizedSourceGeneration();
        // The signature is captured before optimization so it stays comparable with the
        // editable assembly used by the parameter-update fast path.
        auto const parameterSignature = ParameterSignature::compute(*assembly);

        // Share the WGSL path's cleanup passes: CSE/DCE shrink the generated OpenCL source
        // and the driver work that follows.
        for (auto & [resourceId, model] : assembly->getFunctions())
        {
            (void) resourceId;
            if (model)
            {
                (void) nodes::GraphOptimizer::optimize(*model);
            }
        }

        m_boundingBox.reset();
        invalidatePreCompSdf("refreshProgram");
        auto commandStreamKernel = std::optional<std::string>{};
        auto optimizedKernel = std::optional<std::string>{};
        auto translucencyKernel = std::optional<nodes::TranslucencyKernelSource>{};
        bool const generateOptimizedSourceAsync =
          m_codeGenerator == CodeGenerator::Automatic &&
          m_programs->isOptimizedRenderCompilationDeferred();

        if (m_codeGenerator == CodeGenerator::CommandStream ||
            m_codeGenerator == CodeGenerator::Automatic)
        {
            std::stringstream modelKernel;
            getResourceContext()->getCommandBuffer().clear();

            nodes::ToCommandStreamVisitor toCommandStreamVisitor(
              &getResourceContext()->getCommandBuffer(), assembly.get());
            try
            {
                assembly->visitAssemblyNodes(toCommandStreamVisitor);
                toCommandStreamVisitor.write(modelKernel);
            }
            catch (const std::exception & e)
            {
                logMsg(e.what());
                return;
            }

            getResourceContext()->getCommandBuffer().write();

            // Command-stream evaluation cannot express the translucency channel, so the preview
            // source gets the stub entry point the static render kernels always call.
            commandStreamKernel = modelKernel.str() + nodes::createOpaqueTranslucencyKernelSource();
        }

        if (m_codeGenerator == CodeGenerator::Code ||
            (m_codeGenerator == CodeGenerator::Automatic && !generateOptimizedSourceAsync))
        {
            std::stringstream optimizedKernelStream;
            nodes::ToOclVisitor visitor;
            assembly->visitNodes(visitor);
            visitor.write(optimizedKernelStream);

            optimizedKernel = optimizedKernelStream.str();
            translucencyKernel = nodes::createTranslucencyKernelSource(*assembly);
        }

        if (m_codeGenerator == CodeGenerator::Automatic)
        {
            if (!commandStreamKernel.has_value())
            {
                logMsg("Automatic code generation failed to create a command-stream render source");
                return;
            }

            if (generateOptimizedSourceAsync)
            {
                m_programs->setPreviewModelSource(*commandStreamKernel);
                m_programs->setCompiledParameterSignature(parameterSignature);
                logMsg(
                  fmt::format("Captured parameter signature: {}", parameterSignature.toString()));
                logMsg(fmt::format("Published command-stream preview source: {} bytes; optimized "
                                   "source generation deferred",
                                   commandStreamKernel->size()));
                startOptimizedSourceGeneration(
                  assembly, parameterSignature, optimizedSourceGeneration);
                // Only the command-stream preview source is published so far, and it cannot
                // express the channel; the async job publishes the real availability.
                setTranslucencyAvailability(false);
                return;
            }

            if (!optimizedKernel.has_value())
            {
                logMsg("Automatic code generation failed to create both render sources");
                return;
            }
            m_programs->setModelSources(*optimizedKernel + translucencyKernel->source,
                                        *commandStreamKernel,
                                        true);
        }
        else if (m_codeGenerator == CodeGenerator::CommandStream)
        {
            if (!commandStreamKernel.has_value())
            {
                logMsg("Command-stream code generation failed to create a render source");
                return;
            }
            m_programs->setModelSources(*commandStreamKernel, *commandStreamKernel, false);
        }
        else if (m_codeGenerator == CodeGenerator::Code)
        {
            if (!optimizedKernel.has_value())
            {
                logMsg("Optimized code generation failed to create a render source");
                return;
            }
            m_programs->setModelSource(*optimizedKernel + translucencyKernel->source);
        }

        // Capture parameter signature after code generation for fast-path validation
        m_programs->setCompiledParameterSignature(parameterSignature);
        logMsg(fmt::format("Captured parameter signature: {}", parameterSignature.toString()));
        if (translucencyKernel.has_value())
        {
            setTranslucencyAvailability(translucencyKernel->active);
            logMsg(fmt::format("Translucency entry point {}",
                               translucencyKernel->active ? "generated" : "inactive (opaque model)"));
        }
        else
        {
            // Command-stream evaluation cannot express the channel, so nothing is translucent.
            setTranslucencyAvailability(false);
        }
    }

    void ComputeCore::setPreviewOnlyAssembly(nodes::SharedAssembly assembly)
    {
        ProfileFunction;

        m_boundingBox.reset();
        invalidatePreCompSdf("setPreviewOnlyAssembly");

        if (!assembly || !assembly->assemblyModel() || assembly->assemblyModel()->getSize() == 0u)
        {
            m_programs->setRenderOnlyModelSource(std::nullopt);
            m_programs->recompileIfRequired();
            return;
        }

        for (auto & [resourceId, model] : assembly->getFunctions())
        {
            (void) resourceId;
            if (model)
            {
                (void) nodes::GraphOptimizer::optimize(*model);
            }
        }

        std::stringstream optimizedKernelStream;
        nodes::ToOclVisitor visitor;
        assembly->visitNodes(visitor);
        visitor.write(optimizedKernelStream);
        auto const translucencyKernel = nodes::createTranslucencyKernelSource(*assembly);

        m_programs->setRenderOnlyModelSource(optimizedKernelStream.str() +
                                             translucencyKernel.source);
        m_programs->recompileIfRequired();
    }

    void ComputeCore::tryRefreshProgramProtected(nodes::SharedAssembly assembly)
    {
        std::lock_guard<std::recursive_mutex> lock(m_computeMutex);
        refreshProgram(assembly);
    }

    [[nodiscard]] bool ComputeCore::isRenderProgramReady() const
    {
        auto renderProgram = getBestRenderProgram();
        if (!renderProgram)
        {
            return false;
        }
        return renderProgram->isValid() && !renderProgram->isCompilationInProgress();
    }

    std::optional<bool> ComputeCore::tryIsRenderProgramReady() const
    { return m_programs->tryIsBestRenderProgramReady(); }

    [[nodiscard]] bool ComputeCore::isRendererReady() const
    {
        if (!m_meshResourceState)
        {
            return false;
        }
        if (!m_meshResourceState->isModelUpToDate())
        {
            return false;
        }
        return isRenderProgramReady();
    }

    void ComputeCore::compileSlicerProgramBlocking()
    {
        ProfileFunction std::lock_guard<std::recursive_mutex> lock(m_computeMutex);
        m_programs->setVdbRequired(requiresNanoVdbLocked());
        m_programs->recompileBlockingNoLock();

        updateBBox();
    }

    void ComputeCore::logMsg(std::string msg) const
    {
        if (m_eventLogger)
        {
            getLogger().addEvent({std::move(msg), events::Severity::Info});
        }
    }

    void ComputeCore::computeVertexNormals(Mesh & mesh) const
    {
        ProfileFunction std::lock_guard<std::recursive_mutex> lock(m_computeMutex);
        mesh.write();
        m_programs->getSlicerProgram()->calculateNormals(*m_primitives, mesh);
        mesh.read();
    }

    events::Logger & ComputeCore::getLogger() const
    {
        if (!m_eventLogger)
        {
            throw std::runtime_error("logger is missing");
        }
        return *m_eventLogger;
    }

    std::string ComputeCore::getProgramStateSummary() const
    { return m_programs->getDebugStateSummary(); }

    cl_int2 ComputeCore::determineBufferSize(float2 pixelSize_mm) const
    {
        auto const rect = m_resources->getClippingArea();

        auto const w = rect.z - rect.x;
        auto const h = rect.w - rect.y;
        return {{static_cast<int>(ceil(w / pixelSize_mm.x)), //
                 static_cast<int>(ceil(h / pixelSize_mm.y))}};
    }

    void ComputeCore::reinitIfNecssary()
    {
        ProfileFunction

          std::lock_guard<std::recursive_mutex>
            lock(m_computeMutex);
        if (m_ComputeContext->isValid())
        {
            return;
        }
        m_eventLogger->addEvent({"Reinitializing compute context"});

        reset();
        init();
    }

    [[nodiscard]] int ComputeCore::layerNumber() const
    {
        if (layerThickness_mm < std::numeric_limits<double>::epsilon())
        {
            throw std::runtime_error("Layer thickness cannot be zero or negative");
        }
        return static_cast<int>(
          std::round(static_cast<double>(m_sliceHeight_mm) / layerThickness_mm));
    }

    bool ComputeCore::precomputeSdfForWholeBuildPlatform()
    {
        ProfileFunction

          logMsg("ComputeCore::precomputeSdfForWholeBuildPlatform: begin");

        if (!m_programs->getSlicerState().isModelUpToDate())
        {
            recompileIfRequired();
            logMsg(fmt::format(
              "ComputeCore::precomputeSdfForWholeBuildPlatform: post-recompile state {}",
              m_programs->getDebugStateSummary()));
            return false;
        }

        if (!m_programs->getSlicerProgram()->isValid())
        {
            logMsg("ComputeCore::precomputeSdfForWholeBuildPlatform: slicer program invalid");
            return false;
        }

        if (m_precompSdfIsValid.load(std::memory_order_acquire))
        {
            logMsg("ComputeCore::precomputeSdfForWholeBuildPlatform: SDF already valid");
            return true;
        }
        updateBBox();

        if (!m_boundingBox.has_value())
        {
            logMsg("ComputeCore::precomputeSdfForWholeBuildPlatform: no bounding box available");
            return false;
        }

        std::lock_guard<std::recursive_mutex> lock(m_computeMutex);

        auto const margin = 10.f;
        auto prevCompSdfBBox = m_boundingBox.value_or(
          BoundingBox{float4{0.f, 0.f, 0.f, 0.f}, float4{400.f, 400.f, 400.f, 0.f}});
        prevCompSdfBBox.min.x -= margin;
        prevCompSdfBBox.min.y -= margin;
        prevCompSdfBBox.min.z -= margin;

        prevCompSdfBBox.max.x += margin;
        prevCompSdfBBox.max.y += margin;
        prevCompSdfBBox.max.z += margin;

        m_resources->allocatePreComputedSdf(m_preCompSdfSize, m_preCompSdfSize, m_preCompSdfSize);
        m_resources->setPreCompSdfBBox(prevCompSdfBBox);
        m_programs->getSlicerProgram()->precomputeSdf(*m_primitives, prevCompSdfBBox);
        m_precompSdfIsValid.store(true, std::memory_order_release);
        logMsg("ComputeCore::precomputeSdfForWholeBuildPlatform: completed successfully");
        return true;
    }

    void ComputeCore::precomputeSdfForBBox(const BoundingBox & boundingBox)
    {
        ProfileFunction

          std::lock_guard<std::recursive_mutex>
            lock(m_computeMutex);

        m_resources->allocatePreComputedSdf(m_preCompSdfSize, m_preCompSdfSize, m_preCompSdfSize);
        m_resources->setPreCompSdfBBox(boundingBox);
        m_programs->getSlicerProgram()->precomputeSdf(*m_primitives, boundingBox);
    }

    cl::Event ComputeCore::precomputeSdfAsync(cl::CommandQueue const & queue)
    {
        ProfileFunction;

        m_sdfComputationInProgress.store(true);

        // No mutex lock for async operation - caller must ensure thread safety
        // Validate preconditions
        if (!m_programs->getSlicerState().isModelUpToDate())
        {
            logMsg(
              "ComputeCore::precomputeSdfAsync: model not up to date, requesting recompilation");
            recompileIfRequired();

            if (!m_programs->getSlicerState().isModelUpToDate())
            {
                logMsg("ComputeCore::precomputeSdfAsync: model still not up to date after "
                       "recompilation");
                m_sdfComputationInProgress.store(false);
                return cl::Event{};
            }
            else
            {
                logMsg(
                  "ComputeCore::precomputeSdfAsync: model marked up to date after recompilation");
            }
        }

        if (!m_programs->getSlicerProgram()->isValid())
        {
            logMsg(
              "ComputeCore::precomputeSdfAsync: slicer program invalid, requesting recompilation");
            recompileIfRequired();

            if (!m_programs->getSlicerProgram()->isValid())
            {
                logMsg("ComputeCore::precomputeSdfAsync: slicer program remained invalid");
                m_sdfComputationInProgress.store(false);
                return cl::Event{};
            }
            else
            {
                logMsg("ComputeCore::precomputeSdfAsync: slicer program became valid after "
                       "recompilation");
            }
        }

        if (m_precompSdfIsValid.load(std::memory_order_acquire))
        {
            logMsg("ComputeCore::precomputeSdfAsync: SDF already valid, skipping");
            m_sdfComputationInProgress.store(false);
            return cl::Event{};
        }

        // Update bounding box (fast operation, synchronous)
        if (!updateBBox())
        {
            logMsg("ComputeCore::precomputeSdfAsync: updateBBox failed");
            m_sdfComputationInProgress.store(false);
            return cl::Event{};
        }

        if (!m_boundingBox.has_value())
        {
            logMsg("ComputeCore::precomputeSdfAsync: no bounding box available, skipping");
            m_sdfComputationInProgress.store(false);
            return cl::Event{};
        }

        auto const & bbox = m_boundingBox.value();
        logMsg(fmt::format("ComputeCore::precomputeSdfAsync: using bbox min=({:.3f},{:.3f},{:.3f}) "
                           "max=({:.3f},{:.3f},{:.3f})",
                           bbox.min.x,
                           bbox.min.y,
                           bbox.min.z,
                           bbox.max.x,
                           bbox.max.y,
                           bbox.max.z));

        // Expand bounding box with margin
        // When bbox is stale (parameter changed but not yet recomputed), use a larger
        // proportional margin to provide headroom for parameter-induced geometry changes
        auto sdfBBox = m_boundingBox.value();
        float margin = 10.f;
        if (m_boundingBoxStale.load(std::memory_order_acquire))
        {
            auto const dx = bbox.max.x - bbox.min.x;
            auto const dy = bbox.max.y - bbox.min.y;
            auto const dz = bbox.max.z - bbox.min.z;
            auto const diagonal = std::sqrt(dx * dx + dy * dy + dz * dz);
            margin = std::max(20.f, 0.15f * diagonal);
        }
        sdfBBox.min.x -= margin;
        sdfBBox.min.y -= margin;
        sdfBBox.min.z -= margin;
        sdfBBox.max.x += margin;
        sdfBBox.max.y += margin;
        sdfBBox.max.z += margin;

        // Allocate SDF buffer
        m_resources->allocatePreComputedSdf(m_preCompSdfSize, m_preCompSdfSize, m_preCompSdfSize);
        m_resources->setPreCompSdfBBox(sdfBBox);

        logMsg(fmt::format("ComputeCore::precomputeSdfAsync: launching kernel with bbox "
                           "min=({:.3f},{:.3f},{:.3f}) max=({:.3f},{:.3f},{:.3f}) size={}",
                           sdfBBox.min.x,
                           sdfBBox.min.y,
                           sdfBBox.min.z,
                           sdfBBox.max.x,
                           sdfBBox.max.y,
                           sdfBBox.max.z,
                           m_preCompSdfSize));

        // Launch async SDF kernel
        cl::Event sdfEvent =
          m_programs->getSlicerProgram()->precomputeSdfAsync(*m_primitives, sdfBBox, queue);

        if (sdfEvent())
        {
            logMsg("ComputeCore::precomputeSdfAsync: SDF kernel enqueued successfully");
            // Note: m_precompSdfIsValid will be set by caller after event.wait()
        }
        else
        {
            logMsg("ComputeCore::precomputeSdfAsync: failed to enqueue SDF kernel");
        }

        return sdfEvent;
    }

    bool ComputeCore::prepareImageRendering()
    {
        ProfileFunction

          std::lock_guard<std::recursive_mutex>
            lock(m_computeMutex);

        try
        {
            // Caveman logs for headless diagnostics
            try
            {
                std::stringstream ss;
                ss << "ComputeCore.prepareThumbnailGeneration: begin"
                   << " glInterop=" << (m_capabilities == RequiredCapabilities::OpenGLInterop)
                   << " precompValid="
                   << (m_precompSdfIsValid.load(std::memory_order_acquire) ? 1 : 0)
                   << " renderProgValid="
                   << (m_programs->getBestRenderProgram() &&
                       !m_programs->getBestRenderProgram()->isCompilationInProgress())
                   << " slicerValid="
                   << (m_programs->getSlicerProgram() && m_programs->getSlicerProgram()->isValid());
                logMsg(ss.str());
            }
            catch (...)
            {
            }
            // Ensure model is compiled and up to date
            if (!m_programs->getSlicerState().isModelUpToDate())
            {
                // Add explicit debug about model source and states
                try
                {
                    logMsg(std::string(
                             "prepareThumbnailGeneration: slicer not up to date; hasModelSource=") +
                           (m_programs->hasModelSource() ? "1" : "0"));
                    logMsg("prepareThumbnailGeneration: before recompile: " +
                           m_programs->getDebugStateSummary());
                }
                catch (...)
                {
                }

                recompileIfRequired();

                // Check again after recompilation
                if (!m_programs->getSlicerState().isModelUpToDate())
                {
                    // Try a blocking compile as a last resort in headless mode
                    try
                    {
                        logMsg("prepareThumbnailGeneration: retry with blocking compile");
                    }
                    catch (...)
                    {
                    }
                    m_programs->setVdbRequired(requiresNanoVdbLocked());
                    m_programs->recompileBlockingNoLock();
                    if (!m_programs->getSlicerState().isModelUpToDate())
                    {
                        logMsg("Model compilation failed during thumbnail preparation (blocking)");
                        return false;
                    }
                }
                try
                {
                    logMsg("prepareThumbnailGeneration: after compile: " +
                           m_programs->getDebugStateSummary());
                }
                catch (...)
                {
                }
            }

            // Ensure SDF is precomputed
            if (!precomputeSdfForWholeBuildPlatform())
            {
                logMsg("SDF precomputation failed during thumbnail preparation");
                return false;
            }

            // Ensure bounding box is valid
            updateBBox();
            if (!m_boundingBox.has_value())
            {
                logMsg("Bounding box computation failed during thumbnail preparation");
                return false;
            }

            auto const & bb = m_boundingBox.value();
            if (std::isnan(bb.min.x) || std::isnan(bb.min.y) || std::isnan(bb.min.z) ||
                std::isnan(bb.max.x) || std::isnan(bb.max.y) || std::isnan(bb.max.z))
            {
                logMsg("Bounding box contains invalid values during thumbnail preparation");
                return false;
            }

            try
            {
                std::stringstream ss2;
                ss2 << "ComputeCore.prepareThumbnailGeneration: OK bbox min(" << bb.min.x << ","
                    << bb.min.y << "," << bb.min.z << ") max(" << bb.max.x << "," << bb.max.y << ","
                    << bb.max.z << ")";
                logMsg(ss2.str());
            }
            catch (...)
            {
            }

            logMsg("Thumbnail generation preparation completed successfully");
            return true;
        }
        catch (std::exception const & e)
        {
            logMsg("Exception during thumbnail preparation: " + std::string(e.what()));
            return false;
        }
    }

    SharedGLImageBuffer ComputeCore::getResultImage() const
    { return m_resultImage.load(std::memory_order_acquire); }

    SharedGLImageBuffer ComputeCore::getLowResPreviewImage() const
    { return m_lowResPreviewImage.load(std::memory_order_acquire); }

    SharedContourExtractor ComputeCore::getContour() const
    {
        // Preserve the existing synchronous getter behavior for CLI/API callers, but never take
        // m_computeMutex here. The slice worker may need that mutex while loading or compiling a
        // model, and the UI polls getContour() from the render loop.
        {
            std::lock_guard<std::mutex> lockSliceFuture(m_sliceFutureMutex);
            if (m_sliceFuture.valid())
            {
                m_sliceFuture.get();
            }
        }

        return m_contour;
    }

    cl_float ComputeCore::getSliceHeight() const
    { return m_sliceHeight_mm; }

    void ComputeCore::setSliceHeight(cl_float z_mm)
    {
        m_resources->getRenderingSettings().z_mm = z_mm;

        m_sliceHeight_mm = z_mm;
    }
    SharedSlicerProgram ComputeCore::getSlicerProgram() const
    {
        return std::shared_ptr<SlicerProgram>(m_programs->getSlicerProgram(),
                                              [](SlicerProgram *) {}); // Non-owning shared_ptr
    }
    SharedRenderProgram ComputeCore::getBestRenderProgram() const
    {
        return std::shared_ptr<RenderProgram>(m_programs->getBestRenderProgram(),
                                              [](RenderProgram *) {}); // Non-owning shared_ptr
    }

    std::optional<SharedRenderProgram> ComputeCore::tryGetBestRenderProgram() const
    {
        auto renderProgram = m_programs->tryGetBestRenderProgram();
        if (!renderProgram.has_value() || *renderProgram == nullptr)
        {
            return std::nullopt;
        }
        return SharedRenderProgram(*renderProgram, [](RenderProgram *) {});
    }

    RenderBackend ComputeCore::getSelectedRenderBackend() const
    { return m_programs->getSelectedRenderBackend(); }

    std::optional<RenderBackend> ComputeCore::tryGetSelectedRenderBackend() const
    { return m_programs->tryGetSelectedRenderBackend(); }

    SharedRenderProgram ComputeCore::getPreviewRenderProgram() const
    {
        return std::shared_ptr<RenderProgram>(m_programs->getPreviewRenderProgram(),
                                              [](RenderProgram *) {}); // Non-owning shared_ptr
    }
    SharedRenderProgram ComputeCore::getOptimzedRenderProgram() const
    {
        return std::shared_ptr<RenderProgram>(m_programs->getOptimizedRenderProgram(),
                                              [](RenderProgram *) {}); // Non-owning shared_ptr
    }

    bool ComputeCore::setScreenResolution(size_t width, size_t height)
    {
        ProfileFunction auto const currentImage = m_resultImage.load(std::memory_order_acquire);
        if (currentImage && (width == currentImage->getWidth()) &&
            (height == currentImage->getHeight()))
        {
            return false;
        }
        if (!m_computeMutex.try_lock())
        {
            return false;
        }
        std::lock_guard<std::recursive_mutex> lock(m_computeMutex, std::adopt_lock);

        auto const latestImage = m_resultImage.load(std::memory_order_acquire);
        if (latestImage && (width == latestImage->getWidth()) &&
            (height == latestImage->getHeight()))
        {
            return false;
        }

        auto resultImage = std::make_shared<GLImageBuffer>(*m_ComputeContext, width, height);
        resultImage->allocateOnDevice();
        m_resultImage.store(resultImage, std::memory_order_release);
        return true;
    }

    bool ComputeCore::setLowResPreviewResolution(size_t width, size_t height)
    {
        auto const currentImage = m_lowResPreviewImage.load(std::memory_order_acquire);
        if (currentImage && (width == currentImage->getWidth()) &&
            (height == currentImage->getHeight()))
        {
            return false;
        }
        if (!m_computeMutex.try_lock())
        {
            return false;
        }
        std::lock_guard<std::recursive_mutex> lock(m_computeMutex, std::adopt_lock);

        auto const latestImage = m_lowResPreviewImage.load(std::memory_order_acquire);
        if (!latestImage)
        {
            return false;
        }
        if ((width == latestImage->getWidth()) && (height == latestImage->getHeight()))
        {
            return false;
        }

        if (width <= latestImage->getCapacityWidth() && height <= latestImage->getCapacityHeight())
        {
            latestImage->setWidth(width);
            latestImage->setHeight(height);
            return true;
        }

        auto const capacityWidth = std::max(width, latestImage->getCapacityWidth());
        auto const capacityHeight = std::max(height, latestImage->getCapacityHeight());
        auto lowResPreviewImage =
          std::make_shared<GLImageBuffer>(*m_ComputeContext, capacityWidth, capacityHeight);
        lowResPreviewImage->allocateOnDevice();
        lowResPreviewImage->setWidth(width);
        lowResPreviewImage->setHeight(height);
        m_lowResPreviewImage.store(lowResPreviewImage, std::memory_order_release);
        return true;
    }

    std::pair<size_t, size_t> ComputeCore::getLowResPreviewResolution() const
    {
        auto const image = m_lowResPreviewImage.load(std::memory_order_acquire);
        if (!image)
        {
            return {0u, 0u};
        }
        return {image->getWidth(), image->getHeight()};
    }

    SharedPrimitives ComputeCore::getPrimitives() const
    { return m_primitives; }

    SharedResources ComputeCore::getResourceContext() const
    { return m_resources; }

    void ComputeCore::renderResultImageInterOp(DistanceMap & sourceImage,
                                               GLImageBuffer & targetImage) const
    {
        ProfileFunction std::lock_guard<std::recursive_mutex> lock(m_computeMutex);

        throwIfNoOpenGL();
        cl_int err = 0;
        CL_ERROR(m_ComputeContext->GetQueue().finish());
        CL_ERROR(err);
        std::vector<cl::Memory> memObjects;
        memObjects.clear();
        memObjects.push_back(targetImage.getBuffer());
        cl::Event events;

        err = m_ComputeContext->GetQueue().enqueueAcquireGLObjects(&memObjects, nullptr, &events);
        CL_ERROR(err);
        CL_ERROR(events.wait());

        renderResultImageReadPixel(sourceImage, targetImage);

        CL_ERROR(err);
        err = m_ComputeContext->GetQueue().enqueueReleaseGLObjects(&memObjects);
        CL_ERROR(err);
        CL_ERROR(events.wait());

        CL_ERROR(m_ComputeContext->GetQueue().finish());
        CL_ERROR(err);
    }

    void ComputeCore::renderResultImageReadPixel(DistanceMap & sourceImage,
                                                 GLImageBuffer & targetImage) const
    {
        ProfileFunction

          std::lock_guard<std::recursive_mutex>
            lock(m_computeMutex);
        throwIfNoOpenGL();
        m_programs->getSlicerProgram()->renderResultImageReadPixel(sourceImage, targetImage);
    }

    void ComputeCore::renderImage(DistanceMap & sourceImage) const
    {
        ProfileFunction LOG_LOCATION

          std::lock_guard<std::recursive_mutex>
            lock(m_computeMutex);
        throwIfNoOpenGL();
        glFinish();

        auto resultImage = m_resultImage.load(std::memory_order_acquire);
        if (!resultImage)
        {
            return;
        }

        if (resultImage->getWidth() != sourceImage.getWidth() ||
            resultImage->getHeight() != sourceImage.getHeight())
        {
            // Allocate a fresh CL/GL image and publish it atomically so async
            // render jobs holding the previous shared_ptr can finish safely.
            resultImage = std::make_shared<GLImageBuffer>(
              *m_ComputeContext, sourceImage.getWidth(), sourceImage.getHeight());
            resultImage->allocateOnDevice();
            m_resultImage.store(resultImage, std::memory_order_release);
        }

        if (m_ComputeContext->outputMethod() == OutputMethod::interop)
        {
            this->renderResultImageInterOp(sourceImage, *resultImage);
        }
        if (m_ComputeContext->outputMethod() == OutputMethod::readpixel)
        {
            this->renderResultImageReadPixel(sourceImage, *resultImage);
        }
        LOG_LOCATION
    }

    bool ComputeCore::renderScene(size_t startLine, size_t endLine)
    {
        ProfileFunction

          if (!m_computeMutex.try_lock())
        { return false; }
        std::lock_guard<std::recursive_mutex> lock(m_computeMutex, std::adopt_lock);
        throwIfNoOpenGL();
        recompileIfRequired();

        // Use the non-blocking variant: getBestRenderProgram() would block on
        // ProgramManager::m_modelSourceMutex while a background compile/model-source
        // swap holds it, stalling the UI frame. Keep the previous frame instead.
        auto renderProgram = tryGetBestRenderProgram();
        if (!renderProgram.has_value())
        {
            return false;
        }

        if ((*renderProgram)->isCompilationInProgress())
        {
            LOG_LOCATION
            return false;
        }

        glFinish();
        auto resultImage = m_resultImage.load(std::memory_order_acquire);
        if (!resultImage)
        {
            return false;
        }

        auto inputs = m_resources->createRenderSessionInputs(m_resources->getRenderingSettings());
        inputs.settings.approximation = AM_HYBRID;
        inputs.settings.z_mm = m_sliceHeight_mm;
        inputs.settings.time_s = m_resources->getTime_s();
        m_lastUsedApproximation = AM_HYBRID;
        m_lastUsedHQApproximation = AM_HYBRID;
        applyTranslucencyAvailability(inputs.settings);
        (*renderProgram)
          ->renderScene(m_ComputeContext->GetQueue(),
                        *m_primitives,
                        *resultImage,
                        std::move(inputs),
                        startLine,
                        endLine);

        resultImage->invalidateContent();

        // Bind to update GL texture with new rendering
        resultImage->bind();
        resultImage->unbind();

        LOG_LOCATION
        return true;
    }

    bool ComputeCore::renderSceneComputeOnly(cl::CommandQueue const & commandQueue,
                                             size_t startLine,
                                             size_t endLine,
                                             ImageRGBA & targetImage,
                                             cl::Event * completionEvent)
    {
        ProfileFunction

          // This method is designed to be called from worker threads
          // It does NOT require GL context and does NOT call GL functions

          if (!m_computeMutex.try_lock())
        { return false; }
        std::lock_guard<std::recursive_mutex> lock(m_computeMutex, std::adopt_lock);

        // Don't call throwIfNoOpenGL() - we don't need GL for pure compute!
        recompileIfRequired();

        auto renderProgram = tryGetBestRenderProgram();
        if (!renderProgram.has_value())
        {
            return false;
        }

        if ((*renderProgram)->isCompilationInProgress())
        {
            LOG_LOCATION
            return false;
        }

        auto inputs = m_resources->createRenderSessionInputs(m_resources->getRenderingSettings());
        inputs.settings.approximation = AM_HYBRID;
        inputs.settings.z_mm = m_sliceHeight_mm;
        inputs.settings.time_s = m_resources->getTime_s();
        m_lastUsedApproximation = AM_HYBRID;
        m_lastUsedHQApproximation = AM_HYBRID;
        applyTranslucencyAvailability(inputs.settings);

        // Render directly to the target CL image buffer (no GL involved)
        cl::Event const renderEvent =
          (*renderProgram)
            ->renderSceneAsync(
              commandQueue, *m_primitives, targetImage, std::move(inputs), startLine, endLine);

        if (completionEvent != nullptr)
        {
            *completionEvent = renderEvent;
        }

        if (renderEvent())
        {
            commandQueue.flush();
            LOG_LOCATION
            return true;
        }

        LOG_LOCATION
        return false;
    }

    bool ComputeCore::renderSceneComputeOnlyWithSettings(cl::CommandQueue const & commandQueue,
                                                         size_t startLine,
                                                         size_t endLine,
                                                         ImageRGBA & targetImage,
                                                         RenderingSettings settings,
                                                         cl::Event * completionEvent)
    {
        ProfileFunction

          if (!m_computeMutex.try_lock())
        { return false; }
        std::lock_guard<std::recursive_mutex> lock(m_computeMutex, std::adopt_lock);

        recompileIfRequired();

        auto renderProgram = tryGetBestRenderProgram();
        if (!renderProgram.has_value())
        {
            return false;
        }

        if ((*renderProgram)->isCompilationInProgress())
        {
            LOG_LOCATION
            return false;
        }

        m_lastUsedApproximation = settings.approximation;
        m_lastUsedHQApproximation = settings.approximation;
        m_lastUsedPreviewApproximation = settings.approximation;

        auto inputs = m_resources->createRenderSessionInputs(std::move(settings));
        inputs.settings.z_mm = m_sliceHeight_mm;
        inputs.settings.time_s = m_resources->getTime_s();
        applyTranslucencyAvailability(inputs.settings);
        cl::Event const renderEvent =
          (*renderProgram)
            ->renderSceneAsync(
              commandQueue, *m_primitives, targetImage, std::move(inputs), startLine, endLine);

        if (completionEvent != nullptr)
        {
            *completionEvent = renderEvent;
        }

        if (renderEvent())
        {
            commandQueue.flush();
            LOG_LOCATION
            return true;
        }

        LOG_LOCATION
        return false;
    }

    LowResPreviewRenderStatus ComputeCore::renderLowResPreview() const
    {
        ProfileFunction

          if (!m_computeMutex.try_lock())
        { return LowResPreviewRenderStatus::Skipped; }
        std::lock_guard<std::recursive_mutex> lock(m_computeMutex, std::adopt_lock);

        // Low-res preview must stay cheap and independent of mesh complexity.
        // If the precomputed SDF is not ready yet, keep the previous image
        // instead of falling back to full model evaluation.
        if (!m_precompSdfIsValid.load(std::memory_order_acquire))
        {
            return LowResPreviewRenderStatus::Skipped;
        }

        throwIfNoOpenGL();

        // Use the non-blocking variant so a background compile holding
        // ProgramManager::m_modelSourceMutex cannot stall the UI frame.
        auto renderProgram = tryGetBestRenderProgram();
        if (!renderProgram.has_value())
        {
            return LowResPreviewRenderStatus::Skipped;
        }

        glFinish();
        auto lowResPreviewImage = m_lowResPreviewImage.load(std::memory_order_acquire);
        auto resultImage = m_resultImage.load(std::memory_order_acquire);
        if (!lowResPreviewImage || !resultImage)
        {
            return LowResPreviewRenderStatus::Failed;
        }

        auto inputs = m_resources->createRenderSessionInputs(m_resources->getRenderingSettings());
        inputs.settings.approximation = AM_ONLY_PRECOMPSDF;
        compute::selectPreviewRayMarchBudget(inputs.settings);
        inputs.settings.z_mm = m_sliceHeight_mm;
        inputs.settings.time_s = m_resources->getTime_s();
        m_lastUsedApproximation = AM_ONLY_PRECOMPSDF;
        m_lastUsedPreviewApproximation = AM_ONLY_PRECOMPSDF;

        // Disable shadows and AO for low-res preview — consistent with precomp-SDF path
        // and avoids expensive shadow rays and AO samples during interactive editing
        inputs.settings.flags |= RF_DISABLE_SHADOWS | RF_DISABLE_AO;

        (*renderProgram)
          ->renderScene(m_ComputeContext->GetQueue(),
                        *m_primitives,
                        *lowResPreviewImage,
                        std::move(inputs),
                        0,
                        lowResPreviewImage->getHeight());
        (*renderProgram)->resample(*lowResPreviewImage, *resultImage, 0, resultImage->getHeight());
        resultImage->invalidateContent();

        // Ensure GL texture is updated (especially important for readpixel mode)
        resultImage->bind();
        resultImage->unbind();
        return LowResPreviewRenderStatus::Rendered;
    }

    cl::Event ComputeCore::renderLowResPreviewAsync(cl::CommandQueue const & queue,
                                                    ImageRGBA & targetImage) const
    {
        ProfileFunction

          // Note: No mutex lock - caller is responsible for thread safety
          // Note: No glFinish() - this is async, caller handles sync via returned event

          if (!m_precompSdfIsValid.load(std::memory_order_acquire))
        { return cl::Event{}; }

        // Work with a local copy of settings to avoid mutating shared state
        // across threads (the worker thread calls this during streaming preview)
        auto settings = m_resources->getRenderingSettings();

        settings.approximation = AM_ONLY_PRECOMPSDF;
        compute::selectPreviewRayMarchBudget(settings);
        m_lastUsedApproximation = AM_ONLY_PRECOMPSDF;
        m_lastUsedPreviewApproximation = AM_ONLY_PRECOMPSDF;

        // Disable shadows and AO for low-res preview — consistent with precomp-SDF path
        settings.flags |= RF_DISABLE_SHADOWS | RF_DISABLE_AO;

        auto inputs = m_resources->createRenderSessionInputs(std::move(settings));
        inputs.settings.z_mm = m_sliceHeight_mm;
        inputs.settings.time_s = m_resources->getTime_s();
        cl::Event renderEvent = getBestRenderProgram()->renderSceneAsync(
          queue, *m_primitives, targetImage, std::move(inputs), 0, targetImage.getHeight());

        // Flush to ensure commands are submitted to the GPU before returning
        // This is important for proper event completion signaling
        queue.flush();

        return renderEvent;
    }

    cl::Event
    ComputeCore::renderLowResPreviewWithDistanceOutputAsync(cl::CommandQueue const & queue,
                                                            ImageRGBA & targetImage) const
    {
        ProfileFunction

          // Ensure distance buffer is allocated for low-res dimensions
          auto * distanceBuffer = m_resources->getDistanceInitBuffer();
        if (!distanceBuffer)
        {
            // Buffer not allocated yet - fall back to regular preview
            return renderLowResPreviewAsync(queue, targetImage);
        }

        // Work with a local copy of settings to avoid mutating shared state
        auto settings = m_resources->getRenderingSettings();

        if (!m_precompSdfIsValid.load(std::memory_order_acquire))
        {
            return cl::Event{};
        }

        settings.approximation = AM_ONLY_PRECOMPSDF;
        compute::selectPreviewRayMarchBudget(settings);
        m_lastUsedApproximation = AM_ONLY_PRECOMPSDF;
        m_lastUsedPreviewApproximation = AM_ONLY_PRECOMPSDF;

        // Disable shadows and AO for low-res preview — consistent with precomp-SDF path
        settings.flags |= RF_DISABLE_SHADOWS | RF_DISABLE_AO;

        auto inputs = m_resources->createRenderSessionInputs(std::move(settings));
        inputs.settings.z_mm = m_sliceHeight_mm;
        inputs.settings.time_s = m_resources->getTime_s();
        cl::Event renderEvent =
          getBestRenderProgram()->renderSceneWithDistanceOutputAsync(queue,
                                                                     *m_primitives,
                                                                     targetImage,
                                                                     *distanceBuffer,
                                                                     std::move(inputs),
                                                                     0,
                                                                     targetImage.getHeight());

        queue.flush();

        return renderEvent;
    }

    bool ComputeCore::renderSceneWithDistanceInit(cl::CommandQueue const & commandQueue,
                                                  size_t startLine,
                                                  size_t endLine,
                                                  ImageRGBA & targetImage,
                                                  cl::Event * completionEvent)
    {
        ProfileFunction

          if (!m_computeMutex.try_lock())
        { return false; }
        std::lock_guard<std::recursive_mutex> lock(m_computeMutex, std::adopt_lock);

        recompileIfRequired();

        if (getBestRenderProgram()->isCompilationInProgress())
        {
            LOG_LOCATION
            return false;
        }

        auto * distanceBuffer = m_resources->getDistanceInitBuffer();
        if (!distanceBuffer || !m_distanceInitBufferValid.load(std::memory_order_acquire))
        {
            // Fall back to standard rendering if distance buffer not available
            return renderSceneComputeOnly(
              commandQueue, startLine, endLine, targetImage, completionEvent);
        }

        auto inputs = m_resources->createRenderSessionInputs(m_resources->getRenderingSettings());
        inputs.settings.approximation = AM_HYBRID;
        inputs.settings.z_mm = m_sliceHeight_mm;
        inputs.settings.time_s = m_resources->getTime_s();
        applyTranslucencyAvailability(inputs.settings);

        cl::Event const renderEvent =
          getBestRenderProgram()->renderSceneWithDistanceInitAsync(commandQueue,
                                                                   *m_primitives,
                                                                   targetImage,
                                                                   *distanceBuffer,
                                                                   std::move(inputs),
                                                                   startLine,
                                                                   endLine);

        if (completionEvent != nullptr)
        {
            *completionEvent = renderEvent;
        }

        if (renderEvent())
        {
            commandQueue.flush();
            LOG_LOCATION
            return true;
        }

        LOG_LOCATION
        return false;
    }

    bool ComputeCore::isDistanceInitBufferValid() const
    {
        return m_distanceInitBufferValid.load(std::memory_order_acquire) &&
               m_resources->getDistanceInitBuffer() != nullptr;
    }

    void ComputeCore::invalidateDistanceInitBuffer()
    { m_distanceInitBufferValid.store(false, std::memory_order_release); }

    void ComputeCore::setDistanceInitBufferValid()
    { m_distanceInitBufferValid.store(true, std::memory_order_release); }

    bool ComputeCore::renderSceneWithMetrics(cl::CommandQueue const & commandQueue,
                                             size_t startLine,
                                             size_t endLine,
                                             ImageRGBA & targetImage,
                                             cl::Event * completionEvent)
    {
        ProfileFunction;

        if (!m_computeMutex.try_lock())
        {
            return false;
        }
        std::lock_guard<std::recursive_mutex> lock(m_computeMutex, std::adopt_lock);

        if (!m_primitives)
        {
            return false;
        }

        // Ensure metrics buffer is allocated and cleared
        clearMetricsBuffer();

        // Get the metrics buffer from ResourceContext
        auto & metricsBuffer = m_resources->getMetricsBuffer();

        auto inputs = m_resources->createRenderSessionInputs(m_resources->getRenderingSettings());
        inputs.settings.approximation = AM_HYBRID;
        inputs.settings.z_mm = m_sliceHeight_mm;
        inputs.settings.time_s = m_resources->getTime_s();
        applyTranslucencyAvailability(inputs.settings);

        cl::Event const renderEvent =
          getBestRenderProgram()->renderSceneWithMetricsAsync(commandQueue,
                                                              *m_primitives,
                                                              targetImage,
                                                              metricsBuffer,
                                                              std::move(inputs),
                                                              startLine,
                                                              endLine);

        if (completionEvent != nullptr)
        {
            *completionEvent = renderEvent;
        }

        if (renderEvent())
        {
            commandQueue.flush();
            return true;
        }

        return false;
    }

    void ComputeCore::clearMetricsBuffer()
    {
        ProfileFunction;
        std::lock_guard<std::recursive_mutex> lock(m_computeMutex);

        auto & metricsBuffer = m_resources->getMetricsBuffer();
        RayMarchMetrics zeroMetrics{};
        cl_int err = m_ComputeContext->GetQueue().enqueueWriteBuffer(metricsBuffer,
                                                                     CL_TRUE, // blocking write
                                                                     0,
                                                                     sizeof(RayMarchMetrics),
                                                                     &zeroMetrics);
        CL_ERROR(err);
    }

    RayMarchMetrics ComputeCore::readMetricsBuffer() const
    {
        ProfileFunction;
        std::lock_guard<std::recursive_mutex> lock(m_computeMutex);

        RayMarchMetrics metrics{};
        auto & metricsBuffer = m_resources->getMetricsBuffer();

        cl_int err = m_ComputeContext->GetQueue().enqueueReadBuffer(metricsBuffer,
                                                                    CL_TRUE, // blocking read
                                                                    0,
                                                                    sizeof(RayMarchMetrics),
                                                                    &metrics);
        CL_ERROR(err);

        return metrics;
    }

    void ComputeCore::invalidatePreCompSdf(std::string_view reason)
    {
        std::string const reasonStr = reason.empty() ? std::string{} : std::string(reason);

        m_precompSdfIsValid.store(false, std::memory_order_release);
        // Distance buffer depends on SDF being valid, so invalidate it too
        m_distanceInitBufferValid.store(false, std::memory_order_release);
    }

    void ComputeCore::setSdfValid(bool valid)
    {
        m_precompSdfIsValid.store(valid, std::memory_order_release);
        m_sdfComputationInProgress.store(false);
    }

    bool ComputeCore::isSdfValid() const
    { return m_precompSdfIsValid.load(std::memory_order_acquire); }

    ApproximationMode ComputeCore::getLastUsedApproximation() const
    { return m_lastUsedApproximation; }

    ApproximationMode ComputeCore::getLastUsedPreviewApproximation() const
    { return m_lastUsedPreviewApproximation; }

    ApproximationMode ComputeCore::getLastUsedHQApproximation() const
    { return m_lastUsedHQApproximation; }

    events::SharedLogger ComputeCore::getSharedLogger() const
    { return m_eventLogger; }

    CodeGenerator ComputeCore::getCodeGenerator() const
    { return m_codeGenerator; }

    void ComputeCore::setCodeGenerator(CodeGenerator generator)
    {
        m_codeGenerator = generator;
        m_programs->setCodeGenerator(generator);
    }

    void ComputeCore::setOptimizedRenderCompilationDeferred(bool const deferred)
    { m_programs->setOptimizedRenderCompilationDeferred(deferred); }

    bool ComputeCore::isOptimizedRenderCompilationDeferred() const
    { return m_programs->isOptimizedRenderCompilationDeferred(); }

    void ComputeCore::setSlicerCompilationDeferred(bool const deferred)
    { m_programs->setSlicerCompilationDeferred(deferred); }

    bool ComputeCore::isSlicerCompilationDeferred() const
    { return m_programs->isSlicerCompilationDeferred(); }

    std::shared_ptr<ModelState> ComputeCore::getMeshResourceState() const
    {
        // The model-state object is created once in the constructor and is never replaced.
        // Keep this getter lock-free so UI-frame status polling cannot block behind long-running
        // mesh loading, GPU preparation, or compilation work that owns the compute token.
        return m_meshResourceState;
    }

    PlainImage ComputeCore::createThumbnail()
    {
        ProfileFunction std::lock_guard<std::recursive_mutex> lock(m_computeMutex);

        if (!m_thumbnailImage || !m_thumbnailImageHighRes)
        {
            logMsg("ComputeCore.createThumbnail: thumbnail images not initialized");
            throw std::runtime_error("Thumbnail image is not initialized");
        }

        if (m_codeGenerator != CodeGenerator::CommandStream &&
            !m_programs->getRendererState().isModelUpToDate())
        {
            logMsg("ComputeCore.createThumbnail: renderer state not up to date");
            throw std::runtime_error("Model is not up to date");
        }

        if (!m_precompSdfIsValid.load(std::memory_order_acquire))
        {
            logMsg("ComputeCore.createThumbnail: precomputed SDF is not valid");
            throw std::runtime_error("Precomputed SDF is not valid");
        }

        // Only call glFinish if OpenGL is available
        if (m_capabilities == RequiredCapabilities::OpenGLInterop)
        {
            glFinish();
        }
        updateBBox();
        if (!m_boundingBox.has_value())
        {
            logMsg("ComputeCore.createThumbnail: no bounding box available");
            throw std::runtime_error("Bounding box is not valid");
        }

        auto bb = getBoundingBox().value();
        if (std::isnan(bb.min.x) || std::isnan(bb.min.y) || std::isnan(bb.min.z) ||
            std::isnan(bb.max.x) || std::isnan(bb.max.y) || std::isnan(bb.max.z))
        {
            logMsg("ComputeCore.createThumbnail: bounding box invalid values");
            throw std::runtime_error("Bounding box is not valid");
        }

        auto backupEyePosition = m_resources->getEyePosition();
        auto backupViewPerspectiveMat = m_resources->getModelViewPerspectiveMat();

        ui::OrbitalCamera thumbnailCamera;
        const auto thumbnailSize = 256.0f;

        thumbnailCamera.setAngle(0.6f, -2.0f);
        thumbnailCamera.centerView(bb);
        thumbnailCamera.snapToTarget();
        thumbnailCamera.adjustDistanceToTarget(bb, thumbnailSize, thumbnailSize);

        thumbnailCamera.snapToTarget();

        applyCamera(thumbnailCamera);

        m_resources->getRenderingSettings().approximation = AM_FULL_MODEL;
        applyTranslucencyAvailability(m_resources->getRenderingSettings());
        getBestRenderProgram()->renderScene(
          *m_primitives, *m_thumbnailImageHighRes, 0, 0, m_thumbnailImageHighRes->getHeight());

        m_resources->setEyePosition(backupEyePosition);
        m_resources->setModelViewPerspectiveMat(backupViewPerspectiveMat);

        getBestRenderProgram()->resample(
          *m_thumbnailImageHighRes, *m_thumbnailImage, 0, m_thumbnailImage->getHeight());

        m_thumbnailImage->read();

        auto data = m_thumbnailImage->getData();

        unsigned int width = static_cast<unsigned int>(m_thumbnailImage->getWidth());
        unsigned int height = static_cast<unsigned int>(m_thumbnailImage->getHeight());

        PlainImage image;
        image.width = width;
        image.height = height;

        for (unsigned int i = 0; i < width * height; ++i)
        {
            image.data.push_back(
              static_cast<unsigned char>(std::clamp(data[i].x * 255, 0.0f, 255.0f)));
            image.data.push_back(
              static_cast<unsigned char>(std::clamp(data[i].y * 255, 0.0f, 255.0f)));
            image.data.push_back(
              static_cast<unsigned char>(std::clamp(data[i].z * 255, 0.0f, 255.0f)));
            image.data.push_back(static_cast<unsigned char>(255));
        }

        return image;
    }

    PlainImage ComputeCore::createThumbnailPng()
    {
        ProfileFunction

          std::lock_guard<std::recursive_mutex>
            lock(m_computeMutex);

        auto image = createThumbnail();

        PlainImage pngImage;
        pngImage.width = image.width;
        pngImage.height = image.height;

        lodepng::encode(pngImage.data,
                        image.data,
                        static_cast<unsigned int>(image.width),
                        static_cast<unsigned int>(image.height));
        return pngImage;
    }

    void ComputeCore::saveThumbnail(std::filesystem::path const & filename)
    {
        ProfileFunction std::lock_guard<std::recursive_mutex> lock(m_computeMutex);

        auto image = createThumbnail();

        // Save the image as a PNG file
        lodepng::encode(filename.string(),
                        image.data,
                        static_cast<unsigned int>(image.width),
                        static_cast<unsigned int>(image.height));
    }
    void ComputeCore::applyCamera(ui::OrbitalCamera const & camera)
    {
        auto resources = getResourceContext();
        if (!resources)
        {
            return;
        }
        resources->setEyePosition(camera.getEyePosition());
        resources->setModelViewPerspectiveMat(camera.computeModelViewPerspectiveMatrix());
        resources->setCameraProjection(camera.getProjectionMode(),
                                       camera.getProjectionScale(1.0f));
    }

    void ComputeCore::injectSmoothingKernel(std::string const & kernel)
    {
        if (!m_kernelReplacements)
        {
            m_kernelReplacements = std::make_shared<KernelReplacements>();
        }

        m_kernelReplacements->insert_or_assign("// <SMOOTHING KERNEL>", kernel);
    }
}
