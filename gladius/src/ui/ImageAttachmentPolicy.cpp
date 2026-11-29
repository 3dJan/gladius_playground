#include "ImageAttachmentPolicy.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <string_view>

namespace gladius::ui
{
    namespace
    {
        /// @brief Bytes the MIME sniffing needs at most (RIFF/WEBP needs the second chunk marker)
        constexpr std::size_t kSniffWindow = 12u;

        /// @brief Case-insensitive compare of an ASCII literal against decoded magic bytes
        [[nodiscard]] bool hasAsciiPrefix(std::string_view magic,
                                          std::size_t offset,
                                          std::string_view literal)
        {
            if (offset + literal.size() > magic.size())
            {
                return false;
            }
            for (std::size_t i = 0u; i < literal.size(); ++i)
            {
                auto const a = static_cast<unsigned char>(magic[offset + i]);
                auto const b = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(
                                                 literal[i])));
                if (std::tolower(a) != b)
                {
                    return false;
                }
            }
            return true;
        }

        /// @brief Decodes the sniff window so the byte comparisons stay plain ASCII
        [[nodiscard]] std::string magicWindow(std::vector<std::byte> const & bytes)
        {
            auto const count = std::min(bytes.size(), kSniffWindow);
            std::string decoded(count, '\0');
            for (std::size_t i = 0u; i < count; ++i)
            {
                decoded[i] = static_cast<char>(static_cast<unsigned char>(bytes[i]));
            }
            return decoded;
        }

        /// @brief Lower-cased extension of a name or URL, query and fragment removed
        [[nodiscard]] std::string extensionOf(std::string const & name)
        {
            auto const base = name.find_first_of("?#");
            std::string const path = base == std::string::npos ? name : name.substr(0, base);
            auto const slash = path.find_last_of('/');
            std::string const leaf = slash == std::string::npos ? path : path.substr(slash + 1);
            auto const dot = leaf.find_last_of('.');
            if (dot == std::string::npos || dot + 1u >= leaf.size())
            {
                return {};
            }
            std::string ext = leaf.substr(dot + 1u);
            std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            return ext;
        }

        /// @brief File extension for a MIME type, used to name a downloaded image
        [[nodiscard]] std::string extensionForMimeType(std::string const & mimeType)
        {
            if (mimeType == "image/jpeg")
            {
                return "jpg";
            }
            if (mimeType == "image/webp")
            {
                return "webp";
            }
            if (mimeType == "image/gif")
            {
                return "gif";
            }
            return "png";
        }
    } // namespace

    std::string ImageAttachmentPolicy::sniffImageMimeType(std::vector<std::byte> const & bytes)
    {
        static constexpr std::array<unsigned char, 8> kPngSignature
          = {0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au};

        if (bytes.size() < kSniffWindow)
        {
            return {};
        }

        bool isPng = true;
        for (std::size_t i = 0u; i < kPngSignature.size(); ++i)
        {
            if (static_cast<unsigned char>(bytes[i]) != kPngSignature[i])
            {
                isPng = false;
                break;
            }
        }
        if (isPng)
        {
            return "image/png";
        }

        std::string const magic = magicWindow(bytes);
        if (static_cast<unsigned char>(magic[0]) == 0xFFu
            && static_cast<unsigned char>(magic[1]) == 0xD8u
            && static_cast<unsigned char>(magic[2]) == 0xFFu)
        {
            return "image/jpeg";
        }
        if (hasAsciiPrefix(magic, 0u, "RIFF") && hasAsciiPrefix(magic, 8u, "WEBP"))
        {
            return "image/webp";
        }
        if (hasAsciiPrefix(magic, 0u, "GIF87a") || hasAsciiPrefix(magic, 0u, "GIF89a"))
        {
            return "image/gif";
        }
        return {};
    }

    bool ImageAttachmentPolicy::isSupportedImageMimeType(std::string const & mimeType) noexcept
    {
        return mimeType == "image/png" || mimeType == "image/jpeg" || mimeType == "image/webp";
    }

    std::string ImageAttachmentPolicy::mimeTypeForName(std::string const & name)
    {
        auto const ext = extensionOf(name);
        if (ext == "png")
        {
            return "image/png";
        }
        if (ext == "jpg" || ext == "jpeg")
        {
            return "image/jpeg";
        }
        if (ext == "webp")
        {
            return "image/webp";
        }
        if (ext == "gif")
        {
            return "image/gif";
        }
        return {};
    }

    bool ImageAttachmentPolicy::isPlainHttpImageUrl(std::string const & url)
    {
        std::string const scheme = "http://";
        std::string const httpsScheme = "https://";
        std::string_view const trimmed{url};
        auto const startsWithIgnoreCase = [&trimmed](std::string_view literal)
        {
            return trimmed.size() > literal.size()
                && std::equal(literal.begin(),
                              literal.end(),
                              trimmed.begin(),
                              [](char a, char b) {
                                  return std::tolower(static_cast<unsigned char>(a))
                                       == std::tolower(static_cast<unsigned char>(b));
                              });
        };
        std::size_t authorityStart = 0u;
        if (startsWithIgnoreCase(scheme))
        {
            authorityStart = scheme.size();
        }
        else if (startsWithIgnoreCase(httpsScheme))
        {
            authorityStart = httpsScheme.size();
        }
        else
        {
            return false;
        }

        std::string_view const authority = trimmed.substr(
          authorityStart,
          trimmed.find_first_of("/?#", authorityStart) - authorityStart);
        // Credentials in a URL would be forwarded by the fetch and are never useful for an image.
        return !authority.empty() && authority.find('@') == std::string_view::npos;
    }

    std::string ImageAttachmentPolicy::imageFilenameFromUrl(std::string const & url,
                                                            std::string const & mimeType)
    {
        auto const schemeEnd = url.find("://");
        if (schemeEnd == std::string::npos)
        {
            return "image." + extensionForMimeType(mimeType);
        }
        auto const authorityEnd = url.find_first_of("/?#", schemeEnd + 3u);
        auto const pathAndQuery = url.substr(std::min(authorityEnd, url.size()));
        auto const queryStart = pathAndQuery.find_first_of("?#");
        std::string const path = queryStart == std::string::npos
                                   ? pathAndQuery
                                   : pathAndQuery.substr(0, queryStart);
        auto const slash = path.find_last_of('/');
        std::string leaf = slash == std::string::npos ? std::string{} : path.substr(slash + 1u);
        // A basename that carries no extension tells the user nothing about the image.
        if (leaf.find_last_of('.') == std::string::npos)
        {
            return "image." + extensionForMimeType(mimeType);
        }
        return leaf;
    }

    std::string ImageAttachmentPolicy::attachmentLimitDescription()
    {
        return "PNG, JPEG or WebP up to 8 MB";
    }
} // namespace gladius::ui
