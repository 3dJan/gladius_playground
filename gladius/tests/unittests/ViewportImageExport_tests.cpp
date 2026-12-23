#include "io/MeshExportJob.h"
#include "io/ViewportImageExport.h"
#include "kernel/types.h"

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
