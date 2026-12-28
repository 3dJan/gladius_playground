#include "SurfaceInspection.h"

#include "Document.h"
#include "ExpressionToGraphConverter.h"
#include "nodes/PickAttribution.h"
#include "nodes/ThicknessEvaluator.h"
#include "tools/ToolRegistry.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <stdexcept>
#include <tuple>

namespace gladius::design
{
    namespace
    {
        using Json = nlohmann::json;
        using nodes::float3;

        Json encodePoint(float3 const point)
        {
            return {point.x, point.y, point.z};
        }

        std::optional<float3> getNormal(std::optional<float3> const & gradient)
        {
            if (gradient)
            {
                auto const [x, y, z] = *gradient;
                float const length = std::hypot(x, y, z);
                if (std::isfinite(length) && length > 0.f)
                {
                    return float3{x / length, y / length, z / length};
                }
            }
            return std::nullopt;
        }

        Json encodeRevision(SurfaceInspectionSnapshot const & snapshot)
        {
            return {{"document_revision", snapshot.documentVersion},
                    {"preview_revision", snapshot.previewRevision},
                    {"target",
                     {{"resource_id", snapshot.target.resourceId},
                      {"full_document", snapshot.target.isFullDocument()},
                      {"build_item_index", snapshot.target.buildItemIndex},
                      {"component_path", snapshot.target.componentPath}}}};
        }

        float readNumber(Json const & args, char const * key)
        {
            auto const value = args.find(key);
            if (value == args.end() || !value->is_number())
            {
                throw std::invalid_argument(std::string{"Expected a number for "} + key);
            }
            auto const number = value->get<float>();
            if (!std::isfinite(number))
            {
                throw std::invalid_argument(std::string{"Expected a finite number for "} + key);
            }
            return number;
        }

        float3 readBound(Json const & args, char const * key)
        {
            auto const value = args.find(key);
            if (value == args.end() || !value->is_array() || value->size() != 3 ||
                !std::ranges::all_of(*value,
                                     [](Json const & element) { return element.is_number(); }))
            {
                throw std::invalid_argument(std::string{"Expected three numeric coordinates for "} +
                                            key);
            }
            return {(*value)[0].get<float>(), (*value)[1].get<float>(), (*value)[2].get<float>()};
        }

        std::string_view getFailureStatus(nodes::ThicknessStatus const status)
        {
            switch (status)
            {
            case nodes::ThicknessStatus::OffSurface:
                return "off_surface";
            case nodes::ThicknessStatus::UnusableNormal:
                return "unusable_normal";
            case nodes::ThicknessStatus::NoInteriorStart:
                return "no_interior_start";
            case nodes::ThicknessStatus::NoExit:
                return "no_exit";
            case nodes::ThicknessStatus::SampleBudgetExhausted:
                return "sample_budget_exhausted";
            case nodes::ThicknessStatus::NonFiniteField:
                return "non_finite_field";
            case nodes::ThicknessStatus::Measured:
                break;
            }
            throw std::logic_error("Expected a wall thickness failure status");
        }

        nodes::ThicknessResult measureCone(nodes::ShapeField const & field,
                                           float3 const point,
                                           float3 const n,
                                           float const threshold,
                                           float const travel,
                                           nodes::SurfaceSearchOptions const & options)
        {
            auto best = nodes::measureWallThickness(field, point, n, threshold, travel, options);
            if (best.status != nodes::ThicknessStatus::Measured &&
                best.status != nodes::ThicknessStatus::NoExit)
            {
                return best;
            }
            float3 const tangent =
              std::abs(n.z) < 0.9f ? float3{-n.y, n.x, 0.f} : float3{0.f, -n.z, n.y};
            float const length = std::hypot(tangent.x, tangent.y, tangent.z);
            float3 const u{tangent.x / length, tangent.y / length, tangent.z / length};
            float3 const v{n.y * u.z - n.z * u.y, n.z * u.x - n.x * u.z, n.x * u.y - n.y * u.x};
            float const coneSlope = 0.2679492f; // tan(15 degrees)
            for (float3 const axis : {u, v})
            {
                for (float const sign : {-1.f, 1.f})
                {
                    float const offset = coneSlope * sign;
                    auto const candidate = nodes::measureWallThickness(
                      field,
                      point,
                      {n.x + offset * axis.x, n.y + offset * axis.y, n.z + offset * axis.z},
                      threshold,
                      travel,
                      options);
                    if (candidate.measurement &&
                        (!best.measurement ||
                         candidate.measurement->thicknessMm < best.measurement->thicknessMm))
                    {
                        best = candidate;
                    }
                }
            }
            return best;
        }

        Json scan(Document const & document, Json const & args)
        {
            try
            {
                auto const low = readBound(args, "bounds_min_mm");
                auto const high = readBound(args, "bounds_max_mm");
                auto const threshold = readNumber(args, "min_thickness_threshold");
                unsigned grid = 4;
                if (auto const supplied = args.find("grid_size"); supplied != args.end())
                {
                    if (!supplied->is_number_integer() || *supplied < 2 || *supplied > 8)
                    {
                        throw std::invalid_argument("grid_size must be an integer from 2 to 8");
                    }
                    grid = supplied->get<unsigned>();
                }
                auto const snapshot = captureSurfaceInspection(document);
                auto workspace = snapshot.evaluator.createWorkspace();
                auto const field = [&snapshot, &workspace](float3 const point)
                { return snapshot.evaluator.evaluate(point, workspace).distance; };
                auto const normal = [&snapshot, &workspace](float3 const point)
                { return getNormal(snapshot.evaluator.evaluateGradient(point, workspace)); };
                auto const cancelled = [&snapshot, &document]
                { return !snapshot.isCurrent(document); };
                auto const samples =
                  nodes::scanWallThickness(field, normal, low, high, threshold, grid, cancelled);
                if (samples.cancelled || cancelled())
                {
                    return {{"success", false},
                            {"status", "stale_preview"},
                            {"error", "The preview changed; repeat the scan on the current model"}};
                }
                Json measurements = Json::array();
                for (auto const & item : samples.thinnest)
                {
                    measurements.push_back({{"front_mm", encodePoint(item.front)},
                                            {"back_mm", encodePoint(item.back)},
                                            {"thickness_mm", item.thicknessMm},
                                            {"below_threshold", item.isBelowThreshold}});
                }
                auto result = encodeRevision(snapshot);
                result.update({{"success", samples.measuredPoints != 0},
                               {"method", "six_axis_first_hit_grid"},
                               {"grid_size_per_face", grid},
                               {"bounds_min_mm", encodePoint(low)},
                               {"bounds_max_mm", encodePoint(high)},
                               {"threshold_mm", threshold},
                               {"attempted_rays", samples.attemptedRays},
                               {"surface_hits", samples.surfaceHits},
                               {"measured_points", samples.measuredPoints},
                               {"failed_queries", samples.failedQueries},
                               {"thinnest_samples", std::move(measurements)}});
                if (samples.measuredPoints == 0)
                {
                    result["error"] =
                      "The search did not produce any reliable thickness measurements";
                }
                return result;
            }
            catch (std::invalid_argument const & error)
            {
                return {{"success", false}, {"error", error.what()}};
            }
        }

        Json inspect(Document const & document, Json const & args, bool const measure)
        {
            try
            {
                float3 const point{
                  readNumber(args, "x"), readNumber(args, "y"), readNumber(args, "z")};
                float const threshold = measure ? readNumber(args, "min_thickness_threshold") : 0.f;
                if (measure && threshold <= 0.f)
                {
                    throw std::invalid_argument("min_thickness_threshold must be positive");
                }
                auto const snapshot = captureSurfaceInspection(document);
                auto workspace = snapshot.evaluator.createWorkspace();
                auto const & trace = snapshot.evaluator.evaluateTrace(point, workspace);
                nodes::SurfaceSearchOptions const options;
                auto result = describeSurfacePoint(point, trace, options.toleranceMm);
                if (measure && result.at("success") == true)
                {
                    auto const normal = getNormal(trace.gradient);
                    if (std::abs(trace.value.distance) > options.toleranceMm || !normal)
                    {
                        result["success"] = false;
                        result["error"] =
                          "Wall thickness requires a surface point and usable normal";
                        result["status"] = normal ? "off_surface" : "unusable_normal";
                    }
                    else
                    {
                        nodes::ShapeField const field = [&snapshot, &workspace](float3 const sample)
                        { return snapshot.evaluator.evaluate(sample, workspace).distance; };
                        float const travelLimitMm = 250.f;
                        auto const thickness =
                          measureCone(field, point, *normal, threshold, travelLimitMm, options);
                        if (!thickness.measurement)
                        {
                            result["success"] = false;
                            result["error"] = "No reliable wall-thickness measurement";
                            result["status"] = getFailureStatus(thickness.status);
                        }
                        else
                        {
                            auto const & measured = *thickness.measurement;
                            auto const & back =
                              snapshot.evaluator.evaluateTrace(measured.back, workspace);
                            auto backDescription =
                              describeSurfacePoint(measured.back, back, options.toleranceMm);
                            addGeneratedSurfaceSources(document, snapshot, result);
                            addGeneratedSurfaceSources(document, snapshot, backDescription);
                            result = {{"success", true},
                                      {"method", "inward_normal_and_15_degree_cone"},
                                      {"tolerance_mm", options.toleranceMm},
                                      {"thickness_mm", measured.thicknessMm},
                                      {"threshold_mm", threshold},
                                      {"below_threshold", measured.isBelowThreshold},
                                      {"front", std::move(result)},
                                      {"back", std::move(backDescription)}};
                        }
                        result["max_travel_mm"] = travelLimitMm;
                    }
                }
                if (!measure)
                {
                    addGeneratedSurfaceSources(document, snapshot, result);
                }
                if (!snapshot.isCurrent(document))
                {
                    return {
                      {"success", false},
                      {"status", "stale_preview"},
                      {"error", "The preview changed; repeat the query on the current model"}};
                }
                result.update(encodeRevision(snapshot));
                return result;
            }
            catch (std::invalid_argument const & error)
            {
                return {{"success", false}, {"error", error.what()}};
            }
        }
    }

    bool SurfaceInspectionSnapshot::isCurrent(Document const & document) const
    {
        auto const & current = document.getMeshSdfEvaluationConfig();
        return document.documentIdentity() == documentIdentity &&
               document.saveVersion() == documentVersion &&
               document.previewTargetRevision() == previewRevision &&
               meshSdfConfig.method == current.method &&
               meshSdfConfig.useEarlyExit == current.useEarlyExit &&
               meshSdfConfig.inflationDistance == current.inflationDistance &&
               meshSdfConfig.voxelGridResolution == current.voxelGridResolution &&
               meshSdfConfig.fwnBeta == current.fwnBeta &&
               meshSdfConfig.fwnFarFieldFactor == current.fwnFarFieldFactor &&
               meshSdfConfig.fwnUseSignCache == current.fwnUseSignCache &&
               meshSdfConfig.nanovdbVoxelSize_mm == current.nanovdbVoxelSize_mm;
    }

    SurfaceInspectionSnapshot captureSurfaceInspection(Document const & document,
                                                       bool const includeTranslucency)
    {
        auto const token = document.waitForAssemblyToken();
        auto const identity = document.documentIdentity();
        auto const version = document.saveVersion();
        auto const revision = document.previewTargetRevision();
        auto const target = document.getPreviewRenderTarget();
        auto const meshSdfConfig = document.getMeshSdfEvaluationConfig();
        auto const assembly = document.getPreviewAssembly();
        if (!assembly)
        {
            throw std::invalid_argument("No active preview assembly");
        }
        return {identity,
                version,
                revision,
                target,
                meshSdfConfig,
                nodes::InstrumentedCpuVisitor{
                  *assembly, assembly->getAssemblyModelId(), &document.getResourceManager(),
                  document.getBackendKind(), includeTranslucency}};
    }

    Json describeSurfacePoint(float3 const point,
                              nodes::CpuSurfaceTrace const & trace,
                              float const surfaceToleranceMm)
    {
        if (!std::isfinite(trace.value.distance))
        {
            return {{"success", false},
                    {"status", "non_finite_field"},
                    {"error", "The shape output is not finite at this point"}};
        }
        Json contributions = Json::array();
        std::map<std::vector<nodes::NodeId>, nodes::ResourceId> callSites;
        for (auto const & port : trace.ports)
        {
            if (port.nodeType == "FunctionCall")
            {
                auto path = port.callStack;
                path.push_back(port.node);
                callSites.try_emplace(std::move(path), port.model);
            }
        }
        for (auto const & item : nodes::rankPickContributions(trace))
        {
            Json contribution{{"model_resource_id", item.model},
                              {"node_id", item.node},
                              {"call_stack", item.callStack},
                              {"node_type", item.nodeType},
                              {"role", nodes::getPickRoleName(item.role)},
                              {"weight", item.weight}};
            if (!item.callStack.empty())
            {
                Json sites = Json::array();
                std::vector<nodes::NodeId> path;
                for (auto const node : item.callStack)
                {
                    path.push_back(node);
                    if (auto const site = callSites.find(path); site != callSites.end())
                    {
                        sites.push_back({{"model_resource_id", site->second}, {"node_id", node}});
                    }
                }
                contribution["call_sites"] = std::move(sites);
            }
            contributions.push_back(std::move(contribution));
        }
        bool const onSurface = std::abs(trace.value.distance) <= surfaceToleranceMm;
        auto const normal = onSurface ? getNormal(trace.gradient) : std::nullopt;
        return {{"success", true},
                {"point_mm", encodePoint(point)},
                {"distance_mm", trace.value.distance},
                {"normal_status",
                 normal      ? "available"
                 : onSurface ? "unusable_normal"
                             : "off_surface"},
                {"normal", normal ? encodePoint(*normal) : Json(nullptr)},
                {"contributions", std::move(contributions)}};
    }

    void addGeneratedSurfaceSources(Document const & document,
                                    SurfaceInspectionSnapshot const & snapshot,
                                    Json & inspection)
    {
        auto const contributions = inspection.find("contributions");
        if (contributions == inspection.end() || contributions->empty())
        {
            return;
        }
        auto const token = document.waitForAssemblyToken();
        if (!snapshot.isCurrent(document))
        {
            return;
        }
        auto const assembly = document.getAssembly();
        struct FunctionSources
        {
            GeneratedSnippetMap generated;
            nodes::SnippetProvenance const * authored{};
        };
        std::map<nodes::ResourceId, FunctionSources> sources;
        auto const addSource = [&](Json & item) -> std::optional<std::size_t>
        {
            auto const id = item.at("model_resource_id").get<nodes::ResourceId>();
            auto [entry, first] = sources.try_emplace(id);
            if (first && assembly &&
                (snapshot.target.isFullDocument() || id != assembly->getAssemblyModelId()))
            {
                if (auto const original = assembly->findModel(id))
                {
                    nodes::Model model(*original);
                    std::vector<FunctionOutput> outputs;
                    if (auto const * end = model.getEndNode())
                    {
                        for (auto const & [name, parameter] : end->constParameter())
                        {
                            if (auto const & source = parameter.getConstSource())
                            {
                                outputs.emplace_back(name,
                                                     source->type ==
                                                         nodes::ParameterTypeIndex::Float3
                                                       ? ArgumentType::Vector
                                                       : ArgumentType::Scalar);
                            }
                        }
                    }
                    auto const canonical = ExpressionToGraphConverter::convertGraphToSnippet(
                      model, {}, outputs, assembly.get(), &entry->second.generated);
                    auto const & provenance = original->getSnippetProvenance();
                    if (provenance.canonicalSnippet == canonical && original->hasCurrentSnippetProvenance())
                    {
                        entry->second.authored = &provenance;
                    }
                }
            }
            auto const node = item.at("node_id").get<nodes::NodeId>();
            auto const found = entry->second.generated.find(node);
            if (found != entry->second.generated.end())
            {
                auto const & span = found->second;
                item["source_kind"] = "generated_function_snippet";
                item["dsl_line_start"] = span.line;
                item["dsl_line_end"] = span.line;
                item["dsl_symbol_name"] = span.symbol;
                item["expression_snippet"] = span.statement.substr(0, 512);
                if (auto const * authored = entry->second.authored)
                {
                    if (auto const source = authored->spans.find(node);
                        source != authored->spans.end() && source->second.generatedLine == span.line)
                    {
                        auto const & original = source->second;
                        item["authored_source"] = {
                          {"kind", authored->isProgramBody ? "program_snippet" : "function_snippet"},
                          {"line_start", original.startLine},
                          {"line_end", original.endLine},
                          {"symbol", original.symbol},
                          {"excerpt", original.excerpt}};
                        return original.statementOffset;
                    }
                }
            }
            return std::nullopt;
        };
        using ExpressionKey =
          std::tuple<nodes::ResourceId, std::vector<nodes::NodeId>, std::size_t>;
        std::map<ExpressionKey, std::size_t> groupsBySource;
        Json expressions = Json::array();
        for (auto & item : *contributions)
        {
            if (auto const offset = addSource(item))
            {
                auto const [group, inserted] = groupsBySource.try_emplace(
                  ExpressionKey{item.at("model_resource_id").get<nodes::ResourceId>(),
                                item.at("call_stack").get<std::vector<nodes::NodeId>>(),
                                *offset},
                  expressions.size());
                if (inserted)
                {
                    expressions.push_back({{"model_resource_id", item.at("model_resource_id")},
                                           {"call_stack", item.at("call_stack")},
                                           {"source", item.at("authored_source")},
                                           {"weight", item.at("weight")},
                                           {"node_ids", Json::array()}});
                }
                expressions.at(group->second).at("node_ids").push_back(item.at("node_id"));
            }
            if (auto const sites = item.find("call_sites"); sites != item.end())
            {
                for (auto & site : *sites)
                {
                    addSource(site);
                }
            }
        }
        if (!expressions.empty())
        {
            inspection["authored_expressions"] = std::move(expressions);
        }
    }
    void registerSurfaceInspectionTools(tools::ToolRegistry & registry, Document & document)
    {
        Json const coordinate{{"type", "number"},
                              {"description", "World coordinate in millimetres"}};
        Json schema{{"type", "object"},
                    {"required", {"x", "y", "z"}},
                    {"properties", {{"x", coordinate}, {"y", coordinate}, {"z", coordinate}}}};
        registry.registerSyncTool(
          {"inspect_surface_point",
           "Inspect shape, normal and graph contributions at a point in the current preview.",
           schema,
           tools::ToolPolicy::ReadOnly},
          [&document](Json const & args) { return inspect(document, args, false); });

        schema["required"].push_back("min_thickness_threshold");
        schema["properties"]["min_thickness_threshold"] = {
          {"type", "number"},
          {"exclusiveMinimum", 0},
          {"description", "Minimum thickness in millimetres"}};
        registry.registerSyncTool(
          {"measure_wall_thickness",
           "Measure directional wall thickness from a surface point in the current preview.",
           std::move(schema),
           tools::ToolPolicy::ReadOnly},
          [&document](Json const & args) { return inspect(document, args, true); });

        Json const corner{
          {"type", "array"}, {"minItems", 3}, {"maxItems", 3}, {"items", {{"type", "number"}}}};
        registry.registerSyncTool(
          {"scan_wall_thickness",
           "Sample first-hit surfaces of the current preview on a bounded grid. "
           "Reports measured thin regions, not a global thickness certificate.",
           {{"type", "object"},
            {"required", {"bounds_min_mm", "bounds_max_mm", "min_thickness_threshold"}},
            {"properties",
             {{"bounds_min_mm", corner},
              {"bounds_max_mm", corner},
              {"grid_size", {{"type", "integer"}, {"minimum", 2}, {"maximum", 8}}},
              {"min_thickness_threshold", {{"type", "number"}, {"exclusiveMinimum", 0}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&document](Json const & args) { return scan(document, args); });
    }
}
