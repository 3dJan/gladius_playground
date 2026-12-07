#include "OrbitalCamera.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <numbers>
#include <eigen3/Eigen/Core>
#include <eigen3/Eigen/Geometry>
#include <eigen3/Eigen/src/Core/Matrix.h>
#include <fmt/format.h>
#include <iostream>
#include <limits>

namespace gladius::ui
{
    namespace
    {
        /// @brief Extra room, in mm, kept between the fitted eye and the model surface.
        float constexpr MINIMUM_EYE_CLEARANCE = 1.0f;

        struct ViewBasis
        {
            Position right;
            Position up;
            Position forward;
        };

        /**
         * @brief Builds the camera basis the renderers use, without normalizing a degenerate axis.
         * @details Matches computeModelViewPerspectiveMatrix(): forward points from the eye to the
         *          pivot, right = forward x worldZ. At pitch = +/-90 deg that cross product
         *          vanishes, so an arbitrary perpendicular axis is used instead of NaN.
         */
        [[nodiscard]] ViewBasis computeViewBasis(float pitch, float yaw)
        {
            Position forward{-std::cos(yaw) * std::cos(pitch),
                             -std::sin(yaw) * std::cos(pitch),
                             -std::sin(pitch)};
            if (forward.squaredNorm() < 1e-12f)
            {
                forward = Position{0.f, 0.f, -1.f};
            }
            else
            {
                forward.normalize();
            }

            Position right = forward.cross(Position{0.f, 0.f, 1.f});
            if (right.squaredNorm() < 1e-12f)
            {
                right = Position{1.f, 0.f, 0.f};
            }
            else
            {
                right.normalize();
            }

            Position const up = right.cross(forward).normalized();
            return {right, up, forward};
        }

        /// @brief Returns the eight corners of the bounding box.
        [[nodiscard]] std::array<Position, 8> boundingBoxCorners(BoundingBox const & bbox)
        {
            std::array<Position, 8> corners;
            std::size_t index = 0;
            for (float const x : {bbox.min.x, bbox.max.x})
            {
                for (float const y : {bbox.min.y, bbox.max.y})
                {
                    for (float const z : {bbox.min.z, bbox.max.z})
                    {
                        corners[index++] = Position{x, y, z};
                    }
                }
            }
            return corners;
        }

        /// @brief Distance from the pivot to the farthest bounding-box corner.
        [[nodiscard]] float boundingBoxCircumradius(BoundingBox const & bbox,
                                                    Position const & pivot)
        {
            float maxSquaredDistance = 0.0f;
            for (Position const & corner : boundingBoxCorners(bbox))
            {
                maxSquaredDistance = std::max(maxSquaredDistance, (corner - pivot).squaredNorm());
            }
            return std::sqrt(maxSquaredDistance);
        }

        /// @brief Returns the signed shortest angular difference from "from" to "to".
        [[nodiscard]] float shortestAngleDelta(float from, float to)
        {
            auto const twoPi = 2.0f * std::numbers::pi_v<float>;
            float delta = std::fmod(to - from, twoPi);
            if (delta > std::numbers::pi_v<float>)
            {
                delta -= twoPi;
            }
            else if (delta < -std::numbers::pi_v<float>)
            {
                delta += twoPi;
            }
            return delta;
        }
    }

    void OrbitalCamera::mouseInputHandler(int button, int state, float x, float y)
    {
        m_mouseButton = -1;
        if (state == 0)
        {
            m_mouseButton = button;
        }

        m_prevMousPosX = x;
        m_prevMousPosY = y;
    }

    auto OrbitalCamera::mouseMotionHandler(float x, float y) -> bool
    {
        auto const deltaX = x - m_prevMousPosX;
        auto const deltaY = y - m_prevMousPosY;

        bool moving = false;
        if ((m_mouseButton == 0) || (m_mouseButton == 1))
        {
            m_pitchTarget += deltaY * 3.E-3f;
            m_yawTarget -= deltaX * 3.E-3f;
            m_yawTarget = std::fmod(m_yawTarget, 2.0f * std::numbers::pi_v<float>);
            m_pitchTarget = std::fmod(m_pitchTarget, 2.0f * std::numbers::pi_v<float>);

            moving = true;
        }

        // Panning
        if (m_mouseButton == 2)
        {
            panBy(deltaX, deltaY);
            moving = true;
        }

        m_prevMousPosX = x;
        m_prevMousPosY = y;

        return moving;
    }

    void OrbitalCamera::panBy(float deltaX, float deltaY)
    {
        Position const eyeToTarget = (m_lookAt - computeEyePosition()).normalized();
        Position const upVector = {0., 0., 1.};

        Position const cameraXAxis = eyeToTarget.cross(upVector);
        Position const cameraYAxis = eyeToTarget.cross(cameraXAxis);

        m_lookAtTarget = m_lookAtTarget - cameraXAxis * deltaX * 0.3f - cameraYAxis * deltaY * 0.3f;
    }

    void OrbitalCamera::zoom(float increment)
    {
        m_eyeDistTarget += m_eyeDistTarget * increment;
    }

    auto OrbitalCamera::computeModelViewPerspectiveMatrix() const -> cl_float16
    {
        cl_float16 matrix;
        Position eyePos = computeEyePosition();
        Position ww = m_lookAt - eyePos;
        ww.normalize();
        Position const upVector = {0., 0., 1.};
        Position uu = ww.cross(upVector);
        uu.normalize();
        Position vv = uu.cross(ww);
        vv.normalize();

        matrix.s0 = uu.x();
        matrix.s1 = uu.y();
        matrix.s2 = uu.z();
        matrix.s3 = 0.0f;

        matrix.s4 = vv.x();
        matrix.s5 = vv.y();
        matrix.s6 = vv.z();
        matrix.s7 = 0.0f;

        matrix.s8 = ww.x();
        matrix.s9 = ww.y();
        matrix.sa = ww.z();
        matrix.sb = 0.0f;

        matrix.sc = 0.0f;
        matrix.sd = 0.0f;
        matrix.se = 0.0f;
        matrix.sf = 1.0f;

        return matrix;
    }

    bool OrbitalCamera::update(float deltaTime_ms)
    {
        bool changed = false;
        // Generous tolerance: the tail of the easing curve is sub-pixel motion anyway, so snap
        // to the target early instead of rendering frames for imperceptible changes.
        auto constexpr tolerance = 0.01f;
        auto const speedFactor = 15.E-3f;
        constexpr float MAX_DELTA_TIME_MS = 50.f;
        bool const slowFrame = deltaTime_ms > MAX_DELTA_TIME_MS;
        deltaTime_ms = std::min(deltaTime_ms, MAX_DELTA_TIME_MS);

        // Interpolate angles along the shortest arc so wrapped targets (see fmod in
        // mouseMotionHandler) are approached directly instead of spinning the long way round.
        auto const pitchDelta = shortestAngleDelta(m_pitch, m_pitchTarget);
        if (fabs(pitchDelta) > tolerance)
        {
            changed = true;
            m_pitch += pitchDelta * deltaTime_ms * speedFactor;
        }
        else if (m_pitch != m_pitchTarget)
        {
            changed = true;
            m_pitch = m_pitchTarget;
        }

        auto const yawDelta = shortestAngleDelta(m_yaw, m_yawTarget);
        if (fabs(yawDelta) > tolerance)
        {
            changed = true;
            m_yaw += yawDelta * deltaTime_ms * speedFactor;
        }
        else if (m_yaw != m_yawTarget)
        {
            changed = true;
            m_yaw = m_yawTarget;
        }

        auto const eyeDistDelta = (m_eyeDistTarget - m_eyeDist);
        if (fabs(eyeDistDelta) > tolerance)
        {
            changed = true;
            m_eyeDist += eyeDistDelta * deltaTime_ms * speedFactor * 0.5f;
        }

        Position const lookAtDelta = m_lookAtTarget - m_lookAt;
        if (slowFrame && lookAtDelta.squaredNorm() > 0.0f)
        {
            changed = true;
            m_lookAt = m_lookAtTarget;
        }
        else if (lookAtDelta.norm() > tolerance)
        {
            changed = true;
            m_lookAt = m_lookAt + lookAtDelta * deltaTime_ms * speedFactor;
        }

        return changed;
    }

    void OrbitalCamera::snapToTarget()
    {
        m_pitch = m_pitchTarget;
        m_yaw = m_yawTarget;
        m_eyeDist = m_eyeDistTarget;
        m_lookAt = m_lookAtTarget;
    }

    void OrbitalCamera::centerView(BoundingBox const & bbox)
    {
        m_lookAtTarget = {(bbox.max.x + bbox.min.x) * 0.5f,
                          (bbox.max.y + bbox.min.y) * 0.5f,
                          (bbox.max.z + bbox.min.z) * 0.5f};
    }

    void OrbitalCamera::adjustDistanceToTarget(BoundingBox const & bbox,
                                               float viewportWidth,
                                               float viewportHeight,
                                               float projectionScale)
    {
        assert(projectionScale > 0.0f);
        float const aspectRatio = viewportHeight > 0.0f ? viewportWidth / viewportHeight : 1.0f;
        auto const basis = computeViewBasis(m_pitchTarget, m_yawTarget);

        // Screen coordinates span [-0.5, 0.5] and each renderer multiplies them by its own
        // projection scale, so a point is visible when its view-space components satisfy
        // |u| <= halfSpanX * w (perspective) or |u| <= halfSpanX * distance (orthographic).
        float const halfSpanX = 0.5f * projectionScale;
        float const halfSpanY = halfSpanX / aspectRatio;
        auto constexpr fitMargin = 1.05f;

        float requiredDistance = 0.0f;
        for (Position const & corner : boundingBoxCorners(bbox))
        {
            // The eye sits at lookAtTarget - distance * forward, so u and v stay constant while w
            // grows with the distance: every visibility constraint is linear in the distance and
            // never needs a negative one.
            Position const offset = corner - m_lookAtTarget;
            float const u = offset.dot(basis.right);
            float const v = offset.dot(basis.up);
            float const w = offset.dot(basis.forward);

            if (m_projectionMode == compute::ProjectionMode::Perspective)
            {
                requiredDistance = std::max({requiredDistance,
                                             fitMargin * (std::abs(u) / halfSpanX - w),
                                             fitMargin * (std::abs(v) / halfSpanY - w)});
            }
            else
            {
                // Orthographic rays keep their world offset; the visible span grows with the
                // distance because the request derives it from getProjectionScale().
                requiredDistance = std::max(
                  {requiredDistance,
                   fitMargin * std::abs(u) / halfSpanX,
                   fitMargin * std::abs(v) / halfSpanY});
            }
        }

        // Never put the eye inside the model: the pivot is the bounding-box centre, so the
        // circumscribed sphere around it is the smallest safe distance.
        float const circumscribedRadius = boundingBoxCircumradius(bbox, m_lookAtTarget);
        m_eyeDistTarget = std::max(requiredDistance, circumscribedRadius + MINIMUM_EYE_CLEARANCE);
    }

    void OrbitalCamera::setAngle(float pitch, float yaw)
    {
        m_pitchTarget = pitch;
        m_yawTarget = yaw;
    }

    void OrbitalCamera::rotate(float pitch, float yaw)
    {
        m_pitchTarget += pitch;
        m_yawTarget += yaw;
    }

    auto OrbitalCamera::getProjectionMode() const noexcept -> compute::ProjectionMode
    {
        return m_projectionMode;
    }

    void OrbitalCamera::setProjectionMode(compute::ProjectionMode projection) noexcept
    {
        m_projectionMode = projection;
    }

    void OrbitalCamera::toggleProjectionMode() noexcept
    {
        setProjectionMode(m_projectionMode == compute::ProjectionMode::Perspective
                            ? compute::ProjectionMode::Orthographic
                            : compute::ProjectionMode::Perspective);
    }

    float OrbitalCamera::getProjectionScale(float perspectiveScale) const noexcept
    {
        return m_projectionMode == compute::ProjectionMode::Perspective
                 ? perspectiveScale
                 : m_eyeDist * perspectiveScale;
    }

    auto OrbitalCamera::getEyePosition() const -> cl_float3
    {
        auto const eyePos = computeEyePosition();
        return {eyePos.x(), eyePos.y(), eyePos.z()};
    }

    auto OrbitalCamera::computeEyePosition() const -> Position
    {
        return {
          static_cast<cl_float>(m_lookAt.x() + m_eyeDist * std::cos(m_yaw) * std::cos(m_pitch)),
          static_cast<cl_float>(m_lookAt.y() + m_eyeDist * std::sin(m_yaw) * std::cos(m_pitch)),
          static_cast<cl_float>(m_lookAt.z() + m_eyeDist * std::sin(m_pitch))};
    }

    auto OrbitalCamera::getLookAt() -> cl_float3
    {
        return {m_lookAt.x(), m_lookAt.y(), m_lookAt.z()};
    }

    void OrbitalCamera::setLookAt(Position const & lookAt)
    {
        m_lookAtTarget = lookAt;
    }
}
