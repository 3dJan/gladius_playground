#include "io/ImageNormalizer.h"

#include <gtest/gtest.h>

#include <lodepng.h>

#include <string>
#include <vector>

namespace gladius::tests
{
    namespace
    {
        /// @brief A real PNG of the given size, so the resize path is exercised on encoded bytes
        [[nodiscard]] std::vector<std::byte> makePng(unsigned width, unsigned height)
        {
            std::vector<unsigned char> rgba(
              static_cast<std::size_t>(width) * height * 4u, static_cast<unsigned char>(128));
            std::vector<unsigned char> png;
            lodepng::State state;
            state.encoder.zlibsettings.btype = 0;
            state.encoder.zlibsettings.use_lz77 = 0;
            state.encoder.auto_convert = 0;
            state.info_raw.colortype = LCT_RGBA;
            state.info_raw.bitdepth = 8;
            state.info_png.color.colortype = LCT_RGBA;
            state.info_png.color.bitdepth = 8;
            lodepng::encode(png, rgba, width, height, state);
            std::vector<std::byte> bytes(png.size());
            for (std::size_t i = 0; i < png.size(); ++i)
            {
                bytes[i] = static_cast<std::byte>(png[i]);
            }
            return bytes;
        }

        /// @brief Dimensions of an encoded PNG, read back so a resize can be verified
        [[nodiscard]] bool pngSize(std::vector<std::byte> const & bytes,
                                   unsigned & width,
                                   unsigned & height)
        {
            std::vector<unsigned char> rgba;
            unsigned w = 0;
            unsigned h = 0;
            unsigned const err = lodepng::decode(
              rgba,
              w,
              h,
              reinterpret_cast<unsigned char const *>(bytes.data()),
              bytes.size());
            if (err != 0)
            {
                return false;
            }
            width = w;
            height = h;
            return true;
        }
    } // namespace

    TEST(ImageSizeBudget, TargetLongEdge_OversizedPicture_ScalesToTheCap)
    {
        // Act
        auto const edge = gladius::io::ImageSizeBudget::targetLongEdge(2048u, 1024u);

        // Assert: the long edge lands on the cap and the aspect ratio is preserved by the caller
        EXPECT_EQ(edge, gladius::io::ImageSizeBudget::kMaxImageDimension);
        EXPECT_TRUE(gladius::io::ImageSizeBudget::needsDownscale(2048u, 1024u));
    }

    TEST(ImageSizeBudget, TargetLongEdge_SmallPicture_IsLeftAlone)
    {
        // Act / Assert: a picture inside the cap needs no downscale and reports its own longest edge
        EXPECT_FALSE(gladius::io::ImageSizeBudget::needsDownscale(512u, 512u));
        EXPECT_EQ(gladius::io::ImageSizeBudget::targetLongEdge(512u, 512u), 512u);
    }

    TEST(NormaliseImageForRequest, OversizedPng_IsDownscaledToTheCap)
    {
        // Arrange
        auto const original = makePng(2048u, 1024u);

        // Act
        auto const normalised = gladius::io::normaliseImageForRequest(original, "image/png");

        // Assert: smaller, still a picture, and within the pixel cap
        ASSERT_TRUE(normalised.resized);
        EXPECT_LT(normalised.bytes.size(), original.size());
        EXPECT_EQ(normalised.mimeType, "image/png");
        unsigned w = 0;
        unsigned h = 0;
        ASSERT_TRUE(pngSize(normalised.bytes, w, h));
        EXPECT_EQ(std::max(w, h), gladius::io::ImageSizeBudget::kMaxImageDimension);
        EXPECT_EQ(normalised.longEdge, gladius::io::ImageSizeBudget::kMaxImageDimension);
    }

    TEST(NormaliseImageForRequest, SmallPng_IsReturnedUnchanged)
    {
        // Arrange
        auto const original = makePng(256u, 256u);

        // Act
        auto const normalised = gladius::io::normaliseImageForRequest(original, "image/png");

        // Assert: nothing to gain, so the picked bytes stay the sent bytes
        EXPECT_FALSE(normalised.resized);
        EXPECT_EQ(normalised.bytes, original);
        EXPECT_EQ(normalised.mimeType, "image/png");
    }

    TEST(NormaliseImageForRequest, UndecodableBytes_ArePassedThroughUnchanged)
    {
        // Arrange: existing tests and malformed attachments hand over bytes that are not an image
        std::vector<std::byte> const junk{std::byte{1}, std::byte{2}, std::byte{3}};

        // Act
        auto const normalised = gladius::io::normaliseImageForRequest(junk, "image/jpeg");

        // Assert: the failure stays the provider's to report, not a silently empty picture
        EXPECT_FALSE(normalised.resized);
        EXPECT_EQ(normalised.bytes, junk);
        EXPECT_EQ(normalised.mimeType, "image/jpeg");
        EXPECT_EQ(normalised.longEdge, 0u);
    }

    TEST(FitImagesToAggregateBudget, OverBudgetBatch_IsShrunkToFit)
    {
        // Arrange: four pictures that together weigh far more than the budget allows
        std::vector<gladius::io::ImageNormalisation> images;
        for (int i = 0; i < 4; ++i)
        {
            images.push_back(
              gladius::io::ImageNormalisation{makePng(2048u, 2048u), "image/png", false, 0u});
        }
        auto const total = [&images]() {
            std::size_t sum = 0;
            for (auto const & image : images)
            {
                sum += image.bytes.size();
            }
            return sum;
        };
        ASSERT_GT(total(), gladius::io::ImageSizeBudget::kMaxAggregateImageBytes);

        // Act
        auto const fitted = gladius::io::fitImagesToAggregateBudget(images);

        // Assert: the batch now fits, and every picture is still a picture
        EXPECT_TRUE(fitted);
        EXPECT_LE(total(), gladius::io::ImageSizeBudget::kMaxAggregateImageBytes);
        for (auto const & image : images)
        {
            unsigned w = 0;
            unsigned h = 0;
            EXPECT_TRUE(pngSize(image.bytes, w, h));
        }
    }

    TEST(FitImagesToAggregateBudget, WithinBudgetBatch_IsUntouched)
    {
        // Arrange
        std::vector<gladius::io::ImageNormalisation> images;
        images.push_back(
          gladius::io::ImageNormalisation{makePng(256u, 256u), "image/png", false, 0u});

        // Act
        auto const fitted = gladius::io::fitImagesToAggregateBudget(images);

        // Assert: a batch that already fits is not rewritten
        EXPECT_TRUE(fitted);
        EXPECT_FALSE(images.front().resized);
        EXPECT_EQ(images.front().longEdge, 0u);
    }

    TEST(FitImagesToAggregateBudget, UndecodableImages_Alone_ReportTheBudgetAsExceeded)
    {
        // Arrange: bytes that cannot be shrunk must still be counted against the budget
        std::vector<gladius::io::ImageNormalisation> images;
        for (int i = 0; i < 3; ++i)
        {
            std::vector<std::byte> junk(
              gladius::io::ImageSizeBudget::kMaxAggregateImageBytes, std::byte{7});
            images.push_back(
              gladius::io::ImageNormalisation{std::move(junk), "image/png", false, 0u});
        }

        // Act
        auto const fitted = gladius::io::fitImagesToAggregateBudget(images);

        // Assert: the caller is told the request is still too large rather than silently sending it
        EXPECT_FALSE(fitted);
    }
} // namespace gladius::tests