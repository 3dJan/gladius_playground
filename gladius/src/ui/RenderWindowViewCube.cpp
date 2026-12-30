#include "RenderWindow.h"

#include <algorithm>
#include <cmath>

#include "ViewCubeGeometry.h"
#include "imgui.h"

namespace gladius::ui
{
    namespace
    {
        constexpr float AXIS_SCALE = 1.55f;
        constexpr float LABEL_FONT_SIZE = 9.0f;
        constexpr float AXIS_LABEL_FONT_SIZE = 9.0f;
        constexpr float MIN_LABEL_AREA = 160.0f;
        constexpr float DRAG_THRESHOLD = 3.0f;
    } // anonymous namespace

    void RenderWindow::renderViewCube(ImVec2 viewportPos, ImVec2 viewportSize)
    {
        using namespace view_cube;

        ImGuiWindowFlags const windowFlags = ImGuiWindowFlags_NoDecoration |
                                            ImGuiWindowFlags_AlwaysAutoResize |
                                            ImGuiWindowFlags_NoSavedSettings |
                                            ImGuiWindowFlags_NoFocusOnAppearing |
                                            ImGuiWindowFlags_NoNav;
        ImGui::SetNextWindowPos(
          offset(viewportPos, ImVec2(viewportSize.x - CUBE_SIZE - 10.0f, 12.0f)),
          ImGuiCond_Always);
        // Chrome-less floating widget: the cube and its axis ticks are drawn directly on the
        // canvas, matching the design draft.
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.f, 0.f, 0.f, 0.f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 0.f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        if (ImGui::Begin("##ViewCube", nullptr, windowFlags))
        {
            ImVec2 const buttonPos = ImGui::GetCursorScreenPos();
            bool const clicked = ImGui::InvisibleButton("##ViewCubeHit", ImVec2(CUBE_SIZE, CUBE_SIZE));
            bool const hovered = ImGui::IsItemHovered();
            bool const active = ImGui::IsItemActive();

            ImVec2 const center{buttonPos.x + CUBE_SIZE * 0.5f, buttonPos.y + CUBE_SIZE * 0.5f};
            ImVec2 const mousePos = ImGui::GetMousePos();
            CubeView const view =
              computeCubeView(m_camera.getPitchTarget(), m_camera.getYawTarget(), center);
            CubeHit const hit = hovered || active ? hitTestCube(view, mousePos) : CubeHit{};

            auto * const drawList = ImGui::GetWindowDrawList();
            ImVec4 const accent{0.32f, 0.56f, 0.72f, 0.95f};
            ImVec4 const hoverFace{0.32f, 0.50f, 0.64f, 0.95f};
            Vec3 const lightDirection = normalize(Vec3{0.35f, -0.55f, 0.75f});

            for (std::size_t i = 0; i < FACE_LIST.size(); ++i)
            {
                if (!view.faceVisible[i])
                {
                    continue;
                }
                ImVec4 fill{0.20f, 0.22f, 0.26f, 0.96f};
                float const shade =
                  0.60f + 0.40f * std::max(0.f, dot(FACE_LIST[i].normal, lightDirection));
                fill.x *= shade;
                fill.y *= shade;
                fill.z *= shade;
                if (hit.face == static_cast<int>(i))
                {
                    fill = hoverFace;
                }
                drawList->AddConvexPolyFilled(view.projectedFaces[i].data(),
                                               4,
                                               ImGui::ColorConvertFloat4ToU32(fill));
            }

            auto const edgeInfo = collectEdges(view, hit.edge);
            for (std::size_t i = 0; i < edgeInfo.size(); ++i)
            {
                if (!edgeInfo[i].visible)
                {
                    continue;
                }
                ImVec2 const a = view.projected[static_cast<std::size_t>(edgeInfo[i].corners[0])];
                ImVec2 const b = view.projected[static_cast<std::size_t>(edgeInfo[i].corners[1])];
                if (edgeInfo[i].hovered)
                {
                    drawList->AddLine(a, b, ImGui::ColorConvertFloat4ToU32(accent), 2.5f);
                }
                else
                {
                    drawList->AddLine(
                      a, b, ImGui::ColorConvertFloat4ToU32(ImVec4(1.f, 1.f, 1.f, 0.30f)), 1.0f);
                }
            }

            // Color-coded world axes: X red, Y green, Z blue. Only the outward tick from the
            // cube surface is drawn so the lines never cut across the faces; axes that point
            // directly towards the viewer degenerate to a dot and are skipped.
            auto const drawAxis = [&](Vec3 axis, char const * label, ImVec4 color)
            {
                ImVec2 const start = project(axis, view.right, view.up, center);
                ImVec2 const end = project(Vec3{axis.x * AXIS_SCALE,
                                                axis.y * AXIS_SCALE,
                                                axis.z * AXIS_SCALE},
                                           view.right,
                                           view.up,
                                           center);
                ImVec2 const dir{end.x - start.x, end.y - start.y};
                float const len = std::hypot(dir.x, dir.y);
                if (len < 6.0f)
                {
                    return;
                }
                ImU32 const packed = ImGui::ColorConvertFloat4ToU32(color);
                drawList->AddLine(start, end, packed, 2.0f);
                ImVec2 const textSize = ImGui::GetFont()->CalcTextSizeA(
                  AXIS_LABEL_FONT_SIZE, 100.f, 0.0f, label);
                ImVec2 const labelPos{end.x + dir.x / len * 5.0f - textSize.x * 0.5f,
                                      end.y + dir.y / len * 5.0f - textSize.y * 0.5f};
                drawList->AddText(ImGui::GetFont(),
                                  AXIS_LABEL_FONT_SIZE,
                                  labelPos,
                                  packed,
                                  label);
            };
            drawAxis(Vec3{1.f, 0.f, 0.f}, "X", ImVec4{0.90f, 0.33f, 0.33f, 0.95f});
            drawAxis(Vec3{0.f, 1.f, 0.f}, "Y", ImVec4{0.36f, 0.80f, 0.42f, 0.95f});
            drawAxis(Vec3{0.f, 0.f, 1.f}, "Z", ImVec4{0.37f, 0.58f, 0.95f, 0.95f});

            for (std::size_t i = 0; i < FACE_LIST.size(); ++i)
            {
                if (!view.faceVisible[i] || view.faceArea[i] < MIN_LABEL_AREA)
                {
                    continue;
                }
                ImVec2 centroid{0.f, 0.f};
                for (auto const & corner : view.projectedFaces[i])
                {
                    centroid.x += corner.x;
                    centroid.y += corner.y;
                }
                centroid.x *= 0.25f;
                centroid.y *= 0.25f;

                ImVec2 const textSize = ImGui::GetFont()->CalcTextSizeA(
                  LABEL_FONT_SIZE, 1000.0f, 0.0f, FACE_LIST[i].label);
                ImVec2 const textPos{centroid.x - textSize.x * 0.5f,
                                      centroid.y - textSize.y * 0.5f};
                bool const faceHovered = hit.face == static_cast<int>(i);
                drawList->AddText(ImGui::GetFont(),
                                   LABEL_FONT_SIZE,
                                   textPos,
                                   ImGui::ColorConvertFloat4ToU32(
                                     faceHovered ? ImVec4(1.f, 1.f, 1.f, 1.f)
                                                  : ImVec4(0.88f, 0.89f, 0.91f, 0.92f)),
                                   FACE_LIST[i].label);
            }

            for (std::size_t i = 0; i < view.projected.size(); ++i)
            {
                bool cornerVisible = false;
                for (std::size_t f = 0; f < FACE_LIST.size(); ++f)
                {
                    if (view.faceVisible[f] &&
                        containsCorner(FACE_LIST[f].corners, static_cast<int>(i)))
                    {
                        cornerVisible = true;
                        break;
                    }
                }
                if (!cornerVisible)
                {
                    continue;
                }
                bool const cornerHovered = hit.corner == static_cast<int>(i);
                drawList->AddCircleFilled(
                  view.projected[i],
                  cornerHovered ? 3.0f : 1.3f,
                  ImGui::ColorConvertFloat4ToU32(cornerHovered ? accent
                                                                : ImVec4(1.f, 1.f, 1.f, 0.28f)));
            }

            auto const applyView = [this](float pitch, float yaw)
            {
                m_camera.setAngle(std::clamp(pitch, -PI * 0.5f, PI * 0.5f), yaw);
                onCameraManuallyMoved();
                invalidateCameraView();
            };

            if (active && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
            {
                m_viewCubePressX = mousePos.x;
                m_viewCubePressY = mousePos.y;
                m_viewCubeDragPrevX = mousePos.x;
                m_viewCubeDragPrevY = mousePos.y;
                m_viewCubeDragging = false;
            }

            if (active && ImGui::IsMouseDown(ImGuiMouseButton_Left))
            {
                float const totalDx = mousePos.x - m_viewCubePressX;
                float const totalDy = mousePos.y - m_viewCubePressY;
                if (!m_viewCubeDragging && std::hypot(totalDx, totalDy) > DRAG_THRESHOLD)
                {
                    m_viewCubeDragging = true;
                }
                if (m_viewCubeDragging)
                {
                    float const dx = mousePos.x - m_viewCubeDragPrevX;
                    float const dy = mousePos.y - m_viewCubeDragPrevY;
                    if (dx != 0.f || dy != 0.f)
                    {
                        float const pitch = std::clamp(m_camera.getPitchTarget() + dy * 3.0E-3f,
                                                       -PI * 0.5f,
                                                       PI * 0.5f);
                        float const yaw = m_camera.getYawTarget() - dx * 3.0E-3f;
                        m_camera.setAngle(pitch, yaw);
                        onCameraManuallyMoved();
                        invalidateCameraView();
                    }
                    m_viewCubeDragPrevX = mousePos.x;
                    m_viewCubeDragPrevY = mousePos.y;
                }
            }

            if (clicked && !m_viewCubeDragging)
            {
                float pitch = 0.f;
                float yaw = 0.f;
                if (viewForHit(hit, pitch, yaw))
                {
                    applyView(pitch, yaw);
                }
            }

            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left))
            {
                m_viewCubeDragging = false;
            }

            if (hovered && !m_viewCubeDragging)
            {
                ImGui::SetTooltip(
                  "View Cube\nClick a face, edge, or corner to snap\nDrag to orbit");
            }
        }
        ImGui::End();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(1);
    }
}
