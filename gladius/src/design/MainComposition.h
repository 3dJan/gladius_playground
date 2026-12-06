#pragma once

#include <string>
#include <vector>

namespace gladius
{
    class Document;
}

namespace gladius::design
{
    /// @brief One frozen leaf and how it combines into the root function
    struct ComposedComponent
    {
        std::string functionName;
        /// @brief Resource id of the function, used to disambiguate duplicate display names
        unsigned functionId = 0;
        /// @brief CSG mode from the interface contract: union, smooth_union, difference, intersection
        std::string composition = "union";
        /// @brief Blend radius for smooth_union, in millimetres
        double blendRadiusMm = 0.0;
    };

    /**
     * @brief Compose imported leaf functions into `main_3` inside `targetDoc` as a CSG union.
     * @details Rewrites the root `main_3` function via `ProgramSnippetApplier` so each leaf is
     *          evaluated at `pos` and combined with `min(...)`.
     */
    [[nodiscard]] bool composeMain3Union(Document & targetDoc,
                                         std::vector<std::string> const & functionNames,
                                         std::string & errorOut);

    /**
     * @brief Compose frozen leaves into `main_3` using each interface's declared CSG semantics
     * @details `union` uses `min`, `smooth_union` a polynomial smin with the contract's blend
     *          radius, `difference` subtracts the leaf, and `intersection` clips to it. The
     *          resulting snippet is applied through the same parser path as a user edit.
     */
    [[nodiscard]] bool composeMain3FromInterfaces(Document & targetDoc,
                                                  std::vector<ComposedComponent> const & components,
                                                  std::string & errorOut);

} // namespace gladius::design
