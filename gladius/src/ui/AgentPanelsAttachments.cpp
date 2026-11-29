// Attachment handling for the Design Agent composer: clipboard, native/browser file pickers and
// image URLs, the thumbnail strip inside the prompt card and its enlarge/comment modal.

#include "AgentPanels.h"
#include "ClipboardImageHelper.h"
#include "ImageAttachmentPolicy.h"
#include "WebImageAttachmentBridge.h"
#include "../Document.h"

#include <IconsFontAwesome5.h>
#include <imgui.h>
#include <imgui_stdlib.h>
#include <tinyfiledialogs/tinyfiledialogs.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace gladius::ui
{
    void AgentPanels::renderImageControls()
    {
        if (iconButton(ICON_FA_IMAGE, "Attach a reference image from a file"))
        {
#ifdef __EMSCRIPTEN__
            // A browser has no filesystem path to hand back; the shell page opens its native
            // chooser and pushes the bytes over, the same way the credential form does.
            WebImageAttachmentBridge::requestBrowserImagePick();
#else
            char const * filters[] = {"*.png", "*.jpg", "*.jpeg", "*.webp"};
            char const * selected
              = tinyfd_openFileDialog("Attach Reference Image", "", 4, filters, "Image files", 0);
            if (selected != nullptr)
            {
                (void) attachImageFile(selected);
            }
#endif
        }
        ImGui::SameLine();
        if (iconButton(ICON_FA_LINK, "Attach a reference image from a URL"))
        {
            m_imageUrlRowOpen = !m_imageUrlRowOpen;
            if (!m_imageUrlRowOpen)
            {
                cancelImageUrlRow();
            }
        }
        ImGui::SameLine();
        if (iconButton(ICON_FA_PASTE, "Attach the clipboard image (Ctrl/Cmd+V in the prompt field)"))
        {
            attachClipboardImage();
        }
    }

    void AgentPanels::attachClipboardImage()
    {
        auto clip = ClipboardImageHelper::readClipboardImage();
        if (!clip.success || clip.pngBytes.empty())
        {
            return;
        }
        (void) attachImageBytes(clip.filename, std::move(clip.pngBytes), clip.mimeType);
    }

    bool AgentPanels::attachImageBytes(std::string const & filename,
                                       std::vector<std::byte> bytes,
                                       std::string const & mimeType)
    {
        if (bytes.empty())
        {
            m_lastError = "The image is empty: " + filename;
            return false;
        }
        if (!ImageAttachmentPolicy::isWithinAttachmentLimit(bytes.size()))
        {
            m_lastError = "The image is larger than "
                        + ImageAttachmentPolicy::attachmentLimitDescription() + ": " + filename;
            return false;
        }
        // The bytes decide what is sent to the provider; a name that claims something else must not
        // make a JPEG go out as a PNG.
        std::string const sniffed = ImageAttachmentPolicy::sniffImageMimeType(bytes);
        std::string const resolved = ImageAttachmentPolicy::isSupportedImageMimeType(sniffed)
                                       ? sniffed
                                       : (ImageAttachmentPolicy::isSupportedImageMimeType(mimeType)
                                            ? mimeType
                                            : sniffed);
        if (!ImageAttachmentPolicy::isSupportedImageMimeType(resolved))
        {
            m_lastError = "Attached images must be PNG, JPEG or WebP: " + filename;
            return false;
        }

        std::string const key = "att_" + std::to_string(m_nextAttachmentId++);
        m_pendingImages.push_back(PendingImageAttachment{
          filename.empty() ? "image." + resolved.substr(resolved.find('/') + 1u) : filename,
          std::move(bytes),
          resolved,
          "",
          key});
        m_lastError.clear();
        return true;
    }

    void AgentPanels::insertClipboardOrFileImageIntoDocument()
    {
        if (m_document == nullptr)
        {
            return;
        }
        char const * filters[] = {"*.png", "*.jpg", "*.jpeg"};
        char const * selected =
          tinyfd_openFileDialog("Insert Image Into 3MF Document", "", 3, filters, "Image files", 0);
        if (selected == nullptr)
        {
            return;
        }
        try
        {
            (void) m_document->addImageStackResource(selected);
            m_document->markFileAsChanged();
            if (m_onDocumentModified)
            {
                m_onDocumentModified();
            }
        }
        catch (std::exception const & ex)
        {
            m_lastError = std::string("Failed to insert image: ") + ex.what();
        }
    }

    void AgentPanels::renderPendingAttachments()
    {
        auto openInViewer = [this](PendingImageAttachment const & attachment)
        {
            std::string const key = attachment.previewKey;
            m_imageViewer.openWithComment(
              ImageViewerWindow::ImageEntry{
                attachment.previewKey, attachment.filename, attachment.bytes, attachment.mimeType},
              attachment.comment,
              [this, key](std::string const & newComment)
              {
                  for (auto & pending : m_pendingImages)
                  {
                      if (pending.previewKey == key)
                      {
                          pending.comment = newComment;
                          break;
                      }
                  }
              });
        };

        for (std::size_t i = 0; i < m_pendingImages.size(); ++i)
        {
            if (i > 0)
            {
                ImGui::SameLine();
            }
            ImGui::PushID(static_cast<int>(i));
            auto & att = m_pendingImages[i];
            if (att.previewKey.empty())
            {
                att.previewKey = "att_" + std::to_string(m_nextAttachmentId++);
            }
            int w = 0;
            int h = 0;
            std::uintptr_t const texId = getOrCreatePreviewTexture(att.previewKey, att.bytes, w, h);
            float const thumb = m_prompt.config().attachmentThumbSize;
            if (texId != 0u)
            {
                if (ImGui::ImageButton("##thumb",
                                       static_cast<ImTextureID>(texId),
                                       ImVec2(thumb, thumb)))
                {
                    openInViewer(att);
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("%s\nClick to open image viewer & add comment%s",
                                      att.filename.c_str(),
                                      att.comment.empty()
                                        ? ""
                                        : ("\nComment: " + att.comment).c_str());
                }
            }
            else if (ImGui::SmallButton(att.filename.c_str()))
            {
                openInViewer(att);
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("x"))
            {
                if (m_imageViewer.isOpen() && m_imageViewer.currentKey() == att.previewKey)
                {
                    m_imageViewer.close();
                }
                m_pendingImages.erase(m_pendingImages.begin() + static_cast<long>(i));
                ImGui::PopID();
                break;
            }
            ImGui::PopID();
        }
    }

} // namespace gladius::ui
