#pragma once

#include "CadGates.h"
#include "CoroutineFunctionTool.h"
#include "DesignTools.h"
#include "TodoStore.h"

#include <lib3mf_implicit.hpp>
#include <nlohmann/json.hpp>

#include <array>
#include <cstddef>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace gladius::nodes
{
    class Assembly;
    class IssueList;
    class Model;
    struct ValidationIssue;
}

namespace gladius::design::detail
{
    /// @brief Callable signature of a function, e.g. box(dim: vec3, pos: vec3) -> float
    [[nodiscard]] std::string functionSignature(nodes::Model & model);

    /// @brief Output names and type names of a function, in declaration order
    [[nodiscard]] std::vector<std::pair<std::string, std::string>>
    functionOutputs(nodes::Model & model);
    /// @brief Bytes a program listing may occupy; a tool result is re-prefilled every later turn
    inline constexpr std::size_t kMaxSnippetChars = 12000;
    /// @brief Default cap of a read-only listing; named functions are returned in full
    /// @details The listing is re-sent on every later turn, so an unbounded default read is a
    ///          per-turn tax. The model asks for specific functions when it needs more.
    inline constexpr std::size_t kMaxReadSnippetChars = 4000;

    /// @brief Half edge length of the default evaluation domain, in mm
    inline constexpr float kDefaultDomainHalfExtent = static_cast<float>(kDomainHalfExtentMm);

    /**
     * @brief Error text for an unresolvable graph id, listing the ids that do exist.
     * @details A bare "Unknown configurationId" costs a whole extra model turn: the model has to
     *          re-read the design summary before it can retry. The ids are a handful of short
     *          strings, so returning them makes the retry land on the first try.
     */
    template <typename Entry>
    [[nodiscard]] std::string unknownIdError(char const * field,
                                             std::string const & given,
                                             std::map<std::string, Entry> const & entries,
                                             auto const & nameOf)
    {
        std::vector<std::string> options;
        for (auto const & [id, entry] : entries)
        {
            options.push_back(nameOf(entry) + " (" + id + ")");
        }

        std::ostringstream out;
        out << "Unknown " << field << ": " << given << ". Existing " << field << "s (pass the id "
            << "in parentheses, not the name): "
            << (options.empty() ? std::string("none - create one first")
                                : [&]
                                {
                                    std::string joined;
                                    for (auto const & option : options)
                                    {
                                        if (!joined.empty())
                                        {
                                            joined += ", ";
                                        }
                                        joined += option;
                                    }
                                    return joined;
                                }())
            << '.';
        return out.str();
    }

    /**
     * @brief Reads a string array argument, tolerating a single string.
     * @details Models frequently emit "tags": "gyroid" where an array is declared, which makes
     *          nlohmann throw a type error and the tool call fail. A lone string is a valid
     *          one-element list, so accept it instead.
     */
    [[nodiscard]] std::vector<std::string> readStringArray(nlohmann::json const & value);

    /// @brief Overload that reads the array stored under `key`
    [[nodiscard]] std::vector<std::string> readStringArray(nlohmann::json const & args,
                                                           char const * key);

    /**
     * @brief Validates a checklist argument before it reaches the TodoStore.
     * @details The model may write entries as plain labels or as objects with a gate `kind`.
     *          An unknown kind would silently degrade to a self-certifiable entry, so reject it.
     * @return Empty string when valid, otherwise a message naming the offending entry
     */
    [[nodiscard]] std::string validateChecklist(nlohmann::json const & checklist,
                                                bool supportsVision = true);

    /// @brief Validates and converts a checklist JSON value into ChecklistEntry items
    [[nodiscard]] bool parseChecklistEntries(nlohmann::json const & checklist,
                                             std::vector<ChecklistEntry> & out,
                                             std::string & errorOut,
                                             bool supportsVision = true);

    /**
     * @brief Reads a numeric argument, tolerating a numeric string.
     * @details A model that writes "qualityScore": "0.8" instead of 0.8 makes nlohmann throw a
     *          type error, so the whole tool call fails. The value is unambiguous either way.
     */
    [[nodiscard]] double readNumber(nlohmann::json const & args, char const * key, double fallback);

    /// @brief Default deterministic evaluation of a configuration against graph and catalogue rules
    [[nodiscard]] Evaluation defaultEvaluateConfiguration(DesignGraph const & graph,
                                                        DesignCatalogue const & catalogue,
                                                        Configuration const & cfg);

    /**
     * @brief True when any word of the query occurs in the haystack.
     * @details A multi word query such as "lego brick" is how a caller naturally searches; the
     *          items are named "brick_stud" or "building_brick_nm", so requiring the whole
     *          phrase to occur returns nothing and the caller falls back to hand written math.
     */
    [[nodiscard]] bool anyTokenMatches(std::string const & haystack, std::string const & query);

    /// @brief Unproved checklist gaps as one line per entry, for the finish_design error
    [[nodiscard]] std::string gapsAsText(std::vector<ChecklistGap> const & gaps);

    /// @brief True when finish_design can validate without inventing graph structure
    [[nodiscard]] bool isGraphFinishReady(DesignGraph const & graph);

    /**
     * @brief Fills in the design-graph bookkeeping finish_design validates against.
     * @details finish_design needs an active configuration whose selectedVariants cover every
     *          design node. Getting there by hand is four tool calls spread over two to four
     *          model turns, each of which re-prefills the whole conversation. When the host
     *          asked for it, derive the missing node/variant/configuration from the document so
     *          the same validated end state costs no turns at all.
     */
    void autoCompleteDesignGraph(DesignToolContext & ctx);

    /**
     * @brief True when the Gladius function exposes a scalar shape output.
     * @details The builder fails with an opaque message when the sampled function returns only a
     *          colour, and it fails after the output chain resources have already been written,
     *          leaving a level set that points at unusable geometry.
     */
    [[nodiscard]] bool functionReturnsShape(nodes::Assembly & assembly, int functionId);

    /// @brief Name of the scalar geometry output ("shape" or "result"), empty when there is none
    /// @details The level set channel must match this name, otherwise the renderer samples a port
    ///          the function does not have.
    [[nodiscard]] std::string functionGeometryChannel(nodes::Assembly & assembly, int functionId);

    /**
     * @brief Picks the function an output chain should evaluate when the caller names none.
     * @details A function is invisible until a level set samples it, which is exactly the state an
     *          agent-produced document ends up in. Only named functions count: the flattened
     *          assembly itself is serialized as an unnamed implicit function, and wiring a level
     *          set to it would sample the sink instead of the geometry.
     */
    [[nodiscard]] int pickOutputChainFunction(Lib3MF::PModel const & model);

    /**
     * @brief Reads an optional [x,y,z] corner of the evaluation domain.
     * @return False when the field is present but not an array of three numbers.
     */
    [[nodiscard]] bool readDomainPoint(nlohmann::json const & args,
                                       char const * field,
                                       std::array<float, 3> & out);

    /**
     * @brief Rejects a snippet that defines or calls outside the leaf's ownership scope.
     * @details Only the definition headers are checked here; unresolved calls are already
     *          rejected by the parser. Empty scope accepts everything.
     * @return True when the snippet is inside the scope; fills `errorOut` otherwise.
     */
    [[nodiscard]] bool checkComponentScope(DesignToolContext const & ctx,
                                           std::string const & snippet,
                                           std::string & errorOut);

    /**
     * @brief Rewrites unqualified calls to the id-qualified form the parser demands.
     * @details The parser rejects `foo(` when the document holds `foo_60(`. The fix is mechanical,
     *          so doing it here saves a whole model turn (and the prefill of the failed result).
     */
    [[nodiscard]] std::string autoQualifyCalls(std::string const & snippet,
                                               std::vector<std::string> const & errorMessages);

    /**
     * @brief Resolves the ids of a scoped snippet against the document before it is applied.
     * @details A leaf reasons in names, but the document identifies functions by id. Without this
     *          step a retry re-creates `node_2_body_block` under a fresh id instead of editing the
     *          one it wrote last time, and a guessed id can overwrite a template function. Existing
     *          names in the leaf namespace are reused, and an id that already belongs to another
     *          function is remapped to a fresh one; every call in the snippet follows the remap.
     */
    [[nodiscard]] std::string normalizeScopedSnippet(DesignToolContext & ctx,
                                                      std::string const & snippet);

    /// @brief Namespace prefix of a node: `node_<n>_<slug>`
    [[nodiscard]] std::string componentNamespace(DesignGraph const & graph,
                                                 std::string const & nodeId,
                                                 std::string const & nodeName);

    /**
     * @brief Renders one function as the root output, saving the previous root and domain.
     * @details Used by the `preview_component` tool and by the orchestrator's scoped validation:
     *          measuring the leaf function alone instead of whatever the composed design happens
     *          to be. Optional domain corners are wired through the same output-chain path the
     *          ensure_output_chain tool uses.
     */
    [[nodiscard]] bool applyPreview(DesignToolContext & ctx,
                                   std::string const & functionName,
                                   unsigned functionId,
                                   std::optional<std::array<float, 3>> minPoint,
                                   std::optional<std::array<float, 3>> maxPoint,
                                   std::string & errorOut);

    /**
     * @brief Restores the root function and domain saved by `preview_component`.
     * @details Idempotent: a second call is a no-op. Used by `restore_main` and by the
     *          orchestrator after every leaf run, so a failed run can never leave the design
     *          document rendering a preview.
     */
    [[nodiscard]] bool restorePreview(DesignToolContext & ctx, std::string & errorOut);

    /// @brief How much validation detail a tool response carries
    /// @details Read tools run for every inspection call and their payload is re-prefilled on every
    ///          later turn, so they only report the invalid state and the error count. Detailed
    ///          errors belong to the edit that introduced them, `finish_design`, or
    ///          `get_program_validation`.
    enum class ValidationDetail
    {
        Count,   ///< `programValid` and `validationErrorCount` only
        Compact  ///< Plus capped, deduplicated `validationErrors`
    };

    struct ValidationAttachmentOptions
    {
        ValidationDetail detail = ValidationDetail::Compact;
        std::size_t maxErrors = 8;
    };

    /**
     * @brief Validates the document's assembly and attaches any errors to a query response.
     * @details When the node graph has validation errors (missing connections, type mismatches,
     *          cyclic dependencies, etc.), compilation and rendering are skipped, so query tools
     *          would otherwise return stale geometry or silent failures. Attaching a compact
     *          structured summary lets the agent diagnose and fix the broken function without
     *          duplicating megabyte-sized error lists in history.
     * @return True when the program has validation errors (and `response` was annotated).
     */
    bool attachProgramValidationIfInvalid(
      Document * document,
      nlohmann::json & response,
      ValidationAttachmentOptions const & options = {});

    /// @brief Like attachProgramValidationIfInvalid with ValidationDetail::Count
    bool attachProgramValidationBriefIfInvalid(Document * document, nlohmann::json & response);

    /**
     * @brief Where the document's geometry sits in world space, for tool results.
     * @details The assembly is a hierarchy of objects placed by 3MF transforms. A model that
     *          reasons only about main()'s local coordinates draws correct conclusions about
     *          the wrong position, so every spatial tool result carries the build items and
     *          the resulting object origin.
     */
    [[nodiscard]] nlohmann::json spatialContext(Document const & document);

    /**
     * @brief Lightweight metadata describing the active preview render target.
     * @details Includes @c activePreviewTarget, @c previewTargetCount (count of selectable
     *          build items/components), and when multiple parts exist a concise @c viewNote.
     */
    [[nodiscard]] nlohmann::json previewTargetMetadata(Document const & document);

    /**
     * @brief Appends a structured validation summary for an issue list to a response.
     * @details Shared by the document-based check above and by dry-run validation, which has a
     *          candidate issue list but must not touch the live document.
     * @return True when the issue list has at least one error (and `response` was annotated).
     */
    bool appendProgramValidation(
      nodes::IssueList const & issueList,
      nlohmann::json & response,
      ValidationAttachmentOptions const & options = {});

    /// @brief Stable signatures of the error-severity issues, used to diff a candidate program
    /// @details A signature deliberately ignores the numeric node id (the same missing parameter
    ///          on several node instances is one error class) and includes model id, node name,
    ///          parameter, type and message so a different error cannot masquerade as a baseline one.
    [[nodiscard]] std::string validationIssueSignature(nodes::ValidationIssue const & issue);

    [[nodiscard]] std::vector<std::string>
    validationIssueSignatures(nodes::IssueList const & issueList);

    /**
     * @brief True when a plane (origin + normal) does not intersect an axis-aligned box.
     * @details A preset plus an explicit offset can resolve to a plane outside the model, and the
     *          resulting empty image otherwise reads as broken geometry.
     */
    [[nodiscard]] bool planeMissesBox(std::array<float, 3> const & origin,
                                      std::array<float, 3> const & normal,
                                      std::array<float, 3> const & boxMin,
                                      std::array<float, 3> const & boxMax,
                                      double toleranceMm = 1e-3);

    /// @brief Where an axis-aligned box sits relative to the symmetric evaluation domain
    enum class DomainRelation
    {
        Inside,   ///< Every coordinate is within +/- halfExtent
        Crossing, ///< The box overlaps the domain but is clipped at a face
        Outside   ///< The box lies entirely outside the domain on at least one axis
    };

    /// @brief Classifies a box against the symmetric evaluation domain [-h, h]^3
    [[nodiscard]] DomainRelation classifyAgainstDomain(std::array<double, 3> const & boxMin,
                                                       std::array<double, 3> const & boxMax,
                                                       double halfExtent);

    /**
     * @brief RAII wrapper that restores the document root whenever it leaves scope.
     * @details applyPreview/restorePreview is a two-step protocol; an exception or early return
     *          between the two steps would leave the design document rendering the preview as if
     *          it were the real design. This guard makes the restore unconditional.
     */
    class PreviewScope
    {
      public:
        PreviewScope(DesignToolContext & ctx,
                     std::string const & functionName,
                     unsigned functionId,
                     std::optional<std::array<float, 3>> minPoint,
                     std::optional<std::array<float, 3>> maxPoint,
                     std::string & errorOut)
          : m_ctx(ctx)
          , m_errorOut(errorOut)
        {
            m_applied = applyPreview(
              ctx, functionName, functionId, std::move(minPoint), std::move(maxPoint), errorOut);
        }

        ~PreviewScope()
        {
            if (!m_applied)
            {
                return;
            }
            std::string restoreError;
            if (!restorePreview(m_ctx, restoreError) && m_errorOut.empty())
            {
                m_errorOut = restoreError;
            }
        }

        PreviewScope(PreviewScope const &) = delete;
        PreviewScope & operator=(PreviewScope const &) = delete;

        /// @brief True when the preview was applied successfully
        [[nodiscard]] bool applied() const noexcept
        {
            return m_applied;
        }

      private:
        DesignToolContext & m_ctx;
        std::string & m_errorOut;
        bool m_applied = false;
    };

    /**
     * @brief Error response that blocks a geometry edit while no design plan exists.
     * @details Only enforced when the host asked for it (continuous develop). The message names
     *          the tool that fixes it and what a usable plan needs, so the retry lands.
     * @return Null when the edit may proceed, otherwise the tool error to return as-is.
     */
    [[nodiscard]] std::optional<nlohmann::json> planEditBlocker(DesignToolContext const & ctx);

    /// @brief Advances DesignGraph::phase() if appropriate and notifies the UI immediately.
    void notifyDesignStateChanged(DesignToolContext & ctx,
                                                std::optional<DesignPhase> targetPhase = std::nullopt);

    /**
     * @brief Captures the standard orthographic views and judges them against the rubric.
     * @details One judge call costs several viewport captures plus a separate vision completion,
     *          so the verdict is memoised on the assembly revision and the rubric it was judged
     *          against: re-judging unchanged geometry answers the same question twice.
     *          The caller must have established that the design renders - judging broken geometry
     *          is pure waste, since the deterministic gates already name the blockers.
     */
    coro::task<VisualJudgeResult> runVisualReview(DesignToolContext & ctx,
                                                  std::vector<std::string> const & visualRubric);

    /// @brief Serialises a verdict (or its abort evidence) for a tool response
    [[nodiscard]] nlohmann::json visualVerdictAsJson(VisualJudgeResult const & verdict);

    /**
     * @brief Why the current document cannot be judged visually, empty when it can.
     * @details Mirrors the plane-intersection policy: compile errors and an empty scene are
     *          reported with their fixes rather than rendered and judged.
     * @param evidence Structured blockers, program errors, or a bounds warning for the caller
     */
    [[nodiscard]] std::string visualReviewBlocker(DesignToolContext const & ctx,
                                                  nlohmann::json & evidence);

    /**
     * @brief Stores a visual verdict on the active configuration's evaluation notes.
     * @details "Agent assessment" renders subjectiveNotes, so without this the judge computes a
     *          verdict that nothing ever displays. The prefix keeps the independent judge apart
     *          from the model's own self-reported assertions.
     */
    void recordVisualVerdict(DesignGraph & graph,
                             std::string const & configurationId,
                             VisualJudgeResult const & verdict);

    /**
     * @brief Reviews the model when the agent completes a plan milestone, and formats the result.
     * @details Continuous mode has no iteration boundary, so milestone completion is the only
     *          harness-observed moment worth an independent look. Returns {} when vision is
     *          unavailable or the review budget is spent. The verdict is stored on the milestone
     *          so a later review can name the issues that stayed unchanged.
     */
    coro::task<std::string> milestoneVisualReview(DesignToolContext & ctx,
                                                  std::string const & milestoneId);

    /// @brief Register design graph and component structure tools
    void registerDesignGraphTools(tools::ToolRegistry & registry, DesignToolContext & ctx);

    /// @brief Register document, transaction, checkpoint, and program snippet tools
    void registerDesignModelTools(tools::ToolRegistry & registry, DesignToolContext & ctx);

    /// @brief Register library and engineering catalogue tools
    void registerDesignLibraryTools(tools::ToolRegistry & registry, DesignToolContext & ctx);

    /// @brief Register skill discovery over an immutable, capability-filtered skill list
    void registerDesignSkillTools(tools::ToolRegistry & registry,
                                  std::vector<agent::SkillInfo> skills);

    /// @brief Register todo planning and persistent knowledge tools
    void registerDesignPlanningTools(tools::ToolRegistry & registry, DesignToolContext & ctx);

    /// @brief Register viewport, printability, validation, comparison, and decision tools
    void registerDesignValidationTools(tools::ToolRegistry & registry, DesignToolContext & ctx);
} // namespace gladius::design::detail
