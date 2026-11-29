#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace gladius::ui
{
    /// @brief One loaded image and how to present it, produced by every attach path
    /// @details Carries the answer of the browser bridge and of the desktop URL fetch alike, so the
    ///          composer attaches both through the same code.
    struct ImageAttachmentResult
    {
        bool success = false;
        std::string filename;
        std::string mimeType = "image/png";
        std::vector<std::byte> bytes;
        /// @brief Error text when success is false, already phrased for the footer status line
        std::string error;
        /// @brief Id of the request this answer belongs to, so a stale answer can be dropped
        std::string requestId;
    };

    /**
     * @brief Format and size rules shared by every Design Agent prompt-image attach path.
     * @details The composer accepts images from the clipboard, a native or browser file picker,
     *          an image URL and drag-and-drop. All of them funnel through these ImGui-free checks
     *          so a rejected image is rejected the same way regardless of where it came from, and
     *          so the rules stay unit-testable without a UI frame.
     */
    class ImageAttachmentPolicy
    {
      public:
        /// @brief Largest single image the composer accepts, keeping one attach well inside the
        ///        browser heap growth the Wasm module can afford.
        static constexpr std::size_t kMaxImageBytes = 8u * 1024u * 1024u;

        /**
         * @brief Identify an image by its magic bytes rather than by its name.
         * @param bytes Raw image bytes
         * @return MIME type, or empty when the bytes are not a recognised image container.
         */
        [[nodiscard]] static std::string sniffImageMimeType(std::vector<std::byte> const & bytes);

        /// @brief True when the MIME type is one the composer sends to a provider
        [[nodiscard]] static bool isSupportedImageMimeType(std::string const & mimeType) noexcept;

        /// @brief MIME type implied by a filename or URL extension, empty when not an image
        [[nodiscard]] static std::string mimeTypeForName(std::string const & name);

        /// @brief True for a plain http(s) URL without embedded credentials
        [[nodiscard]] static bool isPlainHttpImageUrl(std::string const & url);

        /**
         * @brief Derive a display filename from an image URL
         * @param url Image URL
         * @param mimeType MIME type actually downloaded, used when the URL has no usable basename
         * @return Sanitized basename, or "image.<ext>" derived from mimeType
         */
        [[nodiscard]] static std::string imageFilenameFromUrl(std::string const & url,
                                                              std::string const & mimeType);

        /// @brief True when an image of this byte count may be attached
        [[nodiscard]] static bool isWithinAttachmentLimit(std::size_t byteCount) noexcept
        {
            return byteCount <= kMaxImageBytes;
        }

        /// @brief Human-readable form of the byte limit, for status lines and tooltips
        [[nodiscard]] static std::string attachmentLimitDescription();
    };
} // namespace gladius::ui
