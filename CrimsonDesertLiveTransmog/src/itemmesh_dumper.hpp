#ifndef TRANSMOG_ITEMMESH_DUMPER_HPP
#define TRANSMOG_ITEMMESH_DUMPER_HPP

#include <cstdint>
#include <stop_token>
#include <string>
#include <vector>

namespace Transmog
{
    /// Choose which descriptor names can leave the mesh reader.
    enum class MeshFilter
    {
        KnownAssets,
        /// Preserve custom names for comparison with the part-prefab loader.
        EquipmentCandidates,
    };

    /**
     * @brief Return distinct mesh names in the order of the item's variant records.
     * @param filter KnownAssets restricts carrier sources to recognized families. EquipmentCandidates also
     *               returns custom names that callers must check against the loader or the published catalog.
     * @return An empty vector if the registries or descriptor are unavailable.
     */
    [[nodiscard]] std::vector<std::string>
    variant_meshes_for_item(std::uint16_t item_id, MeshFilter filter = MeshFilter::KnownAssets);

    /**
     * @brief Write the item-prefab TSV next to the plugin DLL, once the swap catalog exists.
     *
     * The dump walks `iteminfo[]` and resolves `*(desc + OFF_META_SUB) -> u16 stringSlot -> stringinfo[slot]` for
     * each entry. That c-string is the `ItemIcon_Prefab_<prefab>` token the engine uses to bind an item to its display
     * mesh. The dump cross-references the loader registry, the StringInfo registry, and a byte-scan of committed
     * asset-bundle memory, so every item gets a row even when its prefab string lives outside the swap-catalog's
     * vtable-filtered slice.
     *
     * @param stop Cooperative stop signal. The catalog wait polls it and abandons the dump on a stop request, which
     *             is what lets teardown join the owning worker.
     * @note Call it AFTER `ItemNameTable::build()` returns Ok, so the InternalName column carries data. The deferred
     *       nametable worker thread can call it safely.
     * @note Neither registry holder is hardcoded. The iteminfo holder comes from ItemNameTable's bounded call-graph
     *       walk and the stringinfo holder from the StringInfoRegistry anchor, so no RVA has to survive a patch.
     * @note Setup/control-plane only: it walks registries and writes a file. It runs on a worker, never a detour.
     */
    void dump_itemmesh_tsv(std::stop_token stop);

    /**
     * @brief Start the TSV dump on a DMK worker, or do nothing when one already runs.
     * @note The worker holds a counted module reference, so the pin ledger shows it while it lives.
     */
    void launch_itemmesh_dump();

    /// Requests stop and joins the dump worker. Idempotent, and safe when no worker started.
    void join_itemmesh_dump() noexcept;
} // namespace Transmog

#endif // TRANSMOG_ITEMMESH_DUMPER_HPP
