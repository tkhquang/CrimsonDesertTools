#include "prefab_wrapper_swap.hpp"
#include "aob_resolver.hpp"
#include "carrier_defaults.hpp"
#include "dye_record_inject.hpp"
#include "item_name_table.hpp"
#include "itemmesh_dumper.hpp"
#include "preset_manager.hpp"
#include "real_part_tear_down.hpp"
#include "shared_state.hpp"
#include "slot_metadata.hpp"
#include "static_info_manager.hpp"
#include "transmog.hpp"
#include "transmog_map.hpp"

#include <cdcore/controlled_char.hpp>

#include <DetourModKit.hpp>

#include <Windows.h>

#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <shared_mutex>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Transmog::prefab_wrapper_swap
{
    namespace
    {
        // Boot-scan worker. Owns the thread that waits for a world before populating the catalog. ~StoppableWorker
        // requests stop and joins, and its counted module reference keeps the worker visible in DMK's pin ledger
        // while it lives - which is what a raw detached thread never was.
        std::optional<DMK::StoppableWorker> s_boot_scan_worker;
    } // namespace

    // A StringInfo row uses the empty-name sentinel. Its definition carries the row index at +0x04
    // and points to the actual wrapper at +0x10. A short name can share the definition's allocation.
    // An index mismatch rejects the row even if a stale field still holds a plausible heap pointer.
    constexpr std::size_t ENTRY_ROW_INDEX_OFF = 0x04;
    constexpr std::size_t WRAPPER_PTR_OFF = 0x10;
    constexpr std::size_t EXT_NAME_MAX = 256;
    constexpr std::size_t LOADER_NAME_CAP = 96;
    constexpr std::uint32_t MIN_PLAUSIBLE_COUNT = 100;
    constexpr std::uint32_t MAX_PLAUSIBLE_COUNT = 200000;

    // The setup thread publishes registry addresses before the catalog worker reads them.
    static std::atomic<std::uintptr_t> s_string_info_registry{0};
    static std::atomic<std::uintptr_t> s_string_info_vtable{0};
    static std::atomic<std::uintptr_t> s_loader_registry_singleton{0};

    // The cascades consumed below are defined in aob_resolver.hpp: struct_copy() (the wrapper struct-copy hot
    // path), natural_pipeline(), part_list_merge() and unlink_by_wrapper(). Each is ordered most-specific-first per
    // the AOB rules in CrimsonDesertCore/external/DetourModKit/docs/misc/aob-signatures.md.

    // Module is "active" when at least one slot has a resolved swap pair installed in any s_swap_map_per_char bucket.
    // Selection is overlay-driven. There are no INI keys for this feature.
    static std::atomic<bool> s_active{false};

    // True once any swap pair is bound in any bucket. Cleared only on world-reload/reset. Lets the natpipe UNLINK hook
    // keep cleaning up installed targets even when the CURRENTLY-active character has no swap (s_active==false) - e.g.
    // switching away from a swapped Damiane to a plain Oongka must still unlink Damiane's target. The empty-list fast
    // path keeps the hot cost negligible for the (common) zero-length unlink calls.
    static std::atomic<bool> s_maps_retained{false};

    // Per-character resolved wrapper address maps. Each character's apply rebuilds ONLY its own bucket so a Damiane
    // apply does not wipe Kliff's substitutions while Kliff's body still has tgt wrappers physically attached. Without
    // per-char buckets, a chained Kliff-then-Damiane sequence leaves the next Kliff teardown with an empty map. The
    // natpipe hook then finds no substitution, the engine searches for the original src wrapper that the body no
    // longer holds, and the unlink fails silently (helm-stuck bug). The hook dispatches by s_active_char_idx so
    // cross-character src collisions (Kliff+Oongka sharing cd_phm_00_ub_00_0054) still resolve to the correct target
    // for the body currently under assembly.
    //   bucket = s_active_char_idx - 1 ([0]=Kliff, [1]=Damiane, [2]=Oongka)
    static std::mutex s_map_mtx;

    /// Seed the engine mixes into its prefab-name hash. Part of the hash's identity, not a tunable.
    static constexpr std::uint32_t PREFAB_HASH_SEED = 0xC5EDEu;
    /// lookup3 consumes 12 bytes per mixing round and folds whatever is left in the tail switch.
    static constexpr std::size_t LOOKUP3_BLOCK_BYTES = 12;

    /**
     * @brief Jenkins lookup3 `hashlittle`, seeded with @ref PREFAB_HASH_SEED.
     *
     * @details MEASURED: a prefab wrapper stores exactly this value at `+0x0C`, over its FULL suffixed name (`_l`,
     *          `_r`, `_in`, `_index01_r` included) and without a trailing NUL. Confirmed on 18 live wrappers across
     *          two independent paths - attached-record identities (`rec+0x40`) and the wrappers handed to the
     *          struct-copy chokepoint. It is also the same hash the game archive uses for an item's prefab list, so
     *          the two namespaces are one.
     *
     *          The swap map keys on this instead of on the wrapper pointer, which removes instance discovery:
     *          every instance of a name carries the same hash, so it no longer matters which one the engine passes.
     *          The catalog and the engine draw from different pools, so pointer keying can hold a correctly-named
     *          binding that never matches.
     * @warning The body below is the reference lookup3 mixing schedule transcribed literally. Do not "tidy" the
     *          rotations or reorder the tail switch: the value has to match the engine's byte for byte.
     */
    static constexpr std::uint32_t prefab_name_hash(std::string_view name) noexcept
    {
        const auto rot = [](std::uint32_t x, int k) constexpr { return (x << k) | (x >> (32 - k)); };

        std::uint32_t a = 0xdeadbeefu + static_cast<std::uint32_t>(name.size()) + PREFAB_HASH_SEED;
        std::uint32_t b = a;
        std::uint32_t c = a;

        std::size_t i = 0;
        std::size_t len = name.size();
        const auto u8 = [&](std::size_t idx) constexpr
        { return static_cast<std::uint32_t>(static_cast<unsigned char>(name[idx])); };
        const auto word = [&](std::size_t idx) constexpr
        { return u8(idx) | (u8(idx + 1) << 8) | (u8(idx + 2) << 16) | (u8(idx + 3) << 24); };

        // clang-format off
        while (len > LOOKUP3_BLOCK_BYTES)
        {
            a += word(i);
            b += word(i + 4);
            c += word(i + 8);
            a -= c; a ^= rot(c, 4);  c += b;
            b -= a; b ^= rot(a, 6);  a += c;
            c -= b; c ^= rot(b, 8);  b += a;
            a -= c; a ^= rot(c, 16); c += b;
            b -= a; b ^= rot(a, 19); a += c;
            c -= b; c ^= rot(b, 4);  b += a;
            i += LOOKUP3_BLOCK_BYTES;
            len -= LOOKUP3_BLOCK_BYTES;
        }
        // Tail: fold the remaining 1..12 bytes, then finalize. A zero-length name returns the seeded value.
        switch (len)
        {
        case 12: c += u8(i + 11) << 24; [[fallthrough]];
        case 11: c += u8(i + 10) << 16; [[fallthrough]];
        case 10: c += u8(i + 9) << 8;   [[fallthrough]];
        case 9:  c += u8(i + 8);        [[fallthrough]];
        case 8:  b += u8(i + 7) << 24;  [[fallthrough]];
        case 7:  b += u8(i + 6) << 16;  [[fallthrough]];
        case 6:  b += u8(i + 5) << 8;   [[fallthrough]];
        case 5:  b += u8(i + 4);        [[fallthrough]];
        case 4:  a += u8(i + 3) << 24;  [[fallthrough]];
        case 3:  a += u8(i + 2) << 16;  [[fallthrough]];
        case 2:  a += u8(i + 1) << 8;   [[fallthrough]];
        case 1:  a += u8(i);            break;
        default: return c; // len == 0
        }
        c ^= b; c -= rot(b, 14);
        a ^= c; a -= rot(c, 11);
        b ^= a; b -= rot(a, 25);
        c ^= b; c -= rot(b, 16);
        a ^= c; a -= rot(c, 4);
        b ^= a; b -= rot(a, 14);
        c ^= b; c -= rot(b, 24);
        // clang-format on
        return c;
    }

    /// What a wrapper holds in its hash slot when the engine has not stored the hash there.
    static constexpr std::uint32_t WRAPPER_HASH_UNSET = 0xFFFFFFFFu;

    /**
     * @brief The name hash of a live wrapper, or 0 when it cannot be read.
     * @details The wrapper's `+0x0C` slot carries the hash when the engine filled it in. Wrappers the StringInfo
     *          registry owns can leave it at WRAPPER_HASH_UNSET, with the hash kept on the registry entry instead, so
     *          an unset slot falls back to hashing the wrapper's own name (`+0x00` char*, `+0x08` u32 length). Both
     *          routes produce the same value, so the swap map's keys match either way.
     */
    static std::uint32_t wrapper_name_hash(std::uintptr_t wrapper) noexcept
    {
        if (!DMK::memory::is_plausible_ptr(DMK::Address{wrapper}))
            return 0;
        const auto stored = DMK::memory::read<std::uint32_t>(DMK::Address{wrapper + 0x0C}).value_or(0);
        if (stored != WRAPPER_HASH_UNSET)
            return stored;
        const auto str = DMK::memory::read<std::uintptr_t>(DMK::Address{wrapper}).value_or(0);
        const auto len = DMK::memory::read<std::uint32_t>(DMK::Address{wrapper + 0x08}).value_or(0);
        if (!DMK::memory::is_plausible_ptr(DMK::Address{str}) || len == 0 || len > EXT_NAME_MAX)
            return 0;
        char name[EXT_NAME_MAX];
        if (!DMK::memory::read_into(DMK::Address{str}, std::span{reinterpret_cast<std::byte *>(name), len}).has_value())
            return 0;
        return prefab_name_hash(std::string_view{name, len});
    }

    // One swap binding. `src_name` is kept so a hit can be confirmed against the wrapper's own name - a 32-bit hash
    // over the whole prefab corpus is not collision-proof, and a wrong substitution renders the wrong mesh.
    struct SwapEntry
    {
        std::uintptr_t tgt_wrapper{0};
        std::string src_name;
    };
    static std::unordered_map<std::uint32_t, SwapEntry> s_swap_map_per_char[3];

    // Body-pointer (the natpipe hook's `a1`) -> character bucket. Learned in the natpipe hook whenever the ACTIVE
    // bucket owns a wrapper for that body (i.e. during the body's own assembly). Consulted when the engine later
    // unlinks that body while a DIFFERENT character is active, so we resolve the OUTGOING body's own bucket and unlink
    // its swap targets - instead of missing on the active bucket and orphaning them (the fake-mask-persists bug).
    // A key on the body, not on s_active_char_idx, is cross-talk-free even when characters share a source wrapper.
    // Only protagonist bodies with an active swap are ever recorded, so the map stays tiny.
    static std::mutex s_body_map_mtx;
    static std::unordered_map<std::uintptr_t, int> s_body_to_char;

    using StructCopyFn = std::int64_t(__fastcall *)(std::int64_t, std::int64_t);

    // Trampoline of the record-copy hook, and the "hook installed" flag for the apply paths. It is published before
    // the hook arms and stays published until the hook stack retires the hook, so every call that reaches the
    // detour can run the engine copy.
    //
    // The copy is a move constructor: its caller appends a record as `slot = &array[count]; copy(slot, &local);
    // ++count`, and the count rises whether the copy ran or not. A detour that skips the original therefore leaves
    // an unconstructed record behind. The caller later copies that record, reads its NULL wrapper and faults on the
    // refcount increment.
    static std::atomic<StructCopyFn> s_orig{nullptr};

    // Per-character target wrapper sets (parallel to s_swap_map_per_char). Used by the secondary-bind hook to detect
    // "is this record one of our substituted ones?" It compares the entry's wrapper-ptr at +0 against the union of all
    // three buckets.
    static std::unordered_set<std::uintptr_t> s_target_wrappers_per_char[3];

    // Validity stamp for the derived per-slot target table below: the world generation and character it was built
    // for. Zero means never built.
    //
    // The table is DERIVED state (preset -> selections -> targets), and the recurring failure was a read of it
    // while it still described a previous world: a reload dressed the new body from the last session's uncommitted
    // picks. A reset at each save-load site does not hold - there are three such branches, a pinned character takes
    // a different one than an unpinned character, and a future patch can add another.
    //
    // A stamp instead makes staleness impossible to READ. Any path that bumps the world generation is covered,
    // paths not yet found included, and a table built for one protagonist can never be served to another.
    static std::mutex s_target_table_stamp_mtx;
    static std::uint64_t s_target_table_world_gen = 0;
    static std::uint32_t s_target_table_char_idx = 0;

    // Target wrapper per slot, per character. s_swap_map_per_char is keyed by SOURCE name hash, so it names what a
    // mesh becomes, not what a SOCKET wears - and the socket is what the mesh-override hook knows. It rebuilds
    // alongside the swap map from the same plans, so the two cannot disagree.
    static std::uintptr_t s_slot_target_wrapper_per_char[3][Transmog::SLOT_COUNT]{};

    // The primary target's opposite-side mesh per slot, 0 when the item ships one side only. A paired slot's second
    // half emits the other side's descriptor, and the override must answer with THAT mesh, or both halves wear one
    // side's mesh and the engine keeps one of them.
    static std::uintptr_t s_slot_side_target_wrapper_per_char[3][Transmog::SLOT_COUNT]{};

    // Direct fakes: slots where the equipped item IS the target, so no substitution happens and nothing lands in
    // s_target_wrappers_per_char. Kept in their OWN set because apply_selections_to_swap_map rebuilds the target set
    // from swap plans alone, which wipes these on the next apply - including the clearing apply, which is exactly when
    // the sweep needs them in order to recognize them as orphans.
    static std::unordered_set<std::uintptr_t> s_direct_fakes_per_char[3];

    // Park old wrappers until the next install identifies which visuals still belong to the body.
    // The swap map mutex protects these addresses. A world reset invalidates every parked wrapper.
    static std::unordered_set<std::uintptr_t> s_pending_stale_per_char[CARRIER_CHAR_COUNT];

    // Destination tracking: every record we substituted, with its original Kliff wrapper. On deactivate, we walk this
    // vector and write the original wrapper back into the dest slot. This reverses our wrapper-substitution at the
    // engine-state level, so LT's tear_down (which walks the auth-table) finds records with ORIGINAL wrappers (the ones
    // it knows about) and can tear them down cleanly. Without this, our substitutions create scene-graph entries LT
    // cannot reach via its auth-table-driven tear-down, leading to stale renders (the helm leak being most visible).
    struct SubstRecord
    {
        /// Dest record's wrapper-ptr slot, which is `a1 + 0`.
        std::uintptr_t dest_addr{0};
        /// Source wrapper that sat at `*a2` before the substitution.
        std::uintptr_t orig_wrapper{0};
    };
    static std::mutex s_subst_log_mtx;
    static std::vector<SubstRecord> s_subst_log;
    static constexpr std::size_t MAX_SUBST_LOG = 256;

    // Natural-pipeline unlink. Called by safe_tear_down and other unmount paths with a list of asset wrappers to unlink
    // from parent+88 records. The function is content-keyed: it walks parent+88 looking for records whose wrapper
    // field == one of the wrappers in the input list.
    //
    // Why we hook here: when LT's struct-copy hook substitutes a Kliff source wrapper with a target wrapper in
    // parent+88, the engine's tear-down still looks up the original Kliff wrapper at unmount time, fails to find it,
    // and leaves the substituted record alive (visible as a ghosted helm/cloak). At natural-pipeline entry we walk the
    // unlink list and replace each Kliff src with the corresponding target so the engine's content-keyed search hits.
    // Originals are restored on the way out so the caller's refcount-release loop decrements the same wrappers it
    // incremented.
    //
    // The fourth argument is a bool flag the engine reads (SafeTearDown passes 0, one other unmount path passes 1). The
    // detour must forward it: a three-argument detour hands the trampoline whatever its own code left in r9.
    //
    // Resolved via natural_pipeline() in aob_resolver.hpp.
    using NaturalPipelineFn =
        std::int64_t(__fastcall *)(std::int64_t a1, std::uint64_t *a2, std::uint64_t *a3, std::uint8_t a4);
    static NaturalPipelineFn s_orig_natural_pipeline = nullptr;
    static std::atomic<std::uint64_t> s_natpipe_hit_count{0};
    static std::atomic<std::uint64_t> s_natpipe_subst_count{0};
    static std::atomic<std::uint64_t> s_natpipe_list_entries{0};

    // Auto-deactivate-on-preset-switch state. Once swap activates and the user applies a body-mesh preset, we record
    // those itemIds. The next apply with DIFFERENT itemIds is treated as a switch-away and triggers
    // deactivate_for_clear before its substitutions can re-bind target wrappers to the new gear.
    static std::mutex s_last_apply_mtx;
    static std::uint16_t s_last_apply_items[5] = {
        0,
        0,
        0,
        0,
        0,
    };
    static bool s_last_apply_valid = false;

    // Wrapper +0x40 slot inside the scene-graph struct.
    static constexpr std::size_t SCENE_GRAPH_WRAPPER_OFF = 0x40;
    // Slot-id u32 lives at struct+0x48 (the factory writes *a3 there).
    static constexpr std::size_t SCENE_GRAPH_SLOT_ID_OFF = 0x48;
    // Helm slot ID - the only slot that needs a scene-graph reverse-write, because helm is the only pair with a
    // suffix mismatch (`_d` -> `_c`) that routes through a separate scene-graph branch. The engine's tear-down cannot
    // reach that branch through runtime-resource-pointer equality. Other pairs preserve their suffix and unlink
    // naturally on the next apply, so a revert of their +0x40 only confuses rendering (visible as chest/cloak clipping
    // on preset-switch).
    static constexpr std::uint32_t HELM_SLOT_ID = 0xAA9A;

    static std::atomic<std::uint64_t> s_call_count{0};
    static std::atomic<std::uint64_t> s_subst_count{0};

    // Substitution write-target guard
    //
    // The record-copy chokepoint is called as `StructCopy(dest, src)` where `src` is a record the caller built on
    // its OWN STACK - verified in the player-loadout site, which does `lea rdx,[rsp+20]` immediately before the call.
    // The substitution therefore writes to a stack temporary that the engine is about to copy into a staging vector.
    // It never reaches a live container, the equip authority table, or anything that serializes into a save.
    //
    // That invariant is the entire safety argument for this feature, so it is checked rather than assumed. A `src` that
    // is NOT on the calling thread's stack means the assumption no longer holds on that path - possibly a new call
    // site introduced by a patch - and the write is refused. A lost substitution is a cosmetic regression. A write
    // into a persistent structure is not, and the two are not worth trading.
    //
    // Range comes from the current thread's TIB (StackBase at gs:[0x08], StackLimit at gs:[0x10]) so it is exact for
    // whichever engine thread happens to be assembling, with no assumptions about which thread that is.
    [[nodiscard]] static bool is_on_current_thread_stack(std::uintptr_t p) noexcept
    {
        const auto stack_base = static_cast<std::uintptr_t>(__readgsqword(0x08));
        const auto stack_limit = static_cast<std::uintptr_t>(__readgsqword(0x10));
        if (stack_limit == 0 || stack_base <= stack_limit)
            return false; // unreadable TIB - fail closed
        return p >= stack_limit && p < stack_base;
    }

    static std::atomic<std::uint64_t> s_guard_rejects{0};

    // Per-apply census of this chokepoint. Several of the gate's exits are deliberately silent in normal play: a
    // non-protagonist assembly is refused without a word, and a wrapper that is not in the swap map is the
    // overwhelmingly common case, far too frequent to log. That silence leaves one question unanswerable from the
    // log alone - when a slot renders untransmogged, did the engine never emit the part through here at all, or did
    // it emit and the gate refuse? These counters, plus the list of wrapper hashes actually seen while the window is
    // open, separate the two.
    //
    // The window is armed by notify_apply_starting and stays armed until the NEXT one, because the substitutions
    // that matter arrive on the engine's async rebuild after notify_apply_finished has already returned. So the
    // steady-state cost is paid on every call, not only during an apply, and everything on that path is bounded
    // deliberately: the counters are relaxed atomics, and both list recorders test their cap BEFORE hashing or
    // locking, so once a list is full the detour is back to plain increments.
    static std::atomic<bool> s_census_armed{false};
    // Detour entries, counted BEFORE any filter.
    static std::atomic<std::uint32_t> s_census_raw{0};
    static std::atomic<std::uint32_t> s_census_calls{0};
    static std::atomic<std::uint32_t> s_census_scope_reject{0};
    static std::atomic<std::uint32_t> s_census_hash_fail{0};
    static std::atomic<std::uint32_t> s_census_miss{0};
    static std::atomic<std::uint32_t> s_census_hit{0};
    static std::mutex s_census_mtx;
    // Cap on the emitted-wrapper list. A single body emits far fewer than this many distinct parts, so the cap is
    // only ever reached by a wrong actor scope, which is itself the answer the census is looking for.
    static constexpr std::size_t CENSUS_SEEN_CAP = 64;
    // Cap on the scope-rejected list. Sized for a crowd of NPCs assembling around the player.
    static constexpr std::size_t CENSUS_REJ_CAP = 128;
    // Deduped and capped at CENSUS_SEEN_CAP.
    static std::vector<std::uint32_t> s_census_seen;
    // Map keys that actually substituted in the window. Bounded by the swap map, which holds one key per bound slot.
    static std::vector<std::uint32_t> s_census_hit_keys;
    // Wrapper hashes that reached the detour but were scope-rejected. Deduped and capped at CENSUS_REJ_CAP.
    static std::vector<std::uint32_t> s_census_rej_seen;
    // Lock-free mirrors of "the matching list is full". Read on the detour path so a saturated list costs neither a
    // name hash nor a mutex acquisition. They are written only under s_census_mtx, alongside the push that fills
    // the list.
    static std::atomic<bool> s_census_seen_full{false};
    static std::atomic<bool> s_census_rej_full{false};
    // 1..3: the character this window is applying, 0 when unknown.
    static std::atomic<std::uint32_t> s_census_bucket{0};

    /**
     * @brief Print one census line: what the struct-copy chokepoint saw since the window was armed.
     *
     * `mapKeys` is what substitution is waiting for, `seenHashes` is what the engine actually emitted for a
     * protagonist. Non-protagonist assemblies never reach the seen list - they are refused upstream and counted in
     * scope_reject - so the list stays short and on-topic. The two together answer the only question that matters
     * when a slot renders untransmogged: an empty seen list means the engine never emitted the part at all, while a
     * seen list that misses every map key means it emitted something the map was not built for.
     */
    static void log_census(std::string_view phase)
    {
        // Name every bound slot whose substitution did NOT happen in this window. A slot that fails to substitute
        // renders the real gear, and that failure is otherwise invisible in the log - the swap is silent about a
        // wrapper it never saw, which is exactly how a visual-only regression stays hidden until someone looks at
        // the character. Reported as the source PREFAB name, so the line points straight at the slot.
        //
        // Restricted to the bucket this window actually applied. The other characters' buckets stay bound while they
        // idle offscreen, and the engine emits nothing for a body it does not assemble, so a report on them marks
        // every idle companion as failed on every apply - noise that buries the one line that means something.
        //
        // Loaded outside the lock: it is an atomic, and the report branches below need it after the lock is
        // released.
        const auto bucket = s_census_bucket.load(std::memory_order_relaxed);
        std::string keys;
        std::string seen;
        std::string missed;
        {
            // ONE scoped_lock over both, never two nested ones. The detour holds s_map_mtx and takes s_census_mtx
            // inside it to record a hit. An acquisition here in the opposite order inverts the lock order.
            // The two-mutex form locks them as a unit and cannot deadlock against that nesting.
            std::scoped_lock lk(s_map_mtx, s_census_mtx);
            for (std::size_t ci = 0; ci < 3; ++ci)
            {
                for (const auto &kv : s_swap_map_per_char[ci])
                {
                    if (bucket != ci + 1 || std::find(s_census_hit_keys.begin(), s_census_hit_keys.end(), kv.first) !=
                                                s_census_hit_keys.end())
                        continue;
                    // Flag the ones that DID reach the chokepoint and were refused for scope. That is the signature
                    // of an install arriving outside the apply window rather than not arriving at all.
                    const bool out_of_scope = std::find(s_census_rej_seen.begin(), s_census_rej_seen.end(), kv.first) !=
                                              s_census_rej_seen.end();
                    missed += std::format(
                        "{}c{}:{}{}",
                        missed.empty() ? "" : " ",
                        ci + 1,
                        kv.second.src_name,
                        out_of_scope ? "(OUT-OF-SCOPE)" : ""
                    );
                }
            }
            // The key and hash dumps are only worth their size - and their formatting cost - when something
            // failed. On a clean pass the counters alone say everything, and printing every bound key plus every
            // wrapper the body emitted, twice per apply, drowns the log.
            if (!missed.empty())
            {
                for (std::size_t ci = 0; ci < 3; ++ci)
                    for (const auto &kv : s_swap_map_per_char[ci])
                        keys += std::format("{}c{}:0x{:08X}", keys.empty() ? "" : " ", ci + 1, kv.first);
                for (const auto h : s_census_seen)
                    seen += std::format("{}0x{:08X}", seen.empty() ? "" : " ", h);
            }
        }
        const auto raw = s_census_raw.load(std::memory_order_relaxed);
        const auto calls = s_census_calls.load(std::memory_order_relaxed);
        const auto scope_reject = s_census_scope_reject.load(std::memory_order_relaxed);
        const auto hash_fail = s_census_hash_fail.load(std::memory_order_relaxed);
        const auto miss = s_census_miss.load(std::memory_order_relaxed);
        const auto hit = s_census_hit.load(std::memory_order_relaxed);
        // Debug, not warning, on every branch. The "apply" line is emitted before the engine's async rebuild has
        // run, so an incomplete substitution list is the NORMAL state there rather than a fault, and a warning fires
        // on every healthy apply. The "tail" line is the one worth reading, and even it lists slots the engine had no
        // reason to rebuild this pass.
        auto &logger = DMK::log();
        if (bucket < 1 || bucket > 3)
        {
            // No bound character means no bucket was checked. Say so rather than falling through to the clean line:
            // a diagnostic that reports success without having looked is worse than one that says nothing.
            logger.debug(
                "[prefab-swap] census({}): raw={} calls={} scopeReject={} hashFail={} miss={} hit={} | "
                "bucket=unknown, substitution not checked",
                phase,
                raw,
                calls,
                scope_reject,
                hash_fail,
                miss,
                hit
            );
            return;
        }
        if (missed.empty())
        {
            logger.debug(
                "[prefab-swap] census({}): raw={} calls={} scopeReject={} hashFail={} miss={} hit={} | all "
                "bound slots substituted",
                phase,
                raw,
                calls,
                scope_reject,
                hash_fail,
                miss,
                hit
            );
            return;
        }
        logger.debug(
            "[prefab-swap] census({}): raw={} calls={} scopeReject={} hashFail={} miss={} hit={} | "
            "NOT-SUBSTITUTED=[{}] | mapKeys=[{}] seenHashes=[{}]",
            phase,
            raw,
            calls,
            scope_reject,
            hash_fail,
            miss,
            hit,
            missed,
            keys,
            seen
        );
    }

    // Bumps a wrapper's refcount via Interlocked, gated on the same condition the engine's own retain path uses
    // (refcount field >= 0). No-op if the wrapper is the sentinel or the refcount is already negative ("static, do not
    // refcount").
    static void increment_wrapper_refcount(std::uintptr_t wrapper) noexcept
    {
        const auto vtable_sentinel = s_string_info_vtable.load(std::memory_order_acquire);
        if (wrapper == vtable_sentinel || !DMK::memory::is_plausible_ptr(DMK::Address{wrapper}))
            return;
        [&]() __declspec(noinline)
        {
            __try
            {
                auto *rc = reinterpret_cast<volatile LONG *>(wrapper + 16);
                if (*rc >= 0)
                    InterlockedIncrement(rc);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
            }
        }();
    }

    // Balances increment_wrapper_refcount: releases one reference on a wrapper we previously bumped at install. Gated
    // on refcount > 0 so we never drive a live wrapper negative (a 0/negative field means "static, do not refcount").
    // Used by deactivate_for_clear's reverse-write to undo the install-time bump when we detach an orphaned target.
    static void decrement_wrapper_refcount(std::uintptr_t wrapper) noexcept
    {
        const auto vtable_sentinel = s_string_info_vtable.load(std::memory_order_acquire);
        if (wrapper == vtable_sentinel || !DMK::memory::is_plausible_ptr(DMK::Address{wrapper}))
            return;
        [&]() __declspec(noinline)
        {
            __try
            {
                auto *rc = reinterpret_cast<volatile LONG *>(wrapper + 16);
                if (*rc > 0)
                    InterlockedDecrement(rc);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
            }
        }();
    }

    /**
     * @brief Reverse-write one substituted record when its slot still holds one of our target wrappers.
     *
     * @details Releases the install-time refcount bump, then restores the original source wrapper. A slot that was
     *          freed, reused or re-substituted fails the membership test and is skipped.
     * @return True when the record reverted.
     */
    static bool revert_one_subst(
        std::uintptr_t dest_addr,
        std::uintptr_t orig_wrapper,
        const std::unordered_set<std::uintptr_t> &our_targets
    ) noexcept
    {
        if (!DMK::memory::is_plausible_ptr(DMK::Address{dest_addr}))
            return false;
        const auto cur = DMK::memory::read<std::uintptr_t>(DMK::Address{dest_addr});
        if (!cur || !DMK::memory::is_plausible_ptr(DMK::Address{*cur}) || our_targets.find(*cur) == our_targets.end())
            return false;
        decrement_wrapper_refcount(*cur); // balance the install-time bump
        return DMK::memory::write_in_place<std::uintptr_t>(DMK::Address{dest_addr}, orig_wrapper).has_value();
    }

    namespace
    {
        using SlotIndices = std::array<int, SLOT_COUNT>;
        constexpr auto EMPTY_SELECTION = []() noexcept
        {
            SlotIndices indices{};
            indices.fill(-1);
            return indices;
        }();

        struct CatalogState
        {
            PrefabCatalog entries;
            std::array<SlotIndices, CARRIER_CHAR_COUNT> sources{};
            std::unordered_map<std::uintptr_t, std::size_t> by_wrapper;
        };

        std::mutex s_catalog_build_mtx;
        bool s_waiting_for_items{false};
        std::shared_mutex s_catalog_mtx;
        // The part-build hook checks readiness before it stamps a world. It needs no catalog lock for this gate.
        std::atomic<bool> s_sources_ready{false};
        std::shared_ptr<const CatalogState> s_catalog;
        std::array<SlotIndices, CARRIER_CHAR_COUNT> s_targets = []() noexcept
        {
            std::array<SlotIndices, CARRIER_CHAR_COUNT> rows{};
            rows.fill(EMPTY_SELECTION);
            return rows;
        }();

        std::atomic<std::uint32_t> s_active_char_idx{0};

        /**
         * @brief Visit interned prefab keys in the appearance loader.
         * @details The table at loader +0x50 stores its count at +0x04 and its array of entry pointers at +0x18.
         *          Each entry pairs the name key at +0x08 with metadata at +0x10. Only the key owns a wrapper.
         *          The name starts at key +0x18. The visitor must copy any name it retains.
         */
        template <typename Visitor>
            requires std::invocable<Visitor &, std::string_view, std::uintptr_t>
        void visit_loader_prefabs(Visitor &&visit)
        {
            constexpr std::size_t table_offset = 0x50;
            constexpr std::uint32_t max_entries = 100000;
            const auto holder = s_loader_registry_singleton.load(std::memory_order_acquire);
            if (!DMK::memory::is_plausible_ptr(DMK::Address{holder}))
                return;
            const auto loader = DMK::memory::read<std::uintptr_t>(DMK::Address{holder}).value_or(0);
            if (!DMK::memory::is_plausible_ptr(DMK::Address{loader}))
                return;
            const auto table = loader + table_offset;
            const auto count = DMK::memory::read<std::uint32_t>(DMK::Address{table + 0x04}).value_or(0);
            const auto data = DMK::memory::read<std::uintptr_t>(DMK::Address{table + 0x18}).value_or(0);
            if (count == 0 || count > max_entries || !DMK::memory::is_plausible_ptr(DMK::Address{data}))
            {
                (void)DMK::log().try_log(
                    DMK::LogLevel::Warning,
                    "[prefab-swap] Invalid loader table: count={} data={:#x}",
                    count,
                    data
                );
                return;
            }

            std::vector<std::uintptr_t> entries(count);
            const auto bulk = DMK::memory::read_into(DMK::Address{data}, std::as_writable_bytes(std::span{entries}));
            const auto sentinel = s_string_info_vtable.load(std::memory_order_acquire);
            std::array<char, LOADER_NAME_CAP> buffer;
            for (std::size_t i = 0; i < count; ++i)
            {
                const auto entry =
                    bulk ? entries[i]
                         : DMK::memory::read<std::uintptr_t>(DMK::Address{data + sizeof(std::uintptr_t) * i})
                               .value_or(0);
                if (!DMK::memory::is_plausible_ptr(DMK::Address{entry}))
                    continue;
                const auto key = DMK::memory::read<std::uintptr_t>(DMK::Address{entry + 0x08}).value_or(0);
                if (key == sentinel || !DMK::memory::is_plausible_ptr(DMK::Address{key}))
                    continue;
                const auto name = static_info::read_name(key + 0x18, buffer);
                if (!name.empty())
                    visit(name, key);
            }
        }

        // A row without a wrapper is a candidate. The loader must supply its exact key before publication.
        using CatalogRows = std::map<std::string, PrefabEntry, std::less<>>;

        void walk_string_info(CatalogRows &rows)
        {
            auto &logger = DMK::log();
            constexpr std::string_view prefix = "cd_";
            constexpr auto prefix_len = prefix.size();
            const auto reg_abs = s_string_info_registry.load(std::memory_order_acquire);
            if (!DMK::memory::is_plausible_ptr(DMK::Address{reg_abs}))
                return;
            const auto registry_ptr = DMK::memory::read<std::uintptr_t>(DMK::Address{reg_abs}).value_or(0);
            if (!DMK::memory::is_plausible_ptr(DMK::Address{registry_ptr}))
                return;

            const auto count =
                DMK::memory::read<std::uint32_t>(DMK::Address{registry_ptr + static_info::COUNT_OFFSET}).value_or(0);
            const auto array_ptr =
                DMK::memory::read<std::uint64_t>(DMK::Address{registry_ptr + static_info::ENTRY_ARRAY_OFFSET})
                    .value_or(0);
            if (count < MIN_PLAUSIBLE_COUNT || count > MAX_PLAUSIBLE_COUNT ||
                !DMK::memory::is_plausible_ptr(DMK::Address{array_ptr}))
                return;
            // StringInfo uses the empty-name sentinel on each row. A different value suggests a stale registry.
            static std::atomic<bool> s_registry_type_checked{false};
            const auto empty_name = s_string_info_vtable.load(std::memory_order_acquire);
            if (empty_name != 0 && !s_registry_type_checked.exchange(true, std::memory_order_acq_rel))
            {
                const auto first_name =
                    DMK::memory::read<std::uintptr_t>(DMK::Address{static_info::name_slot(array_ptr, 0)}).value_or(0);
                if (first_name == empty_name)
                {
                    (void)logger.log_noexcept(DMK::LogLevel::Debug, "[prefab-swap] StringInfo row sentinel matched");
                }
                else
                {
                    (void)logger.try_log(
                        DMK::LogLevel::Warning,
                        "[prefab-swap] StringInfo registry {:#x} has row name {:#x}, expected sentinel {:#x}",
                        registry_ptr,
                        first_name,
                        empty_name
                    );
                }
            }

            // A fault in one row must not hide other readable rows.
            constexpr std::size_t row_words = static_info::ENTRY_STRIDE / sizeof(std::uintptr_t);
            constexpr auto def_word = static_cast<std::size_t>(static_info::DEF_OFFSET) / sizeof(std::uintptr_t);
            static_assert(static_info::ENTRY_STRIDE % sizeof(std::uintptr_t) == 0);
            static_assert(static_info::DEF_OFFSET % sizeof(std::uintptr_t) == 0);
            std::vector<std::uintptr_t> words(static_cast<std::size_t>(count) * row_words);
            const auto bulk = DMK::memory::read_into(DMK::Address{array_ptr}, std::as_writable_bytes(std::span{words}));

            const auto walk_start = std::chrono::steady_clock::now();
            std::uint32_t scanned = 0;
            std::uint32_t index_matched = 0;
            std::uint32_t pref_matched = 0;

            // A short string can live inside the definition. Copy the header once and check each relative
            // offset before it indexes the copy. Longer strings use the same wrapper chain in game memory.
            constexpr std::size_t header_bytes = 0x80;
            std::array<std::byte, header_bytes> header;
            std::array<char, EXT_NAME_MAX> buffer;
            for (std::uint32_t i = 0; i < count; ++i)
            {
                const std::uintptr_t entry_ptr =
                    bulk ? words[static_cast<std::size_t>(i) * row_words + def_word]
                         : DMK::memory::read<std::uint64_t>(DMK::Address{static_info::def_slot(array_ptr, i)})
                               .value_or(0);
                if (!DMK::memory::is_plausible_ptr(DMK::Address{entry_ptr}))
                    continue;
                ++scanned;

                if (!DMK::memory::read_into(DMK::Address{entry_ptr}, header))
                    continue;
                std::uint32_t row_index{};
                std::memcpy(&row_index, header.data() + ENTRY_ROW_INDEX_OFF, sizeof(row_index));
                if (row_index != i)
                    continue;
                ++index_matched;

                std::uintptr_t wrapper{};
                std::memcpy(&wrapper, header.data() + WRAPPER_PTR_OFF, sizeof(wrapper));
                if (!DMK::memory::is_plausible_ptr(DMK::Address{wrapper}))
                    continue;

                std::string_view name;
                const auto offset = wrapper - entry_ptr;
                if (offset <= header.size() - sizeof(std::uintptr_t))
                {
                    std::uintptr_t address{};
                    std::memcpy(&address, header.data() + offset, sizeof(address));
                    const auto start = address - entry_ptr;
                    if (start < header.size())
                    {
                        const std::string_view tail{
                            reinterpret_cast<const char *>(header.data() + start),
                            header.size() - start
                        };
                        if (tail.size() >= prefix_len && !tail.starts_with(prefix))
                            continue;
                        if (const auto end = tail.find('\0'); end != std::string_view::npos)
                            name = tail.substr(0, end);
                    }
                }
                if (name.empty())
                {
                    const auto address = DMK::memory::read<std::uintptr_t>(DMK::Address{wrapper}).value_or(0);
                    name = static_info::read_name(address, buffer);
                }
                if (!name.starts_with(prefix))
                    continue;
                ++pref_matched;
                rows[std::string{name}].wrappers.push_back(wrapper);
            }

            const auto walk_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - walk_start)
                    .count();
            (void)logger.try_log(
                DMK::LogLevel::Debug,
                "[prefab-swap] StringInfo walk: count={} scanned={} index-pass={} prefix-pass={} prefix=\"{}\" ({}ms)",
                count,
                scanned,
                index_matched,
                pref_matched,
                prefix,
                walk_ms
            );
        }
    } // namespace

    void for_each_loader_prefab_name(const std::function<void(std::string_view)> &visit)
    {
        if (visit)
            visit_loader_prefabs([&](std::string_view name, std::uintptr_t) { visit(name); });
    }

    /**
     * @brief Accept only the base mesh and its hair or head variants.
     * @details An extra number before the index identifies another item. A prefix match alone admits that item.
     */
    [[nodiscard]] static bool is_render_variant_of(std::string_view stem, std::string_view src_stem) noexcept
    {
        if (src_stem.empty())
            return false;
        if (stem == src_stem)
            return true;
        if (stem.size() <= src_stem.size() || stem.compare(0, src_stem.size(), src_stem) != 0)
            return false;

        auto rest = std::string_view{stem}.substr(src_stem.size());
        if (rest == "_c" || rest == "_d" || rest == "_dd")
            return true;
        if (rest.rfind("_index", 0) != 0)
            return false;
        rest.remove_prefix(6);
        // At least one digit, then an optional _c / _d / _dd tail. Anything else is a different item.
        std::size_t digits = 0;
        while (digits < rest.size() && rest[digits] >= '0' && rest[digits] <= '9')
            ++digits;
        if (digits == 0)
            return false;
        rest.remove_prefix(digits);
        return rest.empty() || rest == "_c" || rest == "_d" || rest == "_dd";
    }

    /**
     * @brief The `_l` / `_r` side token of a prefab name, or empty when it has none.
     *
     * The token belongs to the SOCKET, not the item: one item's mesh is placed two ways, and the descriptor only
     * ever names one side. A binding built from the descriptor name alone therefore misses the half the engine
     * installs under the other token. The token is the tail of the name, or sits ahead of a trailing `_indexNN`
     * variant (`..._ring_0006_r_index01`). The returned view points into @p name, so a caller can replace it in
     * place.
     */
    static std::string_view side_suffix_of(std::string_view name) noexcept
    {
        if (name.size() >= 2)
        {
            const auto tail = name.substr(name.size() - 2);
            if (tail == "_l" || tail == "_r")
                return tail;
        }
        const auto index_at = name.rfind("_index");
        if (index_at == std::string_view::npos || index_at < 2)
            return {};
        auto rest = name.substr(index_at + 6);
        std::size_t digits = 0;
        while (digits < rest.size() && rest[digits] >= '0' && rest[digits] <= '9')
            ++digits;
        if (digits == 0)
            return {};
        rest.remove_prefix(digits);
        if (!(rest.empty() || rest == "_c" || rest == "_d" || rest == "_dd"))
            return {};
        const auto side = name.substr(index_at - 2, 2);
        if (side == "_l" || side == "_r")
            return side;
        return {};
    }

    /**
     * @brief @p name with its side token replaced by @p side.
     * @return The rewritten name, or empty when @p name carries no side token.
     */
    static std::string with_side_suffix(std::string_view name, std::string_view side)
    {
        const auto cur = side_suffix_of(name);
        if (cur.empty() || side.empty())
            return {};
        std::string out{name};
        out.replace(static_cast<std::size_t>(cur.data() - name.data()), cur.size(), side);
        return out;
    }

    /**
     * @brief Body-rig-stripped stem of a mesh prefab name, or "" when the name is not a body-rig prefab.
     *
     * @details A body-mesh prefab is shaped `cd_<rig>_<NN>_<stem>`, where `<rig>` is a body-rig token (phm=male,
     *          phw=female, pom=orc, pgm/pfw and the rest, all of which start with 'p') and `<NN>` is the rig-index
     *          digits. The `<stem>` (e.g. "mask_00_0271_a") identifies the item's mesh independent of which body
     *          renders it: the SAME logical item is `cd_phm_00_mask_00_0271_a` on Kliff, `cd_phw_01_mask_00_0271_a`
     *          on Damiane and `cd_pom_01_mask_00_0271_a` on Oongka. The rig-index also differs, 00 against 01. A
     *          name with no rig shape (e.g. `cd_t0000_lantern_0003`) returns "" and the caller falls back to an
     *          exact-name match.
     *
     *          Every rig sibling of a carrier registers as a swap source, so the source set covers whichever rig the
     *          wearer's REAL body emits. That tolerates a body-swap mod whose rig differs from the character's
     *          name-derived default.
     */
    static std::string_view rig_stripped_stem(std::string_view name) noexcept
    {
        constexpr std::string_view k_pfx = "cd_";
        if (name.size() <= k_pfx.size() || !name.starts_with(k_pfx))
            return {};
        const std::size_t rig_start = k_pfx.size();
        if (name[rig_start] != 'p') // body-rig tokens all start with 'p' (phm/phw/pom/pgm/pfw/...)
            return {};
        const std::size_t rig_end = name.find('_', rig_start);
        if (rig_end == std::string::npos)
            return {};
        const std::size_t idx_start = rig_end + 1;
        const std::size_t idx_end = name.find('_', idx_start);
        if (idx_end == std::string::npos || idx_end == idx_start)
            return {};
        for (std::size_t k = idx_start; k < idx_end; ++k) // rig-index must be all digits
            if (name[k] < '0' || name[k] > '9')
                return {};
        return name.substr(idx_end + 1);
    }

    namespace
    {
        [[nodiscard]] int index_of(const PrefabCatalog &catalog, std::string_view name) noexcept
        {
            const auto it = std::ranges::lower_bound(catalog, name, {}, &PrefabEntry::name);
            return it != catalog.end() && it->name == name ? static_cast<int>(it - catalog.begin()) : -1;
        }

        /**
         * @brief Resolve the carrier once per character and slot, outside the apply and overlay paths.
         * @details Prefer the first rig mesh. A prop such as a lantern can lack a rig prefix.
         *          If only another rig is resident, its stem still identifies the same carrier.
         */
        [[nodiscard]] int carrier_source_seed(const PrefabCatalog &catalog, CarrierChar character, TransmogSlot slot)
        {
            const auto *name = carrier_for(character, slot).item_name;
            if (!name || *name == '\0')
                return -1;
            const auto id = ItemNameTable::instance().id_of(name);
            if (!id)
                return -1;

            const auto meshes = variant_meshes_for_item(*id);
            if (meshes.empty())
                return -1;
            for (const auto &mesh : meshes)
            {
                const auto stem = rig_stripped_stem(mesh);
                if (stem.empty())
                    continue;
                const int exact = index_of(catalog, mesh);
                if (exact >= 0)
                    return exact;
                for (std::size_t i = 0; i < catalog.size(); ++i)
                {
                    if (rig_stripped_stem(catalog[i].name) == stem)
                        return static_cast<int>(i);
                }
                return -1;
            }
            return index_of(catalog, meshes.front());
        }
    } // namespace

    bool is_catalog_populated() noexcept
    {
        std::shared_lock lock(s_catalog_mtx);
        return s_catalog != nullptr;
    }

    std::shared_ptr<const PrefabCatalog> catalog_snapshot() noexcept
    {
        std::shared_lock lock(s_catalog_mtx);
        if (!s_catalog)
            return {};
        return {s_catalog, &s_catalog->entries};
    }

    bool has_carrier_source(TransmogSlot slot) noexcept
    {
        const auto index = static_cast<std::size_t>(slot);
        std::shared_lock lock(s_catalog_mtx);
        const auto character = s_active_char_idx.load(std::memory_order_acquire);
        return s_catalog && character != 0 && index < SLOT_COUNT && s_catalog->sources[character - 1][index] >= 0;
    }

    std::shared_ptr<const PrefabEntry> selected_prefab(TransmogSlot slot) noexcept
    {
        const auto index = static_cast<std::size_t>(slot);
        std::shared_lock lock(s_catalog_mtx);
        const auto character = s_active_char_idx.load(std::memory_order_acquire);
        if (!s_catalog || character == 0 || index >= SLOT_COUNT)
            return {};
        const auto target = s_targets[character - 1][index];
        if (target < 0)
            return {};
        return {s_catalog, &s_catalog->entries[target]};
    }

    bool select_prefab(TransmogSlot slot, std::string_view name) noexcept
    {
        const auto index = static_cast<std::size_t>(slot);
        std::scoped_lock lock(s_catalog_mtx);
        const auto character = s_active_char_idx.load(std::memory_order_acquire);
        if (!s_catalog || character == 0 || index >= SLOT_COUNT)
            return false;
        // The popup can still hold an older snapshot. A lost row must leave the current pick intact.
        const auto target = index_of(s_catalog->entries, name);
        if (target < 0)
            return false;
        s_targets[character - 1][index] = target;
        return true;
    }

    void clear_selection(TransmogSlot slot) noexcept
    {
        const auto index = static_cast<std::size_t>(slot);
        std::scoped_lock lock(s_catalog_mtx);
        const auto character = s_active_char_idx.load(std::memory_order_acquire);
        if (character != 0 && index < SLOT_COUNT)
            s_targets[character - 1][index] = -1;
    }

    void restore_selections(std::uint32_t character, const std::array<std::string_view, SLOT_COUNT> &names) noexcept
    {
        if (character == 0 || character > CARRIER_CHAR_COUNT)
            return;
        auto targets = EMPTY_SELECTION;
        {
            std::scoped_lock lock(s_catalog_mtx);
            if (s_catalog)
            {
                for (std::size_t i = 0; i < names.size(); ++i)
                {
                    if (!names[i].empty())
                        targets[i] = index_of(s_catalog->entries, names[i]);
                }
            }
            s_targets[character - 1] = targets;
        }
        for (std::size_t i = 0; i < targets.size(); ++i)
        {
            if (targets[i] >= 0)
            {
                (void)DMK::log().try_log(
                    DMK::LogLevel::Trace,
                    "[prefab-swap] preset char[{}] slot[{}] tgt={} \"{}\"",
                    character - 1,
                    i,
                    targets[i],
                    names[i]
                );
            }
        }
    }

    void set_active_char_idx(std::uint32_t idx) noexcept
    {
        s_active_char_idx.store(idx <= CARRIER_CHAR_COUNT ? idx : 0, std::memory_order_release);
    }

    void reset_per_char_state() noexcept
    {
        // Wrapper addresses expire with the world. Picks survive until the preset replaces them.
        set_active_char_idx(0);
        {
            std::scoped_lock lock(s_target_table_stamp_mtx);
            s_target_table_char_idx = 0;
        }
        std::scoped_lock lk(s_map_mtx);
        for (auto &m : s_swap_map_per_char)
            m.clear();
        for (auto &s : s_target_wrappers_per_char)
            s.clear();
        for (auto &s : s_direct_fakes_per_char)
            s.clear();
        for (auto &row : s_pending_stale_per_char)
            row.clear();
        for (auto &row : s_slot_target_wrapper_per_char)
            std::ranges::fill(row, 0);
        for (auto &row : s_slot_side_target_wrapper_per_char)
            std::ranges::fill(row, 0);
        {
            std::scoped_lock lk2(s_body_map_mtx);
            s_body_to_char.clear(); // body pointers point into the previous arena - drop the learned a1->bucket map
        }
        s_maps_retained.store(false, std::memory_order_release);
    }

    bool has_any_selection() noexcept
    {
        std::shared_lock lock(s_catalog_mtx);
        const auto character = s_active_char_idx.load(std::memory_order_acquire);
        for (std::size_t i = 0; i < SLOT_COUNT; ++i)
        {
            if (s_catalog && character != 0 && s_catalog->sources[character - 1][i] >= 0 &&
                s_targets[character - 1][i] >= 0)
                return true;

            // Item-only slots derive their target when the apply plan resolves each item.
            const auto &m = Transmog::slot_mappings()[i];
            if (m.active && m.target_item_id != 0)
                return true;
        }
        return false;
    }

    namespace
    {
        /// Match the loader's short names, which can omit the rig index and other StringInfo markers.
        [[nodiscard]] bool has_loader_tag(std::string_view name) noexcept
        {
            constexpr std::string_view tags[] = {
                "_hel_",      "_ub_",     "_cloak_",   "_hand_",      "_foot_",    "_earring_",
                "_necklace_", "_ring_",   "_lantern_", "_glasses_",   "_mask_00_", "_bag_0",
                "_rinkband_", "_phm_01_", "_phw_01_",  "_03_shield_", "_phm_04_",  "_phw_04_",
                "_phm_06_",   "_phw_06_", "_phm_13_",  "_phw_13_",    "_phm_02_",  "_phw_02_",
            };
            return std::ranges::any_of(tags, [name](std::string_view tag) noexcept { return name.contains(tag); });
        }

        void collect_equipment(CatalogRows &rows, const std::vector<ItemNameTable::Entry> &items)
        {
            for (const auto &item : items)
            {
                if (item.category == TransmogSlot::Count)
                    continue;
                for (const auto &mesh : variant_meshes_for_item(item.id, MeshFilter::EquipmentCandidates))
                {
                    if (!mesh.starts_with("cd_"))
                        rows[mesh].equipment_slots.set(static_cast<std::size_t>(item.category));
                }
            }
        }

        [[nodiscard]] std::shared_ptr<CatalogState> build_catalog(bool &waiting_for_items)
        {
            // StringInfo and the appearance loader own the target wrappers. Source matching uses the
            // prefab name hash, so it covers other pools without scanning the process for copies.
            CatalogRows rows;
            walk_string_info(rows);

            const auto items = ItemNameTable::instance().sorted_entries();
            waiting_for_items = items->empty();
            collect_equipment(rows, *items);
            visit_loader_prefabs(
                [&](std::string_view name, std::uintptr_t wrapper) -> void
                {
                    // Keep the native tag filter independent of the item table. For all other names,
                    // only a prior equipment reference can create the row that accepts this key.
                    if (name.starts_with("cd_"))
                    {
                        if (has_loader_tag(name))
                            rows[std::string{name}].wrappers.push_back(wrapper);
                    }
                    else if (auto it = rows.find(name); it != rows.end())
                    {
                        it->second.wrappers.push_back(wrapper);
                    }
                }
            );

            auto catalog = std::make_shared<CatalogState>();
            catalog->entries.reserve(rows.size());
            catalog->by_wrapper.reserve(rows.size());
            // Map order supplies the binary search order. Merge duplicate StringInfo rows and loader keys
            // before the first wrapper becomes a swap target.
            while (!rows.empty())
            {
                auto node = rows.extract(rows.begin());
                auto &entry = node.mapped();
                if (entry.wrappers.empty())
                    continue;
                entry.name = std::move(node.key());
                auto &wrappers = entry.wrappers;
                std::ranges::sort(wrappers);
                const auto duplicates = std::ranges::unique(wrappers);
                wrappers.erase(duplicates.begin(), duplicates.end());
                for (const auto wrapper : wrappers)
                    catalog->by_wrapper.try_emplace(wrapper, catalog->entries.size());
                catalog->entries.push_back(std::move(entry));
            }

            for (std::size_t i = 0; i < catalog->sources.size(); ++i)
            {
                auto &sources = catalog->sources[i];
                sources.fill(-1);
                if (waiting_for_items)
                    continue;
                for (std::size_t j = 0; j < SLOT_COUNT; ++j)
                {
                    sources[j] = carrier_source_seed(
                        catalog->entries,
                        static_cast<CarrierChar>(i),
                        static_cast<TransmogSlot>(j)
                    );
                }
            }
            return catalog;
        }

        void publish_catalog(const std::shared_ptr<const CatalogState> &next) noexcept
        {
            std::shared_ptr<const CatalogState> previous;
            {
                std::scoped_lock lock(s_catalog_mtx);
                previous = std::exchange(s_catalog, next);
                if (!previous)
                    return;
                // Sort order changes when a mod adds a name. Rebind all characters while both snapshots live.
                for (auto &row : s_targets)
                {
                    for (auto &index : row)
                    {
                        if (index >= 0)
                            index = index_of(next->entries, previous->entries[index].name);
                    }
                }
            }
        }

        enum class CatalogRefresh
        {
            WorldReady,
            ItemsReady,
        };

        void refresh_catalog(CatalogRefresh reason) noexcept
        {
            const auto start = std::chrono::steady_clock::now();
            std::shared_ptr<const CatalogState> next;
            try
            {
                std::scoped_lock lock(s_catalog_build_mtx);
                if (reason == CatalogRefresh::ItemsReady && !s_waiting_for_items)
                    return;
                bool waiting_for_items = false;
                next = build_catalog(waiting_for_items);
                if (!next->entries.empty())
                {
                    publish_catalog(next);
                    s_waiting_for_items = waiting_for_items;
                    s_sources_ready.store(!waiting_for_items, std::memory_order_release);
                }
                else
                {
                    s_waiting_for_items = true;
                }
            }
            catch (const std::exception &error)
            {
                (void)DMK::log()
                    .try_log(DMK::LogLevel::Warning, "[prefab-swap] Catalog refresh failed: {}", error.what());
                return;
            }

            auto &logger = DMK::log();
            if (next->entries.empty())
            {
                (void)logger.log_noexcept(DMK::LogLevel::Warning, "[prefab-swap] No usable prefab wrappers");
                return;
            }
            std::size_t extra_count = 0;
            for (const auto &entry : next->entries)
            {
                if (entry.equipment_slots.none())
                    continue;
                ++extra_count;
                (void)logger.try_log(DMK::LogLevel::Trace, "[prefab-swap] added equipment prefab '{}'", entry.name);
            }
            const auto elapsed = std::chrono::steady_clock::now() - start;
            (void)logger.try_log(
                DMK::LogLevel::Info,
                "[prefab-swap] Catalog populated: {} names per slot, including {} additional equipment prefabs ({}ms)",
                next->entries.size(),
                extra_count,
                std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
            );
        }
    } // namespace

    void populate_slot_catalogs() noexcept
    {
        refresh_catalog(CatalogRefresh::WorldReady);
    }

    void on_item_catalog_ready() noexcept
    {
        refresh_catalog(CatalogRefresh::ItemsReady);
    }

    /// Use the same body override as the item picker. Auto selects the character's default rig.
    static ItemNameTable::BodyKind effective_body_kind_for_char(CarrierChar cc)
    {
        const auto name = std::string(Transmog::carrier_char_name(cc));
        if (name.empty())
            return ItemNameTable::BodyKind::Generic;

        const auto body = PresetManager::instance().body_kind_of(name);
        if (body == "Male")
            return ItemNameTable::BodyKind::Male;
        if (body == "Female")
            return ItemNameTable::BodyKind::Female;
        return ItemNameTable::body_kind_for_character(name);
    }

    std::size_t apply_selections_to_swap_map() noexcept
    try
    {
        auto &logger = DMK::log();

        // Only replace the character under assembly. Other bodies still need their installed wrappers for teardown.
        constexpr auto slot_n = SLOT_COUNT;
        struct SlotPlan
        {
            /// Primary source name for the log, which is the resolved rig.
            std::string src_name;
            /// ALL rig siblings registered as sources, for body-swap robustness.
            std::vector<std::string> src_names;
            std::string tgt_name;
            std::uintptr_t tgt_wrapper{0};
            // Opposite socket of a paired slot. Its own target wrapper, because a `_r` source must reach the target's
            // `_r` mesh. The `_l` target in its place puts the wrong side's geometry in the socket.
            std::string side_tgt_name;
            std::uintptr_t side_tgt_wrapper{0};
        };
        std::array<SlotPlan, slot_n> plans;

        // A character can share a carrier with another actor. The map and the selections must have one owner.
        const auto active_idx = s_active_char_idx.load(std::memory_order_acquire);
        if (active_idx == 0 || active_idx > CARRIER_CHAR_COUNT)
            return 0;
        {
            auto &pm = PresetManager::instance();
            const auto editing_idx = CDCore::character_idx_from_name(pm.editing_character());
            if (editing_idx != 0 && editing_idx != active_idx)
            {
                (void)logger.try_log(
                    DMK::LogLevel::Warning,
                    "[prefab-swap] Refused map for char[{}]: editing='{}' (char[{}]) controlled='{}' pinned={}",
                    active_idx,
                    pm.editing_character(),
                    editing_idx,
                    pm.active_character(),
                    pm.editing_pinned() ? 1 : 0
                );
                return 0;
            }
            (void)logger.try_log(
                DMK::LogLevel::Debug,
                "[prefab-swap] swap-map build: bucket char[{}] editing='{}' controlled='{}' pinned={}",
                active_idx,
                pm.editing_character(),
                pm.active_character(),
                pm.editing_pinned() ? 1 : 0
            );
        }

        // The global item mappings can lag the character switch. Keep the prior map until the preset catches up.
        const auto mappings_owner = Transmog::slot_mappings_owner().load(std::memory_order_acquire);
        if (mappings_owner != 0 && mappings_owner != active_idx)
        {
            (void)logger.try_log(
                DMK::LogLevel::Warning,
                "[prefab-swap] Refused map for char[{}]: slot mappings belong to char[{}]",
                active_idx,
                mappings_owner
            );
            return 0;
        }

        const auto ci = static_cast<std::size_t>(active_idx - 1);
        const auto cc = static_cast<Transmog::CarrierChar>(ci);

        std::shared_ptr<const CatalogState> catalog;
        SlotIndices targets;
        {
            std::shared_lock lock(s_catalog_mtx);
            if (!s_catalog || active_idx != s_active_char_idx.load(std::memory_order_acquire))
                return 0;
            catalog = s_catalog;
            targets = s_targets[ci];
        }

        const auto &cat = catalog->entries;
        if (Transmog::flag_enabled().load(std::memory_order_relaxed))
        {
            for (std::size_t i = 0; i < slot_n; ++i)
            {
                auto tgt_idx = targets[i];
                const bool from_pick_row = (tgt_idx >= 0);

                // Explicit picks take precedence over the item and its body variants.
                if (tgt_idx < 0)
                {
                    // An inactive slot retains its item ID for the picker. It must not reinstall that item.
                    const auto &mapping = Transmog::slot_mappings()[i];
                    const auto target_item_id = mapping.active ? mapping.target_item_id : std::uint16_t{0};
                    if (target_item_id != 0)
                    {
                        // An NPC item can list its own rig before the mesh for the selected body.
                        const auto body_kind = effective_body_kind_for_char(cc);
                        const std::string_view rig_prefix = (body_kind == ItemNameTable::BodyKind::Female)
                                                                ? std::string_view{"cd_phw_"}
                                                                : std::string_view{"cd_phm_"};

                        const auto variants = variant_meshes_for_item(target_item_id, MeshFilter::EquipmentCandidates);
                        // Preserve descriptor order within each priority. A custom mesh only fills a gap.
                        int fallback = -1;
                        for (const auto &mesh : variants)
                        {
                            const int candidate = index_of(cat, mesh);
                            if (candidate < 0)
                                continue;
                            if (mesh.starts_with(rig_prefix))
                            {
                                tgt_idx = candidate;
                                break;
                            }
                            if (mesh.starts_with("cd_"))
                            {
                                if (tgt_idx < 0)
                                    tgt_idx = candidate;
                            }
                            else if (fallback < 0)
                            {
                                fallback = candidate;
                            }
                        }
                        if (tgt_idx < 0)
                            tgt_idx = fallback;
                        if (tgt_idx < 0)
                        {
                            std::string tried;
                            for (const auto &mesh : variants)
                            {
                                if (mesh.empty())
                                    continue;
                                if (!tried.empty())
                                    tried += ", ";
                                tried += mesh;
                            }
                            (void)logger.try_log(
                                DMK::LogLevel::Warning,
                                "[prefab-swap]   char[{}] slot[{}] target NOT derived from item {:#06x} - "
                                "variant meshes [{}] absent from catalog ({} names). The "
                                "carrier stays visible",
                                ci,
                                i,
                                target_item_id,
                                tried.empty() ? "<none>" : tried,
                                cat.size()
                            );
                        }
                    }
                }

                if (tgt_idx < 0 || tgt_idx >= static_cast<int>(cat.size()))
                    continue;

                const auto source_index = catalog->sources[ci][i];
                if (source_index < 0 || static_cast<std::size_t>(source_index) >= cat.size())
                    continue;
                const auto resolved_src_idx = static_cast<std::size_t>(source_index);

                plans[i].src_name = cat[resolved_src_idx].name;
                plans[i].tgt_name = cat[tgt_idx].name;
                plans[i].tgt_wrapper = cat[tgt_idx].wrappers.front();

                // Resolve the target's opposite side, for slots whose prefabs are socket-suffixed. Only the TARGET
                // needs looking up - the counterpart SOURCE costs nothing, since the map is keyed by name hash and
                // the counterpart name is a string edit away.
                if (const auto tgt_side = side_suffix_of(plans[i].tgt_name); !tgt_side.empty())
                {
                    plans[i].side_tgt_name = with_side_suffix(plans[i].tgt_name, (tgt_side == "_l") ? "_r" : "_l");
                    if (!plans[i].side_tgt_name.empty())
                    {
                        const int opposite = index_of(cat, plans[i].side_tgt_name);
                        if (opposite >= 0)
                            plans[i].side_tgt_wrapper = cat[opposite].wrappers.front();
                    }
                }

                // A body override can select a different rig for the same carrier. Props have no rig stem.
                const auto src_stem = rig_stripped_stem(cat[resolved_src_idx].name);
                for (std::size_t k = 0; k < cat.size(); ++k)
                {
                    const bool is_sibling = src_stem.empty()
                                                ? (k == resolved_src_idx)
                                                : is_render_variant_of(rig_stripped_stem(cat[k].name), src_stem);
                    if (!is_sibling)
                        continue;
                    plans[i].src_names.push_back(cat[k].name);
                    (void)logger.try_log(
                        DMK::LogLevel::Trace,
                        "[prefab-swap]   char[{}] slot[{}] src-sibling \"{}\"{}",
                        ci,
                        i,
                        cat[k].name,
                        (k == resolved_src_idx) ? " (primary rig)" : ""
                    );
                }
                (void)logger.try_log(
                    DMK::LogLevel::Trace,
                    "[prefab-swap]   char[{}] slot[{}] src-register primary=\"{}\" stem=\"{}\" "
                    "rigSiblings={} tgt=\"{}\" (0x{:X}) via={}",
                    ci,
                    i,
                    cat[resolved_src_idx].name,
                    src_stem,
                    plans[i].src_names.size(),
                    cat[tgt_idx].name,
                    plans[i].tgt_wrapper,
                    from_pick_row ? "pick-row" : "item-derived"
                );
            }
        }

        // Build the entire replacement before the commit. A failed allocation must leave both the
        // substitution map and its cleanup ledger intact. Hooks only observe the old or the new pair.
        std::unordered_map<std::uint32_t, SwapEntry> swaps;
        std::unordered_set<std::uintptr_t> wrappers;
        std::array<std::uintptr_t, SLOT_COUNT> primary{};
        std::array<std::uintptr_t, SLOT_COUNT> opposite{};
        std::size_t resolved = 0;
        for (std::size_t i = 0; i < slot_n; ++i)
        {
            const auto &plan = plans[i];
            if (plan.tgt_wrapper == 0)
                continue;
            // All instances of one carrier share the hash, even across wrapper pools.
            const auto tgt_hash = prefab_name_hash(plan.tgt_name);
            for (const auto &source_name : plan.src_names)
            {
                const auto h = prefab_name_hash(source_name);
                if (h == tgt_hash)
                    continue; // never redirect the target onto itself
                swaps.insert_or_assign(h, SwapEntry{.tgt_wrapper = plan.tgt_wrapper, .src_name = source_name});
            }
            wrappers.insert(plan.tgt_wrapper);
            primary[i] = plan.tgt_wrapper;
            opposite[i] = plan.side_tgt_wrapper;
            ++resolved;
            (void)logger.try_log(
                DMK::LogLevel::Debug,
                "[prefab-swap]   char[{}] slot[{}] RESOLVED \"{}\" ({} src name(s)) -> \"{}\" (0x{:X})",
                ci,
                i,
                plan.src_name,
                plan.src_names.size(),
                plan.tgt_name,
                plan.tgt_wrapper
            );

            // Opposite socket. Every source name that carries a side suffix also registers its counterpart,
            // pointed at the target's counterpart mesh. This is what a paired slot was missing: the descriptor
            // names one side, the engine may install the other, and only the named side was ever bound.
            if (plan.side_tgt_wrapper != 0)
            {
                std::size_t side_bound = 0;
                for (const auto &source_name : plan.src_names)
                {
                    const auto ss = side_suffix_of(source_name);
                    if (ss.empty())
                        continue;
                    auto counterpart = with_side_suffix(source_name, (ss == "_l") ? "_r" : "_l");
                    if (counterpart.empty())
                        continue;
                    const auto h = prefab_name_hash(counterpart);
                    if (h == prefab_name_hash(plan.side_tgt_name))
                        continue; // never redirect the target onto itself
                    swaps.insert_or_assign(h, SwapEntry{.tgt_wrapper = plan.side_tgt_wrapper, .src_name = counterpart});
                    ++side_bound;
                }
                wrappers.insert(plan.side_tgt_wrapper);
                (void)logger.try_log(
                    DMK::LogLevel::Debug,
                    "[prefab-swap]   char[{}] slot[{}] side-bound -> \"{}\" (0x{:X}, {} counterpart name(s))",
                    ci,
                    i,
                    plan.side_tgt_name,
                    plan.side_tgt_wrapper,
                    side_bound
                );
            }
            else if (!plan.side_tgt_name.empty())
            {
                // Not every item ships both sides. When the counterpart mesh does not exist there is nothing to
                // render on that socket, and the carrier's own mesh stays - say so rather than failing silently.
                (void)logger.try_log(
                    DMK::LogLevel::Warning,
                    "[prefab-swap]   char[{}] slot[{}] side unbound: no wrapper for \"{}\" - that "
                    "socket keeps the carrier's mesh",
                    ci,
                    i,
                    plan.side_tgt_name
                );
            }
        }
        {
            // A worker can publish another catalog or restore a preset while the plan resolves.
            // A stale plan must never replace the newer generation's wrapper addresses.
            std::scoped_lock map_lock(s_map_mtx);
            std::shared_lock catalog_lock(s_catalog_mtx);
            if (active_idx != s_active_char_idx.load(std::memory_order_acquire) || catalog != s_catalog ||
                targets != s_targets[ci] || mappings_owner != slot_mappings_owner().load(std::memory_order_acquire))
                return 0;
            s_swap_map_per_char[ci].swap(swaps);
            s_target_wrappers_per_char[ci].swap(wrappers);
            std::ranges::copy(primary, s_slot_target_wrapper_per_char[ci]);
            std::ranges::copy(opposite, s_slot_side_target_wrapper_per_char[ci]);
            if (resolved > 0)
                s_maps_retained.store(true, std::memory_order_release);
        }
        return resolved;
    }
    catch (const std::exception &error)
    {
        (void)DMK::log().try_log(DMK::LogLevel::Warning, "[prefab-swap] Cannot build swaps: {}", error.what());
        return 0;
    }

    // Arm the swap for a single-slot install. The header explains why this cannot route through
    // reactivate_with_selections. That path drains the substitution ledger for every slot, and a single-slot apply
    // re-installs only its own slot.
    //
    // apply_selections_to_swap_map is a pure recompute. It resolves the selected names to their live wrapper pointers
    // and rebuilds the per-character buckets. It reads no record and reverts nothing, so a slot that already holds a
    // live substitution keeps it.
    //
    // The rebuild is also what keeps this correct across a character switch. A retained map holds the previous
    // character's wrapper pointers, and a bind against those installs that character's mesh.
    std::size_t ensure_armed_for_slot_apply() noexcept
    {
        if (s_orig.load(std::memory_order_acquire) == nullptr)
            return 0; // hook not installed
        if (!has_any_selection())
            return 0; // nothing selected - leave the current state alone
        const auto resolved = apply_selections_to_swap_map();
        if (resolved == 0)
        {
            DMK::log().debug("[prefab-swap] slot-apply arm: no selections resolved - leaving swap state unchanged");
            return 0;
        }
        if (!s_active.exchange(true, std::memory_order_acq_rel))
            DMK::log().debug("[prefab-swap] slot-apply arm: ACTIVATED ({} slot(s) bound)", resolved);
        return resolved;
    }

    // Reactivate using the current per-slot dropdown selections. This is the auto-apply path triggered when the
    // slot-row body combos change in the overlay. It runs a deactivate-then-activate cycle, so the new selection
    // becomes visible without a hotkey press.
    std::size_t reactivate_with_selections() noexcept
    {
        auto &logger = DMK::log();
        if (s_orig.load(std::memory_order_acquire) == nullptr)
            return 0; // hook not installed - nothing to do
        if (s_active.load(std::memory_order_acquire))
        {
            // Cleanly tear down the prior substitution (scene-graph +0x40 reverts plus the staging-record
            // reverse-write) so the new map does not double-bind the previous targets.
            deactivate_for_clear();
        }
        if (!has_any_selection())
        {
            // Nothing left to bind - stay deactivated.
            return 0;
        }
        const auto resolved = apply_selections_to_swap_map();
        if (resolved == 0)
        {
            logger.warning("[prefab-swap] reactivate_with_selections: no slot selections resolved - staying INACTIVE");
            return 0;
        }
        s_active.store(true, std::memory_order_release);
        s_call_count.store(0, std::memory_order_relaxed);
        s_subst_count.store(0, std::memory_order_relaxed);
        {
            std::scoped_lock lk(s_last_apply_mtx);
            s_last_apply_valid = false;
            std::memset(s_last_apply_items, 0, sizeof(s_last_apply_items));
        }
        logger.info("[prefab-swap] reactivated via UI selections ({} slot(s) bound)", resolved);
        return resolved;
    }

    // Hook callback

    // Per-actor scoping for the substitution hooks
    //
    // `on_struct_copy` receives a staging-vector slot as its first argument, not a body, so it cannot tell which
    // actor it assembles for. A dispatch on `s_active_char_idx` instead is only sound while LT drives every apply and
    // therefore knows the answer. The engine assembles several bodies concurrently (player plus companions plus
    // wildlife), so that assumption does not hold on the natural path.
    //
    // The assembly node DOES identify itself: `+0x18` is a StringInfo wrapper holding the appearance asset path, e.g.
    // `character/appearance/1_pc/1_phm/cd_phm_macduff/...` for a protagonist or `character/appearance/2_mon/...` for
    // wildlife. CDCore already maps such a path to a protagonist index, so the scope is derived, not learned - correct
    // from the first call, with no cold-start window and no per-node cache to keep coherent.
    //
    // Zero means "not a protagonist, or unreadable"; consumers fall back to the previous behavior in that case, so a
    // failed resolve degrades to exactly what LT did before rather than dropping the substitution.
    static thread_local std::uint32_t t_scopeCharIdx = 0;

    static constexpr std::ptrdiff_t NODE_APPEARANCE_PATH_OFF = 0x18;

    /// Resolve an assembly node's appearance path to a protagonist index (1..3), or 0 when it is not a protagonist.
    [[nodiscard]] static std::uint32_t scope_char_for_node(std::int64_t node) noexcept
    {
        if (!DMK::memory::is_plausible_ptr(DMK::Address{static_cast<std::uintptr_t>(node)}))
            return 0;
        const auto wrapper =
            DMK::memory::read<std::uint64_t>(DMK::Address{static_cast<std::uintptr_t>(node) + NODE_APPEARANCE_PATH_OFF})
                .value_or(0);
        if (!DMK::memory::is_plausible_ptr(DMK::Address{wrapper}))
            return 0;
        const auto str_ptr =
            DMK::memory::read<std::uint64_t>(DMK::Address{static_cast<std::uintptr_t>(wrapper)}).value_or(0);
        const auto len =
            DMK::memory::read<std::uint32_t>(DMK::Address{static_cast<std::uintptr_t>(wrapper) + 8}).value_or(0);
        if (!DMK::memory::is_plausible_ptr(DMK::Address{str_ptr}) || len == 0 || len >= 512)
            return 0;

        char buf[512];
        if (!DMK::memory::read_into(
                 DMK::Address{static_cast<std::uintptr_t>(str_ptr)},
                 std::span{reinterpret_cast<std::byte *>(buf), len}
            )
                 .has_value())
            return 0;
        return CDCore::classify_appearance_by_path(std::string_view{buf, len});
    }

    using PartListMergeFn = std::int64_t(__fastcall *)(std::int64_t, std::int64_t, std::int64_t);
    static PartListMergeFn s_orig_part_list_merge = nullptr;

    // Publishes the actor scope for the duration of the assembly call. The previous value is saved and restored rather
    // than cleared, because this function can nest (an actor whose assembly triggers another) and a blind clear
    // strands the outer scope at zero for the rest of its own run.
    // Appearance claim-list observation
    //
    // The claim list (`node+0x58` data / `node+0x60` count) is the layer ABOVE realized components. A claim added
    // or removed makes the engine build or drop the part itself, so that is where a fast removal and the empty-slot
    // add case have to happen. The claim add/remove pair lives on the stash node at `a1+0x58`.
    //
    // This logs the protagonist's node address and claim-list shape because the node is otherwise unobtainable from
    // outside the hook. It names a concrete live object to watch for claim-list writes, which is how the engine's own
    // claim mutators get located - without guessing at byte signatures.
    //
    // Kept out of on_part_list_merge's body on purpose: that function uses __try/__finally, and MSVC rejects __try in
    // any function that also needs object unwinding (C2712), which std::string and std::format both require.
    static std::mutex s_claim_log_mtx;
    static std::unordered_set<std::string> s_claim_logged;

    // Observed assembly nodes per protagonist (index 0..2), guarded by s_body_node_mtx.
    //
    // An actor owns SEVERAL of these nodes, each holding a different slice of the attached-record vector - one for
    // the head, others for body parts. With only the most recent one kept, the sweep runs against whichever node
    // assembled last, so a removal hits the wrong node and a mask never clears. Every node has to be swept.
    static std::mutex s_body_node_mtx;
    static std::unordered_set<std::uintptr_t> s_body_nodes_per_char[3];

    /**
     * @brief Attached-record enumeration cap for the sweep's diagnostics. Past this the `have` list is truncated,
     * which is what makes a miss unprovable rather than merely uneventful.
     */
    static constexpr std::uint32_t SWEEP_ENUMERATION_CAP = 64;

    static void log_claim_shape(std::int64_t node, std::uint32_t char_idx) noexcept
    {
        if (char_idx < 1 || char_idx > 3 ||
            !DMK::memory::is_plausible_ptr(DMK::Address{static_cast<std::uintptr_t>(node)}))
            return;
        {
            std::scoped_lock lk(s_body_node_mtx);
            auto &set = s_body_nodes_per_char[char_idx - 1];
            if (set.size() < 32) // bounded: an actor has a handful of nodes, so a runaway set means a wrong key
                set.insert(static_cast<std::uintptr_t>(node));
        }
        const auto claim_data =
            DMK::memory::read<std::uint64_t>(DMK::Address{static_cast<std::uintptr_t>(node) + 0x58}).value_or(0);
        const auto claim_count =
            DMK::memory::read<std::uint32_t>(DMK::Address{static_cast<std::uintptr_t>(node) + 0x60}).value_or(0);
        const auto ready_count =
            DMK::memory::read<std::uint32_t>(DMK::Address{static_cast<std::uintptr_t>(node) + 0x48}).value_or(0);

        auto key = std::format("{:X}|{}|{}", static_cast<std::uintptr_t>(node), claim_count, ready_count);
        {
            std::scoped_lock lk(s_claim_log_mtx);
            if (!s_claim_logged.insert(std::move(key)).second)
                return;
        }
        DMK::log().debug(
            "[body] char={} node=0x{:X} attached(count={} data=0x{:X}) countFieldAddr=0x{:X} readyCount={}",
            char_idx,
            static_cast<std::uintptr_t>(node),
            claim_count,
            static_cast<std::uintptr_t>(claim_data),
            static_cast<std::uintptr_t>(node) + 0x60,
            ready_count
        );
    }

    namespace
    {
        /// The reverse index shares the lifetime of the wrappers it names.
        [[nodiscard]] std::shared_ptr<const PrefabEntry> prefab_for_wrapper(std::uintptr_t wrapper) noexcept
        {
            std::shared_lock lock(s_catalog_mtx);
            if (!s_catalog)
                return {};
            const auto it = s_catalog->by_wrapper.find(wrapper);
            if (it == s_catalog->by_wrapper.end())
                return {};
            return {s_catalog, &s_catalog->entries[it->second]};
        }
    } // namespace

    // Appearance "remove claims of prefab" observation
    //
    // This is the claim-layer removal primitive. It drops a claim instead of a full tear-down of a realized
    // component, so it needs neither `SafeTearDown` nor a scene-graph walk. If it does what it appears to, it is the
    // stale-mesh cleanup LT wants: an apply installs first and drops the stale claim after, in place of a serial
    // tear-down up front.
    //
    // OBSERVATIONAL ONLY. Two things are unknown and both must come from the engine rather than from a guess:
    //   - `a3` / `a4` have no established meaning, so LT cannot construct a call yet. Logging the engine's own values
    //     is how we learn them.
    //   - Whether a dropped claim removes the ALREADY-REALIZED mesh, or only affects the next rebuild. The
    //     before/after claim counts plus the visual answer that.
    //
    // Signature: f(a1 = appearance node, a2 = __int64* -> name wrapper, a3, a4).
    using UnlinkByWrapperFn = std::int64_t(__fastcall *)(std::int64_t, std::int64_t, std::int64_t, std::int64_t);
    static UnlinkByWrapperFn s_orig_unlink_by_wrapper = nullptr;

    /**
     * @brief Resolve `*a2` to a prefab name for the log. Claims are matched on the wrapper reachable at `owner+0x40`,
     * so a plain catalog lookup can miss. An empty result reports as the raw pointer rather than hidden.
     */
    static std::string remove_claims_name(std::int64_t a2) noexcept
    {
        if (!DMK::memory::is_plausible_ptr(DMK::Address{static_cast<std::uintptr_t>(a2)}))
            return {};
        const auto wrapper =
            DMK::memory::read<std::uint64_t>(DMK::Address{static_cast<std::uintptr_t>(a2)}).value_or(0);
        if (!DMK::memory::is_plausible_ptr(DMK::Address{wrapper}))
            return {};
        const auto prefab = prefab_for_wrapper(wrapper);
        return prefab ? prefab->name : std::format("0x{:X}", wrapper);
    }

    // Synthesized NaturalPipeline detach
    //
    // `UnlinkByWrapper` removes an entry from the body's attached-record vector, but the realized component keeps
    // rendering - measured: 10 records identified, 10 unlinked, mesh still on screen. Record bookkeeping and
    // scene-graph detach are separate jobs.
    //
    // `SafeTearDown` performs the actual detach by building a `(wrapper, flag)` list at 16-byte stride and calling
    // NaturalPipeline with it. Its expensive half is `ExpandToMeshes`, which resolves WHICH wrappers to remove from
    // the inventory-equipped item - and LT already knows which: the wrappers it installed.
    //
    // So: build the list ourselves and call NaturalPipeline directly. Same detach, none of the lookup.
    //
    // Called through the TRAMPOLINE so the synthetic call bypasses LT's own natpipe hook. The hook otherwise treats
    // LT's own list as an engine unlink and substitutes into it.
    struct NatpipeContainer
    {
        void *data{nullptr};
        std::uint32_t count{0};
        std::uint32_t cap{0};
    };

    // 16-byte stride. The pipeline reads only the wrapper at +0. The second qword is engine-internal refcount
    // metadata and is safe to leave zero for a synthetic list we own.
    struct NatpipeEntry16
    {
        std::uintptr_t wrapper{0};
        std::uintptr_t meta{0};
    };

    /**
     * @brief SEH-guarded call into the NaturalPipeline trampoline. Isolated because MSVC forbids __try in a function
     * that also needs object unwinding (C2712). Returns -1 on fault.
     */
    static std::int64_t
    call_natpipe_outer_seh(std::uintptr_t parent, NatpipeContainer *a2, NatpipeContainer *a3) noexcept
    {
        if (!s_orig_natural_pipeline || !DMK::memory::is_plausible_ptr(DMK::Address{parent}) || !a2 || !a3)
            return -1;
        __try
        {
            // The flag is the one SafeTearDown's own call passes, the path this synthesized detach stands in for.
            return s_orig_natural_pipeline(
                static_cast<std::int64_t>(parent),
                reinterpret_cast<std::uint64_t *>(a2),
                reinterpret_cast<std::uint64_t *>(a3),
                0
            );
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return -1;
        }
    }

    /**
     * @brief Drop claim entries whose owner went null, and fix the count.
     *
     * The synthesized NaturalPipeline detach clears an entry's owner at `entry+0x08` but leaves `node+0x60`
     * counting it, so the vector keeps a hole. The engine walks it unguarded -
     * `*(QWORD*)(*(QWORD*)(entry+8) + 40)` - and takes an access violation on the null owner.
     *
     * The engine's own erase does what this does: shift the tail down and decrement. No release is needed here,
     * because the entries being dropped already have a null owner.
     *
     * Layout: data `node+0x58`, count `node+0x60`, 16-byte stride, `entry+0x00` dword key, `entry+0x08` owner.
     */
    static std::size_t compact_claim_vector(std::uintptr_t node) noexcept
    {
        if (!DMK::memory::is_plausible_ptr(DMK::Address{node}))
            return 0;
        const auto data = DMK::memory::read<std::uint64_t>(DMK::Address{node + 0x58}).value_or(0);
        const auto count = DMK::memory::read<std::uint32_t>(DMK::Address{node + 0x60}).value_or(0);
        if (!DMK::memory::is_plausible_ptr(DMK::Address{data}) || count == 0 || count > 256)
            return 0;

        std::uint32_t write = 0;
        std::size_t dropped = 0;
        for (std::uint32_t read = 0; read < count; ++read)
        {
            const auto src = static_cast<std::uintptr_t>(data) + static_cast<std::size_t>(read) * 16;
            const auto owner = DMK::memory::read<std::uint64_t>(DMK::Address{src + 8});
            if (!owner)
                return 0; // the vector faulted mid-walk - leave the count alone
            if (*owner == 0)
            {
                ++dropped;
                continue;
            }
            if (write != read)
            {
                const auto dst = static_cast<std::uintptr_t>(data) + static_cast<std::size_t>(write) * 16;
                const auto key = DMK::memory::read<std::uint32_t>(DMK::Address{src});
                if (!key)
                    return 0;
                if (!DMK::memory::write_in_place<std::uint32_t>(DMK::Address{dst}, *key))
                    return 0;
                if (!DMK::memory::write_in_place<std::uint64_t>(DMK::Address{dst + 8}, *owner))
                    return 0;
            }
            ++write;
        }
        if (dropped != 0 && !DMK::memory::write_in_place<std::uint32_t>(DMK::Address{node + 0x60}, write))
            return 0;
        return dropped;
    }

    /**
     * @brief SEH-guarded single-wrapper unlink. It sits in its own function because MSVC forbids __try in any
     * function that also needs C++ object unwinding (C2712).
     *
     * `a2` is a pointer TO a variable holding the wrapper - the engine dereferences it twice (`**a2`). `a3`/`a4` are
     * optional out-vectors and are safe to pass 0.
     *
     * Returns the engine's unlink count, or -1 on fault.
     */
    static std::int64_t call_unlink_by_wrapper_seh(std::uintptr_t parent, std::uintptr_t *wrapper_var) noexcept
    {
        if (!s_orig_unlink_by_wrapper || !DMK::memory::is_plausible_ptr(DMK::Address{parent}) || !wrapper_var ||
            !DMK::memory::is_plausible_ptr(DMK::Address{*wrapper_var}))
            return -1;
        __try
        {
            // Call the TRAMPOLINE, not the hooked address: this is LT's own call, and a route through our own
            // observation hook logs it as if the engine made it.
            return s_orig_unlink_by_wrapper(
                static_cast<std::int64_t>(parent),
                reinterpret_cast<std::int64_t>(wrapper_var),
                0,
                0
            );
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return -1;
        }
    }

    static std::int64_t __fastcall on_remove_claims(std::int64_t a1, std::int64_t a2, std::int64_t a3, std::int64_t a4)
    {
        const auto trampoline = s_orig_unlink_by_wrapper;
        if (!trampoline)
            return 0;

        const auto before =
            DMK::memory::read<std::uint32_t>(DMK::Address{static_cast<std::uintptr_t>(a1) + 0x60}).value_or(0);
        auto name = remove_claims_name(a2);

        // Snapshot what a4 points at. a4 is always a stack address that differs per call, which leaves two readings:
        // an OUT-PARAM the callee writes, or a caller-owned context it only reads. Those need different handling if
        // LT ever constructs this call, because a bogus pointer for the first corrupts the caller's frame.
        // Comparing before/after settles it without any guesswork.
        std::uint64_t a4_before[4]{};
        std::uint64_t a4_after[4]{};
        const bool a4_readable = DMK::memory::is_plausible_ptr(DMK::Address{static_cast<std::uintptr_t>(a4)}) &&
                                 DMK::memory::read_into(
                                     DMK::Address{static_cast<std::uintptr_t>(a4)},
                                     std::span{reinterpret_cast<std::byte *>(a4_before), sizeof(a4_before)}
                                 )
                                     .has_value();

        const auto result = trampoline(a1, a2, a3, a4);

        const auto after =
            DMK::memory::read<std::uint32_t>(DMK::Address{static_cast<std::uintptr_t>(a1) + 0x60}).value_or(0);
        const bool a4_readable_after =
            a4_readable && DMK::memory::read_into(
                               DMK::Address{static_cast<std::uintptr_t>(a4)},
                               std::span{reinterpret_cast<std::byte *>(a4_after), sizeof(a4_after)}
                           )
                               .has_value();
        const bool a4_written = a4_readable_after && std::memcmp(a4_before, a4_after, sizeof(a4_before)) != 0;

        // Report only calls where something actually HAPPENED: a claim was erased, or the engine wrote through a4.
        //
        // This hook fires for every claim erase in the process, not just LT's. The two questions it was built to
        // answer are answered - a4 is an out-param (it is written on a minority of calls), and the argument shapes
        // the engine passes are known, with the conclusion recorded at the canonical-wrapper comment in the sweep
        // below. What is left is the running signal: which erases succeed. Logging the no-ops as well produced 1514
        // of 1533 lines saying "nothing was removed from something I could not even name" - 41% of the whole log,
        // three quarters of which resolved no prefab name at all.
        if (result == 0 && !a4_written)
            return result;

        // Report each distinct (name, delta, a3, a4) shape once. a3/a4 are in the key because a repeat with different
        // args is new information, not noise.
        auto key = std::format("{}|{}->{}|{:X}|{}", name, before, after, static_cast<std::uintptr_t>(a3), a4_written);
        bool fresh = false;
        {
            std::scoped_lock lk(s_claim_log_mtx);
            fresh = s_claim_logged.insert("RC|" + key).second;
        }
        if (fresh)
        {
            DMK::log().debug(
                "[claim-remove] node=0x{:X} prefab=\"{}\" claims {}->{} ret=0x{:X} a3=0x{:X} a4=0x{:X} "
                "a4Written={} a4[0..3] before=[{:X} {:X} {:X} {:X}] after=[{:X} {:X} {:X} {:X}]",
                static_cast<std::uintptr_t>(a1),
                name,
                before,
                after,
                static_cast<std::uintptr_t>(result),
                static_cast<std::uintptr_t>(a3),
                static_cast<std::uintptr_t>(a4),
                a4_written ? 1 : 0,
                a4_before[0],
                a4_before[1],
                a4_before[2],
                a4_before[3],
                a4_after[0],
                a4_after[1],
                a4_after[2],
                a4_after[3]
            );
        }
        return result;
    }

    // Defined below. The claim and substitution diagnostics both name wrappers.
    static std::string wrapper_inline_name(std::uintptr_t wrapper) noexcept;

    static std::int64_t __fastcall on_part_list_merge(std::int64_t a1, std::int64_t a2, std::int64_t a3)
    {
        const auto trampoline = s_orig_part_list_merge;
        if (!trampoline)
            return 0;

        const auto prev = t_scopeCharIdx;
        t_scopeCharIdx = scope_char_for_node(a1);
        log_claim_shape(a1, t_scopeCharIdx);
        std::int64_t result = 0;
        __try
        {
            result = trampoline(a1, a2, a3);
        }
        __finally
        {
            t_scopeCharIdx = prev;
        }
        return result;
    }

    /**
     * @brief Counted detour for the record copy. It substitutes the source wrapper of a protagonist part, then runs
     *        the engine copy.
     * @param caller Return of the game call. It names the game caller in diagnostics, because `_ReturnAddress()`
     *        names the counted thunk here.
     * @return The engine copy's result. Every path runs the engine copy exactly once (see @ref s_orig).
     */
    static std::int64_t on_struct_copy(DMK::hook::CallerFrame caller, std::int64_t a1, std::int64_t a2) noexcept
    {
        const auto trampoline = s_orig.load(std::memory_order_acquire);

        // Cheap guards before any indirect read.
        if (!s_active.load(std::memory_order_acquire))
            return trampoline(a1, a2);

        // LT disabled substitutes nothing, whatever the map still holds.
        //
        // Gating the map BUILD is not enough: a clear does not rebuild the map, it deactivates and restores. The
        // restore re-equips the real item, and while that item is also the carrier its mesh is exactly what the
        // surviving entries key on - so toggling Enabled off tore the fake down and then substituted it straight
        // back on during the restore. The map is data; this is its one consumer, so this is where "off" has to mean
        // off.
        if (!Transmog::flag_enabled().load(std::memory_order_relaxed))
            return trampoline(a1, a2);

        // Deliberately NOT gated on in_transmog(). The engine's own equip must be substituted too, otherwise a gear
        // change attaches and draws the real mesh before LT's debounced apply can replace it - the visible flash of
        // real gear. The swap map is the filter: it holds wrappers only for slots LT is actively driving, and
        // per-actor scoping keeps it to the right body.
        // Counted before the filters below, so "the installer never ran" can be told apart from "it ran and the
        // filters rejected everything". Those are different faults with the same downstream symptom.
        const bool census = s_census_armed.load(std::memory_order_relaxed);
        if (census)
            s_census_raw.fetch_add(1, std::memory_order_relaxed);

        if (!DMK::memory::is_plausible_ptr(DMK::Address{static_cast<std::uintptr_t>(a2)}))
            return trampoline(a1, a2);

        s_call_count.fetch_add(1, std::memory_order_relaxed);
        if (census)
            s_census_calls.fetch_add(1, std::memory_order_relaxed);

        const auto src_wrapper =
            DMK::memory::read<std::uint64_t>(DMK::Address{static_cast<std::uintptr_t>(a2)}).value_or(0);
        // Filter the StringInfo vtable sentinel: a2 sometimes points at the entry's +0x08 vtable slot rather than its
        // wrapper-ptr slot, and src_wrapper then equals the sentinel address. The sentinel resolves through
        // string_info_vtable(). A zero here means the cascade missed, so the equality test never matches and
        // the swap-map lookup proceeds unchanged.
        const auto si_vtable = s_string_info_vtable.load(std::memory_order_acquire);
        if (!DMK::memory::is_plausible_ptr(DMK::Address{src_wrapper}) || src_wrapper == si_vtable)
            return trampoline(a1, a2);

        std::uintptr_t tgt_wrapper = 0;
        // Swap-map key of the entry this call matched, recorded into the census only once the write has actually
        // landed. A record at match time reports a slot as substituted even when the stack-temporary guard or the
        // guarded write refused it, which is exactly the failure the census exists to surface.
        std::uint32_t matched_key = 0;
        if (s_active.load(std::memory_order_acquire))
        {
            // Bucket selection, and the guard against cross-actor bleed.
            //
            // The map is keyed by prefab NAME HASH, which identifies a prefab, not an actor. Now that substitution
            // also runs during the engine's own equips, to pre-empt the gear-change flash, any actor that emits a
            // registered wrapper is a candidate - including NPCs and creatures that wear the same mesh.
            //
            //   scoped 1..3  -> the assembly node identified a protagonist, so use that bucket. Others are
            //                   safe automatically, since each bucket holds only its own character's targets.
            //   scoped 0 + in_transmog -> LT is driving the chokepoint itself (its own apply, no assembly node in
            //                   scope), so the active character is the right answer.
            //   scoped 0 + !in_transmog -> an assembly for something that is NOT a protagonist. Falling back here is
            //                   what re-skins an NPC that wears the same item, so refuse instead.
            const auto scoped = t_scopeCharIdx;
            std::uint32_t active_idx = 0;
            if (scoped >= 1 && scoped <= 3)
                active_idx = scoped;
            else if (Transmog::in_transmog().load(std::memory_order_relaxed))
                active_idx = s_active_char_idx.load(std::memory_order_acquire);
            else
            {
                if (census)
                {
                    s_census_scope_reject.fetch_add(1, std::memory_order_relaxed);
                    // Record WHAT was refused, not just how many. A refusal is expected for NPCs, but it is also what
                    // a protagonist part looks like when its assembly runs after the apply window has closed - the
                    // scope is thread-local and in_transmog is already down by then. Those two are indistinguishable
                    // by count alone, and only the second one means a slot silently fails to install.
                    //
                    // This is the detour's most-travelled exit, so the saturation flag is tested before the name
                    // hash: once the list is full there is nothing left to learn and the branch costs one load.
                    if (!s_census_rej_full.load(std::memory_order_relaxed))
                    {
                        const auto rej_hash = wrapper_name_hash(static_cast<std::uintptr_t>(src_wrapper));
                        if (rej_hash != 0)
                        {
                            std::scoped_lock ck(s_census_mtx);
                            if (s_census_rej_seen.size() < CENSUS_REJ_CAP &&
                                std::find(s_census_rej_seen.begin(), s_census_rej_seen.end(), rej_hash) ==
                                    s_census_rej_seen.end())
                            {
                                // The census is telemetry: a failed allocation drops the record, never the copy.
                                try
                                {
                                    s_census_rej_seen.push_back(rej_hash);
                                }
                                catch (const std::bad_alloc &)
                                {
                                }
                                if (s_census_rej_seen.size() >= CENSUS_REJ_CAP)
                                    s_census_rej_full.store(true, std::memory_order_relaxed);
                            }
                        }
                    }
                }
                return trampoline(a1, a2); // non-protagonist assembly - never substitute
            }
            if (active_idx >= 1 && active_idx <= 3)
            {
                const auto bucket = static_cast<std::size_t>(active_idx - 1);
                // One dword read identifies the wrapper: every instance of a prefab name carries the same hash, so
                // which instance the engine happens to hand us stops mattering.
                const auto src_hash = wrapper_name_hash(static_cast<std::uintptr_t>(src_wrapper));

                if (census)
                {
                    if (src_hash == 0)
                        s_census_hash_fail.fetch_add(1, std::memory_order_relaxed);
                    else if (!s_census_seen_full.load(std::memory_order_relaxed))
                    {
                        std::scoped_lock ck(s_census_mtx);
                        if (s_census_seen.size() < CENSUS_SEEN_CAP &&
                            std::find(s_census_seen.begin(), s_census_seen.end(), src_hash) == s_census_seen.end())
                        {
                            try
                            {
                                s_census_seen.push_back(src_hash);
                            }
                            catch (const std::bad_alloc &)
                            {
                            }
                            if (s_census_seen.size() >= CENSUS_SEEN_CAP)
                                s_census_seen_full.store(true, std::memory_order_relaxed);
                        }
                    }
                }
                if (src_hash != 0)
                {
                    std::scoped_lock lk(s_map_mtx);
                    auto &m = s_swap_map_per_char[bucket];
                    const auto it = m.find(src_hash);
                    if (census)
                        (it != m.end() ? s_census_hit : s_census_miss).fetch_add(1, std::memory_order_relaxed);
                    if (it != m.end())
                    {
                        // Confirm the name on a hit. 32 bits over the whole prefab corpus is not collision-proof, and
                        // a collision here renders some unrelated mesh. Only hits pay for this.
                        const auto nm = wrapper_inline_name(static_cast<std::uintptr_t>(src_wrapper));
                        if (nm == it->second.src_name)
                        {
                            tgt_wrapper = it->second.tgt_wrapper;
                            matched_key = src_hash;
                        }
                        else
                        {
                            (void)DMK::log().try_log(
                                DMK::LogLevel::Warning,
                                "[prefab-swap] hash collision ignored: wrapper \"{}\" hashes to the same value as "
                                "\"{}\" (0x{:08X}) - not substituting",
                                nm,
                                it->second.src_name,
                                src_hash
                            );
                        }
                    }
                }
            }
        }
        if (tgt_wrapper == 0)
            return trampoline(a1, a2);

        // Bump target's refcount BEFORE substitution so that the destination's eventual decrement-on-destruct stays
        // balanced.
        // Refuse any substitution whose destination is not a stack temporary. Checked BEFORE the refcount bump so a
        // rejected write cannot leak a reference. See is_on_current_thread_stack for why this is the safety boundary.
        if (!is_on_current_thread_stack(static_cast<std::uintptr_t>(a2)))
        {
            const auto n = s_guard_rejects.fetch_add(1, std::memory_order_relaxed);
            if (n < 20)
            {
                (void)DMK::log().try_log(
                    DMK::LogLevel::Warning,
                    "[prefab-swap] GUARD: refused substitution - dest 0x{:X} is not on the calling thread's stack "
                    "(src=0x{:X} ra=0x{:X}). The stack-temporary invariant does not hold on this path; skipping the "
                    "write so nothing persistent can be touched.",
                    static_cast<std::uintptr_t>(a2),
                    src_wrapper,
                    reinterpret_cast<std::uintptr_t>(caller.return_address())
                );
            }
            return trampoline(a1, a2);
        }

        increment_wrapper_refcount(tgt_wrapper);

        // Substitute: the caller's source struct (a2) now points at our target wrapper. The struct-copy trampoline
        // will move the wrapper-ptr to dest+0 and write the sentinel back to source+0. The caller's cleanup then sees
        // a sentinel and skips the decrement of the now-unreferenced original wrapper - a small +1 leak we tolerate.
        const auto subst_write = DMK::memory::write_in_place<std::uint64_t>(
            DMK::Address{static_cast<std::uintptr_t>(a2)},
            static_cast<std::uint64_t>(tgt_wrapper)
        );
        if (!subst_write)
        {
            // Write refused - pass through. This leaks a refcount bump on tgt_wrapper. Rare path, accept it.
            return trampoline(a1, a2);
        }

        if (census && matched_key != 0)
        {
            std::scoped_lock ck(s_census_mtx);
            if (std::find(s_census_hit_keys.begin(), s_census_hit_keys.end(), matched_key) == s_census_hit_keys.end())
            {
                try
                {
                    s_census_hit_keys.push_back(matched_key);
                }
                catch (const std::bad_alloc &)
                {
                }
            }
        }

        const auto sc = s_subst_count.fetch_add(1, std::memory_order_relaxed);
        if (sc < 50)
        {
            // Diagnostic for the first N substitutions. `+0x0C` is the wrapper's name hash, the key the swap map
            // is built on.
            const auto src_hash =
                DMK::memory::read<std::uint32_t>(DMK::Address{static_cast<std::uintptr_t>(src_wrapper) + 0x0C})
                    .value_or(0);
            const auto tgt_hash =
                DMK::memory::read<std::uint32_t>(DMK::Address{static_cast<std::uintptr_t>(tgt_wrapper) + 0x0C})
                    .value_or(0);
            (void)DMK::log().try_log(
                DMK::LogLevel::Info,
                "[prefab-swap] SWAP src=0x{:X} -> tgt=0x{:X} (subst #{}) srcName=\"{}\" srcHash=0x{:08X} "
                "tgtName=\"{}\" tgtHash=0x{:08X}",
                src_wrapper,
                tgt_wrapper,
                sc + 1,
                wrapper_inline_name(static_cast<std::uintptr_t>(src_wrapper)),
                src_hash,
                wrapper_inline_name(static_cast<std::uintptr_t>(tgt_wrapper)),
                tgt_hash
            );
        }

        // Run the trampoline - it MOVEs *a2 (our target wrapper) to *a1 (dest+0) and sentinels *a2.
        const auto rc = trampoline(a1, a2);

        // Track the dest so deactivate_for_clear can reverse-write the original Kliff wrapper, restoring engine state
        // to a form LT's auth-table-driven tear_down can walk cleanly.
        // An allocation failure leaves this dest out of the reverse-write, as a full log does.
        {
            std::scoped_lock lk(s_subst_log_mtx);
            if (s_subst_log.size() < MAX_SUBST_LOG)
            {
                try
                {
                    s_subst_log.push_back({static_cast<std::uintptr_t>(a1), src_wrapper});
                }
                catch (const std::bad_alloc &)
                {
                }
            }
        }

        return rc;
    }

    // Natural-pipeline unlink hook.
    //
    // Walks RDX's wrapper list at hook entry. For each entry whose wrapper matches the active character's src in
    // s_swap_map_per_char[s_active_char_idx-1], substitutes to the corresponding target. Calls trampoline. Restores the
    // originals afterwards so the caller's refcount-release loop on the list operates on the same wrappers it
    // incremented.
    //
    // Verbose logging covers four shapes: hook entry (hit#, a1 body, list ptr, count, return address), each entry
    // (orig wrapper, the SUBST or PASSTHROUGH decision, tgt when substituted), the post-call totals (substitutions
    // performed, list count) and the restore (each restoration plus the final list state).
    //
    // Unlink-traversal diagnostic
    //
    // The natural-pipeline hook is the ONLY unlink path LT has: it presents the substituted wrapper during the
    // engine's own traversal so the detach finds what was installed. When it silently matches nothing, the old mesh
    // stays painted and there is no error anywhere - the hook passes through.
    //
    // Silence is therefore ambiguous between "the traversal never ran", "it ran with an empty list", and "it ran with
    // wrappers we never registered". Those need different fixes, so report the list CONTENTS once per distinct shape.
    static std::mutex s_unlink_mtx;
    static std::unordered_set<std::string> s_unlink_reported;

    /**
     * @brief Read a wrapper's inline prefab name straight out of the object.
     *
     * @details The attached record can hold an instance from a different pool than the catalog wrapper.
     *          The string pointer at +0x00 and length at +0x08 identify both by name.
     */
    static std::string wrapper_inline_name(std::uintptr_t wrapper) noexcept
    {
        if (!DMK::memory::is_plausible_ptr(DMK::Address{wrapper}))
            return {};
        const auto str_ptr = DMK::memory::read<std::uint64_t>(DMK::Address{wrapper}).value_or(0);
        const auto len = DMK::memory::read<std::uint32_t>(DMK::Address{wrapper + 8}).value_or(0);
        if (!DMK::memory::is_plausible_ptr(DMK::Address{str_ptr}) || len == 0 || len >= 256)
            return {};
        char buf[256];
        if (!DMK::memory::read_into(
                 DMK::Address{static_cast<std::uintptr_t>(str_ptr)},
                 std::span{reinterpret_cast<std::byte *>(buf), len}
            )
                 .has_value())
            return {};
        return std::string(buf, len);
    }

    static std::int64_t __fastcall
    on_natural_pipeline(std::int64_t a1, std::uint64_t *a2, std::uint64_t *a3, std::uint8_t a4)
    {
        const auto trampoline = s_orig_natural_pipeline;
        if (!trampoline)
            return 0;

        // Passthrough only when the feature has NEVER bound a swap for this world. Deliberately NOT gated on
        // s_active alone: an installed target must still be unlinked when its body is torn down even if the
        // now-active character has no swap (s_active==false) - the cross-character orphan path. The empty-list fast
        // path below keeps the cost negligible for the common zero-length unlink calls.
        if (!s_active.load(std::memory_order_acquire) && !s_maps_retained.load(std::memory_order_acquire))
            return trampoline(a1, a2, a3, a4);

        auto &logger = DMK::log();
        const auto hit_seq = s_natpipe_hit_count.fetch_add(1, std::memory_order_relaxed) + 1;
        const auto caller_ra = reinterpret_cast<std::uintptr_t>(_ReturnAddress());

        // Read the list shape: a2 -> { data: u64*, count: u32, ... }
        // Stride 16 bytes per entry: (wrapper_qword, byte_flag, padding).
        std::uint64_t *list_data = nullptr;
        std::uint32_t list_count = 0;
        if (a2)
        {
            const auto raw =
                DMK::memory::read<std::uint64_t>(DMK::Address{reinterpret_cast<std::uintptr_t>(a2)}).value_or(0);
            list_data = reinterpret_cast<std::uint64_t *>(raw);
            list_count = DMK::memory::read<std::uint32_t>(
                             DMK::Address{reinterpret_cast<std::uintptr_t>(reinterpret_cast<const char *>(a2) + 8)}
            )
                             .value_or(0);
        }

        s_natpipe_list_entries.fetch_add(list_count, std::memory_order_relaxed);

        // The engine takes TWO lists, a2 AND a3, and works when EITHER is populated. On the SafeTearDown path a2
        // carries the real list and a3 is an empty collection. Other call sites populate a3 instead. LT substitutes
        // out of a2 only, which is correct for the path that matters here.

        // Report each distinct non-empty list once, naming every wrapper it carries and whether the swap map knows it.
        if (list_data && list_count > 0 && list_count <= 64)
        {
            std::string desc;
            for (std::uint32_t i = 0; i < list_count; ++i)
            {
                const auto w =
                    DMK::memory::read<std::uint64_t>(DMK::Address{reinterpret_cast<std::uintptr_t>(&list_data[i * 2])})
                        .value_or(0);
                const auto prefab = prefab_for_wrapper(w);
                if (!desc.empty())
                    desc += ", ";
                if (prefab)
                    desc += prefab->name;
                else
                    desc += std::format("0x{:X}", w);
            }
            bool fresh = false;
            {
                std::scoped_lock lk(s_unlink_mtx);
                fresh = s_unlink_reported.insert(desc).second;
            }
            if (fresh)
            {
                logger.trace(
                    "[natpipe] unlink list count={} active={} retained={} ra=0x{:X} [{}]",
                    list_count,
                    s_active.load(std::memory_order_acquire) ? 1 : 0,
                    s_maps_retained.load(std::memory_order_acquire) ? 1 : 0,
                    caller_ra,
                    desc
                );
            }
        }

        // Empty-list fast path: the engine fires this function from many call sites (the render/animation tick among
        // them) with list_count=0. There is nothing for us to do, and a log line per call floods the trace stream. Skip
        // the hook body entirely and call the trampoline.
        constexpr std::uint32_t max_entries = 64;
        std::uint64_t saved[max_entries] = {};
        std::uint32_t subst_count = 0;
        const auto cnt = (list_count < max_entries) ? list_count : max_entries;

        if (!list_data || cnt == 0)
            return trampoline(a1, a2, a3, a4);

        // LT disabled substitutes nothing, whatever the map still holds. A deactivate retains the swap map, and this
        // hook gates on s_maps_retained rather than s_active so the cross-character orphan cleanup survives. The
        // retained entries still key on the real gear's own wrappers. An ungated hook therefore rewrites the engine's
        // own unequip list to an LT target that is not attached. The engine drops claims for that target and the real
        // mesh stays on the body.
        //
        // LT's own tear-down is the exception. It drives this same detach primitive with the target attached, so the
        // substitution is required, including inside the clear that Enabled=off runs after flag_enabled goes false.
        // in_transmog() cannot mark that window because it covers SlotPopulator and PartSlotRefresh only.
        if (!Transmog::flag_enabled().load(std::memory_order_relaxed) && !Transmog::in_engine_tear_down())
            return trampoline(a1, a2, a3, a4);

        // Resolve which character's bucket this teardown/install path applies to. s_active_char_idx is set by
        // PresetManager::apply_to_state BEFORE the engine drives any wrapper traversal, so by the time the hook fires
        // it already points at the body being assembled or torn down. With no active character bound we pass through
        // unchanged.
        const auto active_idx = s_active_char_idx.load(std::memory_order_acquire);
        if (active_idx < 1 || active_idx > 3)
            return trampoline(a1, a2, a3, a4);
        const auto bucket = static_cast<std::size_t>(active_idx - 1);

        // Walk the list under the guarded memory verbs and substitute matching src wrappers. PASSTHROUGH entries
        // (wrapper not in this character's bucket, or a low address) intentionally do not log. The engine queries
        // many unrelated wrappers, and the noise drowns out the rare SUBST events that matter for the body-mesh
        // cleanup path.
        for (std::uint32_t i = 0; i < cnt; ++i)
        {
            const auto orig =
                DMK::memory::read<std::uint64_t>(DMK::Address{reinterpret_cast<std::uintptr_t>(&list_data[i * 2])})
                    .value_or(0);
            saved[i] = orig;
            if (!DMK::memory::is_plausible_ptr(DMK::Address{orig}))
                continue;

            // Lookup in the active character's bucket. Read-only on the hot path, and the bucket is immutable while
            // s_active is true, per LT design.
            const auto orig_hash = wrapper_name_hash(static_cast<std::uintptr_t>(orig));
            std::uintptr_t tgt = 0;
            if (orig_hash != 0)
            {
                std::scoped_lock lk(s_map_mtx);
                auto &m = s_swap_map_per_char[bucket];
                auto it = m.find(orig_hash);
                if (it != m.end())
                    tgt = it->second.tgt_wrapper;
            }

            if (tgt != 0)
            {
                // Active bucket owns this wrapper => a1 is the active character's body (this fires during its
                // assembly). Learn a1 -> bucket so a LATER teardown of this same body, while a DIFFERENT character
                // is active, resolves the correct bucket instead of orphaning the target.
                {
                    std::scoped_lock lk(s_body_map_mtx);
                    s_body_to_char[static_cast<std::uintptr_t>(a1)] = static_cast<int>(bucket);
                }

                // Deliberately NOT registered as a sweep node here.
                //
                // `bucket` is the ACTIVE character, but this hook also fires while the engine assembles OTHER
                // bodies, and a substitution can match there because carriers and source meshes are shared between
                // characters. Registering a1 on a match therefore filed one character's body under another's bucket,
                // and that character's post-apply sweep then detached wrappers from a body it does not own.
                //
                // The part-list merge hook classifies nodes by their appearance path, which is per-actor and cannot
                // confuse two bodies. That is the only source the sweep's node set takes.
            }
            else
            {
                // Active bucket missed: the engine is unlinking a body OTHER than the active character (e.g.
                // Damiane's body torn down during a switch to Oongka - the orphan path). Find which OTHER bucket(s)
                // own this wrapper. Exactly ONE owner is UNAMBIGUOUS, so the substitution is correct with zero
                // cross-talk (there is only one possible target). Only MULTIPLE owners are ambiguous - the same
                // shared carrier swapped to DIFFERENT targets on more than one character. In that case disambiguate
                // by a1 (the body under process, learned during its own assembly). If a1 is unknown, SKIP rather than
                // risk an unlink of the wrong body's mesh. This is why keying by the wrapper's owning bucket, not by
                // s_active_char_idx, is cross-talk-free: a shared wrapper is the ONLY case that can collide, and it is
                // handled explicitly.
                std::size_t match_bucket = 3;
                std::size_t match_count = 0;
                {
                    std::scoped_lock lk(s_map_mtx);
                    for (std::size_t b = 0; b < 3; ++b)
                    {
                        if (b == bucket)
                            continue;
                        const auto it2 = s_swap_map_per_char[b].find(orig_hash);
                        if (it2 != s_swap_map_per_char[b].end())
                        {
                            ++match_count;
                            match_bucket = b;
                            tgt = it2->second.tgt_wrapper;
                        }
                    }
                }
                if (match_count == 0)
                    continue; // not one of our sources in any bucket
                if (match_count > 1)
                {
                    // Shared source in multiple buckets -> resolve by the body, or skip to avoid cross-talk.
                    int body_bucket = -1;
                    {
                        std::scoped_lock lk(s_body_map_mtx);
                        const auto bit = s_body_to_char.find(static_cast<std::uintptr_t>(a1));
                        if (bit != s_body_to_char.end())
                            body_bucket = bit->second;
                    }
                    tgt = 0;
                    if (body_bucket >= 0 && static_cast<std::size_t>(body_bucket) != bucket)
                    {
                        std::scoped_lock lk(s_map_mtx);
                        auto &bm = s_swap_map_per_char[static_cast<std::size_t>(body_bucket)];
                        const auto it2 = bm.find(orig_hash);
                        if (it2 != bm.end())
                        {
                            tgt = it2->second.tgt_wrapper;
                            match_bucket = static_cast<std::size_t>(body_bucket);
                        }
                    }
                    if (tgt == 0)
                    {
                        logger.trace(
                            "[natpipe-hook] hit#{} entry[{}] src 0x{:X} owned by {} buckets, a1=0x{:X} "
                            "unresolved - SKIP (avoid cross-talk)",
                            hit_seq,
                            i,
                            orig,
                            match_count,
                            static_cast<std::uint64_t>(a1)
                        );
                        continue;
                    }
                }
                static constexpr const char *char_name[3] = {
                    "Kliff",
                    "Damiane",
                    "Oongka",
                };
                logger.info(
                    "[prefab-swap] cleanup: unlinked orphaned body-mesh swap on {}'s body as it was torn "
                    "down (target 0x{:X} <- src 0x{:X}, {} owner) - fixes the persistent fake-part after a "
                    "drop / character switch",
                    (match_bucket < 3 ? char_name[match_bucket] : "?"),
                    tgt,
                    orig,
                    match_count
                );
            }

            const auto entry_write = DMK::memory::write_in_place<std::uint64_t>(
                DMK::Address{reinterpret_cast<std::uintptr_t>(&list_data[i * 2])},
                static_cast<std::uint64_t>(tgt)
            );
            if (entry_write)
            {
                ++subst_count;
                logger.trace(
                    "[natpipe-hook] hit#{} entry[{}] SUBST 0x{:X} -> 0x{:X} (src -> tgt) caller_ra=0x{:X}",
                    hit_seq,
                    i,
                    orig,
                    tgt,
                    caller_ra
                );
            }
            else
            {
                logger.warning("[natpipe-hook] hit#{} entry[{}] write FAULTED - skipping", hit_seq, i);
            }
        }

        s_natpipe_subst_count.fetch_add(subst_count, std::memory_order_relaxed);

        // Run the natural pipeline. Engine walks parent+88 looking for our target wrappers, finds them, unlinks them.
        const auto result = trampoline(a1, a2, a3, a4);

        // No substitutions -> no restore needed and no log output. Fall through and return without further work.
        if (subst_count == 0)
            return result;

        // Restore originals so the caller's refcount-release loop on the list decrements the same wrappers it
        // incremented.
        std::uint32_t restored = 0;
        for (std::uint32_t i = 0; i < cnt; ++i)
        {
            if (saved[i] == 0)
                continue;
            const auto cur =
                DMK::memory::read<std::uint64_t>(DMK::Address{reinterpret_cast<std::uintptr_t>(&list_data[i * 2])})
                    .value_or(0);
            if (cur == saved[i])
                continue; // not substituted
            if (DMK::memory::write_in_place<std::uint64_t>(
                    DMK::Address{reinterpret_cast<std::uintptr_t>(&list_data[i * 2])},
                    saved[i]
                ))
                ++restored;
        }
        logger.trace(
            "[natpipe-hook] hit#{} done: substituted {} restored {} result=0x{:X}",
            hit_seq,
            subst_count,
            restored,
            static_cast<std::uintptr_t>(result)
        );
        return result;
    }

    // Init / shutdown

    void register_config() noexcept
    {
        // Body-mesh swap has no INI keys. The hook installs at boot. Source defaults derive at runtime from each
        // character's carrier item in carrier_defaults.hpp::CARRIERS. Target selection is overlay-driven.
    }

    // Self-arm test path
    //
    // Arms the swap map WITHOUT going through the apply pipeline, which is the only way to test the question that
    // matters: can the engine's own assembly install a substitution keyed on the item the player is really wearing?
    //
    // Routing this through the overlay picker cannot answer that. Picking a prefab auto-applies, the apply installs a
    // carrier fake, and the tear-down removes the real item - so by the time any natural assembly runs there is no
    // real item left underneath and the real-item sources in the map describe something that is no longer equipped.
    // The test has to arm and then stay completely out of the way.
    //
    // Sources: every prefab of the REAL equipped helm (all rigs). Target: one hardcoded resident prefab. No apply, no
    // carrier, no tear-down, no bypass. The player then plays normally, and any substitution logged with
    // in_transmog=0 is the engine that carries our swap on its own.

    bool init(DMK::hook::HookStack &hooks)
    {
        auto &logger = DMK::log();

        // RipRelative singleton cascades
        //
        // Three data-pointer cascades resolve StringInfoRegistry, StringInfoVtable and LoaderRegistry. They store
        // into atomic globals consumed by walk_string_info, the loader-registry enumerator and the vtable sentinel
        // filter. Cascade misses are non-fatal: each consumer treats a zero atomic as a soft bypass (the catalog walk
        // returns empty, the vtable filter accepts all entries) so the rest of init() still completes.
        {
            const auto si_reg = anchor_address(AnchorId::StringInfoRegistry);
            if (si_reg)
            {
                s_string_info_registry.store(si_reg, std::memory_order_release);
                logger.debug("[prefab-swap] StringInfoRegistry resolved at 0x{:X}", si_reg);
            }
            else
            {
                logger.warning("[prefab-swap] StringInfoRegistry cascade FAILED - catalog walk will return 0 entries.");
            }

            const auto si_vt = anchor_address(AnchorId::StringInfoVtable);
            if (si_vt)
            {
                s_string_info_vtable.store(si_vt, std::memory_order_release);
                logger.debug("[prefab-swap] StringInfoVtable resolved at 0x{:X}", si_vt);
            }
            else
            {
                logger.warning("[prefab-swap] StringInfoVtable cascade FAILED - StringInfo entry filter degraded.");
            }

            const auto loader_reg = anchor_address(AnchorId::LoaderRegistry);
            if (loader_reg)
            {
                s_loader_registry_singleton.store(loader_reg, std::memory_order_release);
                logger.debug("[prefab-swap] LoaderRegistry resolved at 0x{:X}", loader_reg);
            }
            else
            {
                logger.warning(
                    "[prefab-swap] LoaderRegistry cascade FAILED - AppearanceTableLoader enumeration disabled."
                );
            }
        }

        // Every code address below arrives from the anchor registry, whose code_site validator already rejected a
        // value outside the host image or on a byte that cannot begin an instruction. That is the backstop the
        // walk-back rows need: a drifted prologue length resolves them short while the pattern still matches, and an
        // inline detour written mid-instruction is a delayed crash somewhere unrelated. A rejected anchor arrives as
        // 0 and the feature degrades instead.
        const auto addr = anchor_address(AnchorId::StructCopy);
        if (!addr)
        {
            logger.warning("[prefab-swap] AOB scan failed - feature disabled");
            return false;
        }

        // The counted form owns the teardown drain. The engine runs this copy on its job threads, including the
        // rebuild that the shutdown clear starts, so a raw detour gives no proof that every call left the Logic DLL
        // before the hook retires.
        auto struct_copy = DMK::hook::inline_at<&on_struct_copy>(DMK::hook::InlineRequest{
            .name = "PrefabWrapperSwap_StructCopy",
            .target = DMK::Address{addr},
        });
        if (!struct_copy)
        {
            logger.warning("[prefab-swap] hook creation failed at 0x{:X}: {}", addr, struct_copy.error().message());
            return false;
        }

        // Publish the trampoline BEFORE enable() arms the patch, so no game thread can enter the detour while its
        // original pointer is still null.
        s_orig.store(struct_copy->original<StructCopyFn>(), std::memory_order_release);
        if (auto armed = struct_copy->enable(); !armed)
        {
            logger.warning("[prefab-swap] hook could not be armed at 0x{:X}: {}", addr, armed.error().message());
            s_orig.store(nullptr, std::memory_order_release);
            return false;
        }
        hooks.push(std::move(*struct_copy));

        s_active.store(false, std::memory_order_release);

        // Hook gates on Transmog::in_transmog() so real-item flow is untouched - semantic invariant, not session
        // state.
        logger.info(
            "[prefab-swap] installed at 0x{:X} (INACTIVE - press the toggle hotkey to resolve pairs and activate).",
            addr
        );

        // Natural-pipeline unlink hook. Substitutes src wrappers with target wrappers in the input list before the
        // engine walks parent+88 looking for matches. Resolved through the natural_pipeline() cascade (3
        // anchors, see aob_resolver.hpp). On cascade failure the helm/cloak leak persists, but the rest of the mod
        // still loads.
        {
            const auto natpipe_abs = anchor_address(AnchorId::NaturalPipeline);
            if (!natpipe_abs)
            {
                logger.warning(
                    "[prefab-swap] NaturalPipeline AOB resolve "
                    "FAILED - helm/cloak leak will persist. Other swap features remain active."
                );
            }
            else
            {
                // The target is the pre-unlink wrapper-list walker. The hook substitutes src -> tgt at entry.
                logger.debug("[prefab-swap] NaturalPipeline resolved at 0x{:X}", natpipe_abs);
                // The detour is a no-op when LT swap is OFF. While active, it substitutes src wrappers with
                // target wrappers in the engine's natural unlink list.
                auto natpipe = DMK::hook::inline_at(
                    DMK::hook::InlineRequest{
                        .name = "PrefabWrapperSwap_NaturalPipeline",
                        .target = DMK::Address{natpipe_abs},
                    },
                    &on_natural_pipeline
                );
                if (!natpipe)
                {
                    logger.warning(
                        "[prefab-swap] NaturalPipeline hook creation FAILED ({}) - helm/cloak leak will persist.",
                        natpipe.error().message()
                    );
                }
                else
                {
                    s_orig_natural_pipeline = natpipe->original<NaturalPipelineFn>();
                    if (auto armed = natpipe->enable(); !armed)
                    {
                        logger.warning(
                            "[prefab-swap] NaturalPipeline hook could not be armed ({}) - helm/cloak "
                            "leak will persist.",
                            armed.error().message()
                        );
                        s_orig_natural_pipeline = nullptr;
                    }
                    else
                    {
                        hooks.push(std::move(*natpipe));
                    }
                }
            }
        }

        // Wait off the loader thread. The item table and the world can become available in either order.
        try
        {
            s_boot_scan_worker.emplace(
                "LtPwsBootScan",
                [](std::stop_token stop)
                {
                    auto &log = DMK::log();
                    // Wait for world ready, with no attempt cap: a user can sit at the main menu indefinitely and the
                    // catalog must still populate whenever they finally load. The stop token bounds the wait at
                    // teardown, so a dev reload can unmap the image while the process keeps running.
                    while (!Transmog::is_world_ready())
                    {
                        if (stop.stop_requested())
                        {
                            return;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    }
                    log.info("[prefab-swap] boot-scan: world ready, populating per-slot catalog...");
                    populate_slot_catalogs();

                    // Presets can load before the registry names are available. Resolve those picks against
                    // the published catalog before scheduling the apply.
                    if (stop.stop_requested())
                    {
                        return;
                    }
                    Transmog::PresetManager::instance().apply_to_state();
                    Transmog::manual_apply();
                    log.info("[prefab-swap] boot-scan: preset prefabs re-synced and apply scheduled.");
                }
            );
        }
        catch (const std::exception &e)
        {
            DMK::log().warning("[prefab-swap] could not start the boot-scan worker: {}", e.what());
        }

        // Claim-removal observation hook. See on_remove_claims - observational only, no behavior change.
        {
            const auto rc_addr = anchor_address(AnchorId::UnlinkByWrapper);
            if (!rc_addr)
            {
                logger.warning("[claim-remove] AOB failed - claim-layer removal observation unavailable");
            }
            else
            {
                auto unlink = DMK::hook::inline_at(
                    DMK::hook::InlineRequest{
                        .name = "UnlinkByWrapper",
                        .target = DMK::Address{rc_addr},
                    },
                    &on_remove_claims
                );
                if (!unlink)
                {
                    logger.warning(
                        "[claim-remove] hook creation failed at 0x{:X}: {}",
                        rc_addr,
                        unlink.error().message()
                    );
                }
                else
                {
                    s_orig_unlink_by_wrapper = unlink->original<UnlinkByWrapperFn>();
                    if (auto armed = unlink->enable(); !armed)
                    {
                        logger.warning(
                            "[claim-remove] hook could not be armed at 0x{:X}: {}",
                            rc_addr,
                            armed.error().message()
                        );
                        s_orig_unlink_by_wrapper = nullptr;
                    }
                    else
                    {
                        hooks.push(std::move(*unlink));
                        logger.debug("[claim-remove] hooked at 0x{:X} (observational)", rc_addr);
                    }
                }
            }
        }

        // Per-actor scoping hook. Publishes which protagonist (if any) the assembly running on this thread belongs to,
        // so the struct-copy substitution picks the right per-character bucket instead of assuming LT drove the apply.
        // Purely observational: it reads one field and sets a thread-local, then calls straight through.
        {
            const auto merge_addr = anchor_address(AnchorId::PartListMerge);
            if (!merge_addr)
            {
                logger.warning(
                    "[prefab-swap] PartListMerge AOB failed - per-actor scoping unavailable; falling back "
                    "to the active-character index (correct only while LT drives every apply)."
                );
            }
            else
            {
                auto merge = DMK::hook::inline_at(
                    DMK::hook::InlineRequest{
                        .name = "PartListMerge",
                        .target = DMK::Address{merge_addr},
                    },
                    &on_part_list_merge
                );
                if (!merge)
                {
                    logger.warning(
                        "[prefab-swap] PartListMerge hook creation failed ({}) - per-actor scoping unavailable",
                        merge.error().message()
                    );
                }
                else
                {
                    s_orig_part_list_merge = merge->original<PartListMergeFn>();
                    if (auto armed = merge->enable(); !armed)
                    {
                        logger.warning(
                            "[prefab-swap] PartListMerge hook could not be armed ({}) - per-actor scoping unavailable",
                            armed.error().message()
                        );
                        s_orig_part_list_merge = nullptr;
                    }
                    else
                    {
                        hooks.push(std::move(*merge));
                        logger.info(
                            "[prefab-swap] PartListMerge hooked at 0x{:X} - per-actor scoping active",
                            merge_addr
                        );
                    }
                }
            }
        }

        return true;
    }

    // Defined below, next to deactivate_for_clear which is its other caller.
    static void sweep_stale_visuals(
        std::string_view reason,
        const std::unordered_set<std::uintptr_t> *src_per_char,
        std::size_t &unlinked,
        std::size_t &attempted
    ) noexcept;

    void shutdown()
    {
        // Stop the boot scan first: it polls for a world that can never load, and an unstopped poll holds this
        // image mapped across a main-menu reload. ~StoppableWorker requests stop and joins, so the reset IS the join.
        s_boot_scan_worker.reset();

        // Sweep BEFORE tearing down state. On a dev hot-reload the game keeps running, so the meshes LT installed stay
        // attached. The reloaded DLL starts with empty target sets and no captured body, so it can never identify
        // them again. This is the last moment that knowledge exists.
        //
        // Ordering matters: the trampolines and target sets used by the sweep are cleared further down this function.
        {
            std::size_t unlinked = 0;
            std::size_t attempted = 0;
            sweep_stale_visuals("shutdown", nullptr, unlinked, attempted);
            if (attempted > 0)
            {
                DMK::log().info(
                    "[prefab-swap] shutdown sweep: unlinked {} record(s) from {} attached visual(s)",
                    unlinked,
                    attempted
                );
            }
        }

        // Deactivate only. s_orig stays published: the hook stays armed until the caller's hook stack retires it, and
        // the counted drain there waits for every copy that is already inside the detour (see s_orig).
        s_active.store(false, std::memory_order_release);
        {
            std::scoped_lock lk(s_subst_log_mtx);
            s_subst_log.clear();
        }
        s_sources_ready.store(false, std::memory_order_release);
        {
            std::scoped_lock lock(s_catalog_mtx);
            s_catalog.reset();
            s_targets.fill(EMPTY_SELECTION);
        }
        std::scoped_lock lk(s_map_mtx);
        for (auto &m : s_swap_map_per_char)
            m.clear();
        for (auto &s : s_target_wrappers_per_char)
            s.clear();
        for (auto &s : s_direct_fakes_per_char)
            s.clear();
        s_call_count.store(0, std::memory_order_relaxed);
        s_subst_count.store(0, std::memory_order_relaxed);
    }

    void notify_apply_starting(const std::uint16_t (&itemIds)[5])
    {
        // Arm the chokepoint census. Dump whatever the PREVIOUS window accumulated first: the substitutions that
        // matter arrive on the engine's async rebuild, milliseconds AFTER notify_apply_finished returns, so the
        // window deliberately stays open past the end of an apply and is only closed here, by the next one. The
        // line finished() prints is the apply itself. This one is the apply plus its rebuild tail.
        if (s_census_armed.load(std::memory_order_relaxed))
            log_census("tail");
        {
            std::scoped_lock ck(s_census_mtx);
            s_census_seen.clear();
            s_census_hit_keys.clear();
            s_census_rej_seen.clear();
            // Clear the saturation mirrors under the same lock that empties the lists, so the detour can never see
            // "full" against a list that has already been reset.
            s_census_seen_full.store(false, std::memory_order_relaxed);
            s_census_rej_full.store(false, std::memory_order_relaxed);
        }
        s_census_raw.store(0, std::memory_order_relaxed);
        s_census_calls.store(0, std::memory_order_relaxed);
        s_census_scope_reject.store(0, std::memory_order_relaxed);
        s_census_hash_fail.store(0, std::memory_order_relaxed);
        s_census_miss.store(0, std::memory_order_relaxed);
        s_census_hit.store(0, std::memory_order_relaxed);
        s_census_armed.store(true, std::memory_order_relaxed);
        // Which character this window is for. set_active_char_idx runs ahead of the apply, so this is already bound.
        s_census_bucket.store(s_active_char_idx.load(std::memory_order_acquire), std::memory_order_relaxed);
        // Picker edits take effect when an apply starts.
        // Park direct fakes BEFORE anything else, and unconditionally.
        //
        // deactivate_for_clear is the other parking site, but it bails on `!s_active` - and a direct fake needs no
        // swap, so a character wearing only direct fakes never activates the swap at all. Clearing one then parked
        // nothing, left the sweep with nothing to subtract, and the mesh stayed on forever. Parking here instead ties
        // the cycle to the apply itself: the slot applies that follow re-register whatever is still selected, and the
        // post-apply sweep treats the remainder as orphans.
        {
            std::scoped_lock lk(s_map_mtx);
            for (std::size_t ci = 0; ci < 3; ++ci)
            {
                if (s_direct_fakes_per_char[ci].empty())
                    continue;
                s_pending_stale_per_char[ci].insert(
                    s_direct_fakes_per_char[ci].begin(),
                    s_direct_fakes_per_char[ci].end()
                );
                s_direct_fakes_per_char[ci].clear();
            }
        }

        if (s_orig.load(std::memory_order_acquire) == nullptr)
            return; // hook not installed - nothing to do

        // Disabled slots retain their picks. Only the current apply IDs decide whether this pass installs a fake.
        //
        // A re-arm during cleanup is the failure mode that leaks the original fake mesh on toggle-off. The engine's
        // tear_down_by_item_id calls fire the natural-pipeline unlink with the *real* wrapper of the just-unequipped
        // item. With the swap map armed, the natpipe hook rewrites that to a target wrapper that is not present in
        // parent+88, the engine's unlink misses, and the real-item mesh stays painted on the actor.
        bool any_active_fake = false;
        for (auto id : itemIds)
        {
            if (id != 0)
            {
                any_active_fake = true;
                break;
            }
        }

        // `itemIds` covers the five armor slots only. Every other enabled slot - Necklace, Lantern, Glasses, Mask,
        // Backpack - gets its visual from the same swap now that the carrier is equipped as itself, so judging the
        // pass by the armor array alone reads a Necklace-only apply as cleanup-only. The swap then never arms, no swap
        // map is built, and the carrier's own mesh is what renders.
        //
        // Consult the full per-slot mapping for the remainder. Same test, wider input: a slot is a fake to install
        // when it is ticked AND names a target item.
        if (!any_active_fake)
        {
            for (const auto &m : Transmog::slot_mappings())
            {
                if (m.active && m.target_item_id != 0)
                {
                    any_active_fake = true;
                    break;
                }
            }
        }
        if (any_active_fake)
        {
            // At least one fake will be installed in this pass, so run the regular rebuild + activate cycle.
            (void)reactivate_with_selections();
        }
        else
        {
            // Cleanup-only pass. Force the swap map off so the following tear_down calls run with the natpipe hook in
            // passthrough. Engine teardown then operates on the real wrappers in parent+88 directly, with no spurious
            // src -> tgt substitution. Keep the swap map and target wrappers for the next apply.
            if (s_active.load(std::memory_order_acquire))
                deactivate_for_clear();
        }

        // Record itemIds so notify_apply_finished can stash them for diagnostics (preset-switch detection is no longer
        // needed - every apply rebuilds the swap map fresh from selections).
        std::scoped_lock lk(s_last_apply_mtx);
        std::memcpy(s_last_apply_items, itemIds, sizeof(s_last_apply_items));
        s_last_apply_valid = true;
    }

    /// Collect every known instance so cleanup can match a different wrapper pool.
    static void collect_wrappers_for_item(std::uint16_t item_id, std::unordered_set<std::uintptr_t> &out)
    {
        const auto meshes = variant_meshes_for_item(item_id, MeshFilter::EquipmentCandidates);
        if (meshes.empty())
            return;
        const auto catalog = catalog_snapshot();
        if (!catalog)
            return;
        for (const auto &mesh : meshes)
        {
            const int index = index_of(*catalog, mesh);
            if (index < 0)
                continue;
            const auto &wrappers = (*catalog)[index].wrappers;
            out.insert(wrappers.begin(), wrappers.end());
        }
    }

    void register_direct_fake(std::uint16_t item_id) noexcept
    try
    {
        if (item_id == 0)
            return;
        const auto active_idx = s_active_char_idx.load(std::memory_order_acquire);
        if (active_idx < 1 || active_idx > 3)
            return;

        std::unordered_set<std::uintptr_t> wrappers;
        collect_wrappers_for_item(item_id, wrappers);
        if (wrappers.empty())
        {
            DMK::log().trace("[prefab-swap] direct-fake 0x{:04x}: no catalog wrapper resolved", item_id);
            return;
        }
        {
            std::scoped_lock lk(s_map_mtx);
            auto &set = s_direct_fakes_per_char[static_cast<std::size_t>(active_idx - 1)];
            set.insert(wrappers.begin(), wrappers.end());
        }
        DMK::log().trace(
            "[prefab-swap] direct-fake 0x{:04x}: registered {} wrapper(s) for char {}",
            item_id,
            wrappers.size(),
            active_idx
        );
    }
    catch (const std::exception &error)
    {
        (void)DMK::log()
            .try_log(DMK::LogLevel::Warning, "[prefab-swap] Direct wrapper lookup failed: {}", error.what());
    }

    /**
     * @brief Remove visuals that the just-completed apply did NOT re-install.
     *
     * It runs after the install, so a slot whose target is unchanged keeps its wrapper in the new target set and
     * drops out. Only genuinely-orphaned wrappers - changed slots, cleared slots - detach. That is also what makes
     * the apply feel immediate: the new visual is already on screen before any removal.
     *
     * A parked wrapper is live in one more way: a slot LT has RELEASED (unticked) wears it as its real item. A direct
     * fake is the carrier equipped as itself, so when that carrier is also the real item, the fake's wrappers and the
     * real item's wrappers are the same wrappers. The apply that releases the slot parks them as the fake and then
     * re-attaches them as the real item, so the walk below keeps them instead of detaching the real item it restored.
     */
    static void sweep_pending_stale() noexcept
    {
        std::unordered_set<std::uintptr_t> victims_per_char[3];
        bool any = false;

        // Wrappers a RELEASED slot wears as its real item, for the active character's bucket only. Filled by the slot
        // walk below and consulted when the parked set is walked. Three means "no bucket".
        std::unordered_set<std::uintptr_t> worn_real_wrappers;
        std::unordered_set<std::string> worn_real_names;
        std::size_t worn_ci = 3;

        // "Active + none" (hide a slot). Nothing LT installed is involved: the mesh to remove is the REAL item's, so
        // the pending-stale set can never contain it. Resolve the real item's prefabs and add them as victims, so the
        // same detach that removes LT's own visuals also clears a hidden slot.
        //
        // This is the one case `SafeTearDown` was still doing on LT's behalf - it resolved the equipped item's
        // wrappers via `ExpandToMeshes`. `variant_meshes_for_item` answers the same question.
        {
            const auto active_idx = s_active_char_idx.load(std::memory_order_acquire);
            const auto a1 = Transmog::player_a1().load(std::memory_order_acquire);
            if (active_idx >= 1 && active_idx <= 3 && a1)
            {
                const auto ci = static_cast<std::size_t>(active_idx - 1);
                for (std::size_t i = 0; i < static_cast<std::size_t>(Transmog::TransmogSlot::Count); ++i)
                {
                    const auto &m = Transmog::slot_mappings()[i];
                    // "Ticked, but no target" hides the slot. "Unticked" releases it: the real item is worn again.
                    const bool hidden = m.active && m.target_item_id == 0;
                    const bool released = !m.active;
                    if (!hidden && !released)
                        continue; // a dressed slot: its real item is torn down and its fake sits in a live set
                    const auto game_tag = Transmog::game_slot_from_transmog(static_cast<Transmog::TransmogSlot>(i));
                    const auto real_id = Transmog::real_part_tear_down::get_real_item_id(
                        reinterpret_cast<void *>(a1),
                        static_cast<std::uint16_t>(game_tag)
                    );
                    if (real_id == 0)
                        continue; // nothing worn there - already hidden, or nothing to keep

                    std::unordered_set<std::uintptr_t> wrappers;
                    collect_wrappers_for_item(real_id, wrappers);
                    if (wrappers.empty())
                        continue;
                    if (hidden)
                    {
                        victims_per_char[ci].insert(wrappers.begin(), wrappers.end());
                        any = true;
                        continue;
                    }
                    // Released: these wrappers are on the body as the REAL item, whatever the parked set says. A
                    // direct fake whose carrier IS the real item parks exactly these wrappers, and the untick-restore
                    // that follows re-attaches them as the real item. Both identities the detach matches on are kept,
                    // the canonical pointer and the prefab name, so an attached instance the catalog cannot name by
                    // pointer still counts as worn.
                    worn_ci = ci;
                    for (const auto w : wrappers)
                    {
                        worn_real_wrappers.insert(w);
                        if (auto nm = wrapper_inline_name(w); !nm.empty())
                            worn_real_names.insert(std::move(nm));
                    }
                }
            }
        }
        std::size_t kept_as_real = 0;
        {
            std::scoped_lock lk(s_map_mtx);
            for (std::size_t ci = 0; ci < 3; ++ci)
            {
                for (auto w : s_pending_stale_per_char[ci])
                {
                    // Still installed by the new set -> not stale. Both ledgers count: a slot can be re-filled either
                    // by a substitution (target set) or by re-equipping the item as itself (direct-fake set).
                    if (s_target_wrappers_per_char[ci].find(w) != s_target_wrappers_per_char[ci].end())
                        continue;
                    if (s_direct_fakes_per_char[ci].find(w) != s_direct_fakes_per_char[ci].end())
                        continue;
                    // Worn as the real item of a released slot -> live, not stale. Without this the sweep detaches the
                    // real item the apply just restored, whenever the carrier of a direct fake is that real item.
                    if (ci == worn_ci &&
                        (worn_real_wrappers.contains(w) ||
                         (!worn_real_names.empty() && worn_real_names.contains(wrapper_inline_name(w)))))
                    {
                        ++kept_as_real;
                        continue;
                    }
                    victims_per_char[ci].insert(w);
                    any = true;
                }
                s_pending_stale_per_char[ci].clear();
            }
        }
        if (kept_as_real > 0)
        {
            DMK::log().debug(
                "[prefab-swap] post-apply sweep: kept {} parked wrapper(s) worn as real items on released slot(s)",
                kept_as_real
            );
        }
        if (!any)
            return;

        std::size_t unlinked = 0;
        std::size_t attempted = 0;
        sweep_stale_visuals("post-apply", victims_per_char, unlinked, attempted);
        if (attempted > 0)
        {
            DMK::log().debug(
                "[prefab-swap] post-apply stale sweep: unlinked {} record(s) from {} orphaned visual(s)",
                unlinked,
                attempted
            );
        }
    }

    void notify_apply_finished(const std::uint16_t (&itemIds)[5])
    {
        // Report the census, but leave it ARMED - see notify_apply_starting. Emitted before the `!s_active`
        // early-out below, because the most interesting case - a slot that renders untransmogged - can be one
        // where the swap never activated at all.
        log_census("apply");
        // Sweep BEFORE the s_active gate: a cleanup-only pass (every slot cleared) deactivates, and its parked
        // wrappers still have to be removed.
        //
        // The detach leaves null-owner holes in the node's claim vector, which the engine walks unguarded and
        // faults on when it dereferences `entry+0x08`. sweep_stale_visuals compacts the vector right after the
        // detach, which is what makes this safe to run.
        sweep_pending_stale();

        if (!s_active.load(std::memory_order_acquire))
            return;
        std::scoped_lock lk(s_last_apply_mtx);
        std::memcpy(s_last_apply_items, itemIds, sizeof(s_last_apply_items));
        s_last_apply_valid = true;
    }

    /**
     * @brief Rebuild the target table from the preset when its stamp no longer matches the world and character.
     * @details A reader can run on the engine's part-build thread. The common path compares the stamp.
     *          A world change drops unsaved picks and restores the active preset for the new body.
     */
    static void ensure_target_table_current() noexcept
    {
        const auto world_gen = CDCore::world_generation();
        const auto active_idx = s_active_char_idx.load(std::memory_order_acquire);
        if (active_idx < 1 || active_idx > 3)
            return;

        // A cold start can expose native names before the item table supplies carrier sources.
        // An early stamp suppresses the retry after the complete catalog arrives.
        if (!s_sources_ready.load(std::memory_order_acquire))
            return;

        {
            std::scoped_lock lk(s_target_table_stamp_mtx);
            if (s_target_table_world_gen == world_gen && s_target_table_char_idx == active_idx)
                return;

            // Stamp BEFORE rebuilding. The rebuild re-enters pws and can bind the active character, so a second
            // reader arriving mid-rebuild must not start its own.
            s_target_table_world_gen = world_gen;
            s_target_table_char_idx = active_idx;
        }

        resync_to_preset();
        PresetManager::instance().apply_to_state();
        (void)apply_selections_to_swap_map();

        DMK::log().info(
            "[prefab-swap] target table rebuilt for world {} char[{}] (uncommitted picks discarded)",
            world_gen,
            active_idx - 1
        );
    }

    std::uint32_t target_table_char_idx() noexcept
    {
        std::scoped_lock lk(s_target_table_stamp_mtx);
        return s_target_table_char_idx;
    }

    std::uintptr_t target_wrapper_for_slot(std::size_t slot_idx) noexcept
    {
        if (slot_idx >= Transmog::SLOT_COUNT)
            return 0;

        // Never serve a table that belongs to a different world or character - see ensure_target_table_current.
        ensure_target_table_current();

        const auto active_idx = s_active_char_idx.load(std::memory_order_acquire);
        if (active_idx < 1 || active_idx > 3)
            return 0;
        std::scoped_lock lk(s_map_mtx);
        return s_slot_target_wrapper_per_char[active_idx - 1][slot_idx];
    }

    std::uintptr_t target_wrapper_for_socket(std::size_t slot_idx, std::uintptr_t source_wrapper) noexcept
    {
        if (slot_idx >= Transmog::SLOT_COUNT)
            return 0;

        // Never serve a table that belongs to a different world or character - see ensure_target_table_current.
        ensure_target_table_current();

        const auto active_idx = s_active_char_idx.load(std::memory_order_acquire);
        if (active_idx < 1 || active_idx > 3)
            return 0;
        const auto ci = static_cast<std::size_t>(active_idx - 1);

        // wrapper_inline_name is a guarded memory read and takes no lock, so both names can be read under the map lock.
        const std::string src_name = DMK::memory::is_plausible_ptr(DMK::Address{source_wrapper})
                                         ? wrapper_inline_name(source_wrapper)
                                         : std::string{};

        std::scoped_lock lk(s_map_mtx);
        const auto primary = s_slot_target_wrapper_per_char[ci][slot_idx];
        if (primary == 0 || src_name.empty())
            return primary;

        // The SLOT decides the item and the source mesh decides only the side. The swap map is deliberately not
        // consulted here: it is keyed by source mesh, and a paired slot's carriers are the real items, which the
        // engine re-seats between the two sockets on its own equips. A map answer would move each target with its
        // carrier and the pair would swap ears. Pinned to the socket, Earring1 stays on its ear whatever sits under it.
        const auto side = s_slot_side_target_wrapper_per_char[ci][slot_idx];
        if (side != 0)
        {
            const auto src_side = side_suffix_of(src_name);
            const std::string primary_name = wrapper_inline_name(primary);
            const auto tgt_side = side_suffix_of(primary_name);
            if (!src_side.empty() && !tgt_side.empty() && src_side != tgt_side)
                return side;
        }
        return primary;
    }

    void resync_to_preset() noexcept
    {
        // A save load must discard unsaved picks before the preset restores each character.
        std::scoped_lock lock(s_catalog_mtx);
        s_targets.fill(EMPTY_SELECTION);
    }

    void rebuild_target_table() noexcept
    {
        // Unconditional, unlike ensure_armed_for_slot_apply, which bails when no explicit pick exists. The table is
        // also fed by targets DERIVED from each slot's item, so it has to be rebuilt even with no picks at all -
        // otherwise it keeps whatever the last world left in it, and the slot comes up wearing the stale target.
        (void)apply_selections_to_swap_map();
    }

    void park_slot_target_for_sweep(std::uint16_t prev_item_id) noexcept
    try
    {
        if (prev_item_id == 0)
            return;

        const auto active_idx = s_active_char_idx.load(std::memory_order_acquire);
        if (active_idx < 1 || active_idx > 3)
            return; // no character bound - nothing to attribute the parked wrappers to
        const auto ci = static_cast<std::size_t>(active_idx - 1);

        std::unordered_set<std::uintptr_t> wrappers;
        collect_wrappers_for_item(prev_item_id, wrappers);
        if (wrappers.empty())
            return;

        {
            std::scoped_lock lk(s_map_mtx);
            s_pending_stale_per_char[ci].insert(wrappers.begin(), wrappers.end());
        }
        DMK::log().debug(
            "[prefab-swap] slot-apply: parked {} wrapper(s) of replaced target {:#06x}",
            wrappers.size(),
            prev_item_id
        );
    }
    catch (const std::exception &error)
    {
        (void)DMK::log().try_log(DMK::LogLevel::Warning, "[prefab-swap] Stale wrapper lookup failed: {}", error.what());
    }

    void sweep_after_slot_apply() noexcept
    {
        sweep_pending_stale();
    }

    /**
     * @brief Detach and unlink every visual LT installed, on every body it installed to.
     *
     * Shared by the apply-time deactivate and by shutdown. Shutdown matters for the dev hot-reload path: a reloaded
     * Logic DLL starts with empty target sets and no captured body, so it cannot identify anything as "ours" and the
     * installed meshes stay attached until a save reload rebuilds the body. The sweep on the way out, while that
     * knowledge still exists, is the only point where it can run.
     */
    static void sweep_stale_visuals(
        std::string_view reason,
        const std::unordered_set<std::uintptr_t> *src_per_char,
        std::size_t &unlinked,
        std::size_t &attempted
    ) noexcept
    {
        // Stale-visual sweep. The SubstRecord reverse-write above is structurally unable to do this: its `dest_addr`
        // is `on_struct_copy`'s `a1`, which is a slot in a STAGING VECTOR on the caller's stack - that frame has long
        // since returned by the time we get here, so `revert_one_subst` never validates and `reverted` is always 0.
        //
        // Unlink the wrappers LT actually installed, from the body they were installed on, using the engine's own
        // per-wrapper unlink. That needs neither `SafeTearDown` nor a synthesized NaturalPipeline call.
        if (s_orig_unlink_by_wrapper)
        {
            // Only the character this pass belongs to. Sweeping every bucket let an apply for one protagonist detach
            // on another's body. A "shutdown" reason is the exception, where every body is genuinely going away.
            const auto sweep_idx = s_active_char_idx.load(std::memory_order_acquire);
            const std::size_t sweep_ci =
                (sweep_idx >= 1 && sweep_idx <= 3) ? static_cast<std::size_t>(sweep_idx - 1) : 3;
            const bool all_chars = (src_per_char == nullptr); // shutdown sweep

            for (std::size_t ci = 0; ci < 3; ++ci)
            {
                if (!all_chars && sweep_ci < 3 && ci != sweep_ci)
                    continue;

                std::vector<std::uintptr_t> bodies;
                {
                    std::scoped_lock lk(s_body_node_mtx);
                    bodies.assign(s_body_nodes_per_char[ci].begin(), s_body_nodes_per_char[ci].end());
                }
                for (const auto body : bodies)
                {
                    if (!DMK::memory::is_plausible_ptr(DMK::Address{body}))
                        continue; // never observed assembling - nothing to unlink from

                    std::unordered_set<std::uintptr_t> targets;
                    if (src_per_char)
                    {
                        targets = src_per_char[ci];
                    }
                    else
                    {
                        std::scoped_lock lk(s_map_mtx);
                        targets = s_target_wrappers_per_char[ci];
                        // Shutdown has to take direct fakes with it too - a reloaded Logic DLL starts with empty
                        // ledgers and can no longer identify them as ours.
                        targets.insert(s_direct_fakes_per_char[ci].begin(), s_direct_fakes_per_char[ci].end());
                    }
                    if (targets.empty())
                        continue;

                    // Resolve each target wrapper to its NAME once, so attached records can be matched by identity OR
                    // by name. A prefab has several live wrapper instances in this binary (the `_indexNN` helm variants
                    // and the ready-list instances the catalog cannot name are both examples), so the instance LT
                    // installed into the swap map is frequently NOT the instance sitting in the attached record.
                    std::unordered_set<std::string> target_names;
                    for (auto t : targets)
                    {
                        if (auto name = wrapper_inline_name(t); !name.empty())
                            target_names.insert(std::move(name));
                        else if (const auto prefab = prefab_for_wrapper(t))
                            target_names.insert(prefab->name);
                    }

                    // Enumerate what is ACTUALLY attached and unlink through each record's OWN identity pointer. Our
                    // swap-map wrapper instead makes the engine's content-keyed walk miss the real record, or match
                    // some other one, so the unlink count is non-zero while the stale mesh stays on screen.
                    const auto data = DMK::memory::read<std::uint64_t>(DMK::Address{body + 0x58}).value_or(0);
                    const auto count = DMK::memory::read<std::uint32_t>(DMK::Address{body + 0x60}).value_or(0);
                    if (!DMK::memory::is_plausible_ptr(DMK::Address{data}) || count == 0 || count > 256)
                        continue;

                    std::vector<std::uintptr_t> victims;
                    for (std::uint32_t i = 0; i < count; ++i)
                    {
                        // 16-byte entries. The record pointer is the SECOND qword.
                        const auto rec =
                            DMK::memory::read<std::uint64_t>(DMK::Address{data + static_cast<std::size_t>(i) * 16 + 8})
                                .value_or(0);
                        if (!DMK::memory::is_plausible_ptr(DMK::Address{rec}))
                            continue;
                        const auto ident = DMK::memory::read<std::uint64_t>(DMK::Address{rec + 0x40}).value_or(0);
                        if (!DMK::memory::is_plausible_ptr(DMK::Address{ident}))
                            continue;
                        const bool by_ptr = targets.find(static_cast<std::uintptr_t>(ident)) != targets.end();
                        bool by_name = false;
                        if (!by_ptr && !target_names.empty())
                        {
                            // Read the attached instance's own name - it is frequently NOT a catalog instance.
                            auto nm = wrapper_inline_name(static_cast<std::uintptr_t>(ident));
                            by_name = !nm.empty() && target_names.find(nm) != target_names.end();
                        }
                        if (by_ptr || by_name)
                        {
                            // Offer the CANONICAL wrapper, never the attached record's identity.
                            //
                            // The engine's erase does not search the claim vector by pointer. It first resolves the
                            // wrapper to that prefab's key list through a global registry, then binary-searches by key.
                            // A wrapper that is not the registered canonical instance is absent from that registry, so
                            // the lookup fails, the key list comes back empty, and the erase removes NOTHING - which
                            // is the `claims N->N` this sweep has reported all along.
                            //
                            // It also explains why the detach never retracted anything: NaturalPipeline gates its
                            // commit on the erase having matched, so a lookup miss makes the whole call a no-op.
                            //
                            // A pointer match is already a catalog wrapper (the canonical instance). A name match is
                            // not
                            // - the attached record usually carries its own instance - so resolve that back to the
                            // catalog before offering it, and fall back to the identity only when no canonical instance
                            // is known, which is no worse than what this did before.
                            std::uintptr_t canonical = by_ptr ? static_cast<std::uintptr_t>(ident) : 0;
                            if (canonical == 0)
                            {
                                const auto nm = wrapper_inline_name(static_cast<std::uintptr_t>(ident));
                                const auto catalog = catalog_snapshot();
                                const int index = catalog ? index_of(*catalog, nm) : -1;
                                if (index >= 0)
                                {
                                    const auto wrapper = (*catalog)[index].wrappers.front();
                                    if (DMK::memory::is_plausible_ptr(DMK::Address{wrapper}))
                                        canonical = wrapper;
                                }
                            }
                            victims.push_back(canonical != 0 ? canonical : static_cast<std::uintptr_t>(ident));
                        }
                    }

                    if (victims.empty())
                    {
                        // Nothing we were asked to remove is present in the attached-record vector. Report what IS
                        // there, once per distinct shape: a wrapper we cannot find is indistinguishable from one
                        // attached somewhere this enumeration does not reach, and those need different fixes.
                        std::string want;
                        for (const auto &n : target_names)
                            want += (want.empty() ? "" : ", ") + n;
                        std::string have;
                        for (std::uint32_t i = 0; i < count && i < SWEEP_ENUMERATION_CAP; ++i)
                        {
                            const auto rec = DMK::memory::read<std::uint64_t>(
                                                 DMK::Address{data + static_cast<std::size_t>(i) * 16 + 8}
                            )
                                                 .value_or(0);
                            if (!DMK::memory::is_plausible_ptr(DMK::Address{rec}))
                                continue;
                            const auto ident = DMK::memory::read<std::uint64_t>(DMK::Address{rec + 0x40}).value_or(0);
                            auto nm = wrapper_inline_name(static_cast<std::uintptr_t>(ident));
                            if (!nm.empty())
                                have += (have.empty() ? "" : ", ") + nm;
                        }
                        bool fresh = false;
                        {
                            std::scoped_lock lk(s_claim_log_mtx);
                            fresh = s_claim_logged.insert("MISS|" + want).second;
                        }

                        // Say which of the two cases this is, instead of warning about both.
                        //
                        // Victims are matched by POINTER **or** by NAME above, so an empty victim list means none of
                        // the wanted meshes is on this body under either identity. When the enumeration also covered
                        // every attached record, that is a proof of absence: there is nothing to retract and the sweep
                        // received targets that were registered but never installed on this body. The parked
                        // set carries no provenance, so it cannot tell the two apart. That is routine and must not
                        // read as a failure.
                        //
                        // A TRUNCATED enumeration is the case worth a warning: the wrapper can be attached beyond
                        // the records examined, and then a stale mesh really is left on screen.
                        const bool enumeration_complete = count <= SWEEP_ENUMERATION_CAP;
                        if (fresh)
                        {
                            auto &lg = DMK::log();
                            if (enumeration_complete)
                                lg.debug(
                                    "[prefab-swap] sweep no-op ({}): none of [{}] is attached to body 0x{:X} "
                                    "({} record(s), all examined) - nothing to retract",
                                    reason,
                                    want,
                                    body,
                                    count
                                );
                            else
                                lg.warning(
                                    "[prefab-swap] sweep MISS ({}): wanted [{}] but body 0x{:X} has [{}] "
                                    "- enumeration stopped at {} of {} records, so absence is NOT proven",
                                    reason,
                                    want,
                                    body,
                                    have,
                                    SWEEP_ENUMERATION_CAP,
                                    count
                                );
                        }
                        continue;
                    }
                    attempted += victims.size();

                    // Detach FIRST via a synthesized NaturalPipeline call - this is what actually stops the mesh
                    // rendering. One list holding every victim wrapper, plus the empty second list SafeTearDown passes.
                    std::vector<NatpipeEntry16> entries;
                    entries.reserve(victims.size());
                    for (auto v : victims)
                        entries.push_back(NatpipeEntry16{v, 0});

                    NatpipeContainer list{
                        entries.data(),
                        static_cast<std::uint32_t>(entries.size()),
                        static_cast<std::uint32_t>(entries.size()),
                    };
                    NatpipeContainer empty{
                        nullptr,
                        0,
                        0,
                    };

                    // Removal is UnlinkByWrapper alone - it IS the engine's claim erase.
                    //
                    // Given a wrapper it resolves that prefab's key list, binary-searches the claim vector, and for
                    // each match releases the owner, shifts the tail down and decrements the count. The vector's
                    // invariant is maintained by construction.
                    //
                    // Deliberately NO synthesized NaturalPipeline detach ahead of it. That removed nothing in any
                    // measurement, and it nulled owners in place without touching the count - leaving holes the engine
                    // walks unguarded, which crashes on a preset switch. The engine function also returns void, so any
                    // "unlink count" taken from it is not a real number.
                    //
                    // Detach first - this is what retracts the REALIZED part. Erasing the claim afterwards is
                    // bookkeeping. On its own it drops the claim count and leaves the mesh on screen.
                    //
                    // The detach nulls the owner at `entry+0x08`, which makes that entry unmatchable by the erase below
                    // (it compares `owner+0x40`) and leaves a hole the engine's unguarded walk faults on. The
                    // compaction at the end closes exactly those holes, which is what makes running both safe.
                    const auto detach_rc = call_natpipe_outer_seh(body, &list, &empty);

                    // Claim count either side of the erase. The engine function returns void, so the ONLY way to see
                    // whether it matched anything is whether the vector shrank.
                    const auto claims_before = DMK::memory::read<std::uint32_t>(DMK::Address{body + 0x60}).value_or(0);

                    std::size_t erased = 0;
                    for (auto v : victims)
                    {
                        std::uintptr_t wrapper_var = v; // engine dereferences twice - pass the ADDRESS of a local
                        call_unlink_by_wrapper_seh(body, &wrapper_var);
                        ++erased;
                    }
                    unlinked += erased;

                    const auto claims_after = DMK::memory::read<std::uint32_t>(DMK::Address{body + 0x60}).value_or(0);

                    // Belt and braces: if anything still left a null-owner hole, close it before the engine walks it.
                    const auto dropped = compact_claim_vector(body);

                    DMK::log().debug(
                        "[prefab-swap] stale-erase ({}): {} wrapper(s) offered on body 0x{:X} detachRc={} "
                        "claims {}->{} compacted={}",
                        reason,
                        erased,
                        body,
                        detach_rc,
                        claims_before,
                        claims_after,
                        dropped
                    );
                } // per-body
            }
        }
    }

    void deactivate_for_clear()
    {
        if (!s_active.load(std::memory_order_acquire))
            return;
        s_active.store(false, std::memory_order_release);

        // Flush dye-injector counters before the natpipe hook tears down the swap. The injector itself is stateless
        // across teardown (per-slot state is thread-local and consumed once per slotpop), but the counter dump helps
        // post-mortem when diagnosing missing dye records.
        Transmog::dye_record_inject::restore_all();

        auto &logger = DMK::log();

        // Reverse-write every record we substituted: restore its ORIGINAL source wrapper and release the refcount bump
        // the install did on the target. This is the cleanup the SubstRecord ledger exists for (see its doc-block).
        // The natural-pipeline hook only unlinks a target during ACTIVE re-assembly of that slot on the active
        // character, so a DROPPED swap (preset -> none) or a CROSS-CHARACTER teardown never routes through it. The
        // target wrapper then orphans in the scene graph and leaks its refcount, which climbs with every repeated
        // apply. A drain of the ledger here detaches those orphans.
        //
        // Per-record safety, which is why this is immune to the cross-talk a broader unlink hook causes: each
        // SubstRecord carries its OWN dest_addr and orig_wrapper, so the restore is always correct even when characters
        // share a carrier/source. It is self-validating. A record reverts ONLY when its slot STILL holds one of our
        // target wrappers, so a freed / reused / re-substituted record fails that test and is skipped. Every raw
        // access runs through a guarded read or write.
        std::vector<SubstRecord> drained_records;
        {
            std::scoped_lock lk(s_subst_log_mtx);
            drained_records.swap(s_subst_log);
        }
        std::unordered_set<std::uintptr_t> our_targets;
        {
            std::scoped_lock lk(s_map_mtx);
            for (const auto &s : s_target_wrappers_per_char)
                our_targets.insert(s.begin(), s.end());
        }
        std::size_t reverted = 0;
        for (const auto &r : drained_records)
            if (revert_one_subst(r.dest_addr, r.orig_wrapper, our_targets))
                ++reverted;

        // Swap map and target-wrapper sets are PRESERVED for instant re-activation. Only the per-install substitution
        // ledger (drained above) is consumed. A re-arm substitutes fresh records via on_struct_copy.
        // Park the currently-installed set rather than sweeping it now - see s_pending_stale_per_char.
        std::size_t unlinked = 0;
        std::size_t attempted = 0;
        {
            std::scoped_lock lk(s_map_mtx);
            const auto active_idx_now = s_active_char_idx.load(std::memory_order_acquire);
            const std::size_t active_ci =
                (active_idx_now >= 1 && active_idx_now <= 3) ? static_cast<std::size_t>(active_idx_now - 1) : 3;
            for (std::size_t ci = 0; ci < 3; ++ci)
            {
                // ONLY the character being applied. Parking every bucket scheduled the OTHER characters' installed
                // targets for removal, and the sweep then detached them from their own bodies - an apply for one
                // protagonist stripped the others on load.
                if (active_ci < 3 && ci != active_ci)
                    continue;

                s_pending_stale_per_char[ci].insert(
                    s_target_wrappers_per_char[ci].begin(),
                    s_target_wrappers_per_char[ci].end()
                );
                // Direct fakes park on the same terms: the apply that follows re-registers whichever ones are still
                // selected, so anything left unclaimed falls out as an orphan.
                s_pending_stale_per_char[ci].insert(
                    s_direct_fakes_per_char[ci].begin(),
                    s_direct_fakes_per_char[ci].end()
                );
                s_direct_fakes_per_char[ci].clear();
                // Clear the installed set as well. Nothing is installed once this returns: an install pass rebuilds it
                // immediately in apply_selections_to_swap_map, and a cleanup-only pass (a "None" preset, or Clear)
                // has no rebuild at all.
                //
                // A populated set breaks hiding: the post-apply sweep takes "parked MINUS still-installed", and on a
                // cleanup pass the still-installed set is a stale copy of the parked set, so the subtraction cancels
                // every victim and nothing is detached. Shutdown escapes that because it sweeps the installed set
                // directly rather than the difference.
                s_target_wrappers_per_char[ci].clear();
            }
        }

        logger.info(
            "[prefab-swap] DEACTIVATED - reverted {} substitution(s); stale-sweep unlinked {} record(s) from "
            "{} target(s); swap map RETAINED for next activation.",
            reverted,
            unlinked,
            attempted
        );
    }

} // namespace Transmog::prefab_wrapper_swap
