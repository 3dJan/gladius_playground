#pragma once

#include "MeshSdfMethod.h"
#include "PreviewRenderTarget.h"
#include "nodes/InstrumentedCpuVisitor.h"

#include <cstdint>
#include <nlohmann/json_fwd.hpp>

namespace gladius
{
    class Document;

    namespace tools
    {
        class ToolRegistry;
    }

    namespace design
    {
        /// Detached evaluation of the current preview target on one document revision.
        struct SurfaceInspectionSnapshot
        {
            std::uint64_t documentIdentity;
            std::uint64_t documentVersion;
            std::uint64_t previewRevision;
            PreviewRenderTarget target;
            MeshSdfEvaluationConfig meshSdfConfig;
            nodes::InstrumentedCpuVisitor evaluator;

            [[nodiscard]] bool isCurrent(Document const & document) const;
        };

        [[nodiscard]] SurfaceInspectionSnapshot captureSurfaceInspection(Document const & document,
                                                                          bool includeTranslucency = false);
        [[nodiscard]] nlohmann::json describeSurfacePoint(nodes::float3 point,
                                                          nodes::CpuSurfaceTrace const & trace,
                                                          float surfaceToleranceMm);
        void addGeneratedSurfaceSources(Document const & document,
                                        SurfaceInspectionSnapshot const & snapshot,
                                        nlohmann::json & inspection);
        void registerSurfaceInspectionTools(tools::ToolRegistry & registry, Document & document);
    }
}
