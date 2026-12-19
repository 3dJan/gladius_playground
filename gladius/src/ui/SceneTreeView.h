#pragma once

#include "Document.h"
#include "PreviewRenderTarget.h"

#include <cstddef>
#include <functional>
#include <optional>
#include <set>

namespace gladius::ui
{
    /**
     * @brief Plain-language Parts & Assemblies tree and Inspector that hides raw 3MF wiring.
     *
     * Provides one-click part creation from functions or meshes, grouping into assemblies,
     * a per-item "Solo in Preview" eye icon linked to the Preview dropdown, and an inline
     * Inspector for Name, Position, Shape/Domain, Color, and Translucency.
     */
    class SceneTreeView
    {
      public:
        SceneTreeView() = default;

        /// @brief Set callback invoked whenever the user changes the preview render target.
        void setPreviewTargetChangedCallback(std::function<void()> callback)
        {
            m_previewTargetChangedCallback = std::move(callback);
        }

        /// @brief Render the Parts & Assemblies tree and Inspector.
        /// @return true if the 3MF document was modified.
        [[nodiscard]] bool render(SharedDocument document);

      private:
        [[nodiscard]] bool renderToolbar(SharedDocument const & document);
        [[nodiscard]] bool renderAddPartPopup(SharedDocument const & document);
        [[nodiscard]] bool renderTreeRows(SharedDocument const & document);
        [[nodiscard]] bool renderInspector(SharedDocument const & document);

        std::optional<PreviewRenderTarget> m_selectedTarget;
        std::set<std::size_t> m_multiSelectedBuildItems;
        std::function<void()> m_previewTargetChangedCallback;
    };
} // namespace gladius::ui
