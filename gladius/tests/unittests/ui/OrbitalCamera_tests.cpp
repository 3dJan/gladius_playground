#include "ui/OrbitalCamera.h"

#include <eigen3/Eigen/Geometry>

#include <gtest/gtest.h>

#include <cmath>

namespace gladius::ui::tests
{
    namespace
    {
        [[nodiscard]] float distance(cl_float3 const & lhs, cl_float3 const & rhs)
        {
            float const dx = lhs.x - rhs.x;
            float const dy = lhs.y - rhs.y;
            float const dz = lhs.z - rhs.z;
            return std::sqrt(dx * dx + dy * dy + dz * dz);
        }

        /**
         * @brief Bounding box centred on the origin with the given extent in every axis.
         */
        [[nodiscard]] BoundingBox makeBox(float halfExtent)
        {
            return BoundingBox{float4{-halfExtent, -halfExtent, -halfExtent, 0.0f},
                               float4{halfExtent, halfExtent, halfExtent, 0.0f}};
        }

        /**
         * @brief Largest normalised screen coordinate (in [-0.5, 0.5]) of any box corner.
         *
         * Reproduces the primary-ray convention of the renderer: a corner is visible when the
         * returned value stays within half the projection scale of the request.
         */
        [[nodiscard]] float worstCaseScreenCoordinate(OrbitalCamera & camera,
                                                      BoundingBox const & box,
                                                      float aspectRatio)
        {
            auto const eyeValue = camera.getEyePosition();
            auto const targetValue = camera.getLookAt();
            Position const eye{eyeValue.x, eyeValue.y, eyeValue.z};
            Position const target{targetValue.x, targetValue.y, targetValue.z};

            Position forward = target - eye;
            forward.normalize();
            Position right = forward.cross(Position{0.0f, 0.0f, 1.0f});
            right.normalize();
            Position const up = right.cross(forward);

            bool const orthographic =
              camera.getProjectionMode() == compute::ProjectionMode::Orthographic;
            float const eyeDistance = (target - eye).norm();

            float worst = 0.0f;
            for (int ix = 0; ix < 2; ++ix)
            {
                for (int iy = 0; iy < 2; ++iy)
                {
                    for (int iz = 0; iz < 2; ++iz)
                    {
                        Position const corner{(ix == 0 ? box.min.x : box.max.x),
                                              (iy == 0 ? box.min.y : box.max.y),
                                              (iz == 0 ? box.min.z : box.max.z)};
                        Position const offset = corner - eye;
                        float const u = std::abs(offset.dot(right));
                        float const v = std::abs(offset.dot(up));
                        if (orthographic)
                        {
                            // Orthographic rays keep their world offset; the request scale grows
                            // with the eye distance, so normalise by it.
                            worst = std::max({worst, u / eyeDistance, v * aspectRatio / eyeDistance});
                        }
                        else
                        {
                            // Both renderers map the screen to [-0.5, 0.5] in x and y, so a corner
                            // is visible when u / w stays under 0.5 * horizontalScale and v / w
                            // under 0.5 * verticalScale = 0.5 * horizontalScale / aspect.
                            float const w = offset.dot(forward);
                            worst = std::max({worst, u / w, v * aspectRatio / w});
                        }
                    }
                }
            }
            return worst;
        }
    }

    TEST(OrbitalCamera_AdjustDistanceToTarget, TallViewportWithNeutralFrustum_KeepsWholeBoxInsideFrame)
    {
        // Reproduces the web viewport of a phone-sized portrait panel: the old search collapsed
        // onto the 10 mm minimum and pressed the eye against the model.
        OrbitalCamera camera;
        camera.setAngle(0.6f, -1.6f);
        camera.centerView(makeBox(5.0f));
        camera.adjustDistanceToTarget(makeBox(5.0f), 501.0f, 652.0f,
                                      OrbitalCamera::NEUTRAL_PROJECTION_SCALE);
        camera.snapToTarget();

        // The neutral convention only shows |u| / w <= 0.25, so a 10 mm cube needs well over the
        // old 10 mm floor.
        auto const eyeDistance = distance(camera.getEyePosition(), camera.getLookAt());
        EXPECT_GT(eyeDistance, 20.0f);
        EXPECT_LE(worstCaseScreenCoordinate(camera, makeBox(5.0f), 501.0f / 652.0f), 0.25f);
    }

    TEST(OrbitalCamera_AdjustDistanceToTarget, WideViewportWithNeutralFrustum_KeepsWholeBoxInsideFrame)
    {
        OrbitalCamera camera;
        camera.setAngle(0.6f, -1.6f);
        camera.centerView(makeBox(5.0f));
        camera.adjustDistanceToTarget(makeBox(5.0f), 1600.0f, 900.0f,
                                      OrbitalCamera::NEUTRAL_PROJECTION_SCALE);
        camera.snapToTarget();

        EXPECT_LE(worstCaseScreenCoordinate(camera, makeBox(5.0f), 1600.0f / 900.0f), 0.25f);
        EXPECT_LE(worstCaseScreenCoordinate(camera, makeBox(5.0f), 1600.0f / 900.0f), 0.24f);
    }

    TEST(OrbitalCamera_AdjustDistanceToTarget, OpenClFrustum_FitsSameBoxCloserThanOrEqualToNeutral)
    {
        BoundingBox const box = makeBox(5.0f);
        OrbitalCamera openClCamera;
        openClCamera.setAngle(0.6f, -1.6f);
        openClCamera.centerView(box);
        openClCamera.adjustDistanceToTarget(box, 1024.0f, 768.0f,
                                            OrbitalCamera::OPENCL_PROJECTION_SCALE);
        openClCamera.snapToTarget();

        OrbitalCamera neutralCamera;
        neutralCamera.setAngle(0.6f, -1.6f);
        neutralCamera.centerView(box);
        neutralCamera.adjustDistanceToTarget(box, 1024.0f, 768.0f,
                                             OrbitalCamera::NEUTRAL_PROJECTION_SCALE);
        neutralCamera.snapToTarget();

        auto const openClDistance = distance(openClCamera.getEyePosition(), openClCamera.getLookAt());
        auto const neutralDistance = distance(neutralCamera.getEyePosition(), neutralCamera.getLookAt());
        EXPECT_LT(openClDistance, neutralDistance);
        EXPECT_LE(worstCaseScreenCoordinate(openClCamera, box, 1024.0f / 768.0f), 0.5f);
    }

    TEST(OrbitalCamera_AdjustDistanceToTarget, PendingPivotChange_UsesTargetPivotNotAnimatedPivot)
    {
        // Center View requests pivot and distance in one frame; the fit must already account for
        // the pivot that snapToTarget() applies, otherwise the model leaves the frame.
        BoundingBox const box = makeBox(5.0f);
        OrbitalCamera staleCamera;
        staleCamera.setLookAt({200.0f, 200.0f, 10.0f});
        staleCamera.snapToTarget();
        staleCamera.centerView(box);
        staleCamera.adjustDistanceToTarget(box, 1024.0f, 768.0f,
                                           OrbitalCamera::NEUTRAL_PROJECTION_SCALE);
        staleCamera.snapToTarget();

        auto const targetValue = staleCamera.getLookAt();
        EXPECT_FLOAT_EQ(targetValue.x, 0.0f);
        EXPECT_FLOAT_EQ(targetValue.y, 0.0f);
        EXPECT_FLOAT_EQ(targetValue.z, 0.0f);
        EXPECT_LE(worstCaseScreenCoordinate(staleCamera, box, 1024.0f / 768.0f), 0.25f);
    }

    TEST(OrbitalCamera_AdjustDistanceToTarget, Orthographic_KeepsBoxInsideWorldSpan)
    {
        BoundingBox const box = makeBox(5.0f);
        OrbitalCamera camera;
        camera.setProjectionMode(compute::ProjectionMode::Orthographic);
        camera.setAngle(0.6f, -1.6f);
        camera.centerView(box);
        camera.adjustDistanceToTarget(box, 800.0f, 600.0f,
                                      OrbitalCamera::NEUTRAL_PROJECTION_SCALE);
        camera.snapToTarget();

        // The request scale is getProjectionScale(0.5f) = eyeDist * 0.5, so the visible world half
        // span is 0.25 * eyeDist: the same normalised bound as the perspective case.
        EXPECT_LE(worstCaseScreenCoordinate(camera, box, 800.0f / 600.0f), 0.25f);
        EXPECT_GT(distance(camera.getEyePosition(), camera.getLookAt()), 5.0f * std::sqrt(3.0f));
    }

    TEST(OrbitalCamera_AdjustDistanceToTarget, SmallModel_KeepsEyeOutsideTheModel)
    {
        BoundingBox const box = makeBox(0.05f);
        OrbitalCamera camera;
        camera.setAngle(0.6f, -1.6f);
        camera.centerView(box);
        camera.adjustDistanceToTarget(box, 800.0f, 600.0f,
                                      OrbitalCamera::NEUTRAL_PROJECTION_SCALE);
        camera.snapToTarget();

        auto const eyeDistance = distance(camera.getEyePosition(), camera.getLookAt());
        EXPECT_GE(eyeDistance, 0.05f * std::sqrt(3.0f));
    }

    TEST(OrbitalCamera_Update, WithPendingZoom_InterpolatesTowardTargetDistance)
    {
        OrbitalCamera camera;
        camera.snapToTarget();

        float const initialDistance = distance(camera.getEyePosition(), camera.getLookAt());

        camera.zoom(-0.5f);

        float const distanceBeforeUpdate = distance(camera.getEyePosition(), camera.getLookAt());
        EXPECT_NEAR(distanceBeforeUpdate, initialDistance, 1e-3f);

        EXPECT_TRUE(camera.update(16.f));

        float const distanceAfterUpdate = distance(camera.getEyePosition(), camera.getLookAt());
        EXPECT_LT(distanceAfterUpdate, initialDistance);
        EXPECT_GT(distanceAfterUpdate, initialDistance * 0.5f);
    }

    TEST(OrbitalCamera_Projection, DefaultMode_IsPerspective)
    {
        OrbitalCamera camera;

        EXPECT_EQ(camera.getProjectionMode(), compute::ProjectionMode::Perspective);
        EXPECT_FLOAT_EQ(camera.getProjectionScale(0.5f), 0.5f);
    }

    TEST(OrbitalCamera_Projection, ToggleMode_PreservesPoseAndScalesOrthographicView)
    {
        OrbitalCamera camera;
        camera.snapToTarget();
        auto const eyeBefore = camera.getEyePosition();
        auto const targetBefore = camera.getLookAt();
        float const distanceBefore = distance(eyeBefore, targetBefore);

        camera.toggleProjectionMode();

        auto const eyeAfter = camera.getEyePosition();
        auto const targetAfter = camera.getLookAt();
        EXPECT_EQ(camera.getProjectionMode(), compute::ProjectionMode::Orthographic);
        EXPECT_FLOAT_EQ(eyeAfter.x, eyeBefore.x);
        EXPECT_FLOAT_EQ(eyeAfter.y, eyeBefore.y);
        EXPECT_FLOAT_EQ(eyeAfter.z, eyeBefore.z);
        EXPECT_FLOAT_EQ(targetAfter.x, targetBefore.x);
        EXPECT_FLOAT_EQ(targetAfter.y, targetBefore.y);
        EXPECT_FLOAT_EQ(targetAfter.z, targetBefore.z);
        EXPECT_FLOAT_EQ(camera.getProjectionScale(0.5f), distanceBefore * 0.5f);

        camera.toggleProjectionMode();
        EXPECT_EQ(camera.getProjectionMode(), compute::ProjectionMode::Perspective);
        EXPECT_FLOAT_EQ(camera.getProjectionScale(0.5f), 0.5f);
    }

    TEST(OrbitalCamera_SnapToTarget, WithPendingZoom_AppliesTargetDistance)
    {
        OrbitalCamera camera;
        camera.snapToTarget();

        float const initialDistance = distance(camera.getEyePosition(), camera.getLookAt());

        camera.zoom(-0.5f);
        camera.snapToTarget();

        float const snappedDistance = distance(camera.getEyePosition(), camera.getLookAt());
        EXPECT_NEAR(snappedDistance, initialDistance * 0.5f, 1e-3f);
    }

    TEST(OrbitalCamera_Update, WithPendingRotation_InterpolatesTowardTargetAngle)
    {
        OrbitalCamera camera;
        camera.snapToTarget();
        camera.rotate(0.0f, 0.5f);

        float const yawBeforeUpdate =
          std::atan2(camera.getEyePosition().y - camera.getLookAt().y,
                     camera.getEyePosition().x - camera.getLookAt().x);

        EXPECT_TRUE(camera.update(16.f));

        float const yawAfterUpdate =
          std::atan2(camera.getEyePosition().y - camera.getLookAt().y,
                     camera.getEyePosition().x - camera.getLookAt().x);
        EXPECT_GT(yawAfterUpdate, yawBeforeUpdate);
        EXPECT_LT(yawAfterUpdate, yawBeforeUpdate + 0.5f);
    }

    TEST(OrbitalCamera_Update, WithSmallMouseRotation_StillReportsMoving)
    {
        OrbitalCamera camera;
        camera.snapToTarget();

        // A tiny rotation (typical single-frame mouse drag) must not be swallowed
        // by the interpolation tolerance.
        camera.rotate(0.0f, 0.01f);

        EXPECT_TRUE(camera.update(16.f));
    }

    TEST(OrbitalCamera_Update, WithWrappedYawTarget_TakesShortestPath)
    {
        OrbitalCamera camera;
        camera.setAngle(0.0f, 3.0f);
        camera.snapToTarget();

        float const xOffsetBefore = camera.getEyePosition().x - camera.getLookAt().x;

        // Target wraps past +pi; shortest path continues through -pi (yaw keeps increasing),
        // which monotonically decreases the x-offset. The long way round would increase it.
        camera.setAngle(0.0f, -3.0f);
        (void) camera.update(16.f);

        float const xOffsetAfter = camera.getEyePosition().x - camera.getLookAt().x;
        EXPECT_LT(xOffsetAfter, xOffsetBefore);
    }

    TEST(OrbitalCamera_SetAngle, WithViewCubeFaces_ReportsPitchAndYawTargets)
    {
        constexpr float pi = 3.14159265358979f;
        OrbitalCamera camera;
        // Face -> (pitch, yaw) mapping used by the ViewCube click-to-view.
        struct FaceView
        {
            float pitch;
            float yaw;
        };
        FaceView const views[] = {{pi / 2.f, 0.f}, {-pi / 2.f, 0.f}, {0.f, -pi / 2.f},
                                 {0.f, pi / 2.f}, {0.f, 0.f}, {0.f, pi}};
        for (auto const view : views)
        {
            camera.setAngle(view.pitch, view.yaw);
            EXPECT_FLOAT_EQ(camera.getPitchTarget(), view.pitch);
            EXPECT_FLOAT_EQ(camera.getYawTarget(), view.yaw);
        }
    }

    TEST(OrbitalCamera_Update, WithLongFrame_SnapsLookAtButContinuesOtherAnimations)
    {
        OrbitalCamera camera;
        camera.snapToTarget();

        auto const initialDistance = distance(camera.getEyePosition(), camera.getLookAt());
        float const initialYaw = std::atan2(camera.getEyePosition().y - camera.getLookAt().y,
                                            camera.getEyePosition().x - camera.getLookAt().x);

        camera.setLookAt({100.0f, 20.0f, 30.0f});
        camera.zoom(-0.5f);
        camera.rotate(0.0f, 0.5f);

        EXPECT_TRUE(camera.update(51.f));

        auto const lookAt = camera.getLookAt();
        EXPECT_FLOAT_EQ(lookAt.x, 100.0f);
        EXPECT_FLOAT_EQ(lookAt.y, 20.0f);
        EXPECT_FLOAT_EQ(lookAt.z, 30.0f);

        auto const distanceAfterUpdate = distance(camera.getEyePosition(), lookAt);
        EXPECT_GT(distanceAfterUpdate, initialDistance * 0.5f);
        EXPECT_LT(distanceAfterUpdate, initialDistance);

        auto const yawAfterUpdate = std::atan2(camera.getEyePosition().y - lookAt.y,
                                               camera.getEyePosition().x - lookAt.x);
        EXPECT_GT(yawAfterUpdate, initialYaw);
        EXPECT_LT(yawAfterUpdate, initialYaw + 0.5f);
    }
}