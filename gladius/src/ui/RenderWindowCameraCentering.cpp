#include "RenderWindow.h"

#include <cmath>

namespace gladius::ui
{
    /**
     * @file
     * @brief Permanent centering bookkeeping shared by every RenderWindow backend.
     *
     * Both the OpenCL/OpenGL and the WebGPU variant drive the same camera, so the state machine
     * that decides when the view has to be recentered lives here instead of in the backend files.
     */

    void RenderWindow::updateCameraStateTracking()
    {
        m_lastCameraState = getCurrentCameraState();
        m_lastCameraStateValid = true;
    }

    RenderWindow::CameraState RenderWindow::getCurrentCameraState()
    {
        CameraState state;

        auto const eyePos = m_camera.getEyePosition();
        auto const lookAt = m_camera.getLookAt();

        state.lookAt = Position{lookAt.x, lookAt.y, lookAt.z};

        Position const eyePosition{eyePos.x, eyePos.y, eyePos.z};
        Position const lookAtPosition{lookAt.x, lookAt.y, lookAt.z};
        Position const eyeToLookAt = lookAtPosition - eyePosition;

        state.distance = eyeToLookAt.norm();

        // Derive pitch/yaw from the eye-to-target vector: the camera only exposes targets, and
        // comparing them against the current eye position would miss animated camera changes.
        if (state.distance > 0.0f)
        {
            state.pitch = std::asin(eyeToLookAt.z() / state.distance);
        }
        state.yaw = std::atan2(eyeToLookAt.y(), eyeToLookAt.x());

        return state;
    }

    bool RenderWindow::shouldRecalculateCenter()
    {
        if (!m_permanentCenteringEnabled)
        {
            return false;
        }

        if (m_modelModifiedSinceLastCenter)
        {
            return true;
        }

        if (m_viewportSizeChangedSinceLastCenter)
        {
            return true;
        }

        if (!m_lastCameraStateValid)
        {
            return true;
        }

        auto const currentState = getCurrentCameraState();
        return currentState != m_lastCameraState;
    }

    void RenderWindow::onCameraManuallyMoved()
    {
        // A manual camera move is intentional, so accept it as the new reference. The next model
        // change, viewport resize or manual center request recenters again.
        if (m_permanentCenteringEnabled)
        {
            updateCameraStateTracking();
        }
    }

    void RenderWindow::resetPermanentCenteringTracking()
    {
        m_lastCameraStateValid = false;
        m_viewportSizeChangedSinceLastCenter = false;
    }

    void RenderWindow::markModelModifiedForCentering()
    {
        m_modelModifiedSinceLastCenter = true;
    }

    void RenderWindow::markViewportResizedForCentering()
    {
        m_viewportSizeChangedSinceLastCenter = true;
    }

    void RenderWindow::initializePermanentCenteringTracking()
    {
        updateCameraStateTracking();
        m_modelModifiedSinceLastCenter = true; // Force initial centering
        m_lastViewportSize = m_renderWindowSize_px;
        m_viewportSizeChangedSinceLastCenter = false;
    }

    void RenderWindow::acknowledgeCentering()
    {
        updateCameraStateTracking();
        m_modelModifiedSinceLastCenter = false;
        m_viewportSizeChangedSinceLastCenter = false;
        m_lastViewportSize = m_renderWindowSize_px;
    }

    bool RenderWindow::isBoundingBoxUsableForCentering(BoundingBox const & boundingBox)
    {
        return boundingBox.max.x > boundingBox.min.x && boundingBox.max.y > boundingBox.min.y &&
               boundingBox.max.z > boundingBox.min.z;
    }

    void RenderWindow::applyCenteringToCamera(BoundingBox const & boundingBox,
                                              float projectionScale)
    {
        m_camera.centerView(boundingBox);
        applyDistanceToCamera(boundingBox, projectionScale);
    }

    void RenderWindow::applyDistanceToCamera(BoundingBox const & boundingBox,
                                             float projectionScale)
    {
        m_camera.adjustDistanceToTarget(boundingBox,
                                        m_renderWindowSize_px.x,
                                        m_renderWindowSize_px.y,
                                        projectionScale);
    }

    void RenderWindow::applyFallbackCenteringToCamera()
    {
        m_camera.setLookAt({200.0f, 200.0f, 50.0f});
    }

    float RenderWindow::activeProjectionScale() const noexcept
    {
        // The neutral path derives its frustum from getProjectionScale(0.5f); the OpenCL kernel
        // uses lensLength 1.0.
        return m_core == nullptr ? OrbitalCamera::NEUTRAL_PROJECTION_SCALE
                                 : OrbitalCamera::OPENCL_PROJECTION_SCALE;
    }
}
