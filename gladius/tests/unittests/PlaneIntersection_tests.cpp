#include "compute/PlaneIntersection.h"
#include "design/ManufacturingValidator.h"

#include <algorithm>
#include <cmath>
#include <gtest/gtest.h>
#include <limits>
#include <stdexcept>
#include <vector>

namespace gladius::compute::tests
{
    namespace
    {
        [[nodiscard]] slicer::SdfGrid makeBoxSlice(float minX,
                                                   float minY,
                                                   float maxX,
                                                   float maxY,
                                                   float4 clippingArea,
                                                   int width,
                                                   int height)
        {
            slicer::SdfGrid grid;
            grid.width = width;
            grid.height = height;
            grid.clippingArea = clippingArea;
            grid.values.resize(static_cast<std::size_t>(width) * height);

            float const cx = 0.5f * (minX + maxX);
            float const cy = 0.5f * (minY + maxY);
            float const hx = 0.5f * (maxX - minX);
            float const hy = 0.5f * (maxY - minY);
            float const dx = grid.cellSizeX();
            float const dy = grid.cellSizeY();

            for (int y = 0; y < height; ++y)
            {
                float const wy = clippingArea.y + static_cast<float>(y) * dy;
                for (int x = 0; x < width; ++x)
                {
                    float const wx = clippingArea.x + static_cast<float>(x) * dx;
                    float const qx = std::abs(wx - cx) - hx;
                    float const qy = std::abs(wy - cy) - hy;
                    float const outside = std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f));
                    float const inside = std::min(std::max(qx, qy), 0.0f);
                    grid.values[static_cast<std::size_t>(y) * width + static_cast<std::size_t>(x)] =
                      outside + inside;
                }
            }
            return grid;
        }
    } // namespace

    TEST(PlaneIntersectionTests, ResolvePlaneIntersection_AxisPresets_ProduceOrthonormalBasisAndScaleMetadata)
    {
        RenderBounds const bounds{.min = {-10.0f, -20.0f, 0.0f}, .max = {10.0f, 20.0f, 30.0f}};

        PlaneIntersectionSpec spec;
        spec.preset = "xz";
        spec.offsetMm = 5.0f;
        spec.mode = PlaneIntersectionMode::DistanceField;
        spec.width = 512u;
        spec.height = 512u;

        auto const resolved = resolvePlaneIntersection(spec, bounds);

        EXPECT_EQ(resolved.camera.projection, ProjectionMode::Orthographic);
        EXPECT_NE(resolved.settings.flags & RENDER_FLAG_DISABLE_AO, 0u);
        EXPECT_NE(resolved.settings.flags & RENDER_FLAG_DISABLE_SHADOWS, 0u);
        EXPECT_EQ(resolved.settings.planeIntersectionMode, 2u);
        EXPECT_FLOAT_EQ(resolved.originMm[1], 5.0f);
        EXPECT_FLOAT_EQ(resolved.normal[1], -1.0f);
        EXPECT_GT(resolved.widthMm, 0.0f);
        EXPECT_GT(resolved.mmPerPixel, 0.0f);

        auto const meta = resolved.toMetadataJson();
        EXPECT_EQ(meta["mode"], "distance_field");
        EXPECT_NEAR(meta["mmPerPixel"].get<float>(), resolved.widthMm / 512.0f, 1.0e-5f);

        ASSERT_TRUE(meta.contains("cornersWorldMm"));
        auto const & corners = meta["cornersWorldMm"];
        ASSERT_TRUE(corners.contains("topLeft"));
        ASSERT_TRUE(corners.contains("topRight"));
        ASSERT_TRUE(corners.contains("bottomLeft"));
        ASSERT_TRUE(corners.contains("bottomRight"));
        float const halfW = 0.5f * resolved.widthMm;
        float const halfH = 0.5f * resolved.heightMm;
        EXPECT_NEAR(corners["topLeft"][0].get<float>(), resolved.originMm[0] - halfW, 1.0e-4f);
        EXPECT_NEAR(corners["topLeft"][1].get<float>(), 5.0f, 1.0e-4f);
        EXPECT_NEAR(corners["topLeft"][2].get<float>(), resolved.originMm[2] + halfH, 1.0e-4f);
        EXPECT_NEAR(corners["bottomRight"][0].get<float>(), resolved.originMm[0] + halfW, 1.0e-4f);
        EXPECT_NEAR(corners["bottomRight"][1].get<float>(), 5.0f, 1.0e-4f);
        EXPECT_NEAR(corners["bottomRight"][2].get<float>(), resolved.originMm[2] - halfH, 1.0e-4f);
    }

    TEST(PlaneIntersectionTests, ResolvePlaneIntersection_ArbitraryPlane_NormalizesBasisAndFitsBounds)
    {
        RenderBounds const bounds{.min = {0.0f, 0.0f, 0.0f}, .max = {20.0f, 20.0f, 20.0f}};

        PlaneIntersectionSpec spec;
        spec.originMm = {10.0f, 10.0f, 10.0f};
        spec.normal = {1.0f, 1.0f, 0.0f};
        spec.mode = PlaneIntersectionMode::Shaded;

        auto const resolved = resolvePlaneIntersection(spec, bounds);

        float const normalLen = std::sqrt(resolved.normal[0] * resolved.normal[0] +
                                          resolved.normal[1] * resolved.normal[1] +
                                          resolved.normal[2] * resolved.normal[2]);
        EXPECT_NEAR(normalLen, 1.0f, 1.0e-5f);
        EXPECT_EQ(resolved.settings.planeIntersectionMode, 1u);
        EXPECT_GE(resolved.widthMm, 20.0f);
    }

    TEST(PlaneIntersectionTests, ResolvePlaneIntersection_InvalidPresetOrZeroNormal_ThrowsInvalidArgument)
    {
        RenderBounds const bounds{.min = {0.0f, 0.0f, 0.0f}, .max = {10.0f, 10.0f, 10.0f}};

        PlaneIntersectionSpec badPreset;
        badPreset.preset = "diag";
        EXPECT_THROW((void) resolvePlaneIntersection(badPreset, bounds), std::invalid_argument);

        PlaneIntersectionSpec zeroNormal;
        zeroNormal.normal = {0.0f, 0.0f, 0.0f};
        EXPECT_THROW((void) resolvePlaneIntersection(zeroNormal, bounds), std::invalid_argument);
    }

    TEST(PlaneIntersectionTests, AnalyzeSdfSlices_ThinBoxWall_MeasuresThicknessAndVolume)
    {
        float4 const clip{-12.0f, -12.0f, 12.0f, 12.0f};
        std::vector<slicer::SdfGrid> slices;
        std::vector<float> heights;
        for (int i = 0; i < 6; ++i)
        {
            slices.push_back(makeBoxSlice(-1.0f, -8.0f, 1.0f, 8.0f, clip, 97, 97));
            heights.push_back(static_cast<float>(i) * 2.0f);
        }

        design::PrintabilityLimits limits;
        limits.minWallThicknessMm = 1.2;

        auto const report = design::ManufacturingValidator::analyzeSdfSlices(
          slices, heights, {-1.0, -8.0, 0.0}, {1.0, 8.0, 10.0}, limits);

        EXPECT_TRUE(report.hasSdfPlaneMetrics);
        EXPECT_FALSE(report.hasMeshMetrics);
        EXPECT_EQ(report.sliceCount, 6u);
        EXPECT_GT(report.volumeMm3, 0.0);
        EXPECT_NEAR(report.minWallThicknessMm, 2.0, 0.35);
        EXPECT_DOUBLE_EQ(report.overhangRatio, 0.0);
        EXPECT_TRUE(report.warnings.empty());
    }

    TEST(PlaneIntersectionTests, AnalyzeSdfSlices_UnsupportedOverhang_FlagsWarning)
    {
        float4 const clip{-15.0f, -15.0f, 15.0f, 15.0f};
        std::vector<slicer::SdfGrid> slices;
        std::vector<float> heights{0.0f, 2.0f, 4.0f};

        slices.push_back(makeBoxSlice(-2.0f, -2.0f, 2.0f, 2.0f, clip, 61, 61));
        slices.push_back(makeBoxSlice(-2.0f, -2.0f, 2.0f, 2.0f, clip, 61, 61));
        slices.push_back(makeBoxSlice(-10.0f, -2.0f, 10.0f, 2.0f, clip, 61, 61));

        design::PrintabilityLimits limits;
        limits.maxUnsupportedOverhangRatio = 0.1;

        auto const report = design::ManufacturingValidator::analyzeSdfSlices(
          slices, heights, {-10.0, -2.0, 0.0}, {10.0, 2.0, 4.0}, limits);

        EXPECT_TRUE(report.hasSdfPlaneMetrics);
        EXPECT_GT(report.unsupportedOverhangAreaMm2, 0.0);
        EXPECT_GT(report.overhangRatio, limits.maxUnsupportedOverhangRatio);
        EXPECT_FALSE(report.warnings.empty());
    }

    TEST(PlaneIntersectionTests, AnalyzeSdfSlices_NonFiniteSamples_DoesNotClaimMetrics)
    {
        float4 const clip{-12.0f, -12.0f, 12.0f, 12.0f};
        auto slice = makeBoxSlice(-1.0f, -1.0f, 1.0f, 1.0f, clip, 33, 33);
        slice.values[17] = std::numeric_limits<float>::quiet_NaN();

        auto const report = design::ManufacturingValidator::analyzeSdfSlices(
          {slice}, {0.0f}, {-2.0, -2.0, -1.0}, {2.0, 2.0, 1.0});

        EXPECT_FALSE(report.hasSdfPlaneMetrics);
        EXPECT_FALSE(report.hasMeshMetrics);
        ASSERT_FALSE(report.warnings.empty());
        EXPECT_NE(report.warnings.front().find("non-finite"), std::string::npos);
    }

    TEST(PlaneIntersectionTests, ComputePlaneIntersectionMetrics_NonFiniteSample_IsUnavailable)
    {
        std::vector<float> samples(9u, -1.0f);
        samples[4] = std::numeric_limits<float>::infinity();

        auto const metrics = computePlaneIntersectionMetrics(samples, 3u, 3u, 2.0f, 2.0f);

        EXPECT_FALSE(metrics.available);
    }

    TEST(PlaneIntersectionTests, ComputePlaneIntersectionMetrics_CircleSdf_MeasuresAreaAndContourLength)
    {
        constexpr std::uint32_t kSize = 129u;
        constexpr float kSpanMm = 20.0f;
        constexpr float kRadiusMm = 5.0f;
        std::vector<float> sdf(static_cast<std::size_t>(kSize) * kSize);
        for (std::uint32_t y = 0u; y < kSize; ++y)
        {
            float const wy =
              (static_cast<float>(y) / static_cast<float>(kSize - 1u) - 0.5f) * kSpanMm;
            for (std::uint32_t x = 0u; x < kSize; ++x)
            {
                float const wx =
                  (static_cast<float>(x) / static_cast<float>(kSize - 1u) - 0.5f) * kSpanMm;
                sdf[static_cast<std::size_t>(y) * kSize + x] = std::hypot(wx, wy) - kRadiusMm;
            }
        }

        auto const metrics =
          computePlaneIntersectionMetrics(sdf, kSize, kSize, kSpanMm, kSpanMm);

        EXPECT_TRUE(metrics.available);
        EXPECT_NEAR(metrics.filledAreaMm2, 3.14159265 * kRadiusMm * kRadiusMm, 0.5);
        EXPECT_NEAR(metrics.contourLengthMm, 2.0 * 3.14159265 * kRadiusMm, 0.25);
        EXPECT_NEAR(metrics.perimeterToAreaRatio, 2.0 / kRadiusMm, 0.02);
    }

    TEST(PlaneIntersectionTests, AnalyzeSdfSlices_ScaledSdf_NormalizesSlopeToPhysicalMm)
    {
        // Arrange: a 1.6 mm thick wall represented with a 1.6x scaled SDF (like a dense TPMS field)
        float4 const clip{-4.0f, -4.0f, 4.0f, 4.0f};
        auto makeScaledWallSlice = [&](float halfWidthMm, float fieldScale) {
            slicer::SdfGrid grid;
            grid.width = 97;
            grid.height = 97;
            grid.clippingArea = clip;
            grid.values.resize(static_cast<std::size_t>(grid.width) * grid.height);
            for (int y = 0; y < grid.height; ++y)
            {
                float const wy = clip.y + (clip.w - clip.y) * static_cast<float>(y) / (grid.height - 1);
                for (int x = 0; x < grid.width; ++x)
                {
                    float const wx = clip.x + (clip.z - clip.x) * static_cast<float>(x) / (grid.width - 1);
                    float const distMm = std::max(std::abs(wx) - halfWidthMm, std::abs(wy) - 3.5f);
                    grid.values[static_cast<std::size_t>(y) * grid.width + static_cast<std::size_t>(x)] =
                      distMm * fieldScale;
                }
            }
            return grid;
        };

        std::vector<slicer::SdfGrid> slices;
        std::vector<float> heights{0.0f, 2.0f, 4.0f};
        for (int i = 0; i < 3; ++i)
        {
            slices.push_back(makeScaledWallSlice(0.8f, 1.6f));
        }

        design::PrintabilityLimits limits;
        limits.minWallThicknessMm = 1.2;

        // Act
        auto const report = design::ManufacturingValidator::analyzeSdfSlices(
          slices, heights, {-4.0, -4.0, 0.0}, {4.0, 4.0, 4.0}, limits);

        // Assert: physical wall thickness is 1.6 mm (>= 1.2 mm), not 1.6 / 1.6 = 1.0 mm
        EXPECT_TRUE(report.hasSdfPlaneMetrics);
        EXPECT_NEAR(report.minWallThicknessMm, 1.6, 0.25);
        EXPECT_TRUE(report.warnings.empty());
    }
} // namespace gladius::compute::tests
