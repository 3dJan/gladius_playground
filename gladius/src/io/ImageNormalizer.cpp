#include "ImageNormalizer.h"

// stb_image is declaration-only here: the composer already owns its implementation, and a second
// one would be a duplicate symbol at link time. The resize and encode implementations are owned by
// this file on purpose, because both keep internal state at file scope.
#if defined(__has_include) && __has_include(<stb_image.h>)
#define GLADIUS_NORMALIZER_HAS_STB 1
#include <stb_image.h>
#else
#define GLADIUS_NORMALIZER_HAS_STB 0
#include <lodepng.h>
#endif

#if GLADIUS_NORMALIZER_HAS_STB && defined(__has_include) && __has_include(<stb_image_resize2.h>)
#define GLADIUS_NORMALIZER_HAS_RESIZE 1
#define STB_IMAGE_RESIZE_STATIC
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include <stb_image_resize2.h>
#else
#define GLADIUS_NORMALIZER_HAS_RESIZE 0
#endif

#if GLADIUS_NORMALIZER_HAS_STB && defined(__has_include) && __has_include(<stb_image_write.h>)
#define GLADIUS_NORMALIZER_HAS_WRITE 1
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>
#else
#define GLADIUS_NORMALIZER_HAS_WRITE 0
#endif

#include <algorithm>
#include <limits>
#include <string>

namespace gladius::io
{
    namespace
    {
        /// @brief Decodes encoded bytes into packed RGBA, 0 and 0 when the bytes are not an image
        /// @details Undecodable input is normal, not exceptional: the composer accepts whatever the
        ///          user drops on it and the agent receives whatever a tool produced.
        [[nodiscard]] bool decodeToRgba(std::vector<std::byte> const & bytes,
                                        std::vector<unsigned char> & rgba,
                                        unsigned & width,
                                        unsigned & height)
        {
            rgba.clear();
            width = 0;
            height = 0;
            if (bytes.empty()
                || bytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
            {
                return false;
            }
#if GLADIUS_NORMALIZER_HAS_STB
            int w = 0;
            int h = 0;
            int channels = 0;
            unsigned char * decoded = stbi_load_from_memory(
              reinterpret_cast<stbi_uc const *>(bytes.data()),
              static_cast<int>(bytes.size()),
              &w,
              &h,
              &channels,
              4);
            if (decoded == nullptr || w <= 0 || h <= 0)
            {
                return false;
            }
            rgba.assign(decoded,
                        decoded + static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
            stbi_image_free(decoded);
            width = static_cast<unsigned>(w);
            height = static_cast<unsigned>(h);
            return true;
#else
            unsigned w = 0;
            unsigned h = 0;
            unsigned const err = lodepng::decode(
              rgba,
              w,
              h,
              reinterpret_cast<unsigned char const *>(bytes.data()),
              bytes.size());
            if (err != 0 || w == 0 || h == 0)
            {
                rgba.clear();
                return false;
            }
            width = w;
            height = h;
            return true;
#endif
        }

        /// @brief Packs RGBA pixels back into the byte form the conversation stores
        [[nodiscard]] std::vector<std::byte> toBytes(std::vector<unsigned char> const & rgba)
        {
            std::vector<std::byte> out(rgba.size());
            for (std::size_t i = 0; i < rgba.size(); ++i)
            {
                out[i] = static_cast<std::byte>(rgba[i]);
            }
            return out;
        }

        /// @brief Rescales RGBA pixels to a smaller size, keeping the aspect ratio
        /// @details Only the stb backend can resample; lodepng decodes and encodes but has no
        ///          resize, so the caller keeps the original pixels there and lets the aggregate
        ///          budget decide instead.
        [[nodiscard]] bool resizeRgba(std::vector<unsigned char> const & in,
                                      unsigned inWidth,
                                      unsigned inHeight,
                                      unsigned outWidth,
                                      unsigned outHeight,
                                      std::vector<unsigned char> & out)
        {
#if GLADIUS_NORMALIZER_HAS_RESIZE
            out.assign(static_cast<std::size_t>(outWidth) * static_cast<std::size_t>(outHeight) * 4u,
                       0);
            auto const ok = stbir_resize_uint8_srgb(in.data(),
                                                   static_cast<int>(inWidth),
                                                   static_cast<int>(inHeight),
                                                   0,
                                                   out.data(),
                                                   static_cast<int>(outWidth),
                                                   static_cast<int>(outHeight),
                                                   0,
                                                   STBIR_4CHANNEL)
                         != nullptr;
            if (!ok)
            {
                out.clear();
            }
            return ok;
#else
            (void) in;
            (void) inWidth;
            (void) inHeight;
            (void) outWidth;
            (void) outHeight;
            (void) out;
            return false;
#endif
        }

        /// @brief Encodes RGBA pixels as a PNG, empty when no encoder is available
        [[nodiscard]] std::vector<unsigned char> encodePng(std::vector<unsigned char> const & rgba,
                                                           unsigned width,
                                                           unsigned height)
        {
            std::vector<unsigned char> png;
#if GLADIUS_NORMALIZER_HAS_WRITE
            auto const stride = static_cast<int>(width) * 4;
            auto const * scanlines = rgba.data();
            stbi_write_png_to_func(
              [](void * context, void * data, int size) {
                  auto * out = static_cast<std::vector<unsigned char> *>(context);
                  auto * src = static_cast<unsigned char *>(data);
                  out->insert(out->end(), src, src + size);
              },
              &png,
              static_cast<int>(width),
              static_cast<int>(height),
              4,
              scanlines,
              stride);
#elif !GLADIUS_NORMALIZER_HAS_STB
            lodepng::encode(png, rgba, width, height, LCT_RGBA, 8);
#endif
            return png;
        }
    } // namespace

    unsigned ImageSizeBudget::targetLongEdge(unsigned width, unsigned height) noexcept
    {
        unsigned const longest = std::max(width, height);
        if (longest <= kMaxImageDimension)
        {
            return longest;
        }
        // Scale both edges by one factor so the picture is not stretched, and never round up into
        // the cap: an edge that lands back on the limit would need resizing again.
        auto const factor
          = static_cast<double>(kMaxImageDimension) / static_cast<double>(longest);
        auto const scaled = static_cast<unsigned>(static_cast<double>(longest) * factor);
        return std::max(1u, std::min(scaled, kMaxImageDimension));
    }

    std::string ImageSizeBudget::aggregateLimitDescription()
    {
        return "6 MB of images per request";
    }

    ImageNormalisation normaliseImageForRequest(std::vector<std::byte> const & bytes,
                                                std::string const & mimeType)
    {
        ImageNormalisation result;
        result.bytes = bytes;
        result.mimeType = mimeType.empty() ? "image/png" : mimeType;

        std::vector<unsigned char> rgba;
        unsigned width = 0;
        unsigned height = 0;
        if (!decodeToRgba(bytes, rgba, width, height))
        {
            return result;
        }
        result.longEdge = std::max(width, height);

        unsigned const target
          = ImageSizeBudget::targetLongEdge(width, height);
        if (target == std::max(width, height))
        {
            return result; // Already within the pixel budget: the picked bytes stay the sent bytes.
        }

        auto const scale = static_cast<double>(target) / static_cast<double>(result.longEdge);
        auto const outWidth = std::max(1u, static_cast<unsigned>(static_cast<double>(width) * scale));
        auto const outHeight
          = std::max(1u, static_cast<unsigned>(static_cast<double>(height) * scale));

        std::vector<unsigned char> resized;
        if (!resizeRgba(rgba, width, height, outWidth, outHeight, resized))
        {
            return result; // No resampler on this backend: leave the picture alone.
        }

        auto const png = encodePng(resized, outWidth, outHeight);
        if (png.empty())
        {
            return result;
        }
        result.bytes = toBytes(png);
        result.mimeType = "image/png";
        result.resized = true;
        result.longEdge = target;
        return result;
    }

    bool fitImagesToAggregateBudget(std::vector<ImageNormalisation> & images)
    {
        auto totalBytes = [&images]() {
            std::size_t total = 0;
            for (auto const & image : images)
            {
                total += image.bytes.size();
            }
            return total;
        };
        if (totalBytes() <= ImageSizeBudget::kMaxAggregateImageBytes)
        {
            return true;
        }

        // Shrink the heaviest picture first: a few large images are what overflow the budget, and
        // taking the smallest one first would leave the request oversized for many more passes.
        for (bool progress = true; progress && !images.empty();)
        {
            progress = false;
            std::size_t heaviest = 0;
            for (std::size_t i = 1; i < images.size(); ++i)
            {
                if (images[i].bytes.size() > images[heaviest].bytes.size())
                {
                    heaviest = i;
                }
            }
            if (images.size() == 1u)
            {
                heaviest = 0; // The only picture is the one being attached; it has to give.
            }
            auto const shrunk = normaliseImageForRequest(images[heaviest].bytes, "image/png");
            if (!shrunk.resized || shrunk.bytes.size() >= images[heaviest].bytes.size())
            {
                break; // Nothing left to give: an undecodable or already-smallest image.
            }
            images[heaviest] = shrunk;
            progress = true;
            if (totalBytes() <= ImageSizeBudget::kMaxAggregateImageBytes)
            {
                return true;
            }
        }
        return totalBytes() <= ImageSizeBudget::kMaxAggregateImageBytes;
    }
} // namespace gladius::io