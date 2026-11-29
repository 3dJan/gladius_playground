#include "DesignToolsInternal.h"

#include "AgentToolOutput.h"
#include "Renderability.h"
#include "../Document.h"
#include "../EventLogger.h"
#include "../ExpressionParser.h"
#include "../ExpressionToGraphConverter.h"
#include "../ProgramSnippetApplier.h"
#include "../io/3mf/VolumetricScaffold.h"
#include "../nodes/Assembly.h"
#include "../nodes/GraphOptimizer.h"

#include <array>
#include <exception>
#include <filesystem>
#include <string>
#include <vector>

namespace gladius::design::detail
{
    void registerDesignModelTools(tools::ToolRegistry & registry, DesignToolContext & ctx)
    {
        registry.registerSyncTool(
          {"begin_edit",
           "Begin a grouped edit transaction so multiple model edits form a single undo step.",
           {{"type", "object"},
            {"required", {"description"}},
            {"properties", {{"description", {{"type", "string"}}}}}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document assembly"}};
              }
              auto const assemblyToken = ctx.document->waitForAssemblyToken();
              bool const ok = ctx.transactions.beginEdit(
                args.value("description", "Agent edit"), *ctx.document->getAssembly());
              if (ok)
              {
                  notifyDesignStateChanged(ctx, DesignPhase::DevelopComponents);
              }
              return ok ? nlohmann::json{{"success", true}}
                        : nlohmann::json{{"success", false}, {"error", "Transaction already active"}};
          });

        registry.registerSyncTool(
          {"commit_edit",
           "Commit the active edit transaction to the user undo history.",
           {{"type", "object"}, {"properties", nlohmann::json::object()}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const &) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document assembly"}};
              }
              auto const assemblyToken = ctx.document->waitForAssemblyToken();
              bool const ok = ctx.transactions.commitEdit(*ctx.document->getAssembly());
              return ok ? nlohmann::json{{"success", true}}
                        : nlohmann::json{{"success", false}, {"error", "No active transaction"}};
          });

        registry.registerSyncTool(
          {"rollback_edit",
           "Roll back the active edit transaction, restoring the pre-edit assembly.",
           {{"type", "object"}, {"properties", nlohmann::json::object()}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const &) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document assembly"}};
              }
              auto const assemblyToken = ctx.document->waitForAssemblyToken();
              bool const ok = ctx.transactions.rollbackEdit(*ctx.document->getAssembly());
              return ok ? nlohmann::json{{"success", true}}
                        : nlohmann::json{{"success", false}, {"error", "No active transaction"}};
          });

        registry.registerSyncTool(
          {"create_checkpoint",
           "Create a named design checkpoint of the current assembly.",
           {{"type", "object"},
            {"required", {"label"}},
            {"properties", {{"label", {{"type", "string"}}}, {"level", {{"type", "integer"}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::vector<std::byte> png;
              if (ctx.captureViewport)
              {
                  png = ctx.captureViewport(
                    256, 256, "isometric", compute::ProjectionMode::Orthographic).png;
              }
              std::string id;
              if (ctx.document && ctx.document->getAssembly())
              {
                  // Token: snapshotting the assembly copies every node graph.
                  auto const assemblyToken = ctx.document->waitForAssemblyToken();
                  id = ctx.checkpoints.createCheckpoint(args.value("label", ""),
                                                        args.value("level", 0),
                                                        *ctx.document->getAssembly(),
                                                        std::move(png));
              }
              else
              {
                  nodes::Assembly emptyAssembly;
                  id = ctx.checkpoints.createCheckpoint(
                    args.value("label", ""), args.value("level", 0), emptyAssembly, std::move(png));
              }
              return {{"success", true}, {"checkpointId", id}};
          });

        registry.registerSyncTool(
          {"restore_checkpoint",
           "Restore a previously saved assembly checkpoint.",
           {{"type", "object"},
            {"required", {"checkpointId"}},
            {"properties", {{"checkpointId", {{"type", "string"}}}}}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document assembly"}};
              }
              std::string const id = args.value("checkpointId", "");
              auto const assemblyToken = ctx.document->waitForAssemblyToken();
              bool const ok = ctx.checkpoints.restoreCheckpoint(id, *ctx.document->getAssembly());
              return ok ? nlohmann::json{{"success", true}, {"checkpointId", id}}
                        : nlohmann::json{{"success", false}, {"error", "Unknown checkpointId: " + id}};
          });

        registry.registerSyncTool(
          {"get_model_summary",
           "Inspect the currently open 3MF document's functions, node counts, and build items.",
           {{"type", "object"}, {"properties", {{"bounds", {{"type", "boolean"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document"}};
              }
              auto const assembly = ctx.document->getAssembly();
              nlohmann::json funcs = nlohmann::json::array();
              // Token: reading every function graph must not overlap with mutations.
              // Released before collectRenderabilityFacts(), which probes the 3MF model.
              {
                  auto const assemblyToken = ctx.document->waitForAssemblyToken();
                  for (auto const & [fid, model] : assembly->getFunctions())
                  {
                      if (!model)
                      {
                          continue;
                      }
                      funcs.push_back({{"id", fid},
                                       {"name", model->getDisplayName().value_or("")},
                                       {"nodeCount", model->getSize()}});
                  }
              }
              // Function counts alone cannot tell the model whether anything will be visible, which
              // is why the scene facts ride along. The bounds probe samples the whole model on the
              // GPU, so it stays behind an explicit flag.
              auto const facts = collectRenderabilityFacts(ctx.document, args.value("bounds", false));
              nlohmann::json res = {{"success", true},
                                    {"functionCount", funcs.size()},
                                    {"functions", std::move(funcs)},
                                    {"assemblyModelId", assembly->getAssemblyModelId()},
                                    {"buildItemCount", facts.buildItemCount},
                                    {"levelSetCount", facts.levelSetCount},
                                    {"rootFunctionId", facts.rootFunctionId},
                                    {"rootOutputConsumed", facts.rootShapeConsumed},
                                    {"isRenderable", facts.isRenderable()}};
              if (!facts.modelBounds.empty())
              {
                  res["bounds"] = facts.modelBounds;
                  res["boundsUsable"] = facts.boundsUsable;
              }
              if (!facts.isRenderable())
              {
                  res["notRenderedBecause"] = facts.blockersAsText();
              }
              return res;
          });

        registry.registerSyncTool(
          {"ensure_output_chain",
           "Make the geometry visible by wiring the level set, bounding-box domain and build item "
           "that sample a shape function; a program alone never renders. Only needed when the model "
           "is not rendering yet (get_model_summary reports isRenderable false).",
           {{"type", "object"},
            {"properties",
             {{"functionId",
               {{"type", "integer"},
                {"description",
                 "Shape function to render. Omit to use the root or "
                 "the only function of the document."}}},
              {"minPoint", {{"type", "array"}, {"items", {{"type", "number"}}}}},
              {"maxPoint", {{"type", "array"}, {"items", {{"type", "number"}}}}}}}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document"}};
              }

              std::array<float, 3> minPoint{-kDefaultDomainHalfExtent,
                                            -kDefaultDomainHalfExtent,
                                            -kDefaultDomainHalfExtent};
              std::array<float, 3> maxPoint{kDefaultDomainHalfExtent,
                                            kDefaultDomainHalfExtent,
                                            kDefaultDomainHalfExtent};
              if (!readDomainPoint(args, "minPoint", minPoint)
                  || !readDomainPoint(args, "maxPoint", maxPoint))
              {
                  return {{"success", false},
                          {"error", "minPoint and maxPoint must be [x,y,z] number arrays"}};
              }

              try
              {
                  ctx.document->update3mfModel();

                  int functionId = args.value("functionId", 0);
                  auto const scaffold = [&]() -> io::VolumetricOutputChainReconciliation
                  {
                      // Everything in this scope inspects or mutates the node graph, so it runs
                      // while the assembly token is held. updateDocumentFrom3mfModel() and
                      // refreshModelBlocking() acquire their own locks and must stay outside.
                      auto const assemblyToken = ctx.document->waitForAssemblyToken();

                      ctx.document->getAssembly()->updateInputsAndOutputs();
                      auto const fail = [](std::string message)
                      {
                          io::VolumetricOutputChainReconciliation result{};
                          result.error = std::move(message);
                          return result;
                      };
                      auto const model = ctx.document->get3mfModel();
                      if (!model)
                      {
                          return fail("No 3MF model available");
                      }

                      if (functionId == 0)
                      {
                          functionId = pickOutputChainFunction(model);
                          if (functionId == 0)
                          {
                              return fail(
                                "Cannot tell which function to render. Pass functionId with the id "
                                "of the function that returns the shape.");
                          }
                      }

                      auto function = io::findFunctionResource(model,
                                                               static_cast<ResourceId>(functionId));
                      if (!function)
                      {
                          // A function the agent added lives in the 3MF model under the next free
                          // id, so look it up by the display name the caller already knows.
                          if (auto const gladiusModel = ctx.document->getAssembly()->findModel(
                                static_cast<ResourceId>(functionId));
                              gladiusModel)
                          {
                              function = io::findFunctionResourceByName(
                                model, gladiusModel->getDisplayName().value_or(""));
                          }
                      }
                      if (!function)
                      {
                          return fail("Function " + std::to_string(functionId)
                                      + " does not exist. Read get_model_summary for the ids.");
                      }

                      // lib3mf reports a default 'shape' port for every function, so the Gladius
                      // function is the only place that can say whether the snippet actually
                      // returned one. Checking it here keeps the failure from arriving half
                      // applied, after the level set already exists.
                      if (!functionReturnsShape(*ctx.document->getAssembly(), functionId))
                      {
                          return fail(
                            "Function " + std::to_string(functionId)
                            + " has no scalar 'shape' output, so nothing can be sampled from it. "
                              "Return the signed distance from an output named shape (a 'color' "
                              "output alone is not geometry).");
                      }

                      return io::reconcileVolumetricOutputChain(model,
                                                                function,
                                                                minPoint,
                                                                maxPoint,
                                                                ctx.document->getSharedLogger());
                  }();
                  if (!scaffold.success)
                  {
                      return {{"success", false}, {"error", scaffold.error}};
                  }

                  ctx.document->updateDocumentFrom3mfModel();
                  ctx.document->rebuildResourceDependencyGraph();
                  ctx.document->refreshModelBlocking();
                  ctx.document->markFileAsChanged();
                  ctx.document->signalStructuralEdit();
                  if (ctx.onDocumentModified)
                  {
                      ctx.onDocumentModified();
                  }

                  auto const facts = collectRenderabilityFacts(ctx.document);
                  nlohmann::json res = {{"success", facts.isRenderable()},
                                        {"levelSetId", scaffold.levelSetId},
                                        {"domainMeshId", scaffold.domainMeshId},
                                        {"channel", scaffold.channel},
                                        {"functionId", functionId},
                                        {"isRenderable", facts.isRenderable()}};
                  // Tells the caller when nothing had to change, so a repeated call is not mistaken
                  // for a second chain having been added.
                  res["chainAction"] =
                    scaffold.action == io::VolumetricOutputChainAction::AlreadyWired
                      ? "already-wired"
                      : (scaffold.action == io::VolumetricOutputChainAction::Rebound
                           ? "rebound"
                           : "created");
                  if (!facts.isRenderable())
                  {
                      res["error"] = "The output chain was added but the model still does not render: "
                                     + facts.blockersAsText();
                  }
                  return res;
              }
              catch (std::exception const & ex)
              {
                  return {{"success", false}, {"error", ex.what()}};
              }
          });

        registry.registerSyncTool(
          {"get_program_snippet",
           "Read the current open document's implicit function program listing. Pass functions to "
           "read only the named ones; otherwise the listing is trimmed to keep the prompt small.",
           {{"type", "object"},
            {"properties",
             {{"functions", {{"type", "array"}, {"items", {{"type", "string"}}}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document"}};
              }
              auto const assembly = ctx.document->getAssembly();
              std::string snippet;
              {
                  // Token: the listing conversion traverses every function graph.
                  auto const assemblyToken = ctx.document->waitForAssemblyToken();
                  snippet = ExpressionToGraphConverter::convertProgramToSnippet(*assembly);
              }
              std::vector<std::string> wanted;
              if (args.contains("functions") && args["functions"].is_array())
              {
                  wanted = args["functions"].get<std::vector<std::string>>();
              }
              if (!wanted.empty())
              {
                  std::string const filtered =
                    agent_tool_output::filterProgramListing(snippet, wanted);
                  if (filtered.empty())
                  {
                      return {{"success", false},
                              {"error",
                               "No function matched the requested names. Read the listing "
                               "without 'functions' to see the names, then ask again."}};
                  }
                  return {{"success", true}, {"snippet", filtered}};
              }
              return {{"success", true},
                      {"snippet", agent_tool_output::capProgramListing(snippet, kMaxSnippetChars)}};
          });

        registry.registerSyncTool(
          {"set_program_snippet",
           "Apply a multi-function implicit geometry program snippet directly to the open document and refresh the viewport.",
           {{"type", "object"},
            {"required", {"snippet"}},
            {"properties", {{"snippet", {{"type", "string"}}}}}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document"}};
              }
              std::string const snippet = args.value("snippet", "");
              if (snippet.empty())
              {
                  return {{"success", false}, {"error", "snippet is required"}};
              }
              try
              {
                  std::string normalizedSnippet;
                  std::size_t appliedCount = 0;
                  std::vector<std::string> appliedNames;
                  {
                      auto const token = ctx.document->waitForAssemblyToken();
                      auto assembly = ctx.document->getAssembly();
                      ExpressionParser parser;
                      auto const report = ProgramSnippetApplier::apply(snippet, *assembly, parser);
                      if (!report.failed.empty())
                      {
                          nlohmann::json errs = nlohmann::json::array();
                          for (auto const & f : report.failed)
                          {
                              errs.push_back({{"name", f.displayName}, {"message", f.message}});
                          }
                          return {{"success", false},
                                  {"error", report.failed.front().message},
                                  {"failed", std::move(errs)},
                                  {"hint",
                                   "Nothing was applied: the snippet is only accepted when "
                                   "every listed function converts. Prefix every function with "
                                   "the header comment `// Function: <name> (ID: <n>)` on the "
                                   "line before its signature; IDs must already exist in the "
                                   "document (see get_program_snippet). Use the qualified name "
                                   "name_ID when calling another function, and give every "
                                   "called parameter a source in the caller."}};
                      }
                      for (auto & [fid, funcModel] : assembly->getFunctions())
                      {
                          if (funcModel)
                          {
                              (void)nodes::GraphOptimizer::optimize(*funcModel);
                          }
                      }
                      appliedCount = report.parsed.size();
                      for (auto const & parsed : report.parsed)
                      {
                          appliedNames.push_back(parsed.displayName);
                      }
                      normalizedSnippet =
                        ExpressionToGraphConverter::convertProgramToSnippet(*assembly);
                  }
                  auto const logger = ctx.document->getSharedLogger();
                  std::size_t const prevLogSize = logger ? logger->size() : 0u;

                  ctx.document->update3mfModel();
                  ctx.document->rebuildResourceDependencyGraph();
                  ctx.document->refreshModelBlocking();
                  ctx.document->markFileAsChanged();
                  ctx.document->signalStructuralEdit();
                  if (ctx.onDocumentModified)
                  {
                      ctx.onDocumentModified();
                  }

                  std::vector<std::string> errors;
                  if (logger && logger->size() > prevLogSize)
                  {
                      for (auto it = logger->cbegin() + static_cast<long>(prevLogSize);
                           it != logger->cend();
                           ++it)
                      {
                          if (it->getSeverity() == events::Severity::Error
                              || it->getSeverity() == events::Severity::FatalError)
                          {
                              errors.push_back(it->getMessage());
                          }
                      }
                  }
                  if (!errors.empty())
                  {
                      return {{"success", false},
                              {"error", errors.front()},
                              {"errors", errors},
                              {"appliedFunctions", appliedCount},
                              {"snippet",
                               agent_tool_output::capProgramListing(normalizedSnippet, kMaxSnippetChars)}};
                  }
                  // The snippet is not echoed back on success: the model just wrote it, and the copy
                  // would sit in history and be re-prefilled for every later turn.
                  notifyDesignStateChanged(ctx, DesignPhase::DevelopComponents);
                  return {{"success", true},
                          {"appliedFunctions", appliedCount},
                          {"appliedNames", appliedNames}};
              }
              catch (std::exception const & ex)
              {
                  return {{"success", false}, {"error", ex.what()}};
              }
          });

        registry.registerSyncTool(
          {"insert_image_to_document",
           "Insert an image file into the currently open 3MF document as an image stack resource.",
           {{"type", "object"},
            {"required", {"path"}},
            {"properties", {{"path", {{"type", "string"}}}}}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document)
              {
                  return {{"success", false}, {"error", "No active document"}};
              }
              std::filesystem::path const imgPath(args.value("path", ""));
              if (imgPath.empty() || !std::filesystem::exists(imgPath))
              {
                  return {{"success", false}, {"error", "Image file does not exist"}};
              }
              try
              {
                  auto const key = ctx.document->addImageStackResource(imgPath);
                  ctx.document->refreshModelBlocking();
                  ctx.document->markFileAsChanged();
                  ctx.document->signalStructuralEdit();
                  if (ctx.onDocumentModified)
                  {
                      ctx.onDocumentModified();
                  }
                  return {{"success", true},
                          {"resourceId", key.getResourceId().value_or(0)},
                          {"displayName", key.getDisplayName()}};
              }
              catch (std::exception const & ex)
              {
                  return {{"success", false}, {"error", ex.what()}};
              }
          });
    }
} // namespace gladius::design::detail
