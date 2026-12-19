#pragma once

#include "ResourceKey.h"

#include <cstddef>
#include <string>
#include <vector>

namespace gladius
{
    /**
     * @brief Identifies which portion of a 3MF document the preview window renders.
     *
     * Instances are keyed by `(buildItemIndex, componentPath)` rather than resource ID
     * alone so repeated placements of the same 3MF component remain distinguishable.
     */
    struct PreviewRenderTarget
    {
        enum class Kind
        {
            FullDocument,
            BuildItem,
            Component
        };

        Kind kind = Kind::FullDocument;
        std::size_t buildItemIndex = 0;
        std::vector<std::size_t> componentPath;
        ResourceId resourceId = 0;
        std::string label = "Full Document";

        [[nodiscard]] bool isFullDocument() const noexcept
        {
            return kind == Kind::FullDocument;
        }

        [[nodiscard]] bool matchesSelection(PreviewRenderTarget const & other) const noexcept
        {
            if (kind != other.kind)
            {
                return false;
            }
            if (kind == Kind::FullDocument)
            {
                return true;
            }
            return buildItemIndex == other.buildItemIndex && componentPath == other.componentPath;
        }
    };

    /**
     * @brief A selectable entry displayed in the preview render target dropdown.
     */
    struct PreviewRenderTargetOption
    {
        PreviewRenderTarget target;
        std::string label;
        std::size_t depth = 0;
        bool isLeaf = false;
    };
} // namespace gladius
