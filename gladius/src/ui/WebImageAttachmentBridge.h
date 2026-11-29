#pragma once

#include "ImageAttachmentPolicy.h"

#include <cstddef>
#include <string>
#include <vector>

namespace gladius::ui
{
    /**
     * @brief Browser bridge for the two image sources that only JavaScript can reach.
     * @details A native file picker and a cross-origin image fetch cannot run on the WASM thread, so
     *          the shell page performs them and pushes the bytes back into WASM memory, the way the
     *          credential form and the clipboard bridge do. Requests are asynchronous: the UI thread
     *          asks for one and picks the answer up on a later frame with `consumePendingImage`.
     *          Native builds get no-op stubs and use the desktop file dialog instead.
     */
    class WebImageAttachmentBridge
    {
      public:
        /// @brief Opens the browser's native image chooser; the answer arrives via consumePendingImage
        static void requestBrowserImagePick();

        /// @brief Drops the outstanding fetch request so a late answer is discarded
        static void cancelPendingRequest();

        /**
         * @brief Downloads an image URL in the browser and hands the bytes to the UI thread
         * @param url Plain http(s) URL
         * @param requestId Identifies this request; a later answer carries it back
         * @return True when the shell page accepted the request
         */
        static bool requestBrowserImageFetch(std::string const & url, std::string const & requestId);

        /**
         * @brief Takes the image downloaded since the last call, if any
         * @param out Receives the bytes, filename and MIME type (or the error text)
         * @return True when an answer was available
         */
        static bool consumePendingImage(ImageAttachmentResult & out);
    };
} // namespace gladius::ui
