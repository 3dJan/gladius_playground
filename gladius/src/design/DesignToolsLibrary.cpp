#include "DesignToolsInternal.h"

#include "../Document.h"
#include "../ExpressionToGraphConverter.h"
#include "../FileSystemUtils.h"
#include "../io/3mf/Lib3mfLoader.h"
#include "../io/3mf/LibraryMetadata.h"
#include "../nodes/Assembly.h"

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
          {"list_skills",
           "List available built-in Gladius design skills.",
           {{"type", "object"}, {"properties", nlohmann::json::object()}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const &) -> nlohmann::json
          {
              if (!ctx.skills)
              {
                  return {{"success", true}, {"skills", nlohmann::json::array()}};
              }
              nlohmann::json arr = nlohmann::json::array();
              for (auto const & s : ctx.skills->skills())
              {
                  arr.push_back({{"name", s.name}, {"description", s.description}});
              }
              return {{"success", true}, {"skills", std::move(arr)}};
          });

        registry.registerSyncTool(
          {"load_skill",
           "Load detailed instructions for a built-in Gladius design skill by name.",
           {{"type", "object"},
            {"required", {"name"}},
            {"properties", {{"name", {{"type", "string"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.skills)
              {
                  return {{"success", false}, {"error", "Skills registry unavailable"}};
              }
              std::string const name = args.value("name", "");
              auto const skill = ctx.skills->findSkill(name);
              if (!skill.has_value())
              {
                  return {{"success", false}, {"error", "Unknown skill: " + name}};
              }
              return {{"success", true},
                      {"name", skill->name},
                      {"description", skill->description},
                      {"content", skill->content}};
          });

        registry.registerSyncTool(
          {"list_library_items",
           "Search the Gladius 3MF component/function library by optional category or query keyword.",
           {{"type", "object"},
            {"properties",
             {{"category", {{"type", "string"}}}, {"query", {{"type", "string"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [](nlohmann::json const & args) -> nlohmann::json
          {
              std::string const catFilter = args.value("category", "");
              std::string query = args.value("query", "");
              std::transform(query.begin(),
                             query.end(),
                             query.begin(),
                             [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

              auto toLower = [](std::string s)
              {
                  std::transform(s.begin(),
                                 s.end(),
                                 s.begin(),
                                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                  return s;
              };

              std::set<std::string> categories;
              std::error_code ec;
              for (auto const & root : {getUserLibraryDir(), getShippedLibraryDir()})
              {
                  if (!std::filesystem::exists(root, ec)
                      || !std::filesystem::is_directory(root, ec))
                  {
                      continue;
                  }
                  for (auto const & dir : std::filesystem::directory_iterator(root, ec))
                  {
                      if (dir.is_directory(ec))
                      {
                          std::string const name = dir.path().filename().string();
                          if (!name.empty() && name[0] != '.'
                              && (catFilter.empty() || catFilter == name))
                          {
                              categories.insert(name);
                          }
                      }
                  }
              }

              nlohmann::json items = nlohmann::json::array();
              std::set<std::string> seen;
              for (auto const & cat : categories)
              {
                  for (auto const & root : {getUserLibraryDir(), getShippedLibraryDir()})
                  {
                      auto const catDir = root / cat;
                      if (!std::filesystem::exists(catDir, ec)
                          || !std::filesystem::is_directory(catDir, ec))
                      {
                          continue;
                      }
                      for (auto const & file : std::filesystem::directory_iterator(catDir, ec))
                      {
                          if (!file.is_regular_file(ec) || file.path().extension() != ".3mf")
                          {
                              continue;
                          }
                          std::string const entryName = file.path().stem().string();
                          std::string const key = cat + "/" + entryName;
                          if (!seen.insert(key).second)
                          {
                              continue;
                          }

                          std::string desc;
                          std::string tags;
                          try
                          {
                              auto wrapper = io::loadLib3mfScoped();
                              auto model = wrapper->CreateModel();
                              auto reader = model->QueryReader("3mf");
                              reader->ReadFromFile(file.path().string());
                              if (auto meta = io::readLibraryMetadata(model))
                              {
                                  desc = meta->libraryDescription;
                                  tags = meta->libraryTags;
                              }
                          }
                          catch (...)
                          {
                          }

                          if (!query.empty())
                          {
                              std::string const haystack =
                                toLower(cat + " " + entryName + " " + desc + " " + tags);
                              if (!anyTokenMatches(haystack, query))
                              {
                                  continue;
                              }
                          }

                          items.push_back({{"category", cat},
                                           {"name", entryName},
                                           {"description", desc},
                                           {"tags", tags}});
                      }
                  }
              }

              nlohmann::json result{{"success", true}, {"count", items.size()}, {"items", std::move(items)}};
              if (items.empty() && !query.empty())
              {
                  // A phrase like "lego brick" never occurs in a name or tag. Say so and offer the
                  // categories, otherwise the caller has no way to recover except by guessing again.
                  std::string categoryList;
                  for (auto const & cat : categories)
                  {
                      if (!categoryList.empty())
                      {
                          categoryList += ", ";
                      }
                      categoryList += cat;
                  }
                  result["note"] =
                    "No library item matches every word of the query. Search one keyword "
                    "at a time (names, tags and descriptions are matched individually) or "
                    "omit the query to list everything. Categories: "
                    + categoryList;
              }
              return result;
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
                  return {{"success", false},
                          {"error", "Library item not found: " + category + "/" + name}};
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

                  auto const match = ctx.document->mergeAndResolve(entryPath, targetFuncName);
                  if (match.id == 0)
                  {
                      return {{"success", false},
                              {"error", "Failed to import library function: " + targetFuncName}};
                  }

                  ctx.document->update3mfModel();
                  ctx.document->rebuildResourceDependencyGraph();
                  ctx.document->refreshModelBlocking();
                  ctx.document->markFileAsChanged();
                  ctx.document->signalStructuralEdit();
                  if (ctx.onDocumentModified)
                  {
                      ctx.onDocumentModified();
                  }

                  std::string importedSnippet;
                  if (auto const assembly = ctx.document->getAssembly())
                  {
                      auto const assemblyToken = ctx.document->waitForAssemblyToken();
                      if (auto const it = assembly->getFunctions().find(match.id);
                          it != assembly->getFunctions().end() && it->second)
                      {
                          importedSnippet =
                            ExpressionToGraphConverter::convertGraphToSnippet(*it->second);
                      }
                  }

                  return {{"success", true},
                          {"functionId", match.id},
                          {"functionName",
                           match.model ? match.model->getDisplayName().value_or(targetFuncName)
                                       : targetFuncName},
                          {"snippet", importedSnippet}};
              }
              catch (std::exception const & ex)
              {
                  return {{"success", false}, {"error", ex.what()}};
              }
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
              uint32_t const functionId = args.value("functionId", 0u);
              std::string const category = args.value("category", "");
              std::string const name = args.value("name", "");
              std::string const description = args.value("description", "");
              bool const overwrite = args.value("overwrite", false);
              if (functionId == 0 || category.empty() || name.empty())
              {
                  co_return {{"success", false},
                          {"error", "functionId, category, and name are required"}};
              }

              auto const assembly = ctx.document->getAssembly();
              bool functionExists = false;
              {
                  // Token: the lookup must not race with function-map mutations.
                  auto const assemblyToken = ctx.document->waitForAssemblyToken();
                  functionExists =
                    assembly->getFunctions().find(functionId) != assembly->getFunctions().end();
              }
              if (!functionExists)
              {
                  co_return {{"success", false}, {"error", "Function ID not found in active document"}};
              }

              std::filesystem::path const targetDir = getUserLibraryDir() / category;
              std::filesystem::path const targetPath = targetDir / (name + ".3mf");
              std::error_code ec;
              if (std::filesystem::exists(targetPath, ec) && !overwrite)
              {
                  // Naming the existing entry tells the model the goal is already met, so it moves on
                  // instead of retrying the export for several more turns.
                  co_return {{"success", false},
                          {"error",
                           "Library item already exists at " + targetPath.string()
                             + ". The component is already reusable: import_library_item to use "
                               "it, or call export_library_item again with overwrite=true only "
                               "if the geometry actually changed."}};
              }

              try
              {
                  std::filesystem::create_directories(targetDir, ec);
                  std::filesystem::path const tempPath =
                    std::filesystem::temp_directory_path()
                    / ("gladius_lib_export_" + std::to_string(functionId) + ".3mf");

                  ctx.document->update3mfModel();
                  {
                      auto writer = ctx.document->get3mfModel()->QueryWriter("3mf");
                      writer->WriteToFile(tempPath.string());
                  }

                  auto wrapper = io::loadLib3mfScoped();
                  auto exportedModel = wrapper->CreateModel();
                  {
                      auto reader = exportedModel->QueryReader("3mf");
                      reader->ReadFromFile(tempPath.string());
                  }

                  io::LibraryMetadata meta;
                  meta.libraryFunctions =
                    io::serializeResourceIds({static_cast<Lib3MF_uint32>(functionId)});
                  meta.libraryDescription = description;
                  auto const tagsVec = readStringArray(args, "tags");
                  for (std::size_t i = 0; i < tagsVec.size(); ++i)
                  {
                      if (i > 0)
                      {
                          meta.libraryTags += ",";
                      }
                      meta.libraryTags += tagsVec[i];
                  }
                  io::writeLibraryMetadata(exportedModel, meta);

                  if (ctx.captureViewport)
                  {
                      auto capture = co_await ctx.captureViewport(
                        256, 256, "iso", compute::ProjectionMode::Orthographic);
                      auto & pngBytes = capture.png;
                      if (!pngBytes.empty())
                      {
                          std::vector<Lib3MF_uint8> buf(pngBytes.size());
                          std::transform(pngBytes.begin(),
                                         pngBytes.end(),
                                         buf.begin(),
                                         [](std::byte b) { return static_cast<Lib3MF_uint8>(b); });
                          if (exportedModel->HasPackageThumbnailAttachment())
                          {
                              exportedModel->RemovePackageThumbnailAttachment();
                          }
                          auto thumb = exportedModel->CreatePackageThumbnailAttachment();
                          thumb->ReadFromBuffer(buf);
                      }
                  }

                  {
                      auto writer = exportedModel->QueryWriter("3mf");
                      writer->WriteToFile(targetPath.string());
                  }
                  std::filesystem::remove(tempPath, ec);

                  co_return {{"success", true},
                          {"category", category},
                          {"name", name},
                          {"path", targetPath.string()},
                          {"functionId", functionId}};
              }
              catch (std::exception const & ex)
              {
                  co_return {{"success", false}, {"error", ex.what()}};
              }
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
} // namespace gladius::design::detail
