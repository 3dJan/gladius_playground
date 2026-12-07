#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace gladius::io
{
    /// @brief Outcome of normalising one image for the wire
    struct ImageNormalisation
    {
        /// @brief Bytes to send: the input unchanged, or the resized and re-encoded picture
        std::vector<std::byte> bytes;
        /// @brief MIME type of `bytes`; always "image/png" after a successful re-encode
        std::string mimeType;
        /// @brief True when the image was resized, so the caller can report what changed
        bool resized = false;
        /// @brief Longest edge of `bytes` after normalisation, 0 when the image could not be decoded
        unsigned longEdge = 0;
    };

    /**
     * @brief Bounds the pixel dimensions and total weight of every image a run sends.
     * @details A provider rejects a request that is too large for its context or its request-body
     *          limit, and neither number is visible from a single image: a handful of full-size
     *          pictures is what pushes a long session past both. The composer therefore caps the
     *          long edge of every image and the aggregate weight of the ones attached together, and
     *          the agent applies the same aggregate cap to the images its tools produce.
     *
     *          The checks are ImGui-free and pure, so a rejected or resized image behaves the same
     *          whether it arrived from the clipboard, a file picker, a URL or a tool result.
     */
    class ImageSizeBudget
    {
      public:
        /// @brief Longest edge kept per image; larger pictures are downscaled proportionally
        static constexpr unsigned kMaxImageDimension = 1024u;

        /**
         * @brief Total image weight the composer accepts per request, in raw bytes.
         * @details Sized to leave room under the tightest endpoint request-body limit for the text,
         *          the system prompt and the tool schemas that share the same request.
         */
        static constexpr std::size_t kMaxAggregateImageBytes = 6u * 1024u * 1024u;

        /// @brief True when every image attached together stays inside the aggregate budget
        [[nodiscard]] static bool isWithinAggregateLimit(std::size_t totalBytes) noexcept
        {
            return totalBytes <= kMaxAggregateImageBytes;
        }

        /// @brief True when an image needs no downscaling because both edges are within the cap
        [[nodiscard]] static bool needsDownscale(unsigned width, unsigned height) noexcept
        {
            return width > kMaxImageDimension || height > kMaxImageDimension;
        }

        /// @brief Longest edge a picture may keep, after the aspect ratio is preserved
        [[nodiscard]] static unsigned targetLongEdge(unsigned width, unsigned height) noexcept;

        /// @brief Human-readable form of the aggregate limit, for status lines and tooltips
        [[nodiscard]] static std::string aggregateLimitDescription();
    };

    /**
     * @brief Resizes and re-encodes an image so it fits the size budgets
     * @details Only shrinks: an image that is already within both limits is returned untouched, so
     *          the bytes the user picked stay the bytes the model sees. Bytes that cannot be decoded
     *          are also returned untouched, which keeps a malformed attachment a provider problem
     *          rather than a silently empty picture.
     * @param bytes Raw image bytes
     * @param mimeType MIME type reported for `bytes`; only reused when the image is left untouched
     * @return The bytes to send, their MIME type, and whether a resize happened
     */
    [[nodiscard]] ImageNormalisation normaliseImageForRequest(std::vector<std::byte> const & bytes,
                                                             std::string const & mimeType);

    /**
     * @brief Shrinks a set of images until their combined weight fits the aggregate budget
     * @details Applied to whatever a run is about to send at once — the composer's attachments and a
     *          tool's captures alike — because the limit that matters is the request, not the image.
     *          Images are downscaled one at a time, largest first, and re-checked after each pass;
     *          an image that cannot be decoded is left as it is and counted against the budget.
     * @param images Images to shrink, by reference so the caller keeps the resized bytes
     * @return True when every image is inside the aggregate budget afterwards
     */
    bool fitImagesToAggregateBudget(std::vector<ImageNormalisation> & images);
} // namespace gladius::io