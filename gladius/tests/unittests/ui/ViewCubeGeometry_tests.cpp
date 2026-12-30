#include "ui/ViewCubeGeometry.h"

#include <gtest/gtest.h>

#include <cmath>

namespace gladius::ui::tests
{
    namespace
    {
        constexpr float PI = gladius::ui::view_cube::PI;
    }

    TEST(ViewCubeGeometry_Faces, AllFaces_AreCoplanarWithMatchingNormals)
    {
        using namespace gladius::ui::view_cube;
        for (auto const & face : FACE_LIST)
        {
            Vec3 const a = cornerAt(face.corners[0]);
            Vec3 const b = cornerAt(face.corners[1]);
            Vec3 const c = cornerAt(face.corners[2]);
            Vec3 const d = cornerAt(face.corners[3]);
            Vec3 const normal = normalize(Vec3{(b.y - a.y) * (c.z - a.z) - (b.z - a.z) * (c.y - a.y),
                                                (b.z - a.z) * (c.x - a.x) - (b.x - a.x) * (c.z - a.z),
                                                (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x)});
            EXPECT_GT(dot(normal, face.normal), 0.999f);
            EXPECT_NEAR(dot(Vec3{d.x - a.x, d.y - a.y, d.z - a.z}, face.normal), 0.f, 1e-5f);
        }
    }

    TEST(ViewCubeGeometry_Project, FrontView_PlacesPositiveXCornersToTheRight)
    {
        using namespace gladius::ui::view_cube;
        ImVec2 const center{100.f, 100.f};
        CubeView const view = computeCubeView(0.f, -PI * 0.5f, center);

        // Camera at -Y looking toward +Y: world +X must map to screen right.
        EXPECT_GT(view.projected[5].x, center.x);
        EXPECT_LT(view.projected[4].x, center.x);
        EXPECT_NEAR(std::abs(view.projected[5].x - center.x), CUBE_RADIUS, 1e-3f);
    }

    TEST(ViewCubeGeometry_ComputeView, AnyOrientation_FitsInsideTheWidget)
    {
        using namespace gladius::ui::view_cube;
        ImVec2 const center{48.f, 48.f};
        for (float pitch = -PI * 0.5f; pitch <= PI * 0.5f; pitch += PI * 0.25f)
        {
            for (float yaw = -PI; yaw <= PI; yaw += PI * 0.25f)
            {
                CubeView const view = computeCubeView(pitch, yaw, center);
                for (auto const & point : view.projected)
                {
                    EXPECT_GT(point.x, 0.f);
                    EXPECT_LT(point.x, CUBE_SIZE);
                    EXPECT_GT(point.y, 0.f);
                    EXPECT_LT(point.y, CUBE_SIZE);
                }
            }
        }
    }

    TEST(ViewCubeGeometry_HitTest, FrontViewCenter_HitsFrontFace)
    {
        using namespace gladius::ui::view_cube;
        ImVec2 const center{48.f, 48.f};
        CubeView const view = computeCubeView(0.f, -PI * 0.5f, center);
        CubeHit const hit = hitTestCube(view, center);

        ASSERT_EQ(hit.corner, -1);
        ASSERT_EQ(hit.edge, -1);
        ASSERT_EQ(hit.face, 2);
        EXPECT_STREQ(FACE_LIST[2].label, "FRONT");

        float pitch = 1.f;
        float yaw = 1.f;
        ASSERT_TRUE(viewForHit(hit, pitch, yaw));
        EXPECT_NEAR(pitch, 0.f, 1e-5f);
        EXPECT_NEAR(yaw, -PI * 0.5f, 1e-5f);
    }

    TEST(ViewCubeGeometry_HitTest, FrontTopRightCorner_ReturnsCornerView)
    {
        using namespace gladius::ui::view_cube;
        ImVec2 const center{48.f, 48.f};
        CubeView const view = computeCubeView(0.6f, -1.2f, center);
        ImVec2 const cornerPos = view.projected[5]; // (+1, -1, +1)
        CubeHit const hit = hitTestCube(view, cornerPos);

        ASSERT_EQ(hit.corner, 5);
        float pitch = 0.f;
        float yaw = 0.f;
        ASSERT_TRUE(viewForHit(hit, pitch, yaw));
        EXPECT_NEAR(pitch, std::asin(1.f / std::sqrt(3.f)), 1e-4f);
        EXPECT_NEAR(yaw, -PI * 0.25f, 1e-4f);
    }

    TEST(ViewCubeGeometry_HitTest, FrontTopEdgeMidpoint_ReturnsEdgeView)
    {
        using namespace gladius::ui::view_cube;
        ImVec2 const center{48.f, 48.f};
        CubeView const view = computeCubeView(0.6f, -1.2f, center);
        ImVec2 const midpoint{(view.projected[4].x + view.projected[5].x) * 0.5f,
                               (view.projected[4].y + view.projected[5].y) * 0.5f};
        CubeHit const hit = hitTestCube(view, midpoint);

        ASSERT_EQ(hit.corner, -1);
        ASSERT_GE(hit.edge, 0);
        float pitch = 0.f;
        float yaw = 0.f;
        ASSERT_TRUE(viewForHit(hit, pitch, yaw));
        EXPECT_NEAR(pitch, PI * 0.25f, 1e-4f);
        EXPECT_NEAR(yaw, -PI * 0.5f, 1e-4f);
    }

    TEST(ViewCubeGeometry_HitTest, BackFaceWhenVisible_ReturnsBackView)
    {
        using namespace gladius::ui::view_cube;
        ImVec2 const center{48.f, 48.f};
        CubeView const view = computeCubeView(0.f, PI * 0.5f, center);
        CubeHit const hit = hitTestCube(view, center);

        ASSERT_EQ(hit.face, 3);
        EXPECT_STREQ(FACE_LIST[3].label, "BACK");
    }
}
