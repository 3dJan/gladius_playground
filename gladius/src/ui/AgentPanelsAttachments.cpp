// Attachment handling for the Design Agent composer: clipboard and file imports, the thumbnail strip
// inside the prompt card and its enlarge/comment modal.

#include "AgentPanels.h"
#include "ClipboardImageHelper.h"
#include "../Document.h"

#include <IconsFontAwesome5.h>
#include <imgui.h>
#include <tinyfiledialogs/tinyfiledialogs.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace gladius::ui
{
    void AgentPanels::renderImageControls(float buttonSize)
    {
        if (ImGui::Button(reinterpret_cast<char const *>(ICON_FA_IMAGE),
                          ImVec2(buttonSize, buttonSize)))
        {
            char const * filters[] = {"*.png", "*.jpg", "*.jpeg"};
            char const * selected =
              tinyfd_openFileDialog("Attach Reference Image", "", 3, filters, "Image files", 0);
            if (selected != nullptr)
            {
                (void) attachImageFile(selected);
            }
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Attach a reference image to the next prompt");
        }
        ImGui::SameLine();
        if (ImGui::Button(reinterpret_cast<char const *>(ICON_FA_PASTE),
                          ImVec2(buttonSize, buttonSize)))
        {
            attachClipboardImage();
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Attach the clipboard image (Ctrl/Cmd+V in the prompt field)");
        }
    }

    void AgentPanels::attachClipboardImage()
    {
        auto clip = ClipboardImageHelper::readClipboardImage();
        if (!clip.success || clip.pngBytes.empty())
        {
            return;
        }
        std::string const key = "att_" + std::to_string(m_nextAttachmentId++);
        m_pendingImages.push_back(PendingImageAttachment{
          std::move(clip.filename), std::move(clip.pngBytes), std::move(clip.mimeType), "", key});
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
