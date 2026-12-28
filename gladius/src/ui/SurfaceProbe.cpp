#include "SurfaceProbe.h"

#include "Document.h"
#include "design/SurfaceInspection.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <imgui.h>
#include <stdexcept>

namespace gladius::ui
{
    std::shared_ptr<nodes::CpuSurfaceTrace const>
    SurfaceProbe::render(std::shared_ptr<Document> const & document,
                         std::shared_ptr<nodes::CpuSurfaceTrace const> const & pinned)
    {
#ifndef __EMSCRIPTEN__
        if (!document || !ImGui::CollapsingHeader("Coordinate Probe"))
        {
            return pinned;
        }

        ImGui::SetNextItemWidth(240.f);
        if (ImGui::InputFloat3("Point (world mm)", m_point.data(), "%.3f"))
        {
            m_requested = false;
        }
        if (ImGui::Button("Inspect Point"))
        {
            m_requested = true;
            m_result.reset();
        }
        if (m_work.valid() && m_work.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        {
            m_result = m_work.get();
        }
        if (!m_requested)
        {
            return pinned;
        }
        ImGui::SameLine();
        if (ImGui::Button("Use Viewport Pin"))
        {
            m_requested = false;
            return pinned;
        }
        if (!std::ranges::all_of(m_point, [](float const coordinate) { return std::isfinite(coordinate); }))
        {
            ImGui::TextUnformatted("Enter three finite coordinates.");
            return nullptr;
        }

        Request const request{m_point, document->documentIdentity(), document->saveVersion(),
                              document->previewTargetRevision()};
        if (m_result && m_result->request == request)
        {
            if (m_result->trace)
            {
                ImGui::Text("Shape %.6g mm. Hover a node's type label for its values.",
                            m_result->trace->value.distance);
                if (auto const translucency = m_result->trace->value.translucency)
                {
                    if (std::isfinite(*translucency))
                    {
                        ImGui::Text("Translucency %.6g", *translucency);
                    }
                    else
                    {
                        ImGui::TextUnformatted("Translucency is not finite at this point.");
                    }
                }
            }
            else
            {
                ImGui::TextWrapped("%s", m_result->error.c_str());
            }
            return m_result->trace;
        }

        ImGui::TextUnformatted(m_result ? "Updating stale probe..." : "Evaluating point...");
        if (!m_work.valid())
        {
            m_work = std::async(std::launch::async,
                                [document, request]
                                {
                                    Result result{request, nullptr, {}};
                                    try
                                    {
                                        auto const snapshot = design::captureSurfaceInspection(*document, true);
                                        result.request.documentIdentity = snapshot.documentIdentity;
                                        result.request.documentVersion = snapshot.documentVersion;
                                        result.request.previewRevision = snapshot.previewRevision;
                                        auto workspace = snapshot.evaluator.createWorkspace();
                                        auto const & [x, y, z] = request.point;
                                        auto trace = snapshot.evaluator.evaluateInstrumented({x, y, z}, workspace);
                                        if (!std::isfinite(trace.value.distance))
                                        {
                                            result.error = "The shape is not finite at this point.";
                                            return result;
                                        }
                                        result.trace = std::make_shared<nodes::CpuSurfaceTrace const>(std::move(trace));
                                    }
                                    catch (std::invalid_argument const & error)
                                    {
                                        result.error = error.what();
                                    }
                                    return result;
                                });
        }
        return nullptr;
#else
        (void) document;
        return pinned;
#endif
    }

    void SurfaceProbe::reset()
    {
        m_requested = false;
        m_result.reset();
    }
}
