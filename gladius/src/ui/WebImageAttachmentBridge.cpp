#include "WebImageAttachmentBridge.h"

#include <mutex>
#include <utility>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

namespace gladius::ui
{
#ifdef __EMSCRIPTEN__
    namespace
    {
        std::mutex g_bridgeMutex;
        ImageAttachmentResult g_pendingImage;

        /// @brief The request whose answer is still expected, empty when none is outstanding
        std::string g_expectedRequestId;
    } // namespace

    extern "C"
    {
        /**
         * @brief Receives image bytes staged by the browser shell
         * @param requestId Id of the request this answer belongs to
         * @param filename UTF-8 display name chosen by the browser or the URL
         * @param mimeType UTF-8 MIME type reported by the browser
         * @param data Image bytes in WASM memory, copied here
         * @param size Number of bytes at `data`
         */
        EMSCRIPTEN_KEEPALIVE void gladiusOnWebImageBytes(char const * requestId,
                                                         char const * filename,
                                                         char const * mimeType,
                                                         uint8_t const * data,
                                                         int size)
        {
            ImageAttachmentResult result;
            result.requestId = requestId != nullptr ? requestId : "";
            result.filename = filename != nullptr && *filename != '\0' ? filename : "image.png";
            if (mimeType != nullptr && *mimeType != '\0')
            {
                // Browsers report "image/jpeg; charset=binary" style values; only the type matters.
                std::string const declared = mimeType;
                result.mimeType = declared.substr(0, declared.find(';'));
            }
            if (data != nullptr && size > 0)
            {
                result.bytes.resize(static_cast<std::size_t>(size));
                for (int i = 0; i < size; ++i)
                {
                    result.bytes[static_cast<std::size_t>(i)] = static_cast<std::byte>(data[i]);
                }
                result.success = true;
            }
            else
            {
                result.error = "The browser did not return any image data.";
            }

            std::lock_guard<std::mutex> lock(g_bridgeMutex);
            // A picker answer is not tied to a request id; a fetch answer has to match the one
            // still outstanding, otherwise a replaced URL request would attach the wrong image.
            // A picker answer must not clear that expectation, or an in-flight fetch could never
            // land.
            bool const matches = result.requestId.empty() || result.requestId == g_expectedRequestId;
            if (!matches)
            {
                return;
            }
            if (!result.requestId.empty())
            {
                g_expectedRequestId.clear();
            }
            g_pendingImage = std::move(result);
        }

        /// @brief Receives a browser-side failure for one image request
        EMSCRIPTEN_KEEPALIVE void gladiusOnWebImageError(char const * requestId, char const * error)
        {
            std::lock_guard<std::mutex> lock(g_bridgeMutex);
            std::string const id = requestId != nullptr ? requestId : "";
            if (!id.empty() && id != g_expectedRequestId)
            {
                return;
            }
            if (!id.empty())
            {
                g_expectedRequestId.clear();
            }
            g_pendingImage = ImageAttachmentResult{};
            g_pendingImage.requestId = id;
            g_pendingImage.success = false;
            g_pendingImage.error
              = error != nullptr && *error != '\0' ? error : "The browser could not load the image.";
        }
    }

    void WebImageAttachmentBridge::requestBrowserImagePick()
    {
        EM_ASM({
            if (typeof window.gladiusOpenBrowserImagePicker === 'function') {
                window.gladiusOpenBrowserImagePicker();
            } else if (typeof window.gladiusSetBrowserFileStatus === 'function') {
                window.gladiusSetBrowserFileStatus('The browser image picker is unavailable.', true);
            }
        });
    }

    bool WebImageAttachmentBridge::requestBrowserImageFetch(std::string const & url,
                                                            std::string const & requestId)
    {
        {
            std::lock_guard<std::mutex> lock(g_bridgeMutex);
            g_pendingImage = ImageAttachmentResult{};
            g_expectedRequestId = requestId;
        }
        return EM_ASM_INT({
            if (typeof window.gladiusFetchImageFromUrl === 'function') {
                window.gladiusFetchImageFromUrl(UTF8ToString($0), UTF8ToString($1));
                return 1;
            }
            if (typeof window.gladiusSetBrowserFileStatus === 'function') {
                window.gladiusSetBrowserFileStatus('The browser image download is unavailable.', true);
            }
            return 0;
        },
                          url.c_str(),
                          requestId.c_str())
          != 0;
    }

    void WebImageAttachmentBridge::cancelPendingRequest()
    {
        // Only the expectation is dropped: an answer that already arrived still gets attached,
        // which is what a picker or dropped image would do anyway.
        std::lock_guard<std::mutex> lock(g_bridgeMutex);
        g_expectedRequestId.clear();
    }

    bool WebImageAttachmentBridge::consumePendingImage(ImageAttachmentResult & out)
    {
        std::lock_guard<std::mutex> lock(g_bridgeMutex);
        if (!g_pendingImage.success && g_pendingImage.error.empty())
        {
            return false;
        }
        out = std::move(g_pendingImage);
        g_pendingImage = ImageAttachmentResult{};
        return true;
    }
#else
    void WebImageAttachmentBridge::requestBrowserImagePick()
    {
    }

    bool WebImageAttachmentBridge::requestBrowserImageFetch(std::string const &,
                                                            std::string const &)
    {
        return false;
    }

    void WebImageAttachmentBridge::cancelPendingRequest()
    {
    }

    bool WebImageAttachmentBridge::consumePendingImage(ImageAttachmentResult &)
    {
        return false;
    }
#endif
} // namespace gladius::ui
