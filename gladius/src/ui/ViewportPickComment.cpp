#include "ViewportPickComment.h"

#include "Document.h"
#include "compute/PlaneIntersection.h"

#include <cmath>
#include <imgui_stdlib.h>
#include <lodepng.h>
#include <stdexcept>

namespace gladius::ui
{
    namespace
    {
        using nodes::float3;

        void renderSection(StagedSurfaceComment & comment,
                           nodes::ShapeField const & field,
                           float3 const point,
                           compute::RenderCamera const & camera,
                           compute::RenderBounds const & bounds)
        {
            if (!comment.context.at("normal").is_array())
            {
                comment.sectionStatus =
                  "Cross-section unavailable: the surface normal is undefined";
                return;
            }
            auto const n = comment.context.at("normal").get<std::array<float, 3>>();
            auto const cross = [&n](std::array<float, 3> const & v)
            {
                return std::array{
                  n[1] * v[2] - n[2] * v[1], n[2] * v[0] - n[0] * v[2], n[0] * v[1] - n[1] * v[0]};
            };
            auto planeNormal = cross(camera.forwardDirection);
            if (std::hypot(planeNormal[0], planeNormal[1], planeNormal[2]) < 0.001f)
            {
                planeNormal = cross(camera.rightDirection);
            }
            compute::PlaneIntersectionSpec spec;
            spec.originMm = {point.x, point.y, point.z};
            spec.normal = planeNormal;
            spec.upHint = n;
            spec.width = 256;
            spec.height = 256;
            auto const plane = compute::resolvePlaneIntersection(spec, bounds);
            std::vector<unsigned char> rgba;
            rgba.reserve(spec.width * spec.height * 4);
            for (unsigned y = 0; y < spec.height; ++y)
            {
                for (unsigned x = 0; x < spec.width; ++x)
                {
                    float const u =
                      (static_cast<float>(x) + 0.5f) * plane.mmPerPixel - plane.widthMm * 0.5f;
                    float const v =
                      plane.heightMm * 0.5f - (static_cast<float>(y) + 0.5f) * plane.mmPerPixel;
                    float const distance = field({point.x + u * plane.right[0] + v * plane.up[0],
                                                  point.y + u * plane.right[1] + v * plane.up[1],
                                                  point.z + u * plane.right[2] + v * plane.up[2]});
                    if (!std::isfinite(distance))
                    {
                        comment.sectionStatus = "Cross-section unavailable: non-finite field";
                        return;
                    }
                    auto const color = std::abs(distance) <= plane.mmPerPixel
                                         ? std::array{255, 195, 86}
                                       : distance < 0.f ? std::array{55, 144, 192}
                                                        : std::array{27, 33, 42};
                    for (auto component : color)
                    {
                        rgba.push_back(static_cast<unsigned char>(component));
                    }
                    rgba.push_back(255);
                }
            }

            PlainImage image;
            if (lodepng::encode(image.data, rgba, spec.width, spec.height) != 0u)
            {
                comment.sectionStatus = "Cross-section PNG encoding failed";
                return;
            }
            compute::annotatePlaneIntersectionPng(image, plane);
            comment.sectionPng.reserve(image.data.size());
            for (auto byte : image.data)
            {
                comment.sectionPng.push_back(static_cast<std::byte>(byte));
            }
            comment.context["section"] = plane.toMetadataJson();
            comment.sectionStatus = "Cross-section ready";
        }

        bool isSamePixel(ImVec2 const a, ImVec2 const b)
        {
            return std::abs(a.x - b.x) < 1.f && std::abs(a.y - b.y) < 1.f;
        }
    }

    bool StagedSurfaceComment::isCurrent(Document const & document) const
    {
        return document.documentIdentity() == documentIdentity &&
               document.saveVersion() == documentVersion &&
               document.previewTargetRevision() == previewRevision;
    }

    bool ViewportPickComment::Request::matchesView(Request const & other) const
    {
        return viewRevision == other.viewRevision && isSamePixel(imageMin, other.imageMin) &&
               isSamePixel(imageMax, other.imageMax);
    }

    bool ViewportPickComment::Request::isCurrent(Request const & other) const
    {
        return matchesView(other) && documentIdentity == other.documentIdentity &&
               documentVersion == other.documentVersion && previewRevision == other.previewRevision;
    }

    void ViewportPickComment::bind(std::shared_ptr<Document> document, Stage stage)
    {
        m_document = std::move(document);
        m_stage = std::move(stage);
    }

    void ViewportPickComment::setEnabled(bool enabled)
    {
        if (enabled == m_enabled)
        {
            return;
        }
        m_enabled = enabled;
        m_hover.reset();
        m_pin.reset();
        m_probe.reset();
        m_queuedClick.reset();
        m_pendingPick.reset();
    }

    void ViewportPickComment::renderMenu()
    {
        auto const * label =
          m_enabled ? "Pick / Comment (On)###PickComment" : "Pick / Comment###PickComment";
        if (ImGui::MenuItem(label, nullptr, &m_enabled))
        {
            m_hover.reset();
            m_pin.reset();
            m_probe.reset();
            m_queuedClick.reset();
        }
    }

    void ViewportPickComment::render(ImVec2 const imageMin,
                                     ImVec2 const imageMax,
                                     bool const canPick,
                                     std::uint64_t const viewRevision,
                                     compute::RenderCamera const & camera,
                                     float const projectionScale,
                                     std::optional<compute::RenderBounds> const & bounds)
    {
        auto const document = m_document.lock();
        auto const pixel = ImGui::GetMousePos();
        bool const hovered = m_enabled && ImGui::IsWindowHovered() && !ImGui::IsAnyItemHovered() &&
                             !ImGui::IsAnyItemActive() &&
                             ImGui::IsMouseHoveringRect(imageMin, imageMax);
        Request const request{pixel, imageMin, imageMax, viewRevision,
                              document ? document->documentIdentity() : 0,
                              document ? document->saveVersion() : 0,
                              document ? document->previewTargetRevision() : 0};
        auto const acceptPickResult = [&](Result result)
        {
            if (m_enabled && document && canPick && result.request.isCurrent(request))
            {
                if (result.snapshot)
                {
                    m_snapshot = result.snapshot;
                }
                if (result.pin && result.hit)
                {
                    m_probe = result;
                    m_pin = std::move(result);
                    ImGui::OpenPopup("Surface comment");
                }
                else if (hovered && isSamePixel(pixel, result.request.pixel))
                {
                    m_hover = std::move(result);
                }
            }
        };
        if (m_pendingPick.has_value())
        {
            Result result = std::move(*m_pendingPick);
            m_pendingPick.reset();
            acceptPickResult(std::move(result));
        }
        if (m_work.valid() && m_work.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        {
            acceptPickResult(m_work.get());
        }
        if (!m_enabled || !document)
        {
            m_hover.reset();
            m_pin.reset();
            return;
        }
        if (m_pin && !m_pin->comment.isCurrent(*document))
        {
            m_pin.reset();
            m_message =
              "The model changed. Pick the surface again; your comment text is preserved.";
        }
        if (m_probe && !m_probe->comment.isCurrent(*document))
        {
            m_probe.reset();
        }

        std::optional<ImVec2> marker;
        if (m_pin)
        {
            marker = projectSurfacePointToImage(
              m_pin->point, imageMin, imageMax, camera, projectionScale);
        }
        else if (m_probe && m_probe->comment.isCurrent(*document))
        {
            marker = projectSurfacePointToImage(
              m_probe->point, imageMin, imageMax, camera, projectionScale);
        }
        bool const markerClicked =
          marker && !m_pin && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
          std::abs(pixel.x - marker->x) <= 6.f && std::abs(pixel.y - marker->y) <= 6.f;
        if (markerClicked && m_probe)
        {
            m_pin = *m_probe;
            ImGui::OpenPopup("Surface comment");
        }

        if (!canPick || (m_queuedClick && !m_queuedClick->isCurrent(request)))
        {
            m_queuedClick.reset();
        }
        if (canPick && hovered && !m_pin && !markerClicked &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Left))
        {
            m_queuedClick = request;
        }
        auto const snapshot = m_snapshot;
        bool const isCurrentHover =
          hovered && canPick && m_hover && isSamePixel(pixel, m_hover->request.pixel) &&
          m_hover->request.isCurrent(request);
        if (!isCurrentHover)
        {
            m_hover.reset();
        }
        if (!m_pin && canPick && bounds && bounds->isValid() && !m_work.valid() &&
            (m_queuedClick || (hovered && !isCurrentHover)))
        {
            bool const clicked = m_queuedClick.has_value();
            auto const requested = m_queuedClick.value_or(request);
            m_queuedClick.reset();
            auto const ray =
              makeSurfacePickRay(requested.pixel, imageMin, imageMax, camera, projectionScale, *bounds);
            if (ray)
            {
                auto pickTask = [document,
                   snapshot,
                   ray = *ray,
                   requested,
                   clicked,
                   camera,
                   bounds = *bounds]
                  {
                      Result result;
                      result.request = requested;
                      result.pin = clicked;
                      try
                      {
                          result.snapshot =
                            snapshot && snapshot->isCurrent(*document)
                              ? snapshot
                              : std::make_shared<design::SurfaceInspectionSnapshot const>(
                                  design::captureSurfaceInspection(*document));
                          auto const & evaluator = result.snapshot->evaluator;
                          auto workspace = evaluator.createWorkspace();
                          nodes::ShapeField const field =
                            [&evaluator, &workspace](float3 const point)
                          { return evaluator.evaluate(point, workspace).distance; };
                          auto const hit = nodes::findSurfaceCrossing(field, ray);
                          if (!hit.crossing)
                          {
                              result.error = hit.status == nodes::SurfaceSearchStatus::NoCrossing
                                               ? "No surface here"
                                               : "Could not resolve a surface at this point";
                              return result;
                          }
                          result.point = hit.crossing->point;
                          auto trace = evaluator.evaluateInstrumented(result.point, workspace);
                          result.highlights = nodes::rankPickContributions(trace);
                          result.comment = {
                            result.snapshot->documentIdentity,
                            result.snapshot->documentVersion,
                            result.snapshot->previewRevision,
                            design::describeSurfacePoint(result.point, trace, 0.002f),
                            {},
                            {}};
                          result.comment.context["document_revision"] =
                            result.snapshot->documentVersion;
                          result.comment.context["preview_revision"] =
                            result.snapshot->previewRevision;
                          result.comment.context["build_item_index"] =
                            result.snapshot->target.buildItemIndex;
                          result.comment.context["component_path"] =
                            result.snapshot->target.componentPath;
                          result.hit = true;
                          if (clicked)
                          {
                              design::addGeneratedSurfaceSources(
                                *document, *result.snapshot, result.comment.context);
                              renderSection(result.comment, field, result.point, camera, bounds);
                              result.probe =
                                std::make_shared<nodes::CpuSurfaceTrace const>(std::move(trace));
                          }
                      }
                      catch (std::invalid_argument const & error)
                      {
                          result.error = error.what();
                      }
                      return result;
                  };
#ifdef __EMSCRIPTEN__
                // The browser build is single-threaded (no pthreads), so std::async cannot be
                // used; evaluate the pick inline and consume the result on the next frame.
                m_pendingPick = pickTask();
#else
                m_work = std::async(std::launch::async, std::move(pickTask));
#endif
            }
            else
            {
                Result miss;
                miss.request = requested;
                miss.error = "No surface here";
                m_hover = std::move(miss);
            }
        }

        if (hovered && !m_pin)
        {
            if (m_hover && m_hover->hit)
            {
                ImGui::SetTooltip("%zu contributing nodes - click to comment",
                                  m_hover->highlights.size());
            }
            else if (m_hover && !m_hover->error.empty())
            {
                ImGui::SetTooltip("%s", m_hover->error.c_str());
            }
            else if (!canPick)
            {
                ImGui::SetTooltip("Pick / Comment needs a settled, unclipped preview");
            }
            else if (!bounds || !bounds->isValid())
            {
                ImGui::SetTooltip("Surface picking needs valid model bounds");
            }
        }
        if (marker)
        {
            ImGui::GetWindowDrawList()->AddCircleFilled(
              *marker, 5.f, IM_COL32(255, 184, 61, 255));
        }
        renderComment();
    }

    void ViewportPickComment::renderComment()
    {
        if (ImGui::BeginPopup("Surface comment"))
        {
            if (!m_pin)
            {
                ImGui::CloseCurrentPopup();
            }
            else
            {
                auto const & point = m_pin->point;
                ImGui::Text("(%.3f, %.3f, %.3f) mm", point.x, point.y, point.z);
                for (auto const & item : m_pin->highlights)
                {
                    ImGui::BulletText(
                      "%s: node %d", item.nodeType.c_str(), static_cast<int>(item.node));
                }
                ImGui::TextUnformatted(m_pin->comment.sectionStatus.c_str());
                ImGui::InputTextMultiline("Comment", &m_text, {320.f, 80.f});
                ImGui::BeginDisabled(m_text.find_first_not_of(" \t\r\n") == std::string::npos);
                if (ImGui::Button("Stage in Design Agent") && m_stage)
                {
                    if (m_stage(m_text, m_pin->comment))
                    {
                        m_text.clear();
                        m_message.clear();
                        ImGui::CloseCurrentPopup();
                    }
                    else
                    {
                        m_message =
                          "The agent composer has another draft, or the pick is no longer current.";
                    }
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                if (ImGui::Button("Cancel"))
                {
                    m_text.clear();
                    m_message.clear();
                    m_pin.reset();
                    m_probe.reset();
                    ImGui::CloseCurrentPopup();
                }
                if (!m_message.empty())
                {
                    ImGui::TextWrapped("%s", m_message.c_str());
                }
            }
            ImGui::EndPopup();
        }
        else
        {
            m_pin.reset();
        }
    }

    std::span<nodes::PickContribution const> ViewportPickComment::highlights() const
    {
        auto const document = m_document.lock();
        if (!document)
        {
            return {};
        }
        if (m_pin && m_pin->comment.isCurrent(*document))
        {
            return m_pin->highlights;
        }
        if (m_hover && m_hover->hit && m_hover->comment.isCurrent(*document))
        {
            return m_hover->highlights;
        }
        return m_probe && m_probe->comment.isCurrent(*document)
                 ? std::span<nodes::PickContribution const>{m_probe->highlights}
                 : std::span<nodes::PickContribution const>{};
    }

    std::shared_ptr<nodes::CpuSurfaceTrace const> ViewportPickComment::getProbe() const
    {
        auto const document = m_document.lock();
        return document && m_probe && m_probe->comment.isCurrent(*document) ? m_probe->probe
                                                                           : nullptr;
    }
}
