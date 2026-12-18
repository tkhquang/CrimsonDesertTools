// overlay_ui/item_picker_popup.hpp
//
// Search-filterable picker popup that the per-slot loop opens. It handles item selection plus the cross-slot
// body-mesh prefab browser. When `auto_apply` is true, a hover over an item starts a debounce timer. Once that timer
// expires the slot-scoped apply fires through manual_apply_slot, so only the hovered slot re-equips.

#ifndef TRANSMOG_OVERLAY_UI_ITEM_PICKER_POPUP_HPP
#define TRANSMOG_OVERLAY_UI_ITEM_PICKER_POPUP_HPP

#include "overlay_ui/state.hpp"
#include "transmog_map.hpp"

#include <cstddef>
#include <cstdint>

namespace Transmog
{

    /// The slot editor uses the result to keep item and prefab overrides mutually exclusive.
    enum class PickerResult
    {
        NoChange,
        Item,
        Prefab,
        ClearPrefab,
    };

    /**
     * @brief Draw one slot's item and prefab picker.
     * @param target_item_id The selected item. A prefab pick leaves carrier selection to the slot editor.
     * @return The action to apply after the popup closes or commits a preview.
     */
    [[nodiscard]] PickerResult draw_item_picker_popup(
        const char *popup_id,
        SlotUIState &ui,
        TransmogSlot slot_category,
        std::uint16_t &target_item_id,
        bool auto_apply,
        std::size_t slot_idx
    );

} // namespace Transmog

#endif // TRANSMOG_OVERLAY_UI_ITEM_PICKER_POPUP_HPP
