#include "RenderWindow.h"

namespace gladius::ui
{
    std::optional<compute::RenderRequest>
    RenderWindow::createViewportExportRequest(std::uint32_t const width, std::uint32_t const height)
    {
        if (width == 0u || height == 0u)
        {
            return std::nullopt;
        }

        auto const stamp = m_renderUpdateCoordinator.latestStamp();
        compute::RenderViewport const viewport{
          .width = width, .height = height, .firstRow = 0u, .endRow = height};
        std::optional<compute::RenderRequest> request;

        if (m_neutralBackendActive)
        {
            auto * const session = getActiveRenderBackendSession();
            if (session == nullptr || !session->hasMaterializedScene())
            {
                return std::nullopt;
            }

            async_rendering::RenderTaskRequest task;
            task.type = async_rendering::RenderTaskType::RealtimeFullFrame;
            task.stamp = stamp;
            task.width = width;
            task.height = height;
            task.lineCount = height;
            request = m_neutralRenderScheduler.createRequest(task);
            if (!request.has_value())
            {
                return std::nullopt;
            }
            request->freshness.sceneGeneration = session->getSceneGeneration();
        }
#if defined(GLADIUS_ENABLE_OPENCL)
        else if (m_core != nullptr)
        {
            auto const resources = m_core->getResourceContext();
            if (!resources)
            {
                return std::nullopt;
            }

            compute::RenderFreshnessStamp const freshness{
              .sceneGeneration = stamp.sceneEpoch,
              .viewGeneration = stamp.viewEpoch,
              .parameterGeneration = stamp.parameterEpoch};
            request = compute::OpenCLRenderRequestFactory::create(*resources, viewport, freshness);
            if (auto const boundingBox = m_core->getBoundingBox(); boundingBox.has_value())
            {
                compute::RenderBounds const modelBounds{
                  .min = {boundingBox->min.x, boundingBox->min.y, boundingBox->min.z},
                  .max = {boundingBox->max.x, boundingBox->max.y, boundingBox->max.z}};
                if (modelBounds.isValid())
                {
                    request->modelBounds = modelBounds;
                }
            }
        }
#endif

        if (!request.has_value())
        {
            return std::nullopt;
        }

        auto const eye = m_camera.getEyePosition();
        auto const & matrix = m_camera.computeModelViewPerspectiveMatrix();
        auto const aspectRatio = static_cast<float>(width) / static_cast<float>(height);
        auto const projectionScale =
          m_camera.getProjectionScale(m_neutralBackendActive
                                        ? OrbitalCamera::NEUTRAL_PROJECTION_SCALE
                                        : OrbitalCamera::OPENCL_PROJECTION_SCALE);
        request->camera = {.eyePosition = {eye.x, eye.y, eye.z},
                           .forwardDirection = {matrix.s8, matrix.s9, matrix.sa},
                           .rightDirection = {matrix.s0, matrix.s1, matrix.s2},
                           .upDirection = {matrix.s4, matrix.s5, matrix.s6},
                           .projection = m_camera.getProjectionMode()};
        request->frustum = {.horizontalScale = projectionScale,
                            .verticalScale = projectionScale / aspectRatio};
        request->viewport = viewport;
        return request->isValid() ? request : std::nullopt;
    }
}
