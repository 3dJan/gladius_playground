// "Attach image from URL" row of the Design Agent composer: an inline field plus the download
// itself, which runs in the browser on WASM and on a worker thread natively.

#include "AgentPanels.h"
#include "WebImageAttachmentBridge.h"
#include "../agent/providers/HttpClient.h"

#include <imgui.h>

#include <algorithm>
#include <cstring>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>

namespace gladius::ui
{
    namespace
    {
        constexpr float kImageUrlInputWidth = 360.0f;
        constexpr float kImageUrlRowHeight = 30.0f;
        constexpr float kImageUrlSpacerHeight = 4.0f;
        constexpr int kImageUrlBuffer = 512;
        constexpr int kImageFetchTimeoutSeconds = 30;
    } // namespace

    float AgentPanels::measureImageUrlRow() const
    {
        if (!m_imageUrlRowOpen)
        {
            return 0.0f;
        }
        // renderImageUrlRow() draws a leading spacer, then the field with its buttons on one line.
        // Each item also leaves its own vertical spacing behind, so the row is scale-aware.
        float const spacing = ImGui::GetStyle().ItemSpacing.y;
        return kImageUrlSpacerHeight + spacing + std::max(ImGui::GetFrameHeight(), kImageUrlRowHeight)
             + spacing;
    }

    void AgentPanels::cancelImageUrlRow()
    {
        m_imageUrlRowOpen = false;
        m_imageUrlDraft.clear();
        m_imageFetchStatus.clear();
        m_imageFetchRequestId.clear();
        m_imageFetchRunning = false;
        WebImageAttachmentBridge::cancelPendingRequest();
        m_imageFetchCancel.requestCancellation();
    }

    void AgentPanels::renderImageUrlRow()
    {
        if (!m_imageUrlRowOpen)
        {
            return;
        }

        ImGui::PushID("agentImageUrlRow");
        ImGui::Dummy(ImVec2(0.0f, 4.0f));

        char urlBuffer[kImageUrlBuffer]{};
        strncpy(urlBuffer, m_imageUrlDraft.c_str(), sizeof(urlBuffer) - 1);
        ImGui::SetNextItemWidth(kImageUrlInputWidth);
        bool const urlEdited = ImGui::InputText("##imageUrl", urlBuffer, sizeof(urlBuffer));
        m_imageUrlDraft = urlBuffer;

        bool const running = m_imageFetchRunning.load();
        ImGui::SameLine();
        if (!running)
        {
            if (ImGui::Button("Fetch") && !m_imageUrlDraft.empty())
            {
                requestImageUrlAttachment();
            }
        }
        else if (ImGui::Button("Cancel"))
        {
            cancelImageUrlRow();
        }

        ImGui::SameLine();
        if (ImGui::SmallButton("Close##imageUrlRow"))
        {
            cancelImageUrlRow();
        }

        if (urlEdited && m_imageUrlDraft.empty())
        {
            m_imageFetchStatus.clear();
        }

        if (!m_imageFetchStatus.empty())
        {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", m_imageFetchStatus.c_str());
        }
        ImGui::PopID();
    }

    void AgentPanels::requestImageUrlAttachment()
    {
        std::string const url = m_imageUrlDraft;
        if (!ImageAttachmentPolicy::isPlainHttpImageUrl(url))
        {
            m_imageFetchStatus = "Enter a plain http(s) image URL";
            return;
        }

        m_imageFetchStatus.clear();

        if (m_imageFetchRunning.load())
        {
            return;
        }

#ifdef __EMSCRIPTEN__
        // The browser performs the fetch, so the response is binary safe and CORS is the browser's.
        m_imageFetchRequestId = std::to_string(++m_imageFetchRequestCounter);
        m_imageFetchRunning = true;
        m_imageFetchStatus = "Fetching image...";
        if (!WebImageAttachmentBridge::requestBrowserImageFetch(url, m_imageFetchRequestId))
        {
            m_imageFetchRunning = false;
            m_imageFetchRequestId.clear();
            m_imageFetchStatus = "The browser did not start the download";
        }
#else
        if (m_imageFetchThread.joinable())
        {
            m_imageFetchThread.join();
        }

        m_imageFetchRunning = true;
        m_imageFetchCancel.reset();
        m_imageFetchStatus = "Fetching image...";
        m_imageFetchThread = std::thread([this, url]()
        {
            ImageAttachmentResult result;
            try
            {
                agent::CurlHttpTransport transport;
                agent::HttpRequest request;
                request.url = url;
                request.timeoutSeconds = kImageFetchTimeoutSeconds;
                agent::HttpResponse const response = transport.getJson(request, m_imageFetchCancel);
                if (response.cancelled)
                {
                    result.error = "Image fetch cancelled";
                }
                else if (!response.error.empty())
                {
                    result.error = response.error;
                }
                else if (response.statusCode < 200 || response.statusCode >= 300)
                {
                    result.error = "HTTP " + std::to_string(response.statusCode);
                }
                else
                {
                    result.bytes.assign(
                      reinterpret_cast<std::byte const *>(response.body.data()),
                      reinterpret_cast<std::byte const *>(response.body.data())
                        + response.body.size());
                    result.filename = ImageAttachmentPolicy::imageFilenameFromUrl(url, "image/png");
                    result.mimeType = ImageAttachmentPolicy::mimeTypeForName(result.filename);
                }
            }
            catch (const std::exception & ex)
            {
                result.error = ex.what();
            }

            std::lock_guard<std::mutex> const lock(m_imageFetchMutex);
            m_imageFetchPendingApply = true;
            m_imageFetchResult = std::move(result);
        });
#endif
    }

    void AgentPanels::pollImageAttachments()
    {
        ImageAttachmentResult pending;
        bool const fromBrowser = WebImageAttachmentBridge::consumePendingImage(pending);
        if (!fromBrowser)
        {
            std::lock_guard<std::mutex> const lock(m_imageFetchMutex);
            if (!m_imageFetchPendingApply)
            {
                return;
            }
            m_imageFetchPendingApply = false;
            pending = std::move(m_imageFetchResult);
            m_imageFetchResult = {};
        }

        m_imageFetchRunning = false;
        if (!pending.error.empty())
        {
            // A cancelled fetch has nobody left to report to: its row is already gone.
            if (m_imageUrlRowOpen)
            {
                m_imageFetchStatus = pending.error;
            }
            m_imageFetchRequestId.clear();
            return;
        }

        m_imageFetchStatus.clear();
        attachImageBytes(pending.filename, std::move(pending.bytes), pending.mimeType);
        // Only a URL answer owns the row; a picker or dropped image leaves the draft alone.
        if (!pending.requestId.empty())
        {
            m_imageFetchRequestId.clear();
            cancelImageUrlRow();
        }
    }
} // namespace gladius::ui
