#pragma once

#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace gladius::design
{
    /**
     * @brief Trims tool results down to what actually helps the model decide.
     * @details Tool results stay in the conversation for every later turn, so one chatty read is
     *          re-prefilled for the rest of the run. Images inside a JSON result are the worst
     *          offender: a variant preview costs about as many prompt tokens as a viewport capture.
     */
    namespace agent_tool_output
    {
        /// @brief Marker text left where content was removed
        constexpr char const * kTruncationNote =
          "... trimmed; ask again with a narrower request for the rest";

        /**
         * @brief Drops base64 previews and internal id counters from a design-graph dump.
         * @param graph the graph as produced by `DesignGraph::toJson`
         * @return the same structure without the fields that only bloat the prompt
         */
        [[nodiscard]] nlohmann::json compactDesignGraph(nlohmann::json graph);

        /**
         * @brief Keeps at most `maxChars` of a program listing, splitting on function boundaries.
         * @param snippet the full listing
         * @param maxChars budget for the returned listing
         * @return the trimmed listing, ending with `kTruncationNote` when something was dropped
         */
        [[nodiscard]] std::string capProgramListing(std::string const & snippet, std::size_t maxChars);

        /**
         * @brief Keeps only the functions whose display name is in `wanted`.
         * @param snippet the full listing
         * @param wanted function display names, matched case-sensitively against the header line;
         *        `name_ID` (the qualified call form) is accepted too
         * @return the filtered listing; empty when nothing matched
         */
        [[nodiscard]] std::string filterProgramListing(std::string const & snippet,
                                                       std::vector<std::string> const & wanted);

        /**
         * @brief Lists the display names of every function in a program listing.
         * @param snippet the full listing
         * @return the names in listing order; lets a failed name lookup be reported without a
         *         second tool call
         */
        [[nodiscard]] std::vector<std::string> programFunctionNames(std::string const & snippet);

        /**
         * @brief Lists `name (ID n)` entries of every function, deduplicated.
         * @details Several functions can share a display name; without the id the listing is
         *          ambiguous and the model cannot address the one it means.
         */
        [[nodiscard]] std::vector<std::string> programFunctionEntries(std::string const & snippet);

        /**
         * @brief Reports requested bare names that match several function blocks.
         * @details Function display names are not unique and a duplicate makes a bare-name read
         *          ambiguous. Returning every matching body wastes tokens and hides the ambiguity;
         *          the caller should ask the model to use `name_ID` instead.
         * @return `[{name, ids:[...]}]` for every ambiguous requested bare name, empty otherwise
         */
        [[nodiscard]] nlohmann::json ambiguousProgramFunctions(
          std::string const & snippet,
          std::vector<std::string> const & wanted);
    } // namespace agent_tool_output
} // namespace gladius::design
