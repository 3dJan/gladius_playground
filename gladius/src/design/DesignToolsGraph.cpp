#include "DesignToolsInternal.h"

#include "AgentToolOutput.h"
#include "../Document.h"

#include <algorithm>
#include <cctype>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace gladius::design::detail
{
    void registerDesignGraphTools(tools::ToolRegistry & registry, DesignToolContext & ctx)
    {
        registry.registerSyncTool(
          {"get_design_summary",
           "Get a summary of the current design phase, requirements, nodes, variants, and active configuration.",
           {{"type", "object"}, {"properties", nlohmann::json::object()}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const &) -> nlohmann::json
          {
              // Compact: the full dump (previews included) rode along in history for every later
              // turn and cost more prompt tokens than any other single tool result.
              nlohmann::json res = agent_tool_output::compactDesignGraph(ctx.graph.toJson());
              // The summary already starts with the goal; sending both repeats several KB.
              res.erase("goal");
              res["success"] = true;
              res["summary"] = ctx.graph.summarize();
              return res;
          });

        registry.registerSyncTool(
          {"add_requirement",
           "Add a user-requested or directly entailed requirement. Do not add implementation assumptions as requirements.",
           {{"type", "object"},
            {"required", {"description"}},
            {"properties",
             {{"description", {{"type", "string"}}},
              {"category", {{"type", "string"}}},
              {"mandatory",
               {{"type", "boolean"},
                {"description",
                 "True only for a user-stated requirement or direct mathematical consequence; otherwise false."}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::string const desc = args.value("description", "");
              if (desc.empty())
              {
                  return {{"success", false}, {"error", "description is required"}};
              }
              std::string const id = ctx.graph.addRequirement(
                desc,
                args.value("category", "functional"),
                args.value("mandatory", false),
                /*derivedByAi=*/true);
              notifyDesignStateChanged(ctx);
              return {{"success", true}, {"requirementId", id}};
          });

        registry.registerSyncTool(
          {"add_function",
           "Add a function or component node to the hierarchical design graph. "
           "Only use parentNodeId for true containment under a system or function_group; "
           "siblings in the same assembly share the same parentNodeId.",
           {{"type", "object"},
            {"required", {"name"}},
            {"properties",
             {{"nodeId",
               {{"type", "string"},
                {"description",
                 "Optional existing node to update: replaces its addressedRequirements "
                 "without creating a node"}}},
              {"name", {{"type", "string"}}},
              {"type",
               {{"type", "string"},
                {"enum", {"system", "function_group", "function", "component", "feature"}}}},
              {"parentNodeId", {{"type", "string"}}},
              {"addressedRequirements", {{"type", "array"}, {"items", {{"type", "string"}}}}},
              {"operation",
               {{"type", "string"},
                {"enum", {"union", "smooth_union", "difference", "intersection"}}}},
              {"targets", {{"type", "array"}, {"items", {{"type", "string"}}}}},
              {"blendRadiusMm", {{"type", "number"}}},
              {"justification", {{"type", "string"}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (std::string const existingNodeId = args.value("nodeId", "");
                  !existingNodeId.empty())
              {
                  if (ctx.graph.findNode(existingNodeId) == nullptr)
                  {
                      return {{"success", false},
                              {"error",
                               "Unknown nodeId: " + existingNodeId
                                 + ". nodeId only updates an existing design node; omit it to "
                                   "create a new node. Existing nodes: "
                                 + [&ctx]()
                                   {
                                       std::string list;
                                       for (auto const & [id, node] : ctx.graph.nodes())
                                       {
                                           if (!list.empty())
                                           {
                                               list += ", ";
                                           }
                                           list += node.name + " (" + id + ")";
                                       }
                                       return list.empty() ? std::string{"none"} : list;
                                   }()}};
                  }
                  std::vector<std::string> addressedReqs
                    = readStringArray(args, "addressedRequirements");
                  if (!ctx.graph.setNodeAddressedRequirements(existingNodeId,
                                                             std::move(addressedReqs)))
                  {
                      return {{"success", false},
                              {"error", "Could not update node: " + existingNodeId}};
                  }
                  notifyDesignStateChanged(ctx, DesignPhase::DecomposeFunctions);
                  return {{"success", true},
                          {"nodeId", existingNodeId},
                          {"updated", true},
                          {"addressedRequirements",
                           args.value("addressedRequirements", std::vector<std::string>{})}};
              }
              std::string const name = args.value("name", "");
              if (name.empty())
              {
                  return {{"success", false}, {"error", "name is required"}};
              }
              std::string const typeStr = args.value("type", "function");
              DesignNodeType nodeType = DesignNodeType::Function;
              if (typeStr == "system")
                  nodeType = DesignNodeType::System;
              else if (typeStr == "function_group")
                  nodeType = DesignNodeType::FunctionGroup;
              else if (typeStr == "component")
                  nodeType = DesignNodeType::Component;
              else if (typeStr == "feature")
                  nodeType = DesignNodeType::Feature;

              std::string const parentId = args.value("parentNodeId", "");
              if (!parentId.empty())
              {
                  DesignNode const * parentNode = ctx.graph.findNode(parentId);
                  if (parentNode == nullptr)
                  {
                      return {{"success", false}, {"error", "Unknown parentNodeId: " + parentId}};
                  }
                  if ((parentNode->type == DesignNodeType::Component
                       || parentNode->type == DesignNodeType::Feature)
                      && (nodeType == DesignNodeType::Component
                          || nodeType == DesignNodeType::Function))
                  {
                      return {{"success", false},
                              {"error",
                               "Cannot nest component/function '" + name + "' under leaf node '"
                                 + parentNode->name + "' (" + parentId
                                 + "). Sibling components must share a 'system' or "
                                   "'function_group' parentNodeId (or omit parentNodeId for top-level)."}};
                  }
                  constexpr std::size_t kMaxDecompositionDepth = 4;
                  constexpr std::size_t kHardDecompositionDepth = 6;
                  std::size_t const newDepth = ctx.graph.nodeDepth(parentId) + 1;
                  if (newDepth >= kHardDecompositionDepth)
                  {
                      return {{"success", false},
                              {"error",
                               "Decomposition depth limit ("
                                 + std::to_string(kHardDecompositionDepth)
                                 + ") reached; model this leaf directly instead of splitting further"}};
                  }
                  if (newDepth >= kMaxDecompositionDepth && args.value("justification", "").empty())
                  {
                      return {{"success", false},
                              {"error",
                               "Decomposition at depth >= "
                                 + std::to_string(kMaxDecompositionDepth)
                                 + " requires a non-empty 'justification' explaining why further splitting is needed"}};
                  }
              }

              std::vector<std::string> addressedReqs = readStringArray(args, "addressedRequirements");
              std::vector<std::string> const targets = readStringArray(args, "targets");
              for (auto const & target : targets)
              {
                  if (ctx.graph.findNode(target) == nullptr)
                  {
                      return {{"success", false}, {"error", "Unknown target node: " + target}};
                  }
              }
              std::string const operation = args.value("operation", "union");
              double const blendRadiusMm = args.value("blendRadiusMm", 0.0);
              if (operation == "smooth_union" && blendRadiusMm <= 0.0)
              {
                  return {{"success", false},
                          {"error", "smooth_union requires a positive blendRadiusMm"}};
              }
              if ((operation == "difference" || operation == "intersection") && targets.empty())
              {
                  return {{"success", false},
                          {"error", operation + " requires at least one target node"}};
              }

              std::string const id =
                ctx.graph.addNode(nodeType, name, parentId, std::move(addressedReqs));
              if (operation != "union" || !targets.empty() || blendRadiusMm > 0.0)
              {
                  (void) ctx.graph.setNodeComposition(
                    id, compositionModeFromString(operation), blendRadiusMm, targets);
              }
              notifyDesignStateChanged(ctx, DesignPhase::DecomposeFunctions);
              return {{"success", true},
                      {"nodeId", id},
                      {"depth", ctx.graph.nodeDepth(id)},
                      {"operation", operation},
                      {"targets", targets}};
          });

        registry.registerSyncTool(
          {"create_variant",
           "Create a solution principle or geometric variant for a design node.",
           {{"type", "object"},
            {"required", {"nodeId", "name"}},
            {"properties",
             {{"nodeId", {{"type", "string"}}},
              {"name", {{"type", "string"}}},
              {"rationale", {{"type", "string"}}},
              {"fidelity",
               {{"type", "string"}, {"enum", {"symbolic", "envelope", "structural", "detailed"}}}},
              {"parameters", {{"type", "object"}}},
              {"modelResourceId", {{"type", "integer"}}},
              {"functionName", {{"type", "string"}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::string const nodeId = args.value("nodeId", "");
              std::string const name = args.value("name", "");
              std::string const fidStr = args.value("fidelity", "symbolic");
              FidelityLevel fid = FidelityLevel::Symbolic;
              if (fidStr == "envelope")
                  fid = FidelityLevel::Envelope;
              else if (fidStr == "structural")
                  fid = FidelityLevel::Structural;
              else if (fidStr == "detailed")
                  fid = FidelityLevel::Detailed;

              nlohmann::json const params =
                args.contains("parameters") && args["parameters"].is_object()
                  ? args["parameters"]
                  : nlohmann::json::object();

              std::string const id =
                ctx.graph.createVariant(nodeId, name, args.value("rationale", ""), fid, params);
              if (id.empty())
              {
                  return {{"success", false},
                          {"error",
                           unknownIdError("nodeId",
                                          nodeId,
                                          ctx.graph.nodes(),
                                          [](DesignNode const & n) { return n.name; })}};
              }
              uint32_t const resId = args.value("modelResourceId", 0u);
              std::string const fnName = args.value("functionName", "");
              if (resId != 0u || !fnName.empty())
              {
                  ctx.graph.setVariantResource(id, resId, fnName);
              }
              notifyDesignStateChanged(ctx, DesignPhase::GenerateSolutionPrinciples);
              return {{"success", true}, {"variantId", id}};
          });

        registry.registerSyncTool(
          {"reject_variant",
           "Reject a weak or incompatible variant while preserving its rationale.",
           {{"type", "object"},
            {"required", {"variantId"}},
            {"properties", {{"variantId", {{"type", "string"}}}, {"reason", {{"type", "string"}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::string const vid = args.value("variantId", "");
              bool const ok = ctx.graph.rejectVariant(vid, args.value("reason", ""));
              if (ok)
              {
                  return nlohmann::json{{"success", true}};
              }
              return {{"success", false},
                      {"error",
                       unknownIdError("variantId",
                                      vid,
                                      ctx.graph.variants(),
                                      [](DesignVariant const & v) { return v.name; })}};
          });

        registry.registerSyncTool(
          {"report_subtask",
           "Report that the current sub-task (requirements or decomposition) is complete and why. "
           "The orchestrator treats a run without this report as failed work.",
           {{"type", "object"},
            {"required", {"summary"}},
            {"properties", {{"summary", {{"type", "string"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (ctx.subtaskGate)
              {
                  std::string const gateError = ctx.subtaskGate();
                  if (!gateError.empty())
                  {
                      return {{"success", false},
                              {"reported", false},
                              {"error", gateError},
                              {"hint",
                               "Fix the listed gaps in this phase, then call report_subtask again."}};
                  }
              }
              ctx.lastSubtaskSummary = args.value("summary", "");
              ++ctx.subtaskReports;
              return {{"success", true},
                      {"reported", true},
                      {"summary", ctx.lastSubtaskSummary},
                      {"hint", "Stop now: the orchestrator owns the next phase."}};
          });

        registry.registerSyncTool(
          {"freeze_component",
           "Freeze a design node so configuration switches or hybridizations do not alter it.",
           {{"type", "object"},
            {"required", {"nodeId"}},
            {"properties", {{"nodeId", {{"type", "string"}}}, {"frozen", {{"type", "boolean"}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::string const nid = args.value("nodeId", "");
              bool const freeze = args.value("frozen", true);
              bool const ok = freeze ? ctx.graph.freezeNode(nid) : ctx.graph.unfreezeNode(nid);
              if (ok)
              {
                  return nlohmann::json{{"success", true}};
              }
              return {{"success", false},
                      {"error",
                       unknownIdError("nodeId",
                                      nid,
                                      ctx.graph.nodes(),
                                      [](DesignNode const & n) { return n.name; })}};
          });

        registry.registerSyncTool(
          {"define_interface",
           "Attach an explicit component interface specification to a variant.",
           {{"type", "object"},
            {"required", {"variantId", "name", "kind"}},
            {"properties",
             {{"variantId", {{"type", "string"}}},
              {"name", {{"type", "string"}}},
              {"kind", {{"type", "string"}}},
              {"specification", {{"type", "object"}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::string const vid = args.value("variantId", "");
              Interface iface{vid + "_" + args.value("name", "iface"),
                              args.value("name", ""),
                              args.value("kind", "mount"),
                              args.value("specification", nlohmann::json::object())};
              bool const ok = ctx.graph.defineInterface(vid, std::move(iface));
              return ok ? nlohmann::json{{"success", true}}
                        : nlohmann::json{{"success", false}, {"error", "Unknown variantId: " + vid}};
          });

        registry.registerSyncTool(
          {"create_configuration",
           "Create a named system configuration mapping nodeIds to variantIds.",
           {{"type", "object"},
            {"required", {"name", "selectedVariants"}},
            {"properties",
             {{"name", {{"type", "string"}}}, {"selectedVariants", {{"type", "object"}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::unordered_map<std::string, std::string> sel;
              if (args.contains("selectedVariants") && args["selectedVariants"].is_object())
              {
                  for (auto const & [k, v] : args["selectedVariants"].items())
                  {
                      if (v.is_string())
                      {
                          sel[k] = v.get<std::string>();
                      }
                  }
              }
              std::vector<std::string> violations;
              bool const compat = ctx.catalogue.checkCompatibility(sel, violations);
              std::string const cid =
                ctx.graph.createConfiguration(args.value("name", "Concept"), std::move(sel));
              notifyDesignStateChanged(ctx, DesignPhase::BuildSystemConcepts);
              return {{"success", true},
                      {"configurationId", cid},
                      {"compatible", compat},
                      {"violations", violations}};
          });

        design::registerCoroutineTool(registry,
          {"activate_configuration",
           "Activate a system configuration in the design graph (preserving frozen nodes).",
           {{"type", "object"},
            {"required", {"configurationId"}},
            {"properties", {{"configurationId", {{"type", "string"}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> coro::task<nlohmann::json>
          {
              std::string const cid = args.value("configurationId", "");
              bool const ok = ctx.graph.activateConfiguration(cid);
              if (ok && ctx.captureViewport)
              {
                  auto png = (co_await ctx.captureViewport(
                              256, 256, "isometric", compute::ProjectionMode::Orthographic))
                               .png;
                  if (!png.empty())
                  {
                      ctx.graph.setConfigurationPreview(cid, std::move(png));
                  }
              }
              if (ok)
              {
                  notifyDesignStateChanged(ctx, DesignPhase::BuildSystemConcepts);
                  co_return nlohmann::json{{"success", true}, {"configurationId", cid}};
              }
              co_return {{"success", false},
                      {"error",
                       unknownIdError("configurationId",
                                      cid,
                                      ctx.graph.configurations(),
                                      [](Configuration const & c) { return c.name; })}};
          });

        registry.registerSyncTool(
          {"hybridize_variants",
           "Combine two configurations by overriding specified non-frozen nodes.",
           {{"type", "object"},
            {"required", {"name", "baseConfigId", "overrideConfigId", "overrideNodeIds"}},
            {"properties",
             {{"name", {{"type", "string"}}},
              {"baseConfigId", {{"type", "string"}}},
              {"overrideConfigId", {{"type", "string"}}},
              {"overrideNodeIds", {{"type", "array"}, {"items", {{"type", "string"}}}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::vector<std::string> nodes;
              if (args.contains("overrideNodeIds") && args["overrideNodeIds"].is_array())
              {
                  for (auto const & item : args["overrideNodeIds"])
                  {
                      if (item.is_string())
                      {
                          nodes.push_back(item.get<std::string>());
                      }
                  }
              }
              auto const res = ctx.graph.hybridizeConfigurations(args.value("name", "Hybrid"),
                                                                 args.value("baseConfigId", ""),
                                                                 args.value("overrideConfigId", ""),
                                                                 nodes);
              if (!res.has_value())
              {
                  return {{"success", false}, {"error", "Invalid baseConfigId or overrideConfigId"}};
              }
              return {{"success", true}, {"configurationId", *res}};
          });

        registry.registerSyncTool(
          {"hybridize_configurations",
           "Recombine two existing system configurations into a new hybrid configuration by overriding selected node IDs.",
           {{"type", "object"},
            {"required", {"newName", "baseConfigId", "overrideConfigId", "overrideNodeIds"}},
            {"properties",
             {{"newName", {{"type", "string"}}},
              {"baseConfigId", {{"type", "string"}}},
              {"overrideConfigId", {{"type", "string"}}},
              {"overrideNodeIds", {{"type", "array"}, {"items", {{"type", "string"}}}}},
              {"activate", {{"type", "boolean"}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::string const newName = args.value("newName", "");
              std::string const baseId = args.value("baseConfigId", "");
              std::string const overId = args.value("overrideConfigId", "");
              auto const nodeIds = readStringArray(args, "overrideNodeIds");
              if (newName.empty() || baseId.empty() || overId.empty())
              {
                  return {{"success", false},
                          {"error", "newName, baseConfigId, and overrideConfigId are required"}};
              }
              auto const newId = ctx.graph.hybridizeConfigurations(newName, baseId, overId, nodeIds);
              if (!newId.has_value())
              {
                  return {{"success", false}, {"error", "Base or override configuration not found"}};
              }
              if (args.value("activate", false))
              {
                  ctx.graph.activateConfiguration(*newId);
              }
              return {{"success", true}, {"configurationId", *newId}};
          });

        registry.registerSyncTool(
          {"add_variant_feedback",
           "Attach feedback or review comments to a design variant or configuration.",
           {{"type", "object"},
            {"required", {"targetId", "feedback"}},
            {"properties",
             {{"targetId", {{"type", "string"}}}, {"feedback", {{"type", "string"}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::string const targetId = args.value("targetId", "");
              std::string const feedback = args.value("feedback", "");
              if (targetId.empty())
              {
                  return {{"success", false}, {"error", "targetId is required"}};
              }
              if (ctx.graph.setVariantFeedback(targetId, feedback)
                  || ctx.graph.setConfigurationFeedback(targetId, feedback)
                  || ctx.checkpoints.setFeedback(targetId, feedback))
              {
                  return {{"success", true}, {"targetId", targetId}};
              }
              return {{"success", false}, {"error", "Target ID not found: " + targetId}};
          });

        registry.registerSyncTool(
          {"score_component_reusability",
           "Score a finished component/function for engineering quality and library reusability (0.0-1.0).",
           {{"type", "object"},
            {"required", {"componentName", "qualityScore", "reusabilityScore"}},
            {"properties",
             {{"componentName", {{"type", "string"}}},
              {"qualityScore", {{"type", "number"}}},
              {"reusabilityScore", {{"type", "number"}}},
              {"rationale", {{"type", "string"}}},
              {"suggestedCategory", {{"type", "string"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [](nlohmann::json const & args) -> nlohmann::json
          {
              double const quality = std::clamp(readNumber(args, "qualityScore", 0.0), 0.0, 1.0);
              double const reusability =
                std::clamp(readNumber(args, "reusabilityScore", 0.0), 0.0, 1.0);
              bool const recommendExport = (quality >= 0.75 && reusability >= 0.75);
              return {{"success", true},
                      {"componentName", args.value("componentName", "")},
                      {"qualityScore", quality},
                      {"reusabilityScore", reusability},
                      {"recommendLibraryExport", recommendExport},
                      {"suggestedCategory", args.value("suggestedCategory", "components")},
                      {"rationale", args.value("rationale", "")}};
          });

        registry.registerSyncTool(
          {"get_node",
           "Inspect a decomposed design node, its children, and its variants.",
           {{"type", "object"},
            {"required", {"nodeId"}},
            {"properties", {{"nodeId", {{"type", "string"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::string const nid = args.value("nodeId", "");
              auto const * node = ctx.graph.findNode(nid);
              if (!node)
              {
                  std::string error = unknownIdError("nodeId",
                                                      nid,
                                                      ctx.graph.nodes(),
                                                      [](DesignNode const & n) { return n.name; });
                  if (ctx.document != nullptr && ctx.document->getAssembly() != nullptr
                      && !nid.empty()
                      && std::all_of(nid.begin(), nid.end(), [](unsigned char c)
                                      { return std::isdigit(c) != 0; }))
                  {
                      try
                      {
                          auto const functionId = static_cast<ResourceId>(std::stoul(nid));
                          if (auto const model =
                                ctx.document->getAssembly()->findModel(functionId);
                              model != nullptr)
                          {
                              error += " " + nid + " is a function ID, not a design node ID: read "
                                       "it with get_program_snippet(functions=[\""
                                       + model->getDisplayName().value_or("") + "_" + nid + "\"]).";
                          }
                      }
                      catch (std::exception const &)
                      {
                      }
                  }
                  return {{"success", false}, {"error", std::move(error)}};
              }
              nlohmann::json vars = nlohmann::json::array();
              for (auto const & vid : node->variantIds)
              {
                  if (auto const * v = ctx.graph.findVariant(vid))
                  {
                      vars.push_back({{"id", v->id},
                                      {"name", v->name},
                                      {"status", toString(v->status)},
                                      {"fidelity", toString(v->fidelity)},
                                      {"modelResourceId", v->modelResourceId},
                                      {"functionName", v->functionName},
                                      {"parameters", v->parameters},
                                      {"pruningScore", v->evaluation.pruningScore}});
                  }
              }
              return {{"success", true},
                      {"id", node->id},
                      {"type", toString(node->type)},
                      {"name", node->name},
                      {"status", toString(node->status)},
                      {"addressedRequirements", node->addressedRequirements},
                      {"children", node->children},
                      {"variants", std::move(vars)}};
          });

        registry.registerSyncTool(
          {"get_children",
           "List child design nodes for a parent nodeId, or top-level root nodes when omitted.",
           {{"type", "object"}, {"properties", {{"nodeId", {{"type", "string"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::string const nid = args.value("nodeId", "");
              nlohmann::json out = nlohmann::json::array();
              if (nid.empty())
              {
                  std::set<std::string> hasParent;
                  for (auto const & [_id, n] : ctx.graph.nodes())
                  {
                      for (auto const & c : n.children)
                      {
                          hasParent.insert(c);
                      }
                  }
                  for (auto const & [id, n] : ctx.graph.nodes())
                  {
                      if (!hasParent.contains(id))
                      {
                          out.push_back({{"id", n.id},
                                         {"type", toString(n.type)},
                                         {"name", n.name},
                                         {"status", toString(n.status)},
                                         {"variantCount", n.variantIds.size()},
                                         {"childCount", n.children.size()}});
                      }
                  }
                  return {{"success", true}, {"children", std::move(out)}};
              }
              auto const * parent = ctx.graph.findNode(nid);
              if (!parent)
              {
                  return {{"success", false},
                          {"error",
                           unknownIdError("nodeId",
                                          nid,
                                          ctx.graph.nodes(),
                                          [](DesignNode const & n) { return n.name; })}};
              }
              for (auto const & cid : parent->children)
              {
                  if (auto const * child = ctx.graph.findNode(cid))
                  {
                      out.push_back({{"id", child->id},
                                     {"type", toString(child->type)},
                                     {"name", child->name},
                                     {"status", toString(child->status)},
                                     {"variantCount", child->variantIds.size()},
                                     {"childCount", child->children.size()}});
                  }
              }
              return {{"success", true}, {"nodeId", nid}, {"children", std::move(out)}};
          });

        registry.registerSyncTool(
          {"get_active_configuration",
           "Return the currently active system configuration and its selected component variants.",
           {{"type", "object"}, {"properties", nlohmann::json::object()}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const &) -> nlohmann::json
          {
              auto const active = ctx.graph.activeConfiguration();
              if (!active)
              {
                  return {{"success", true}, {"active", false}};
              }
              return {{"success", true},
                      {"active", true},
                      {"configurationId", active->id},
                      {"name", active->name},
                      {"selectedVariants", active->selectedVariants},
                      {"evaluation",
                       {{"deterministicPassed", active->evaluation.deterministicPassed},
                        {"deterministicWarnings", active->evaluation.deterministicWarnings},
                        {"pruningScore", active->evaluation.pruningScore}}},
                      {"userFeedback", active->userFeedback}};
          });

        registry.registerSyncTool(
          {"substitute_variant",
           "Swap a component variant in a configuration after validating frozen state, interfaces, and catalogue compatibility.",
           {{"type", "object"},
            {"required", {"nodeId", "variantId"}},
            {"properties",
             {{"configurationId", {{"type", "string"}}},
              {"nodeId", {{"type", "string"}}},
              {"variantId", {{"type", "string"}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::string cfgId = args.value("configurationId", "");
              if (cfgId.empty())
              {
                  if (auto const active = ctx.graph.activeConfiguration())
                  {
                      cfgId = active->id;
                  }
              }
              if (cfgId.empty())
              {
                  return {{"success", false},
                          {"error", "No configurationId provided and no active configuration"}};
              }
              std::string err;
              if (!ctx.graph.substituteVariant(
                    cfgId, args.value("nodeId", ""), args.value("variantId", ""), err))
              {
                  return {{"success", false}, {"error", err}};
              }
              auto const * cfg = ctx.graph.findConfiguration(cfgId);
              std::vector<std::string> violations;
              bool const compat =
                cfg != nullptr ? ctx.catalogue.checkCompatibility(cfg->selectedVariants, violations) : true;
              return {{"success", true},
                      {"configurationId", cfgId},
                      {"compatible", compat},
                      {"violations", violations},
                      {"selectedVariants",
                       cfg ? nlohmann::json(cfg->selectedVariants) : nlohmann::json::object()}};
          });

        nlohmann::json const iterationDecisionSchema = nlohmann::json::parse(R"json({
          "type": "object",
          "required": ["decision"],
          "properties": {
            "decision": { "type": "string", "enum": ["continue", "complete", "ask_user"] },
            "rationale": { "type": "string" },
            "focusNodes": { "type": "array", "items": { "type": "string" } },
            "instructionsByNode": { "type": "object", "additionalProperties": { "type": "string" } }
          }
        })json");

        registry.registerSyncTool(
          {"report_iteration_decision",
           "Close the current scrum iteration as the product owner: decide whether another pass "
           "makes sense, which nodes to refine, which to accept, and what new requirements or "
           "components the next pass must cover.",
           iterationDecisionSchema,
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (ctx.iterationDecision == nullptr)
              {
                  return {{"success", false},
                          {"error", "No iteration review is active in this run"}};
              }
              auto & decision = *ctx.iterationDecision;
              ctx.iterationDecisionReported = true;
              decision.decision = args.value("decision", "continue");
              decision.rationale = args.value("rationale", "");
              auto readList = [&args](char const * field, std::vector<std::string> & out)
              {
                  if (args.contains(field) && args[field].is_array())
                  {
                      for (auto const & entry : args[field])
                      {
                          if (entry.is_string())
                          {
                              out.push_back(entry.get<std::string>());
                          }
                      }
                  }
              };
              readList("focusNodes", decision.focusNodes);
              readList("acceptNodes", decision.acceptNodes);
              readList("rejectNodes", decision.rejectNodes);
              if (args.contains("instructionsByNode") && args["instructionsByNode"].is_object())
              {
                  for (auto const & [nodeId, text] : args["instructionsByNode"].items())
                  {
                      if (text.is_string())
                      {
                          decision.instructionsByNode[nodeId] = text.get<std::string>();
                      }
                  }
              }
              if (args.contains("newRequirements") && args["newRequirements"].is_array())
              {
                  for (auto const & entry : args["newRequirements"])
                  {
                      if (entry.is_string())
                      {
                          auto const id = ctx.graph.addRequirement(entry.get<std::string>(),
                                                                   "functional",
                                                                   true,
                                                                   /*derivedByAi=*/true);
                          decision.addedRequirements.push_back(id);
                      }
                  }
              }
              if (args.contains("newFunctions") && args["newFunctions"].is_array())
              {
                  for (auto const & entry : args["newFunctions"])
                  {
                      if (!entry.is_object())
                      {
                          continue;
                      }
                      auto const name = entry.value("name", "");
                      if (name.empty())
                      {
                          continue;
                      }
                      auto const nodeId = ctx.graph.addNode(
                        design::DesignNodeType::Component, name);
                      decision.addedNodes.push_back(nodeId);
                  }
              }
              return {{"success", true},
                      {"decision", decision.decision},
                      {"addedRequirements", decision.addedRequirements},
                      {"addedNodes", decision.addedNodes}};
          });

        registry.registerSyncTool(
          {"report_component",
           "Submit a structured self-report for a scoped component node before handing back to the orchestrator.",
           {{"type", "object"},
            {"required", {"nodeId"}},
            {"properties",
             {{"nodeId", {{"type", "string"}}},
              {"satisfied", {{"type", "array"}, {"items", {{"type", "string"}}}}},
              {"unsatisfied", {{"type", "array"}, {"items", {{"type", "string"}}}}},
              {"evidence", {{"type", "object"}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::string const nodeId = args.value("nodeId", "");
              if (nodeId.empty() || ctx.graph.findNode(nodeId) == nullptr)
              {
                  return {{"success", false}, {"error", "Unknown nodeId: " + nodeId}};
              }
              ComponentReport report;
              report.nodeId = nodeId;
              if (args.contains("satisfied") && args["satisfied"].is_array())
              {
                  for (auto const & entry : args["satisfied"])
                  {
                      if (entry.is_string())
                      {
                          report.satisfied.push_back(entry.get<std::string>());
                      }
                  }
              }
              if (args.contains("unsatisfied") && args["unsatisfied"].is_array())
              {
                  for (auto const & entry : args["unsatisfied"])
                  {
                      if (entry.is_string())
                      {
                          report.unsatisfied.push_back(entry.get<std::string>());
                      }
                  }
              }
              if (args.contains("evidence") && args["evidence"].is_object())
              {
                  report.evidence = args["evidence"];
              }
              ctx.componentReports[nodeId] = std::move(report);
              return {{"success", true}, {"nodeId", nodeId}};
          });

        registry.registerSyncTool(
          {"set_component_evaluation",
           "Record deterministic/heuristic/subjective evaluation notes on the active variant of a component node.",
           {{"type", "object"},
            {"required", {"nodeId"}},
            {"properties",
             {{"nodeId", {{"type", "string"}}},
              {"variantId", {{"type", "string"}}},
              {"deterministicPassed", {{"type", "array"}, {"items", {{"type", "string"}}}}},
              {"deterministicWarnings", {{"type", "array"}, {"items", {{"type", "string"}}}}},
              {"heuristicNotes", {{"type", "array"}, {"items", {{"type", "string"}}}}},
              {"subjectiveNotes", {{"type", "array"}, {"items", {{"type", "string"}}}}},
              {"pruningScore", {{"type", "number"}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::string const nodeId = args.value("nodeId", "");
              auto const * node = ctx.graph.findNode(nodeId);
              if (node == nullptr)
              {
                  return {{"success", false}, {"error", "Unknown nodeId: " + nodeId}};
              }
              std::string variantId = args.value("variantId", "");
              if (variantId.empty())
              {
                  if (auto const cfg = ctx.graph.activeConfiguration())
                  {
                      auto const it = cfg->selectedVariants.find(nodeId);
                      if (it != cfg->selectedVariants.end())
                      {
                          variantId = it->second;
                      }
                  }
              }
              if (variantId.empty() && !node->variantIds.empty())
              {
                  variantId = node->variantIds.front();
              }
              if (variantId.empty())
              {
                  return {{"success", false}, {"error", "No variant found for nodeId: " + nodeId}};
              }
              Evaluation eval;
              auto readStrings = [&](char const * key, std::vector<std::string> & out)
              {
                  if (args.contains(key) && args[key].is_array())
                  {
                      for (auto const & s : args[key])
                      {
                          if (s.is_string())
                          {
                              out.push_back(s.get<std::string>());
                          }
                      }
                  }
              };
              readStrings("deterministicPassed", eval.deterministicPassed);
              readStrings("deterministicWarnings", eval.deterministicWarnings);
              readStrings("heuristicNotes", eval.heuristicNotes);
              readStrings("subjectiveNotes", eval.subjectiveNotes);
              eval.pruningScore = args.value("pruningScore", 0.0);
              if (!ctx.graph.setVariantEvaluation(variantId, std::move(eval)))
              {
                  return {{"success", false}, {"error", "Unknown variantId: " + variantId}};
              }
              return {{"success", true}, {"nodeId", nodeId}, {"variantId", variantId}};
          });
    }
} // namespace gladius::design::detail
