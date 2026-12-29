#pragma once

namespace gladius::ui
{
    /**
     * @brief Records which panels the compact layout hid, so the desktop layout can bring them back.
     * @details The compact profile gives the whole main space to the Design Agent panel, so the
     *          Model Editor, Preview and Slice start hidden. Without this record those panels stay
     *          hidden after the surface profile returns to Desktop and the user has to re-show
     *          every one of them by hand.
     */
    struct CompactHiddenPanels
    {
        bool restoreModelEditor{false};
        bool restoreSlice{false};
        bool restorePreview{false};

        /// @brief Remember the panels that are about to be hidden. Only panels that were visible
        ///        before the hide are marked for restore, so panels the user had already hidden
        ///        stay hidden on the way back to Desktop.
        void capture(bool modelEditorVisible, bool sliceVisible, bool previewVisible) noexcept
        {
            restoreModelEditor = modelEditorVisible;
            restoreSlice = sliceVisible;
            restorePreview = previewVisible;
        }

        /// @brief True when at least one panel waits to be restored.
        [[nodiscard]] bool any() const noexcept
        {
            return restoreModelEditor || restoreSlice || restorePreview;
        }

        void clear() noexcept
        {
            *this = CompactHiddenPanels{};
        }
    };
} // namespace gladius::ui