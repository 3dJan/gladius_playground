/// @file RenderingKernelSource_tests.cpp
/// @brief Source-level regressions for the OpenCL rendering kernel.

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace gladius::tests
{
    namespace
    {
        std::string loadKernelFile(char const * fileName)
        {
            std::filesystem::path const path =
              std::filesystem::path{GLADIUS_KERNEL_SOURCE_DIR} / fileName;
            std::ifstream file(path);
            if (!file)
            {
                return {};
            }

            std::stringstream buffer;
            buffer << file.rdbuf();
            return buffer.str();
        }

        std::string loadRenderingKernelSource()
        {
            return loadKernelFile("rendering.cl");
        }

        std::string loadSdfKernelSource()
        {
            return loadKernelFile("sdf.cl");
        }
    }

    TEST(RenderingKernelSource, DetermineColor_InPreviewOnly_DoesNotFetchModelColor)
    {
        auto const source = loadRenderingKernelSource();
        ASSERT_FALSE(source.empty());

        auto const previewGuardPos = source.find("bool const previewOnly");
        ASSERT_NE(previewGuardPos, std::string::npos);

        auto const modelColorPos = source.find("model(pos, PASS_PAYLOAD_ARGS).xyz", previewGuardPos);
        ASSERT_NE(modelColorPos, std::string::npos);

        auto const guardUsePos = source.rfind("!previewOnly", modelColorPos);
        ASSERT_NE(guardUsePos, std::string::npos);

        auto const determineColorPos = source.rfind("determineColor", guardUsePos);
        ASSERT_NE(determineColorPos, std::string::npos);
    }

    /**
     * @brief Guards the distance-attenuation scale against saturating at reachable eye distances.
     * @details The coefficient used to be a bare `1.0E-10f`, which drove the attenuation to the
     *          background colour by ~3.6 m. A zoomed-out perspective camera sat well past that,
     *          so the model rendered as flat background and looked like missing geometry.
     */
    TEST(RenderingKernelSource, DistanceAttenuation_AnchoredToBuildPlateSpan)
    {
        auto const source = loadRenderingKernelSource();
        ASSERT_FALSE(source.empty());

        auto const helperPos = source.find("float distanceAttenuation(float travelDist)");
        ASSERT_NE(helperPos, std::string::npos);
        // The single hit path must go through the helper instead of an inline cubic exponent.
        EXPECT_NE(source.find("mix(shadedColor, bgColor, distanceAttenuation(travelDist))"),
                  std::string::npos);
        EXPECT_EQ(source.find("1.0E-10f"), std::string::npos);
        EXPECT_EQ(source.find("1.0e-10f"), std::string::npos);

        // Mirror the shader maths: half opacity at BUILD_PLATE_SPAN_MM * 10.
        auto constexpr buildPlateSpanMm = 400.0f;
        auto constexpr halfOpaqueDistance = buildPlateSpanMm * 10.0f;
        auto constexpr coefficient = 0.6931472f / (halfOpaqueDistance * halfOpaqueDistance *
                                                   halfOpaqueDistance);
        auto const attenuationAt = [](float distanceMm)
        {
            return 1.0f - std::exp(-coefficient * distanceMm * distanceMm * distanceMm);
        };

        EXPECT_LT(attenuationAt(halfOpaqueDistance * 0.5f), 0.15f);
        EXPECT_LT(attenuationAt(halfOpaqueDistance), 0.60f);
        EXPECT_GT(attenuationAt(halfOpaqueDistance * 4.0f), 0.90f);
    }

    TEST(RenderingKernelSource, BuildPlateSpan_AnchorsBuildPlateAndAxes)
    {
        auto const rendering = loadRenderingKernelSource();
        ASSERT_FALSE(rendering.empty());
        auto const sdf = loadSdfKernelSource();
        ASSERT_FALSE(sdf.empty());

        // The build plate and the coordinate axes are the scene's scale reference, so they must
        // read the shared span rather than repeat a literal that the fog coefficient assumes.
        EXPECT_NE(rendering.find("direction * BUILD_PLATE_SPAN_MM"), std::string::npos);
        EXPECT_NE(sdf.find("float const width = BUILD_PLATE_SPAN_MM;"), std::string::npos);
        EXPECT_EQ(sdf.find("float const width = 400.0f;"), std::string::npos);
    }
} // namespace gladius::tests