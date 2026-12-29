#include "DesignToolsInternal.h"

#include <algorithm>
#include <string>
#include <vector>

namespace gladius::design::detail
{
    void registerDesignPlanningTools(tools::ToolRegistry & registry, DesignToolContext & ctx)
    {
        // The benchmark's `off` arm must not see the plan tools at all, or the model creates a
        // plan the harness never surfaces, gates or re-anchors.
        if (ctx.designPlanEnabled)
        {
        registry.registerSyncTool(
          {"create_design_plan",
           "Create a short design plan before the first geometry edit: intent and 1-6 ordered "
           "steps (title + measurable doneWhen). Step 1 activates automatically.",
           {{"type", "object"},
            {"required", {"intent", "milestones"}},
            {"properties",
             {{"intent", {{"type", "string"}, {"description", "Short statement of the goal."}}},
              {"invariants",
               {{"type", "array"},
                {"items", {{"type", "string"}}},
                {"description", "Optional constraints to preserve (bounds, symmetry, wall thickness)."}}},
              {"milestones",
               {{"type", "array"},
                {"minItems", 1},
                {"maxItems", DesignPlan::MAX_MILESTONES},
                {"items",
                 {{"type", "object"},
                  {"required", {"title", "doneWhen"}},
                  {"properties",
                   {{"title", {{"type", "string"}}},
                    {"doneWhen",
                     {{"type", "string"},
                      {"description",
                       "Observable proof (e.g. a measured span, gate verdict, or visible feature)."}}}}}}}}},
              {"rejectedApproaches",
               {{"type", "array"},
                {"items",
                 {{"type", "object"},
                  {"required", {"approach", "reason"}},
                  {"properties",
                   {{"approach", {{"type", "string"}}}, {"reason", {{"type", "string"}}}}}}}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              DesignPlan & plan = ctx.graph.plan();
              std::vector<PlanMilestone> milestones;
              if (args.contains("milestones") && args["milestones"].is_array())
              {
                  for (auto const & item : args["milestones"])
                  {
                      if (!item.is_object())
                      {
                          continue;
                      }
                      PlanMilestone milestone;
                      milestone.title = item.value("title", "");
                      milestone.doneWhen = item.value("doneWhen", "");
                      milestone.addressesRequirements =
                        readStringArray(item, "addressesRequirements");
                      milestone.verification = readStringArray(item, "verification");
                      milestones.push_back(std::move(milestone));
                  }
              }
              std::vector<RejectedApproach> rejected;
              if (args.contains("rejectedApproaches") && args["rejectedApproaches"].is_array())
              {
                  for (auto const & item : args["rejectedApproaches"])
                  {
                      if (!item.is_object())
                      {
                          continue;
                      }
                      rejected.push_back(
                        {item.value("approach", ""), item.value("reason", "")});
                  }
              }
              std::string reason;
              if (!plan.create(args.value("intent", ""),
                               readStringArray(args, "invariants"),
                               readStringArray(args, "architectureNotes"),
                               std::move(milestones),
                               std::move(rejected),
                               readStringArray(args, "openQuestions"),
                               &reason))
              {
                  return {{"success", false}, {"error", reason}};
              }
              notifyDesignStateChanged(ctx);
              std::vector<std::string> ids;
              for (auto const & milestone : plan.milestones())
              {
                  ids.push_back(milestone.id);
              }
              return {{"success", true},
                      {"milestoneIds", std::move(ids)},
                      {"next",
                       "Step m1 is active. Work on it, then call update_design_plan "
                       "(action complete_milestone) with what you observed."},
                      {"card", plan.summarizeCard()}};
          });

        registry.registerSyncTool(
          {"get_design_plan",
           "Read the full design plan: milestones, evidence, invariants and rejected approaches.",
           {{"type", "object"}, {"properties", nlohmann::json::object()}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const &) -> nlohmann::json
          {
              DesignPlan const & plan = ctx.graph.plan();
              nlohmann::json result = plan.toJson();
              result["success"] = true;
              result["empty"] = plan.empty();
              if (plan.empty())
              {
                  result["hint"] = "No plan yet. Call create_design_plan first.";
              }
              return result;
          });

        registerCoroutineTool(registry,
          {"update_design_plan",
           "Update the design plan. complete_milestone records evidence and automatically activates "
           "the next pending step. activate_milestone switches steps. block_milestone needs a "
           "reason. add_rejected_approach records a failed path. revise logs a plan change.",
           {{"type", "object"},
            {"required", {"action"}},
            {"properties",
             {{"action",
               {{"type", "string"},
                {"enum",
                 {"activate_milestone",
                  "complete_milestone",
                  "block_milestone",
                  "add_rejected_approach",
                  "add_invariant",
                  "revise"}}}},
              {"milestoneId", {{"type", "string"}, {"description", "e.g. m1, m2 (see get_design_plan)"}}},
              {"evidence",
               {{"type", "string"},
                {"description", "Measurement or observation that proves a completed milestone."}}},
              {"reason", {{"type", "string"}}},
              {"summary", {{"type", "string"}, {"description", "What changed in the plan."}}},
              {"approach", {{"type", "string"}}},
              {"invariant", {{"type", "string"}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> coro::task<nlohmann::json>
          {
              DesignPlan & plan = ctx.graph.plan();
              if (plan.empty())
              {
                  co_return {{"success", false},
                             {"error", "No design plan yet. Call create_design_plan first."}};
              }
              std::string const action = args.value("action", "");
              std::string const milestoneId = args.value("milestoneId", "");
              std::string reason;
              bool ok = false;
              if (action == "activate_milestone")
              {
                  ok = plan.activateMilestone(milestoneId, &reason);
              }
              else if (action == "complete_milestone")
              {
                  ok = plan.completeMilestone(
                    milestoneId, args.value("evidence", ""), &reason);
              }
              else if (action == "block_milestone")
              {
                  ok = plan.blockMilestone(
                    milestoneId, args.value("reason", ""), &reason);
              }
              else if (action == "add_rejected_approach")
              {
                  ok = plan.addRejectedApproach(
                    args.value("approach", ""), args.value("reason", ""), &reason);
              }
              else if (action == "add_invariant")
              {
                  ok = plan.addInvariant(args.value("invariant", ""), &reason);
              }
              else if (action == "revise")
              {
                  ok = plan.revise(
                    args.value("reason", ""), args.value("summary", ""), &reason);
              }
              else
              {
                  reason = "Unknown action '" + action + "'.";
              }
              if (!ok)
              {
                  co_return {{"success", false}, {"error", reason}};
              }
              notifyDesignStateChanged(ctx);
              nlohmann::json result = {{"success", true}, {"card", plan.summarizeCard()}};
              // Milestone completion is the harness-observed moment worth an independent look in
              // a loop that has no iteration boundary; the verdict arrives as advisory text.
              if (action == "complete_milestone")
              {
                  if (std::string const review =
                        co_await detail::milestoneVisualReview(ctx, milestoneId);
                      !review.empty())
                  {
                      result["visualReview"] = review;
                  }
              }
              co_return result;
          });

        }

        registry.registerSyncTool(
          {"create_todo_list",
           "Replace or initialize the planning todo list with structured items and optional checklists.",
           {{"type", "object"},
            {"required", {"items"}},
            {"properties",
             {{"items",
               {{"type", "array"},
                {"items",
                 {{"type", "object"},
                  {"required", {"title"}},
                  {"properties",
                   {{"title", {{"type", "string"}}},
                    {"description", {{"type", "string"}}},
                    {"checklist", TodoStore::checklistSchema()}}}}}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.todos)
              {
                  return {{"success", false}, {"error", "TodoStore unavailable"}};
              }
              ctx.todos->clear();
              nlohmann::json created = nlohmann::json::array();
              if (args.contains("items") && args["items"].is_array())
              {
                  for (auto const & item : args["items"])
                  {
                      std::vector<ChecklistEntry> checks;
                      std::string error;
                      if (!parseChecklistEntries(
                            item.value("checklist", nlohmann::json{}), checks, error, ctx.supportsVision))
                      {
                          return {{"success", false}, {"error", error}};
                      }
                      std::string const id = ctx.todos->addItem(
                        item.value("title", ""), item.value("description", ""), std::move(checks));
                      created.push_back(id);
                  }
              }
              notifyDesignStateChanged(ctx);
              return {{"success", true}, {"todoIds", std::move(created)}};
          });

        registry.registerSyncTool(
          {"add_todo_item",
           "Add a single planning todo item with optional checklist steps.",
           {{"type", "object"},
            {"required", {"title"}},
            {"properties",
             {{"title", {{"type", "string"}}},
              {"description", {{"type", "string"}}},
              {"checklist", TodoStore::checklistSchema()}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.todos)
              {
                  return {{"success", false}, {"error", "TodoStore unavailable"}};
              }
              std::vector<ChecklistEntry> checks;
              std::string error;
              if (!parseChecklistEntries(args.value("checklist", nlohmann::json{}), checks, error, ctx.supportsVision))
              {
                  return {{"success", false}, {"error", error}};
              }
              bool const hasChecks = !checks.empty();
              bool const scoped = std::any_of(
                checks.begin(),
                checks.end(),
                [](ChecklistEntry const & entry) { return !entry.scopeNodeId.empty(); });
              std::string const id = ctx.todos->addItem(
                args.value("title", ""), args.value("description", ""), std::move(checks));
              notifyDesignStateChanged(ctx);
              nlohmann::json res = {{"success", true}, {"todoId", id}};
              std::vector<std::string> leafIds;
              for (auto const & [nodeId, node] : ctx.graph.nodes())
              {
                  if (node.children.empty()
                      && (node.type == DesignNodeType::Component
                          || node.type == DesignNodeType::Function
                          || node.type == DesignNodeType::Feature))
                  {
                      leafIds.push_back(nodeId);
                  }
              }
              if (!leafIds.empty() && hasChecks && !scoped)
              {
                  std::string names;
                  for (std::size_t index = 0; index < leafIds.size() && index < 8; ++index)
                  {
                      if (!names.empty())
                      {
                          names += ", ";
                      }
                      names += leafIds[index];
                  }
                  res["warning"] =
                    "None of these checklist entries carries a scopeNodeId. The decomposition "
                    "gate requires at least one entry scoped to each leaf (" +
                    names + ").";
              }
              return res;
          });

        registry.registerSyncTool(
          {"update_todo_item",
           "Update a planning todo item's status or checklist step completion.",
           {{"type", "object"},
            {"required", {"todoId", "status"}},
            {"properties",
             {{"todoId", {{"type", "string"}}},
              {"status",
               {{"type", "string"}, {"enum", {"pending", "in_progress", "done", "blocked"}}}},
              {"description", {{"type", "string"}}},
              {"checklist", TodoStore::checklistSchema()},
              {"checkIndex", {{"type", "integer"}}},
              {"checked", {{"type", "boolean"}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.todos)
              {
                  return {{"success", false}, {"error", "TodoStore unavailable"}};
              }
              std::string const id = args.value("todoId", "");
              TodoStatus const st = todoStatusFromString(args.value("status", "pending"));
              std::vector<ChecklistEntry> checks;
              std::vector<ChecklistEntry> const * checklist = nullptr;
              if (args.contains("checklist"))
              {
                  std::string error;
                  if (!parseChecklistEntries(args["checklist"], checks, error, ctx.supportsVision))
                  {
                      return {{"success", false}, {"error", error}};
                  }
                  if (TodoItem const * existing = ctx.todos->findItem(id))
                  {
                      for (auto const & prev : existing->checklist)
                      {
                          if (!isDeterministic(prev.kind))
                          {
                              continue;
                          }
                          auto match = std::find_if(checks.begin(),
                                                    checks.end(),
                                                    [&](ChecklistEntry const & next) {
                                                        return next.kind == prev.kind
                                                               && next.label == prev.label
                                                               && next.scopeNodeId == prev.scopeNodeId;
                                                    });
                          if (match == checks.end())
                          {
                              return {{"success", false},
                                      {"todoId", id},
                                      {"error",
                                       "cannot remove or relabel deterministic checklist entry \""
                                         + prev.label + "\" (\"kind\" is part of its identity). "
                                         "Keep the entry as given, add a new checklist entry "
                                         "instead, or use reclassify_checklist_entry to replace an "
                                         "unproved visual entry with a measurable gate."}};
                          }
                          if (prev.checked)
                          {
                              match->checked = true;
                              match->evidence = prev.evidence;
                          }
                      }
                  }
                  checklist = &checks;
              }
              bool ok = ctx.todos->updateItem(id, st, args.value("description", ""), checklist);
              if (ok && args.contains("checkIndex"))
              {
                  ok = ctx.todos->toggleChecklistEntry(
                    id, args.value("checkIndex", 0u), args.value("checked", true));
                  if (!ok)
                  {
                      return {{"success", false},
                              {"todoId", id},
                              {"error",
                               "deterministic checklist entries are checked only by gates, not by you"}};
                  }
              }
              if (ok)
              {
                  notifyDesignStateChanged(ctx);
              }
              return {{"success", ok}, {"todoId", id}};
          });

        registry.registerSyncTool(
          {"reclassify_checklist_entry",
           "Replace an unproved visual checklist entry with a measurable gate or a user sign-off "
           "entry. A promoted gate is re-checked for free on every validation, unlike a visual "
           "entry that costs a vision call each time.",
           {{"type", "object"},
            {"required", {"todoId", "checkIndex", "kind", "justification"}},
            {"properties",
             {{"todoId", {{"type", "string"}}},
              {"checkIndex", {{"type", "integer"}, {"minimum", 0}}},
              {"kind",
               {{"type", "string"},
                {"enum",
                 {"geometry",
                  "plane_intersection",
                  "manufacturing",
                  "dimensions",
                  "domain_bounds",
                  "interface",
                  "renderability",
                  "user"}}}},
              {"label", {{"type", "string"}}},
              {"specification",
               {{"type", "object"},
                {"description",
                 "Plane-intersection thresholds; required for kind plane_intersection."}}},
              {"justification",
               {{"type", "string"},
                {"description",
                 "Why the original visual criterion is covered by the replacement."}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.todos)
              {
                  return {{"success", false}, {"error", "TodoStore unavailable"}};
              }
              // Promoting a subjective criterion into a measurable gate is worth doing even with a
              // vision judge: the gate then costs nothing on every later check, whereas the judge
              // pays a vision call for the same answer each time.
              std::string const id = args.value("todoId", "");
              int const rawIndex = args.value("checkIndex", -1);
              std::string const justification = args.value("justification", "");
              std::string const kindString = args.value("kind", "");
              auto const kind = parseChecklistKind(kindString);
              if (rawIndex < 0 || !kind.has_value() || *kind == ChecklistKind::Visual)
              {
                  return {{"success", false},
                          {"error", "checkIndex >= 0 and a non-visual kind are required"}};
              }
              if (justification.empty())
              {
                  return {{"success", false}, {"error", "justification must not be empty"}};
              }
              TodoItem const * item = ctx.todos->findItem(id);
              auto const index = static_cast<std::size_t>(rawIndex);
              if (item == nullptr || index >= item->checklist.size())
              {
                  return {{"success", false}, {"error", "Unknown todoId or checkIndex"}};
              }
              nlohmann::json candidate = {
                {"label", args.value("label", item->checklist[index].label)}, {"kind", kindString}};
              if (args.contains("specification"))
              {
                  candidate["specification"] = args["specification"];
              }
              std::vector<ChecklistEntry> parsed;
              std::string error;
              if (!parseChecklistEntries(
                    nlohmann::json::array({candidate}), parsed, error, ctx.supportsVision))
              {
                  return {{"success", false}, {"error", error}};
              }
              std::string reason;
              if (!ctx.todos->reclassifyChecklistEntry(
                    id, index, std::move(parsed.front()), justification, &reason))
              {
                  return {{"success", false}, {"todoId", id}, {"error", reason}};
              }
              notifyDesignStateChanged(ctx);
              return {{"success", true}, {"todoId", id}, {"kind", kindString}};
          });

        registry.registerSyncTool(
          {"list_todos",
           "List all planning todos and their checklist items.",
           {{"type", "object"}, {"properties", nlohmann::json::object()}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const &) -> nlohmann::json
          {
              if (!ctx.todos)
              {
                  return {{"success", false}, {"error", "TodoStore unavailable"}};
              }
              nlohmann::json res = ctx.todos->toJson();
              res["success"] = true;
              return res;
          });

        registry.registerSyncTool(
          {"store_knowledge",
           "Store a concise, reusable engineering learning or pattern in persistent cross-platform knowledge storage.",
           {{"type", "object"},
            {"required", {"title", "summary"}},
            {"properties",
             {{"title", {{"type", "string"}}},
              {"category", {{"type", "string"}}},
              {"tags", {{"type", "array"}, {"items", {{"type", "string"}}}}},
              {"summary", {{"type", "string"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.knowledge)
              {
                  return {{"success", false}, {"error", "KnowledgeStore unavailable"}};
              }
              std::string const id = ctx.knowledge->store(args.value("title", ""),
                                                          args.value("category", "general"),
                                                          readStringArray(args, "tags"),
                                                          args.value("summary", ""));
              return {{"success", true}, {"knowledgeId", id}};
          });

        registry.registerSyncTool(
          {"search_knowledge",
           "Search persistent agent knowledge and past learnings by keyword or category.",
           {{"type", "object"},
            {"properties",
             {{"query", {{"type", "string"}}},
              {"category", {{"type", "string"}}},
              {"limit", {{"type", "integer"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.knowledge)
              {
                  return {{"success", false}, {"error", "KnowledgeStore unavailable"}};
              }
              std::string const query = args.value("query", "");
              std::string const category = args.value("category", "");
              if (query.empty() && category.empty())
              {
                  return {{"success", false},
                          {"error",
                           "search_knowledge needs a query or a category. Entries are never listed "
                           "in full: search for the topic you are working on."}};
              }
              std::size_t const limit =
                std::min<std::size_t>(10, static_cast<std::size_t>(std::max(1, args.value("limit", 5))));
              auto const hits = ctx.knowledge->search(query, category, limit);
              constexpr std::size_t kMaxExcerptChars = 400;
              nlohmann::json arr = nlohmann::json::array();
              for (auto const & e : hits)
              {
                  bool const truncated = e.summary.size() > kMaxExcerptChars;
                  arr.push_back({{"id", e.id},
                                 {"title", e.title},
                                 {"category", e.category},
                                 {"tags", e.tags},
                                 {"summary", e.summary.substr(0, kMaxExcerptChars)},
                                 {"truncated", truncated},
                                 {"summaryLength", e.summary.size()},
                                 {"useCount", e.useCount}});
              }
              nlohmann::json result{
                {"success", true}, {"count", arr.size()}, {"entries", std::move(arr)}};
              if (hits.size() == limit)
              {
                  result["note"] = "Result capped at the requested limit; refine the query if needed.";
              }
              result["hint"] =
                hits.empty()
                  ? std::string{"No matching knowledge entries were found; do not repeat the search "
                                 "with a near-identical query."}
                  : std::string{"Use get_knowledge with an entry id to read a truncated summary in full."};
              return result;
          });

        registry.registerSyncTool(
          {"get_knowledge",
           "Read one persistent knowledge entry in full by id.",
           {{"type", "object"},
            {"required", {"id"}},
            {"properties", {{"id", {{"type", "string"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.knowledge)
              {
                  return {{"success", false}, {"error", "KnowledgeStore unavailable"}};
              }
              auto const entry = ctx.knowledge->get(args.value("id", ""));
              if (!entry.has_value())
              {
                  return {{"success", false}, {"error", "Unknown knowledge id"}};
              }
              return {{"success", true},
                      {"id", entry->id},
                      {"title", entry->title},
                      {"category", entry->category},
                      {"tags", entry->tags},
                      {"summary", entry->summary},
                      {"createdAt", entry->createdAt},
                      {"updatedAt", entry->updatedAt},
                      {"useCount", entry->useCount}};
          });

        registry.registerSyncTool(
          {"update_knowledge",
           "Update an existing persistent knowledge entry.",
           {{"type", "object"},
            {"required", {"id"}},
            {"properties",
             {{"id", {{"type", "string"}}},
              {"title", {{"type", "string"}}},
              {"category", {{"type", "string"}}},
              {"tags", {{"type", "array"}, {"items", {{"type", "string"}}}}},
              {"summary", {{"type", "string"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.knowledge)
              {
                  return {{"success", false}, {"error", "KnowledgeStore unavailable"}};
              }
              bool const ok = ctx.knowledge->update(args.value("id", ""),
                                                    args.value("title", ""),
                                                    args.value("category", ""),
                                                    readStringArray(args, "tags"),
                                                    args.value("summary", ""));
              return {{"success", ok}};
          });

        registry.registerSyncTool(
          {"delete_knowledge",
           "Delete an outdated or incorrect knowledge entry by ID.",
           {{"type", "object"},
            {"required", {"id"}},
            {"properties", {{"id", {{"type", "string"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.knowledge)
              {
                  return {{"success", false}, {"error", "KnowledgeStore unavailable"}};
              }
              return {{"success", ctx.knowledge->remove(args.value("id", ""))}};
          });
    }
} // namespace gladius::design::detail
