#include "nodes/ThicknessEvaluator.h"

#include <algorithm>
#include <cmath>
#include <gtest/gtest.h>
#include <limits>
#include <stdexcept>
#include <tuple>

namespace gladius::nodes::tests
{
    TEST(ThicknessEvaluator, MeasureWallThickness_AnalyticPlates_ReturnsBackWallInMillimetres)
    {
        for (auto const thickness : {1.2f, 2.5f})
        {
            ShapeField const field = [thickness](float3 const point)
            { return std::abs(point.x - thickness * 0.5f) - thickness * 0.5f; };

            auto const result =
              measureWallThickness(field, {0.f, 0.f, 0.f}, {-2.f, 0.f, 0.f}, 2.f, 5.f);

            ASSERT_EQ(result.status, ThicknessStatus::Measured);
            ASSERT_TRUE(result.measurement);
            EXPECT_NEAR(result.measurement->thicknessMm, thickness, 0.01f);
            EXPECT_NEAR(result.measurement->back.x, thickness, 0.01f);
            EXPECT_EQ(result.measurement->isBelowThreshold, thickness < 2.f);
        }
    }

    TEST(ThicknessEvaluator, MeasureWallThickness_HollowCylinder_StopsAtNearCavityWall)
    {
        ShapeField const cylinder = [](float3 const point)
        { return std::abs(std::hypot(point.x, point.y) - 4.4f) - 0.6f; };

        auto const result =
          measureWallThickness(cylinder, {5.f, 0.f, 0.f}, {1.f, 0.f, 0.f}, 1.5f, 12.f);

        ASSERT_EQ(result.status, ThicknessStatus::Measured);
        ASSERT_TRUE(result.measurement);
        EXPECT_NEAR(result.measurement->back.x, 3.8f, 0.01f);
        EXPECT_NEAR(result.measurement->thicknessMm, 1.2f, 0.01f);
    }

    TEST(ThicknessEvaluator,
         MeasureWallThickness_InvalidStartOrUnboundedSolid_DoesNotReportMeasurement)
    {
        ShapeField const halfSpace = [](float3 const point) { return point.x; };
        auto const offSurface =
          measureWallThickness(halfSpace, {0.1f, 0.f, 0.f}, {1.f, 0.f, 0.f}, 1.f, 4.f);
        auto const reversedNormal =
          measureWallThickness(halfSpace, {0.f, 0.f, 0.f}, {-1.f, 0.f, 0.f}, 1.f, 4.f);
        auto const unbounded =
          measureWallThickness(halfSpace, {0.f, 0.f, 0.f}, {1.f, 0.f, 0.f}, 1.f, 4.f);

        EXPECT_EQ(offSurface.status, ThicknessStatus::OffSurface);
        EXPECT_EQ(reversedNormal.status, ThicknessStatus::NoInteriorStart);
        EXPECT_EQ(unbounded.status, ThicknessStatus::NoExit);
        EXPECT_FALSE(unbounded.measurement);
    }

    TEST(ThicknessEvaluator, FindSurfaceCrossing_ScaledField_RefinesFirstSampledSignChange)
    {
        ShapeField const field = [](float3 const point) { return (1.1234f - point.z) * 50.f; };
        SurfaceRay const ray{{0.f, 0.f, 0.f}, {0.f, 0.f, 7.f}, 4.f};

        auto const result = findSurfaceCrossing(field, ray);

        ASSERT_EQ(result.status, SurfaceSearchStatus::Hit);
        ASSERT_TRUE(result.crossing);
        EXPECT_NEAR(result.crossing->distanceMm, 1.1234f, 0.001f);
        EXPECT_NEAR(result.crossing->point.z, 1.1234f, 0.001f);
    }

    TEST(ThicknessEvaluator, FindSurfaceCrossing_NonFiniteFieldOrSampleLimit_ReturnsExplicitFailure)
    {
        ShapeField const field = [](float3 const point)
        { return point.x > 0.f ? std::numeric_limits<float>::quiet_NaN() : 1.f; };
        ShapeField const constant = [](float3) { return 1.f; };
        SurfaceRay const ray{{0.f, 0.f, 0.f}, {1.f, 0.f, 0.f}, 4.f};

        EXPECT_EQ(findSurfaceCrossing(field, ray).status, SurfaceSearchStatus::NonFiniteField);
        EXPECT_EQ(findSurfaceCrossing(constant, ray, {.maxSamples = 2}).status,
                  SurfaceSearchStatus::SampleBudgetExhausted);
        EXPECT_THROW(std::ignore = findSurfaceCrossing(field, {{}, {}, 1.f}),
                     std::invalid_argument);
    }

    TEST(ThicknessEvaluator, ScanWallThickness_BoundedPlate_FindsThinRegionAndReportsCoverage)
    {
        ShapeField const field = [](float3 const p)
        {
            return std::max(
              {std::abs(p.x - 0.6f) - 0.6f, std::abs(p.y) - 5.f, std::abs(p.z) - 5.f});
        };
        auto const normal = [](float3 const p) -> std::optional<float3>
        {
            if (std::abs(std::abs(p.x - 0.6f) - 0.6f) < 0.002f)
            {
                return float3{p.x < 0.6f ? -1.f : 1.f, 0.f, 0.f};
            }
            return std::nullopt;
        };

        auto const scan =
          scanWallThickness(field, normal, {0.f, -5.f, -5.f}, {1.2f, 5.f, 5.f}, 2.f, 2, {});

        EXPECT_EQ(scan.attemptedRays, 24u);
        EXPECT_EQ(scan.surfaceHits, 24u);
        EXPECT_EQ(scan.measuredPoints, 8u);
        EXPECT_EQ(scan.failedQueries, 16u);
        ASSERT_EQ(scan.thinnest.size(), 4u);
        EXPECT_TRUE(scan.thinnest.front().isBelowThreshold);
        EXPECT_NEAR(scan.thinnest.front().thicknessMm, 1.2f, 0.01f);
    }
}
