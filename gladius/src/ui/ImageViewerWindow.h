#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <imgui.h>
#include <string>
#include <vector>

namespace gladius::ui
{
    /**
     * @brief Standalone ImGui window for inspecting full-size images with panning and zooming.
     * @details Used for both agent tool-generated images (viewport captures, plane intersections,
     *          reference images) and user-attached prompt images.
     */
    class ImageViewerWindow
    {
      public:
        using TextureResolver =
          std::function<std::uintptr_t(std::string const & key,
                                       std::vector<std::byte> const & imageBytes,
                                       int & outWidth,
                                       int & outHeight)>;

        using CommentCallback = std::function<void(std::string const & comment)>;

        struct ImageEntry
        {
            std::string key;
            std::string title;
            std::vector<std::byte> bytes;
            std::string mimeType = "image/png";
        };

        /// @brief Opens the viewer for a read-only image (e.g. tool output or conversation turn)
        void open(ImageEntry entry);

        /// @brief Opens the viewer for a mutable attachment with an inline comment editor
        void openWithComment(ImageEntry entry,
                             std::string initialComment,
                             CommentCallback onCommentChanged);

        void close();

        [[nodiscard]] bool isOpen() const noexcept
        {
            return m_open;
        }

        [[nodiscard]] std::string const & currentKey() const noexcept
        {
            return m_entry.key;
        }

        /// @brief Resets zoom and pan so the image fits the canvas
        void resetView();

        /// @brief Renders the viewer window if open
        void render(TextureResolver const & resolveTexture);

      private:
        void renderToolbar(int imageWidth, int imageHeight, float fitScale);
        void renderCanvas(std::uintptr_t textureId, int imageWidth, int imageHeight, float fitScale);
        void renderCommentBar();

        ImageEntry m_entry;
        bool m_open = false;
        bool m_focusRequested = false;

        bool m_fitMode = true;
        float m_zoom = 1.0f;
        ImVec2 m_panOffset{0.0f, 0.0f};

        std::string m_comment;
        CommentCallback m_onCommentChanged;
    };
} // namespace gladius::ui
