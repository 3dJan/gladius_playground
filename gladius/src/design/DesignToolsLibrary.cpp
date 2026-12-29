#include "DesignToolsInternal.h"
#include "LibraryExport.h"
#include "LibraryIndex.h"

#include "../Document.h"
#include "../ExpressionToGraphConverter.h"
#include "../FileSystemUtils.h"
#include "../io/3mf/Lib3mfLoader.h"
#include "../io/3mf/LibraryMetadata.h"
#include "../nodes/Assembly.h"
#include "../nodes/FunctionDeduplicator.h"

#include <algorithm>
#include <cctype>
#include <exception>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace gladius::design::detail
{
    void registerDesignLibraryTools(tools::ToolRegistry & registry, DesignToolContext & ctx)
    {
        registry.registerSyncTool(
          {"search_library_items",
           "Search the Gladius 3MF library by keyword, category, and page. Returns compact ranked "
           "hits; use get_library_item for details and import_library_item to use one.",
           {{"type", "object"},
            {"properties",
             {{"query", {{"type", "string"}}},
              {"category", {{"type", "string"}}},
              {"page", {{"type", "integer"}}},
              {"pageSize", {{"type", "integer"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (ctx.libraryIndex == nullptr)
              {
                  return {{"success", false}, {"error", "Library index unavailable"}};
              }
              std::string const query = args.value("query", "");
              std::string const category = args.value("category", "");
              std::size_t const page =
                static_cast<std::size_t>(std::max(0, args.value("page", 0)));
              std::size_t const pageSize =
                static_cast<std::size_t>(std::max(1, args.value("pageSize", 10)));
              auto const hits = ctx.libraryIndex->search(query, category, page, pageSize);

              nlohmann::json items = nlohmann::json::array();
              for (auto const & hit : hits.items)
              {
                  nlohmann::json tags = nlohmann::json::array();
                  for (std::size_t i = 0; i < std::min<std::size_t>(hit.entry.tags.size(), 6); ++i)
                  {
                      tags.push_back(hit.entry.tags[i]);
                  }
                  nlohmann::json functions = nlohmann::json::array();
                  for (std::size_t i = 0;
                       i < std::min<std::size_t>(hit.entry.functionNames.size(), 6);
                       ++i)
                  {
                      functions.push_back(hit.entry.functionNames[i]);
                  }
                  items.push_back({{"category", hit.entry.category},
                                   {"name", hit.entry.name},
                                   {"description", hit.shortDescription},
                                   {"tags", std::move(tags)},
                                   {"functions", std::move(functions)},
                                   {"score", hit.score}});
              }

              nlohmann::json result{{"success", true},
                                    {"total", hits.total},
                                    {"page", hits.page},
                                    {"pageSize", hits.pageSize},
                                    {"hasMore", hits.hasMore},
                                    {"items", std::move(items)}};
              if (query.empty() && category.empty())
              {
                  nlohmann::json cats = nlohmann::json::array();
                  for (auto const & c : ctx.libraryIndex->categories())
                  {
                      cats.push_back({{"name", c.name}, {"count", c.count}});
                  }
                  result["categories"] = std::move(cats);
                  result["note"] =
                    "No query: categories are listed instead of every item. Search with a keyword "
                    "or pass a category to page through its entries.";
              }
              else if (hits.total == 0)
              {
                  result["note"] =
                    "No match. Search one keyword at a time (names, tags, functions and "
                    "descriptions are ranked individually) or call without a query to see the "
                    "categories.";
              }
              return result;
          });

        registry.registerSyncTool(
          {"get_library_item",
           "Read one library entry in detail before importing it: description, tags, function "
           "names, category and origin.",
           {{"type", "object"},
            {"required", {"category", "name"}},
            {"properties",
             {{"category", {{"type", "string"}}}, {"name", {{"type", "string"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (ctx.libraryIndex == nullptr)
              {
                  return {{"success", false}, {"error", "Library index unavailable"}};
              }
              std::string const category = args.value("category", "");
              std::string const name = args.value("name", "");
              auto const entry = ctx.libraryIndex->find(category, name);
              if (!entry.has_value())
              {
                  return {{"success", false},
                          {"error", "Library item not found: " + category + "/" + name}};
              }
              return {{"success", true},
                      {"category", entry->category},
                      {"name", entry->name},
                      {"description", entry->description},
                      {"tags", entry->tags},
                      {"functions", entry->functionNames},
                      {"shipped", entry->shipped},
                      {"hint",
                       "Import with import_library_item(category, name); it returns the function "
                       "signature and snippet to call."}};
          });

        registry.registerSyncTool(
          {"import_library_item",
           "Import a reusable library item into the currently open document and return its function signature.",
           {{"type", "object"},
            {"required", {"category", "name"}},
            {"properties",
             {{"category", {{"type", "string"}}}, {"name", {{"type", "string"}}}}}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (auto blocker = planEditBlocker(ctx))
              {
                  return *blocker;
              }
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document"}};
              }
              std::string const category = args.value("category", "");
              std::string const name = args.value("name", "");
              if (category.empty() || name.empty())
              {
                  return {{"success", false}, {"error", "category and name are required"}};
              }

              std::filesystem::path entryPath;
              std::error_code ec;
              for (auto const & root : {getUserLibraryDir(), getShippedLibraryDir()})
              {
                  auto const candidate = root / category / (name + ".3mf");
                  if (std::filesystem::exists(candidate, ec))
                  {
                      entryPath = candidate;
                      break;
                  }
              }
              if (entryPath.empty())
              {
                  std::string suggestionText;
                  if (ctx.libraryIndex != nullptr)
                  {
                      auto const hits = ctx.libraryIndex->search(name, category, 0, 4);
                      for (auto const & hit : hits.items)
                      {
                          if (!suggestionText.empty())
                          {
                              suggestionText += ", ";
                          }
                          suggestionText += hit.entry.category + "/" + hit.entry.name;
                      }
                  }
                  std::string message = "Library item not found: " + category + "/" + name;
                  if (!suggestionText.empty())
                  {
                      message += ". Closest matches: " + suggestionText;
                  }
                  else
                  {
                      message += ". Call search_library_items first to discover available entries";
                  }
                  return {{"success", false}, {"error", std::move(message)}};
              }

              try
              {
                  auto wrapper = io::loadLib3mfScoped();
                  auto libModel = wrapper->CreateModel();
                  auto reader = libModel->QueryReader("3mf");
                  reader->ReadFromFile(entryPath.string());
                  auto metadata = io::readLibraryMetadata(libModel);

                  std::string targetFuncName;
                  if (metadata.has_value())
                  {
                      auto taggedIds = io::parseResourceIds(metadata->libraryFunctions);
                      auto funcIter = libModel->GetFunctions();
                      while (funcIter->MoveNext())
                      {
                          auto func = funcIter->GetCurrentFunction();
                          if (!taggedIds.empty()
                              && std::find(taggedIds.begin(),
                                           taggedIds.end(),
                                           func->GetModelResourceID())
                                   != taggedIds.end())
                          {
                              targetFuncName = func->GetDisplayName();
                              break;
                          }
                      }
                  }
                  if (targetFuncName.empty())
                  {
                      auto funcIter = libModel->GetFunctions();
                      if (funcIter->MoveNext())
                      {
                          targetFuncName = funcIter->GetCurrentFunction()->GetDisplayName();
                      }
                  }
                  if (targetFuncName.empty())
                  {
                      return {{"success", false}, {"error", "Library item contains no functions"}};
                  }

                  std::set<nodes::ResourceId> preExistingIds;
                  if (auto const assembly = ctx.document->getAssembly())
                  {
                      for (auto const & [id, model] : assembly->getFunctions())
                      {
                          preExistingIds.insert(id);
                          if (model
                              && model->getDisplayName().value_or("") == targetFuncName)
                          {
                              return {{"success", true},
                                      {"alreadyImported", true},
                                      {"functionId", id},
                                      {"functionName", targetFuncName},
                                      {"snippet",
                                       ExpressionToGraphConverter::convertGraphToSnippet(
                                         *model)}};
                          }
                      }
                  }

                  auto const match = ctx.document->mergeAndResolve(entryPath, targetFuncName);
                  if (match.id == 0)
                  {
                      return {{"success", false},
                              {"error", "Failed to import library function: " + targetFuncName}};
                  }

                  nodes::ResourceId resolvedId = match.id;
                  nlohmann::json deduplicatedFunctions = nlohmann::json::array();
                  if (auto const assembly = ctx.document->getAssembly())
                  {
                      auto const assemblyToken = ctx.document->waitForAssemblyToken();
                      std::vector<nodes::ResourceId> newIds;
                      for (auto const & [id, model] : assembly->getFunctions())
                      {
                          if (model && !preExistingIds.contains(id)
                              && id != assembly->getAssemblyModelId())
                          {
                              newIds.push_back(id);
                          }
                      }
                      for (auto const newId : newIds)
                      {
                          auto const newModel = assembly->findModel(newId);
                          if (!newModel)
                          {
                              continue;
                          }
                          nodes::ResourceId keep = 0;
                          for (auto const & [oldId, oldModel] : assembly->getFunctions())
                          {
                              if (oldId == assembly->getAssemblyModelId() || !oldModel
                                  || preExistingIds.find(oldId) == preExistingIds.end())
                              {
                                  continue;
                              }
                              if (oldModel->getDisplayName().value_or("")
                                    == newModel->getDisplayName().value_or("")
                                  && nodes::sameFunctionGraph(*oldModel, *newModel))
                              {
                                  keep = oldId;
                                  break;
                              }
                          }
                          if (keep != 0)
                          {
                              (void) nodes::FunctionDeduplicator::mergeInto(
                                *assembly, newId, keep);
                              deduplicatedFunctions.push_back(
                                {{"removedId", newId}, {"keptId", keep}});
                              if (resolvedId == newId)
                              {
                                  resolvedId = keep;
                              }
                          }
                      }
                  }

                  ctx.document->update3mfModel();
                  ctx.document->rebuildResourceDependencyGraph();
                  ctx.document->refreshModelBlocking();
                  ctx.document->markFileAsChanged();
                  ctx.document->signalStructuralEdit();
                  // The assembly changed: without this the cached program listing keeps serving
                  // the pre-import functions and the imported function looks invisible.
                  ctx.cache.invalidate();
                  if (ctx.onDocumentModified)
                  {
                      ctx.onDocumentModified();
                  }

                  std::string importedSnippet;
                  if (auto const assembly = ctx.document->getAssembly())
                  {
                      auto const assemblyToken = ctx.document->waitForAssemblyToken();
                      if (auto const it = assembly->getFunctions().find(resolvedId);
                          it != assembly->getFunctions().end() && it->second)
                      {
                          importedSnippet =
                            ExpressionToGraphConverter::convertGraphToSnippet(*it->second);
                      }
                  }

                  nlohmann::json res = {
                    {"success", true},
                    {"functionId", resolvedId},
                    {"functionName",
                     resolvedId == match.id && match.model
                       ? match.model->getDisplayName().value_or(targetFuncName)
                       : targetFuncName},
                    {"snippet", importedSnippet}};
                  if (!deduplicatedFunctions.empty())
                  {
                      res["deduplicatedFunctions"] = std::move(deduplicatedFunctions);
                  }
                  return res;
              }
              catch (std::exception const & ex)
              {
                  return {{"success", false}, {"error", ex.what()}};
              }
          });

        // Deeply nested item schema kept as JSON text so the shape stays readable.
        nlohmann::json const librarySelectionSchema = nlohmann::json::parse(R"json({
  "type": "object",
  "required": ["selections"],
  "properties": {
    "selections": {
      "type": "array",
      "items": {
        "type": "object",
        "required": ["nodeId", "items"],
        "properties": {
          "nodeId": {"type": "string"},
          "items": {
            "type": "array",
            "items": {
              "type": "object",
              "required": ["category", "name"],
              "properties": {
                "category": {"type": "string"},
                "name": {"type": "string"},
                "functionIds": {"type": "array", "items": {"type": "integer"}},
                "description": {"type": "string"},
                "tags": {"type": "array", "items": {"type": "string"}},
                "rationale": {"type": "string"}
              }
            }
          }
        }
      }
    }
  }
})json");

        registry.registerSyncTool(
          {"report_library_selection",
           "Record which library items were imported for which component node so the component "
           "agents inherit them instead of searching again.",
           librarySelectionSchema,
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!args.contains("selections") || !args["selections"].is_array())
              {
                  return {{"success", false}, {"error", "selections must be an array"}};
              }
              std::size_t recorded = 0;
              for (auto const & selection : args["selections"])
              {
                  if (!selection.is_object())
                  {
                      continue;
                  }
                  std::string const nodeId = selection.value("nodeId", "");
                  if (nodeId.empty() || ctx.graph.findNode(nodeId) == nullptr)
                  {
                      return {{"success", false}, {"error", "Unknown nodeId: " + nodeId}};
                  }
                  auto & refs = ctx.librarySelection[nodeId];
                  if (!selection.contains("items") || !selection["items"].is_array())
                  {
                      continue;
                  }
                  for (auto const & item : selection["items"])
                  {
                      if (!item.is_object())
                      {
                          continue;
                      }
                      std::string const category = item.value("category", "");
                      std::string const name = item.value("name", "");
                      if (category.empty() || name.empty())
                      {
                          continue;
                      }
                      std::vector<std::string> tags;
                      if (item.contains("tags") && item["tags"].is_array())
                      {
                          for (auto const & tag : item["tags"])
                          {
                              if (tag.is_string())
                              {
                                  tags.push_back(tag.get<std::string>());
                              }
                          }
                      }
                      std::vector<std::uint32_t> functionIds;
                      if (item.contains("functionIds") && item["functionIds"].is_array())
                      {
                          for (auto const & id : item["functionIds"])
                          {
                              if (id.is_number_unsigned() || id.is_number_integer())
                              {
                                  functionIds.push_back(id.get<std::uint32_t>());
                              }
                          }
                      }
                      if (functionIds.empty())
                      {
                          functionIds.push_back(0);
                      }
                      for (auto const functionId : functionIds)
                      {
                          design::LibraryRef ref{category,
                                                 name,
                                                 item.value("description", ""),
                                                 tags,
                                                 functionId};
                          bool const duplicate = std::any_of(
                            refs.begin(),
                            refs.end(),
                            [&](design::LibraryRef const & existing)
                            {
                                return existing.category == ref.category
                                       && existing.name == ref.name
                                       && existing.functionId == ref.functionId;
                            });
                          if (!duplicate)
                          {
                              refs.push_back(std::move(ref));
                              ++recorded;
                          }
                      }
                  }
              }
              ctx.librarySelectionReported = true;
              return {{"success", true}, {"recorded", recorded}};
          });

        design::registerCoroutineTool(registry,
          {"export_library_item",
           "Non-destructively export a reusable function from the active document into the user 3MF library without modifying the open document.",
           {{"type", "object"},
            {"required", {"functionId", "category", "name", "description"}},
            {"properties",
             {{"functionId", {{"type", "integer"}}},
              {"category", {{"type", "string"}}},
              {"name", {{"type", "string"}}},
              {"description", {{"type", "string"}}},
              {"tags", {{"type", "array"}, {"items", {{"type", "string"}}}}},
              {"overwrite", {{"type", "boolean"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> coro::task<nlohmann::json>
          {
              if (!ctx.document || !ctx.document->getAssembly() || !ctx.document->get3mfModel())
              {
                  co_return {{"success", false}, {"error", "No active document"}};
              }
              LibraryExportRequest request;
              request.functionId = args.value("functionId", 0u);
              request.category = args.value("category", "");
              request.name = args.value("name", "");
              request.description = args.value("description", "");
              request.tags = readStringArray(args, "tags");
              request.overwrite = args.value("overwrite", false);
              if (request.functionId == 0 || request.category.empty() || request.name.empty())
              {
                  co_return {{"success", false},
                          {"error", "functionId, category, and name are required"}};
              }

              std::vector<std::byte> thumbnail;
              if (ctx.captureViewport)
              {
                  auto capture =
                    co_await ctx.captureViewport(256, 256, "iso", compute::ProjectionMode::Orthographic);
                  thumbnail = std::move(capture.png);
              }
              auto const result = exportFunctionToLibrary(*ctx.document, request, thumbnail);
              if (!result.success)
              {
                  co_return {{"success", false}, {"error", result.error}};
              }
              co_return {{"success", true},
                      {"category", request.category},
                      {"name", request.name},
                      {"path", result.path.string()},
                      {"functionId", request.functionId}};
          });

        registry.registerSyncTool(
          {"query_catalogue",
           "Query the engineering design catalogue for reusable component principles, parameter bounds, interfaces, and snippet templates.",
           {{"type", "object"},
            {"properties", {{"function", {{"type", "string"}}}, {"query", {{"type", "string"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::string const fn = args.value("function", "");
              std::string const q = args.value("query", "");
              nlohmann::json items = nlohmann::json::array();
              auto matchesQuery = [&](CatalogueEntry const & e)
              {
                  if (!fn.empty())
                  {
                      if (std::find(e.functions.begin(), e.functions.end(), fn) == e.functions.end())
                      {
                          return false;
                      }
                  }
                  if (!q.empty())
                  {
                      std::string hay = e.id + " " + e.name;
                      for (auto const & f : e.functions)
                      {
                          hay += " " + f;
                      }
                      std::string hayLower = hay;
                      std::string qLower = q;
                      std::transform(hayLower.begin(), hayLower.end(), hayLower.begin(), ::tolower);
                      std::transform(qLower.begin(), qLower.end(), qLower.begin(), ::tolower);
                      return anyTokenMatches(hayLower, qLower);
                  }
                  return true;
              };
              for (auto const & [_id, e] : ctx.catalogue.entries())
              {
                  if (!matchesQuery(e))
                  {
                      continue;
                  }
                  nlohmann::json params = nlohmann::json::object();
                  for (auto const & [pName, p] : e.parameters)
                  {
                      params[pName] = {
                        {"type", p.type},
                        {"default", p.defaultValue},
                        {"minimum", p.hasMin ? nlohmann::json(p.minimum) : nlohmann::json(nullptr)},
                        {"maximum", p.hasMax ? nlohmann::json(p.maximum) : nlohmann::json(nullptr)}};
                  }
                  items.push_back({{"id", e.id},
                                   {"name", e.name},
                                   {"functions", e.functions},
                                   {"parameters", std::move(params)},
                                   {"processes", e.processes},
                                   {"supportsRequired", e.supportsRequired},
                                   {"interfaces", e.interfaces},
                                   {"generator", e.generator},
                                   {"snippetTemplate", e.snippetTemplate}});
              }
              return {{"success", true}, {"count", items.size()}, {"entries", std::move(items)}};
          });
    }

    void registerDesignSkillTools(tools::ToolRegistry & registry,
                                  std::vector<agent::SkillInfo> skills)
    {
        registry.registerSyncTool(
          {"list_skills",
           "List skills whose required tools are available in this run.",
           {{"type", "object"}, {"properties", nlohmann::json::object()}},
           tools::ToolPolicy::ReadOnly},
          [skills](nlohmann::json const &) -> nlohmann::json
          {
              nlohmann::json arr = nlohmann::json::array();
              for (auto const & skill : skills)
              {
                  arr.push_back({{"name", skill.name}, {"description", skill.description}});
              }
              return {{"success", true}, {"skills", std::move(arr)}};
          });

        registry.registerSyncTool(
          {"load_skill",
           "Load detailed instructions for an available design skill by name.",
           {{"type", "object"},
            {"required", {"name"}},
            {"properties", {{"name", {{"type", "string"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [skills](nlohmann::json const & args) -> nlohmann::json
          {
              std::string const name = args.value("name", "");
              auto const it = std::find_if(
                skills.begin(),
                skills.end(),
                [&](agent::SkillInfo const & skill) { return skill.name == name; });
              if (it == skills.end())
              {
                  return {{"success", false}, {"error", "Unknown or unavailable skill: " + name}};
              }
              return {{"success", true},
                      {"name", it->name},
                      {"description", it->description},
                      {"content", it->content}};
          });
    }

} // namespace gladius::design::detail
