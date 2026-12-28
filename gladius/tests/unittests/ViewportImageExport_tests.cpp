#include "io/MeshExportJob.h"
#include "io/ViewportImageExport.h"
#include "kernel/types.h"
#include "ui/ViewportPickComment.h"

#include <gtest/gtest.h>
#include <lodepng.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace gladius::io::tests
{
    namespace
    {
        compute::RenderRequest makeRenderRequest()
        {
            compute::RenderRequest request;
            request.viewport = {.width = 1920u, .height = 1080u, .firstRow = 0u, .endRow = 1080u};
            request.settings.flags |= static_cast<std::uint32_t>(RF_USE_PRECOMPUTED_SDF) |
                                      compute::RENDER_FLAG_FAST_SHADOW |
                                      compute::RENDER_FLAG_FAST_AO |
                                      compute::RENDER_FLAG_DISABLE_SHADOWS |
                                      compute::RENDER_FLAG_DISABLE_AO;
            request.settings.mode = compute::RenderMode::PrecomputedSdf;
            request.settings.maxRaySteps = 1024u;
            request.settings.previewMaxRaySteps = 128u;
            request.settings.ambientOcclusionEnabled = false;
            request.settings.shadowsEnabled = false;
            request.settings.shadowTapCount = 8u;
            return request;
        }

        std::filesystem::path makeTemporaryPngPath()
        {
            auto const uniqueSuffix = std::chrono::steady_clock::now().time_since_epoch().count();
            return std::filesystem::temp_directory_path() /
                   ("gladius_viewport_image_" + std::to_string(uniqueSuffix) + ".png");
        }
    }

    TEST(ViewportPickComment, MakeSurfacePickRay_OffsetWideImage_HitsExpectedWorldPoint)
    {
        ImVec2 const min{100.f, 50.f};
        ImVec2 const max{500.f, 250.f};
        ImVec2 const pixel{400.f, 100.f};
        compute::RenderBounds const bounds{{-10.f, -10.f, -1.f}, {10.f, 10.f, 1.f}};
        compute::RenderCamera camera{.eyePosition = {0.f, 0.f, 10.f},
                                     .forwardDirection = {0.f, 0.f, -1.f},
                                     .rightDirection = {1.f, 0.f, 0.f},
                                     .upDirection = {0.f, 1.f, 0.f}};
        nodes::ShapeField const plane = [](nodes::float3 const p) { return p.z; };
        for (auto const mode : {compute::ProjectionMode::Perspective,
                                compute::ProjectionMode::Orthographic})
        {
            camera.projection = mode;
            auto const ray = ui::makeSurfacePickRay(pixel, min, max, camera, 2.f, bounds);
            ASSERT_TRUE(ray);
            auto const hit = nodes::findSurfaceCrossing(plane, *ray);
            ASSERT_TRUE(hit.crossing);
            auto const expected = mode == compute::ProjectionMode::Perspective ? 5.f : 0.5f;
            EXPECT_NEAR(hit.crossing->point.x, expected, 0.001f);
            EXPECT_NEAR(hit.crossing->point.y, expected * 0.5f, 0.001f);
            EXPECT_NEAR(hit.crossing->point.z, 0.f, 0.001f);
        }

        EXPECT_FALSE(ui::makeSurfacePickRay(max, min, max, camera, 2.f, bounds));
        camera.projection = compute::ProjectionMode::Perspective;
        compute::RenderBounds const narrow{{-1.f, -1.f, -1.f}, {1.f, 1.f, 1.f}};
        EXPECT_FALSE(ui::makeSurfacePickRay(pixel, min, max, camera, 2.f, narrow));
    }

    TEST(ViewportPickComment, ProjectSurfacePointToImage_OffsetWideImage_RoundTripsPickRay)
    {
        ImVec2 const min{100.f, 50.f};
        ImVec2 const max{500.f, 250.f};
        ImVec2 const pixel{400.f, 100.f};
        compute::RenderBounds const bounds{{-10.f, -10.f, -1.f}, {10.f, 10.f, 1.f}};
        compute::RenderCamera camera{.eyePosition = {0.f, 0.f, 10.f},
                                     .forwardDirection = {0.f, 0.f, -1.f},
                                     .rightDirection = {1.f, 0.f, 0.f},
                                     .upDirection = {0.f, 1.f, 0.f}};
        nodes::ShapeField const plane = [](nodes::float3 const p) { return p.z; };
        for (auto const mode : {compute::ProjectionMode::Perspective,
                                compute::ProjectionMode::Orthographic})
        {
            camera.projection = mode;
            auto const ray = ui::makeSurfacePickRay(pixel, min, max, camera, 2.f, bounds);
            ASSERT_TRUE(ray);
            auto const hit = nodes::findSurfaceCrossing(plane, *ray);
            ASSERT_TRUE(hit.crossing);
            auto const projected = ui::projectSurfacePointToImage(
              hit.crossing->point, min, max, camera, 2.f);
            ASSERT_TRUE(projected);
            EXPECT_NEAR(projected->x, pixel.x, 1.e-3f);
            EXPECT_NEAR(projected->y, pixel.y, 1.e-3f);

            ImVec2 const resizedMin{50.f, 20.f};
            ImVec2 const resizedMax{650.f, 320.f};
            auto const reprojected = ui::projectSurfacePointToImage(
              hit.crossing->point, resizedMin, resizedMax, camera, 2.f);
            ASSERT_TRUE(reprojected);
            auto const reprojectedRay =
              ui::makeSurfacePickRay(*reprojected, resizedMin, resizedMax, camera, 2.f, bounds);
            ASSERT_TRUE(reprojectedRay);
            auto const reprojectedHit = nodes::findSurfaceCrossing(plane, *reprojectedRay);
            ASSERT_TRUE(reprojectedHit.crossing);
            EXPECT_NEAR(reprojectedHit.crossing->point.x, hit.crossing->point.x, 1.e-3f);
            EXPECT_NEAR(reprojectedHit.crossing->point.y, hit.crossing->point.y, 1.e-3f);
            EXPECT_NEAR(reprojectedHit.crossing->point.z, hit.crossing->point.z, 1.e-3f);
        }

        camera.projection = compute::ProjectionMode::Perspective;
        EXPECT_FALSE(ui::projectSurfacePointToImage({20.f, 0.f, 0.f}, min, max, camera, 2.f));
        EXPECT_FALSE(ui::projectSurfacePointToImage({0.f, 0.f, 11.f}, min, max, camera, 2.f));
        camera.projection = compute::ProjectionMode::Orthographic;
        EXPECT_FALSE(ui::projectSurfacePointToImage({0.f, 0.f, 11.f}, min, max, camera, 2.f));
        EXPECT_TRUE(ui::projectSurfacePointToImage({0.f, 0.f, 0.f}, min, max, camera, 2.f));
        EXPECT_FALSE(ui::projectSurfacePointToImage({0.f, 0.f, 0.f}, min, max, camera, 0.f));
    }

    TEST(ViewportImageExport, Dimensions_EnforcesResolutionLimit)
    {
        EXPECT_FALSE(isValidViewportImageDimensions({0u, 1080u}));
        EXPECT_TRUE(isValidViewportImageDimensions({7680u, 4320u}));
        EXPECT_FALSE(isValidViewportImageDimensions({7681u, 4320u}));
        EXPECT_FALSE(isValidViewportImageDimensions({7680u, 4321u}));
    }

    TEST(ViewportImageExport, Request_UsesHighQualitySupersampledSettings)
    {
        auto request = makeViewportImageRenderRequest(makeRenderRequest(), {1920u, 1080u});

        EXPECT_EQ(request.viewport.width, 2688u);
        EXPECT_EQ(request.viewport.height, 1512u);
        EXPECT_EQ(request.viewport.firstRow, 0u);
        EXPECT_EQ(request.viewport.endRow, 1512u);
        EXPECT_EQ(request.settings.mode, compute::RenderMode::FullModel);
        EXPECT_EQ(request.settings.maxRaySteps, compute::MAX_RAY_STEPS);
        EXPECT_EQ(request.settings.previewMaxRaySteps, compute::MAX_RAY_STEPS);
        EXPECT_EQ(request.settings.shadowTapCount, compute::DEFAULT_SHADOW_TAPS);
        EXPECT_EQ(request.settings.aoTapCount, compute::DEFAULT_AO_TAPS);
        EXPECT_TRUE(request.settings.shadowsEnabled);
        EXPECT_TRUE(request.settings.ambientOcclusionEnabled);
        EXPECT_FALSE(request.skipCpuReadback);
        EXPECT_FALSE(request.collectGpuTiming);
        EXPECT_FALSE(request.collectMetrics);
        EXPECT_EQ(request.maxPixelsPerDispatch, VIEWPORT_IMAGE_DISPATCH_PIXEL_BUDGET);
        EXPECT_EQ(request.settings.flags &
                    (static_cast<std::uint32_t>(RF_USE_PRECOMPUTED_SDF) |
                     compute::RENDER_FLAG_FAST_SHADOW | compute::RENDER_FLAG_FAST_AO |
                     compute::RENDER_FLAG_DISABLE_SHADOWS | compute::RENDER_FLAG_DISABLE_AO),
                  0u);
    }

    TEST(ViewportImageExport, TileLayout_CoversMaximumSupersampledFrameWithSafeChunks)
    {
        constexpr ViewportImageDimensions renderDimensions{10752u, 6048u};
        auto const tiles = makeViewportImageTileLayout(renderDimensions);
        auto request = makeRenderRequest();
        request.viewport = {.width = renderDimensions.width,
                            .height = renderDimensions.height,
                            .firstRow = 0u,
                            .endRow = renderDimensions.height};
        auto const maxTilePixels =
          static_cast<std::uint64_t>(MAX_VIEWPORT_IMAGE_TILE_DIMENSION) *
          MAX_VIEWPORT_IMAGE_TILE_DIMENSION;
        std::uint64_t totalPixels = 0u;
        std::uint32_t currentTop = 0u;
        std::uint32_t nextLeft = 0u;
        std::uint32_t currentRowHeight = 0u;
        bool firstTile = true;

        ASSERT_EQ(tiles.size(), 18u);
        for (auto const & tile : tiles)
        {
            EXPECT_LE(tile.dimensions.width, MAX_VIEWPORT_IMAGE_TILE_DIMENSION);
            EXPECT_LE(tile.dimensions.height, MAX_VIEWPORT_IMAGE_TILE_DIMENSION);
            EXPECT_LE(static_cast<std::uint64_t>(tile.dimensions.width) * tile.dimensions.height,
                      maxTilePixels);
            EXPECT_LE(tile.left + tile.dimensions.width, renderDimensions.width);
            EXPECT_LE(tile.top + tile.dimensions.height, renderDimensions.height);

            if (firstTile || tile.top != currentTop)
            {
                if (!firstTile)
                {
                    EXPECT_EQ(nextLeft, renderDimensions.width);
                    EXPECT_EQ(tile.top, currentTop + currentRowHeight);
                }
                currentTop = tile.top;
                currentRowHeight = tile.dimensions.height;
                nextLeft = 0u;
            }

            EXPECT_EQ(tile.left, nextLeft);
            EXPECT_EQ(tile.dimensions.height, currentRowHeight);
            auto const tileRequest = makeViewportImageTileRenderRequest(
              request, tile.left, tile.top, tile.dimensions);
            EXPECT_TRUE(tileRequest.isValid());
            nextLeft += tile.dimensions.width;
            totalPixels +=
              static_cast<std::uint64_t>(tile.dimensions.width) * tile.dimensions.height;
            firstTile = false;
        }

        EXPECT_EQ(nextLeft, renderDimensions.width);
        EXPECT_EQ(currentTop + currentRowHeight, renderDimensions.height);
        EXPECT_EQ(totalPixels,
                  static_cast<std::uint64_t>(renderDimensions.width) * renderDimensions.height);
    }

    TEST(ViewportImageExport, TileRequest_PreservesPerspectivePixelRays)
    {
        auto request = makeRenderRequest();
        request.viewport = {.width = 5u, .height = 3u, .firstRow = 0u, .endRow = 3u};
        request.frustum = {.horizontalScale = 0.8f, .verticalScale = 0.6f};
        auto const tile =
          makeViewportImageTileRenderRequest(request, 1u, 1u, {3u, 2u});

        ASSERT_TRUE(tile.isValid());
        EXPECT_EQ(tile.viewport.width, 3u);
        EXPECT_EQ(tile.viewport.height, 2u);
        for (std::uint32_t y = 0u; y < tile.viewport.height; ++y)
        {
            auto const fullScreenY = 0.5f - static_cast<float>(y + 1u) / 2.0f;
            auto const tileScreenY = 0.5f - static_cast<float>(y) /
                                                    static_cast<float>(tile.viewport.height - 1u);
            for (std::uint32_t x = 0u; x < tile.viewport.width; ++x)
            {
                auto const fullScreenX = static_cast<float>(x + 1u) / 4.0f - 0.5f;
                auto const tileScreenX =
                  static_cast<float>(x) / static_cast<float>(tile.viewport.width - 1u) - 0.5f;
                for (std::size_t axis = 0u; axis < 3u; ++axis)
                {
                    auto const expected =
                      request.camera.forwardDirection[axis] +
                      request.camera.rightDirection[axis] *
                        (fullScreenX * request.frustum.horizontalScale) +
                      request.camera.upDirection[axis] *
                        (fullScreenY * request.frustum.verticalScale);
                    auto const actual =
                      tile.camera.forwardDirection[axis] +
                      tile.camera.rightDirection[axis] *
                        (tileScreenX * tile.frustum.horizontalScale) +
                      tile.camera.upDirection[axis] *
                        (tileScreenY * tile.frustum.verticalScale);
                    EXPECT_NEAR(actual, expected, 1.0e-6f);
                }
            }
        }
    }

    TEST(ViewportImageExport, TileRequest_PreservesOrthographicPixelOrigins)
    {
        auto request = makeRenderRequest();
        request.camera.projection = compute::ProjectionMode::Orthographic;
        request.viewport = {.width = 5u, .height = 3u, .firstRow = 0u, .endRow = 3u};
        request.frustum = {.horizontalScale = 0.8f, .verticalScale = 0.6f};
        auto const tile =
          makeViewportImageTileRenderRequest(request, 1u, 1u, {3u, 2u});

        ASSERT_TRUE(tile.isValid());
        for (std::uint32_t y = 0u; y < tile.viewport.height; ++y)
        {
            auto const fullScreenY = 0.5f - static_cast<float>(y + 1u) / 2.0f;
            auto const tileScreenY = 0.5f - static_cast<float>(y) /
                                                    static_cast<float>(tile.viewport.height - 1u);
            for (std::uint32_t x = 0u; x < tile.viewport.width; ++x)
            {
                auto const fullScreenX = static_cast<float>(x + 1u) / 4.0f - 0.5f;
                auto const tileScreenX =
                  static_cast<float>(x) / static_cast<float>(tile.viewport.width - 1u) - 0.5f;
                for (std::size_t axis = 0u; axis < 3u; ++axis)
                {
                    auto const expected =
                      request.camera.eyePosition[axis] +
                      request.camera.rightDirection[axis] *
                        (fullScreenX * request.frustum.horizontalScale) +
                      request.camera.upDirection[axis] *
                        (fullScreenY * request.frustum.verticalScale);
                    auto const actual =
                      tile.camera.eyePosition[axis] +
                      tile.camera.rightDirection[axis] *
                        (tileScreenX * tile.frustum.horizontalScale) +
                      tile.camera.upDirection[axis] *
                        (tileScreenY * tile.frustum.verticalScale);
                    EXPECT_NEAR(actual, expected, 1.0e-6f);
                }
            }
        }
    }

    TEST(ViewportImageExport, WritePng_DownsamplesAndProducesDecodableImage)
    {
        compute::RenderFrame const frame{.width = 2u,
                                         .height = 2u,
                                         .firstRow = 0u,
                                         .endRow = 2u,
                                         .pixels = {0xff0000ffu,
                                                    0xff00ff00u,
                                                    0xffff0000u,
                                                    0xffffffffu}};
        auto const outputPath = makeTemporaryPngPath();

        ASSERT_NO_THROW(writeViewportImagePng(frame, {1u, 1u}, outputPath, {}, {}));

        std::vector<unsigned char> decoded;
        unsigned width = 0u;
        unsigned height = 0u;
        auto const error = lodepng::decode(decoded, width, height, outputPath.string());
        std::error_code removeError;
        std::filesystem::remove(outputPath, removeError);

        ASSERT_EQ(error, 0u) << lodepng_error_text(error);
        EXPECT_EQ(width, 1u);
        EXPECT_EQ(height, 1u);
        ASSERT_EQ(decoded.size(), 4u);
        EXPECT_EQ(decoded[0], 128u);
        EXPECT_EQ(decoded[1], 128u);
        EXPECT_EQ(decoded[2], 128u);
        EXPECT_EQ(decoded[3], 255u);
    }

    TEST(ViewportImageExport, WritePng_CancellationRemovesPartialFile)
    {
        compute::RenderFrame const frame{.width = 2u,
                                         .height = 2u,
                                         .firstRow = 0u,
                                         .endRow = 2u,
                                         .pixels = {0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu}};
        auto const outputPath = makeTemporaryPngPath();

        EXPECT_THROW(writeViewportImagePng(
                       frame, {1u, 1u}, outputPath, [] { return true; }, {}),
                     MeshExportCancelled);
        EXPECT_FALSE(std::filesystem::exists(outputPath));
    }
}
