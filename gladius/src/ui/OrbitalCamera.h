#pragma once

#include "../ComputeTypes.h"
#include "../compute/RenderContracts.h"
#include "../kernel/types.h"
#include <cmath>
#include <eigen3/Eigen/Core>
#include <eigen3/Eigen/src/Core/Matrix.h>

namespace gladius::ui
{

    using Position = Eigen::Vector3f;
    class OrbitalCamera
    {
      public:
        void mouseInputHandler(int button, int state, float x, float y);
        auto mouseMotionHandler(float x, float y) -> bool;
        [[nodiscard]] auto getEyePosition() const -> cl_float3;
        auto getLookAt() -> cl_float3;
        void setLookAt(Position const & lookAt);

        void zoom(float increment);

        /**
         * @brief Moves the look-at point in the camera plane, as a drag of the given pixel delta.
         * @details Shared by the middle-mouse pan and the two-finger touch pan so both move the
         *          model at the same rate.
         */
        void panBy(float deltaX, float deltaY);

        auto computeModelViewPerspectiveMatrix() const -> cl_float16;
        bool update(float deltaTime_ms);

        /// @brief Immediately applies all target camera values without interpolation.
        void snapToTarget();

        void centerView(BoundingBox const & bbox);

        /// @brief Screen-coordinate multiplier the OpenCL kernel applies to primary rays.
        static constexpr float OPENCL_PROJECTION_SCALE = 1.0f;
        /// @brief Screen-coordinate multiplier the neutral compute backend applies to primary rays.
        static constexpr float NEUTRAL_PROJECTION_SCALE = 0.5f;

        /**
         * @brief Fits m_eyeDistTarget so the whole bounding box is inside the rendered frustum.
         * @param projectionScale The value the active renderer passes to getProjectionScale(): 1.0
         *        for the OpenCL kernel (lensLength = 1.0) and 0.5 for the neutral compute backend.
         */
        void adjustDistanceToTarget(BoundingBox const & bbox,
                                    float viewportWidth,
                                    float viewportHeight,
                                    float projectionScale = OPENCL_PROJECTION_SCALE);

        void setAngle(float pitch, float yaw);
        void rotate(float pitch, float yaw);
        [[nodiscard]] float getPitchTarget() const noexcept { return m_pitchTarget; }
        [[nodiscard]] float getYawTarget() const noexcept { return m_yawTarget; }
        [[nodiscard]] auto getProjectionMode() const noexcept -> compute::ProjectionMode;
        void setProjectionMode(compute::ProjectionMode projection) noexcept;
        void toggleProjectionMode() noexcept;
        [[nodiscard]] float getProjectionScale(float perspectiveScale) const noexcept;

      private:
        auto computeEyePosition() const -> Position;

        float m_eyeDist = 100.0f;
        float m_eyeDistTarget = 800.0f;

        float m_pitch = 0.6f;
        float m_yaw = -1.6f;

        float m_pitchTarget = 0.6f;
        float m_yawTarget = -1.6f;
        compute::ProjectionMode m_projectionMode{compute::ProjectionMode::Perspective};

        float m_prevMousPosX = 0.f;
        float m_prevMousPosY = 0.f;
        int m_mouseButton = -1;
        Position m_lookAt{200.f, 200.f, 10.f};
        Position m_lookAtTarget{200.f, 200.f, 10.f};
    };
}