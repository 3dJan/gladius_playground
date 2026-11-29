#include "ImageViewerWindow.h"

#include <IconsFontAwesome5.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace gladius::ui
{
    namespace
    {
        constexpr float kMinZoom = 0.05f;
        constexpr float kMaxZoom = 32.0f;
        constexpr float kZoomStepFactor = 1.25f;
        constexpr float kWheelZoomBase = 1.15f;

        float computeFitScale(ImVec2 canvasSize, int imageWidth, int imageHeight)
        {
            if (imageWidth <= 0 || imageHeight <= 0 || canvasSize.x <= 1.0f || canvasSize.y <= 1.0f)
            {
                return 1.0f;
            }
            float const scaleX = canvasSize.x / static_cast<float>(imageWidth);
            float const scaleY = canvasSize.y / static_cast<float>(imageHeight);
            return std::clamp(std::min(scaleX, scaleY), kMinZoom, kMaxZoom);
        }

        void drawCheckerboardBackground(ImDrawList & drawList, ImVec2 min, ImVec2 max)
        {
            drawList.AddRectFilled(min, max, IM_COL32(28, 28, 32, 255));
            constexpr float kCellSize = 16.0f;
            ImU32 const altColor = IM_COL32(38, 38, 44, 255);
            int const cols = static_cast<int>(std::ceil((max.x - min.x) / kCellSize));
            int const rows = static_cast<int>(std::ceil((max.y - min.y) / kCellSize));
            for (int r = 0; r < rows; ++r)
            {
                for (int c = (r & 1); c < cols; c += 2)
                {
                    ImVec2 const cellMin(min.x + static_cast<float>(c) * kCellSize,
                                         min.y + static_cast<float>(r) * kCellSize);
                    ImVec2 const cellMax(std::min(cellMin.x + kCellSize, max.x),
                                         std::min(cellMin.y + kCellSize, max.y));
                    drawList.AddRectFilled(cellMin, cellMax, altColor);
                }
            }
        }
    } // namespace

    void ImageViewerWindow::open(ImageEntry entry)
    {
        m_entry = std::move(entry);
        m_comment.clear();
        m_onCommentChanged = {};
        m_open = true;
        m_focusRequested = true;
        resetView();
    }

    void ImageViewerWindow::openWithComment(ImageEntry entry,
                                            std::string initialComment,
                                            CommentCallback onCommentChanged)
    {
        m_entry = std::move(entry);
        m_comment = std::move(initialComment);
        m_onCommentChanged = std::move(onCommentChanged);
        m_open = true;
        m_focusRequested = true;
        resetView();
    }

    void ImageViewerWindow::close()
    {
        m_open = false;
        m_onCommentChanged = {};
    }

    void ImageViewerWindow::resetView()
    {
        m_fitMode = true;
        m_zoom = 1.0f;
        m_panOffset = ImVec2(0.0f, 0.0f);
    }

    void ImageViewerWindow::render(TextureResolver const & resolveTexture)
    {
        if (!m_open)
        {
            return;
        }

        ImGuiViewport const * viewport = ImGui::GetMainViewport();
        if (viewport != nullptr)
        {
            ImGui::SetNextWindowSize(
              ImVec2(std::min(960.0f, viewport->WorkSize.x * 0.75f),
                     std::min(740.0f, viewport->WorkSize.y * 0.80f)),
              ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowPos(
              ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                     viewport->WorkPos.y + viewport->WorkSize.y * 0.5f),
              ImGuiCond_FirstUseEver,
              ImVec2(0.5f, 0.5f));
        }

        if (m_focusRequested)
        {
            ImGui::SetNextWindowFocus();
            m_focusRequested = false;
        }

        ImGuiWindowFlags const windowFlags =
          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
        if (!ImGui::Begin("Image Viewer##AgentImageViewer", &m_open, windowFlags))
        {
            ImGui::End();
            return;
        }

        if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)
            && ImGui::IsKeyPressed(ImGuiKey_Escape))
        {
            close();
            ImGui::End();
            return;
        }

        int imageWidth = 0;
        int imageHeight = 0;
        std::uintptr_t const textureId =
          resolveTexture ? resolveTexture(m_entry.key, m_entry.bytes, imageWidth, imageHeight) : 0u;

        float const commentBarHeight =
          m_onCommentChanged ? (ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y)
                             : 0.0f;
        float const toolbarHeight =
          ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y;
        ImVec2 const avail = ImGui::GetContentRegionAvail();
        ImVec2 const estimatedCanvas(std::max(1.0f, avail.x),
                                     std::max(1.0f, avail.y - toolbarHeight - commentBarHeight));
        float const fitScale = computeFitScale(estimatedCanvas, imageWidth, imageHeight);

        renderToolbar(imageWidth, imageHeight, fitScale);
        ImGui::Separator();

        ImVec2 const canvasAvail = ImGui::GetContentRegionAvail();
        ImVec2 const canvasSize(std::max(1.0f, canvasAvail.x),
                                std::max(1.0f, canvasAvail.y - commentBarHeight));

        ImGui::BeginChild("##ImageViewerCanvas",
                          canvasSize,
                          false,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        renderCanvas(textureId, imageWidth, imageHeight, fitScale);
        ImGui::EndChild();

        if (m_onCommentChanged)
        {
            renderCommentBar();
        }

        ImGui::End();
    }

    void ImageViewerWindow::renderToolbar(int imageWidth, int imageHeight, float fitScale)
    {
        if (!m_entry.title.empty())
        {
            ImGui::TextUnformatted(m_entry.title.c_str());
            ImGui::SameLine();
        }
        if (imageWidth > 0 && imageHeight > 0)
        {
            ImGui::TextDisabled("(%dx%d)", imageWidth, imageHeight);
            ImGui::SameLine();
        }

        float const activeZoom = m_fitMode ? fitScale : m_zoom;

        if (ImGui::Button("Fit"))
        {
            resetView();
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Fit image to window (or double-click canvas)");
        }
        ImGui::SameLine();
        if (ImGui::Button("1:1"))
        {
            m_fitMode = false;
            m_zoom = 1.0f;
            m_panOffset = ImVec2(0.0f, 0.0f);
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Actual size (100%%)");
        }
        ImGui::SameLine();
        if (ImGui::Button("-"))
        {
            m_fitMode = false;
            m_zoom = std::clamp(activeZoom / kZoomStepFactor, kMinZoom, kMaxZoom);
        }
        ImGui::SameLine();
        ImGui::Text("%.0f%%", activeZoom * 100.0f);
        ImGui::SameLine();
        if (ImGui::Button("+"))
        {
            m_fitMode = false;
            m_zoom = std::clamp(activeZoom * kZoomStepFactor, kMinZoom, kMaxZoom);
        }
        ImGui::SameLine();
        ImGui::TextDisabled("Drag to pan, scroll to zoom");
    }

    void ImageViewerWindow::renderCanvas(std::uintptr_t textureId,
                                         int imageWidth,
                                         int imageHeight,
                                         float fitScale)
    {
        ImVec2 const canvasMin = ImGui::GetCursorScreenPos();
        ImVec2 const canvasSize = ImGui::GetContentRegionAvail();
        ImVec2 const canvasMax(canvasMin.x + std::max(1.0f, canvasSize.x),
                               canvasMin.y + std::max(1.0f, canvasSize.y));

        ImDrawList & drawList = *ImGui::GetWindowDrawList();
        drawCheckerboardBackground(drawList, canvasMin, canvasMax);

        if (textureId == 0u || imageWidth <= 0 || imageHeight <= 0)
        {
            char const * msg = m_entry.bytes.empty() ? "No image data" : "Unable to display image";
            ImVec2 const textSize = ImGui::CalcTextSize(msg);
            ImVec2 const center(canvasMin.x + (canvasSize.x - textSize.x) * 0.5f,
                                canvasMin.y + (canvasSize.y - textSize.y) * 0.5f);
            drawList.AddText(center, ImGui::GetColorU32(ImGuiCol_TextDisabled), msg);
            return;
        }

        ImGui::InvisibleButton("##CanvasInteraction",
                               ImVec2(std::max(1.0f, canvasSize.x), std::max(1.0f, canvasSize.y)),
                               ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonMiddle);
        bool const hovered = ImGui::IsItemHovered();
        bool const active = ImGui::IsItemActive();

        ImGuiIO const & io = ImGui::GetIO();
        ImVec2 const canvasCenter(canvasMin.x + canvasSize.x * 0.5f,
                                  canvasMin.y + canvasSize.y * 0.5f);

        if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
        {
            resetView();
        }

        if (hovered && std::abs(io.MouseWheel) > 0.0f)
        {
            float const oldZoom = m_fitMode ? fitScale : m_zoom;
            float const newZoom = std::clamp(
              oldZoom * std::pow(kWheelZoomBase, io.MouseWheel), kMinZoom, kMaxZoom);
            float const ratio = (oldZoom > 0.0f) ? (newZoom / oldZoom) : 1.0f;

            ImVec2 const oldPan = m_fitMode ? ImVec2(0.0f, 0.0f) : m_panOffset;
            ImVec2 const cursorFromCenter(io.MousePos.x - canvasCenter.x - oldPan.x,
                                          io.MousePos.y - canvasCenter.y - oldPan.y);
            m_panOffset.x = io.MousePos.x - canvasCenter.x - cursorFromCenter.x * ratio;
            m_panOffset.y = io.MousePos.y - canvasCenter.y - cursorFromCenter.y * ratio;
            m_zoom = newZoom;
            m_fitMode = false;
        }

        if (active
            && (ImGui::IsMouseDragging(ImGuiMouseButton_Left)
                || ImGui::IsMouseDragging(ImGuiMouseButton_Middle)))
        {
            if (m_fitMode)
            {
                m_zoom = fitScale;
                m_fitMode = false;
            }
            m_panOffset.x += io.MouseDelta.x;
            m_panOffset.y += io.MouseDelta.y;
        }

        float const activeZoom = m_fitMode ? fitScale : m_zoom;
        ImVec2 const activePan = m_fitMode ? ImVec2(0.0f, 0.0f) : m_panOffset;

        float const drawW = static_cast<float>(imageWidth) * activeZoom;
        float const drawH = static_cast<float>(imageHeight) * activeZoom;
        ImVec2 const imgMin(canvasCenter.x + activePan.x - drawW * 0.5f,
                            canvasCenter.y + activePan.y - drawH * 0.5f);
        ImVec2 const imgMax(imgMin.x + drawW, imgMin.y + drawH);

        drawList.PushClipRect(canvasMin, canvasMax, true);
        drawList.AddImage(static_cast<ImTextureID>(textureId), imgMin, imgMax);
        drawList.AddRect(imgMin, imgMax, IM_COL32(255, 255, 255, 45));
        drawList.PopClipRect();
    }

    void ImageViewerWindow::renderCommentBar()
    {
        ImGui::Separator();
        char commentBuf[512];
        std::snprintf(commentBuf, sizeof(commentBuf), "%s", m_comment.c_str());
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::InputTextWithHint(
              "##ViewerComment", "Comment / Feedback for this attachment...", commentBuf, sizeof(commentBuf)))
        {
            m_comment = commentBuf;
            if (m_onCommentChanged)
            {
                m_onCommentChanged(m_comment);
            }
        }
    }
} // namespace gladius::ui
