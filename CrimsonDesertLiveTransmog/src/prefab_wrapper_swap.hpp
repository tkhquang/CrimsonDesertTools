#ifndef TRANSMOG_PREFAB_WRAPPER_SWAP_HPP
#define TRANSMOG_PREFAB_WRAPPER_SWAP_HPP

#include "shared_state.hpp"

#include <DetourModKit/hook.hpp>

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// Each character owns a row of picks and a separate swap map. Two characters can share a carrier name
// but select different targets. A body also needs its own map for teardown after another character applies.
// Workers take the build mutex before the catalog mutex. The apply commit takes the swap map mutex before
// the catalog mutex. A world reset takes the swap map mutex before the body map mutex.

// Pointer-swap body-mesh override.
//
// Hooks the 96-byte record-copy operator (AnchorId::StructCopy). When the source record's wrapper names a prefab the
// active character's swap map holds, the wrapper-ptr is replaced with a registered target before the copy completes.
//
// The swap map keys on the prefab NAME HASH the wrapper carries at `+0x0C`, not on a wrapper pointer. Every instance
// of a name carries the same hash, so the engine can hand over any pool instance and the lookup still resolves. The
// catalog and the engine draw from different pools, which is what pointer keying can never bridge.
//
// Each StringInfo definition points to its wrapper at +0x10. The wrapper stores a string pointer at +0x00,
// length at +0x08, hash at +0x0C and reference count at +0x10. An unset hash falls back to the name.
//
// Refcount handling: the `Target` wrapper is `_InterlockedIncrement`'d before substitution, so the destination's
// eventual destruction-time decrement stays balanced. The `Source` wrapper keeps its leftover +1 from the pre-copy
// bump. The net effect is a per-substitution +1 leak on the source - acceptable for these small wrapper allocations
// that StringInfo keeps alive for the session.
//
// Why this does not break inventory: the swap map is the filter. It carries entries only for the slots LT drives, and
// the per-actor scope derived by the part-list-merge hook keeps each substitution on the protagonist that owns it. A
// non-protagonist assembly is refused outright.
//
// No INI keys. The hook installs unconditionally at boot. Per-slot source defaults derive at runtime from each
// character's carrier item, and target selection is user-driven through the overlay picker.

namespace Transmog::prefab_wrapper_swap
{
    /// Registers this module's INI keys. The body-mesh swap declares none.
    void register_config() noexcept;

    /**
     * @brief Install the record-copy, natural-pipeline, claim-removal and part-list-merge hooks.
     *
     * @param hooks Stack that owns every hook this module installs.
     * @return True when the record-copy hook armed. A miss on any other anchor degrades that feature alone.
     */
    [[nodiscard]] bool init(DetourModKit::hook::HookStack &hooks);

    /// Sweeps installed visuals, then drops every catalog, swap map and target set.
    void shutdown();

    /**
     * @brief Programmatic deactivation. Clears the active flag and preserves the swap map for a cheap re-arm.
     *
     * @details The natpipe hook stops substituting once the flag is false. `Transmog::clear_all_transmog` calls this
     *          so a "Clear" action also removes any pointer-swap effect. Without it the re-apply-real pass
     *          re-substitutes target wrappers and the user stays in the body-mesh override outfit instead of the
     *          carrier's mesh. Idempotent.
     */
    void deactivate_for_clear();

    /**
     * @brief Arm the swap for a single-slot install, without disturbance of any other slot.
     *
     * @return The number of slots bound.
     * @details `notify_apply_starting` cannot serve this path. It routes through `reactivate_with_selections`. That
     *          function starts with an unconditional `deactivate_for_clear` whenever the swap is already active.
     *          `deactivate_for_clear` drains the WHOLE substitution ledger and reverse-writes every live record,
     *          across every slot and every character. A single-slot apply re-installs only its own slot. Every other
     *          slot then stays reverted to its base mesh until the next full apply.
     *
     *          This entry point instead rebuilds the name-to-wrapper map from the current selections and raises the
     *          active flag. It never touches the ledger. The re-install appends its own record through the
     *          struct-copy hook.
     * @warning Call it only when the slot INSTALLS a fake. On a single-slot tear-down the swap must stay as it is. An
     *          armed map rewrites the wrapper that the engine's unlink pass looks for, the unlink misses, and the old
     *          mesh stays painted on the actor.
     */
    std::size_t ensure_armed_for_slot_apply() noexcept;

    /**
     * @brief Character index (1-based, matching CDCore) the per-slot target table currently holds targets for. Zero
     *        means unbound.
     *
     * @details The table holds ONE character's targets at a time. Anything that installs those targets onto a body
     *          must check this against the body's own character (Transmog::char_idx_for_equip_slot), or it dresses
     *          whichever body it is handed with whichever character's table happens to be current.
     */
    [[nodiscard]] std::uint32_t target_table_char_idx() noexcept;

    /**
     * @brief Target wrapper bound to @p slot_idx for the character currently being applied, or 0 when the slot has no
     *        target.
     *
     * @details Answers what this SOCKET must wear, which the source-hash-keyed swap map cannot.
     */
    [[nodiscard]] std::uintptr_t target_wrapper_for_slot(std::size_t slot_idx) noexcept;

    /**
     * @brief Target wrapper for the descriptor the engine is building on @p slot_idx, chosen for the mesh it
     *        replaces.
     * @param slot_idx Slot the socket belongs to.
     * @param source_wrapper Wrapper the engine resolved for the descriptor: the real or carrier mesh.
     * @return The slot's primary target, or its opposite-side counterpart when @p source_wrapper names the other
     *         side. 0 when the slot has no target.
     * @details The slot decides the item and the descriptor decides only the side. A paired slot's second half emits
     *          the other side's descriptor, and @ref target_wrapper_for_slot answers one side for both halves, which
     *          puts two same-side meshes on one body, of which the engine keeps one. The swap map is not consulted:
     *          keyed by source mesh, it would move a target along with a carrier the engine re-seated on the other
     *          socket, and the pair would swap sides.
     */
    [[nodiscard]] std::uintptr_t
    target_wrapper_for_socket(std::size_t slot_idx, std::uintptr_t source_wrapper) noexcept;

    /**
     * @brief Discard uncommitted prefab picks so a save-load starts from the preset alone.
     *
     * @details Call before PresetManager::apply_to_state, which re-mirrors the preset's own picks. Clears the TARGET
     *          column only. The source column is a derived default, seeded once from each character's carrier item,
     *          and nothing re-derives it - see the note in the definition.
     */
    void resync_to_preset() noexcept;

    /**
     * @brief Rebuild the per-slot target table from current selections and slot targets.
     *
     * @details Needs no live actor, so it can run while a new world is still under construction - which is when
     *          socket_mesh_override reads it.
     */
    void rebuild_target_table() noexcept;

    /**
     * @brief Mark ONE slot's previous target as stale, so the post-apply sweep removes it.
     *
     * @param prev_item_id The target being replaced. Zero is a no-op.
     * @details The full apply gets this for free: `notify_apply_starting` runs a deactivate cycle that parks every
     *          installed target, the rebuild re-registers only what is still selected, and the sweep detaches the
     *          difference. A single-slot apply cannot use that cycle, because a park of everything while only one
     *          slot re-installs sweeps the other slots' live targets off the body. It parks only the target it
     *          replaces.
     *
     *          Without this a single-slot target change parks nothing, the sweep finds no candidates, and the
     *          previous mesh stays on screen. It is the whole reason an Instant-Apply pick behaved differently from
     *          Apply All.
     * @warning Call BEFORE @ref ensure_armed_for_slot_apply, and only when the target actually changes. The id that
     *          is being re-installed parks the wrappers the sweep is about to see as live.
     */
    void park_slot_target_for_sweep(std::uint16_t prev_item_id) noexcept;

    /**
     * @brief Run the post-apply sweep for a single-slot apply.
     *
     * @details Same sweep `notify_apply_finished` drives, exposed for the path that does not go through it. Detaches
     *          parked wrappers that the just-completed apply did not re-install. Safe with nothing parked - it
     *          returns immediately.
     */
    void sweep_after_slot_apply() noexcept;

    /**
     * @brief Notify the module of an upcoming apply's slot itemIds.
     *
     * @param itemIds The five armor-slot item ids this apply installs.
     * @details The itemIds decide between an install pass and a cleanup-only pass. An install pass rebuilds the swap
     *          map and activates. A cleanup-only pass (every id zero) deactivates, so the tear-down calls that follow
     *          run with the hook in passthrough.
     */
    void notify_apply_starting(const std::uint16_t (&itemIds)[5]);

    /**
     * @brief Notify the module of a completed apply's slot itemIds.
     *
     * @param itemIds The five armor-slot item ids this apply installed.
     * @details Records them so the next `notify_apply_starting` can detect a switch. No-op when inactive.
     */
    void notify_apply_finished(const std::uint16_t (&itemIds)[5]);

    /**
     * @brief One selectable prefab and the wrapper instances that share its name.
     * @details The picker retains the catalog for the lifetime of each view. Game pointers belong to the world.
     */
    struct PrefabEntry
    {
        std::string name;
        /// Each published entry has at least one wrapper. The first serves as the swap target.
        std::vector<std::uintptr_t> wrappers;
        /// Custom names inherit slot families from the equipment records that reference them.
        std::bitset<SLOT_COUNT> equipment_slots{};
    };

    using PrefabCatalog = std::vector<PrefabEntry>;

    /**
     * @brief Visit all loader names for the diagnostic dump, without the picker filters.
     * @param visit Receives a view valid only for the call. An empty visitor skips the walk.
     * @note Worker only. Visitor and allocation failures propagate to the dump worker.
     */
    void for_each_loader_prefab_name(const std::function<void(std::string_view)> &visit);

    /**
     * @brief Publish a sorted catalog and rebind all characters by name.
     * @details The world worker collects native prefabs and custom equipment that the loader recognizes.
     *          A failed scan leaves the previous snapshot intact.
     */
    void populate_slot_catalogs() noexcept;

    /// Complete discovery if the world worker ran before the item table became available.
    void on_item_catalog_ready() noexcept;

    /// Return true once the world worker publishes a usable catalog.
    [[nodiscard]] bool is_catalog_populated() noexcept;

    /// Retain the sorted entries across a refresh, or return null before the first publication.
    [[nodiscard]] std::shared_ptr<const PrefabCatalog> catalog_snapshot() noexcept;

    /// Return true if the bound character has a carrier for this slot.
    [[nodiscard]] bool has_carrier_source(TransmogSlot slot) noexcept;

    /// Retain the bound character's pick and its catalog, or return null for an empty slot.
    [[nodiscard]] std::shared_ptr<const PrefabEntry> selected_prefab(TransmogSlot slot) noexcept;

    /**
     * @brief Select a prefab by name for the bound character.
     * @return False without a change if the character, slot or name is unavailable.
     */
    [[nodiscard]] bool select_prefab(TransmogSlot slot, std::string_view name) noexcept;

    /// Clear the bound character's override and preserve the slot's carrier.
    void clear_selection(TransmogSlot slot) noexcept;

    /**
     * @brief Resolve one preset against one catalog snapshot. Empty or unknown names clear their slots.
     * @param character One-based character index from the preset. A concurrent character switch cannot redirect it.
     * @param names Prefab names in slot order.
     */
    void restore_selections(std::uint32_t character, const std::array<std::string_view, SLOT_COUNT> &names) noexcept;

    /// Bind the picker and the apply path to a character. Zero removes the current association.
    void set_active_char_idx(std::uint32_t idx) noexcept;

    /// Drop world-specific wrapper addresses. Keep picks until the preset restores them.
    void reset_per_char_state() noexcept;

    /**
     * @brief Rebuild the bound character's swap map from explicit picks and item variants.
     * @return The number of resolved slots, or zero if the character or catalog is unavailable.
     */
    [[nodiscard]] std::size_t apply_selections_to_swap_map() noexcept;

    /// Return true if a carrier has a pick or an active item can supply a target.
    [[nodiscard]] bool has_any_selection() noexcept;

    /**
     * @brief Reactivate using the current per-slot dropdown selections.
     *
     * @return The count of slots successfully bound.
     * @details When already active, it deactivates first to clean up the previous substitutions (scene-graph plus
     *          staging) before it rebuilds the swap map from the new selections and re-arms. With all selections
     *          cleared it deactivates and stays inactive.
     *
     *          The slot-row dropdowns use this for auto-apply on selection change. It mirrors the carrier-item picker
     *          flow in the overlay, where any change immediately reapplies that slot.
     */
    [[nodiscard]] std::size_t reactivate_with_selections() noexcept;

    /**
     * @brief Record a DIRECT fake - a slot where the carrier item IS the target item, so it is equipped as itself and
     *        no prefab substitution happens at all.
     *
     * @param item_id The item equipped as itself.
     * @details Such a slot installs a visual without ever passing through `on_struct_copy`, so nothing lands in this
     *          character's installed-wrapper set and the post-apply sweep has no victim to look for. The slot then
     *          keeps its mesh attached forever once cleared. Resolution of the item's prefabs here, plus their
     *          addition to the installed set, makes the existing park-then-subtract machinery cover direct fakes for
     *          free: the next apply parks them, the rebuilt set no longer lists them, so they fall out as orphans and
     *          get detached. One exception: a parked wrapper that a released (unticked) slot wears as its REAL item is
     *          kept, because the carrier of a direct fake can be the real item itself, and detaching it would take the
     *          restored real item down with it.
     */
    void register_direct_fake(std::uint16_t item_id) noexcept;
} // namespace Transmog::prefab_wrapper_swap

#endif // TRANSMOG_PREFAB_WRAPPER_SWAP_HPP
