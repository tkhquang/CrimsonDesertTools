#include "rt_shadow_fix.hpp"
#include "shared_state.hpp"
#include "visibility_write.hpp"

#include <DetourModKit/hook.hpp>
#include <DetourModKit/memory.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace EquipHide
{
    namespace
    {
        // Engine objects share one owner link at +0x10: a component points at its owning pa::SceneObjectClient, and a
        // scene object points at its parent. The character root scene object has a null parent. To re-verify, compare
        // a part component's +0x10 with the scene object the proxy at component+0x1C8 holds through its handle at
        // +0x38. The proxy update passes that same scene object as the first argument of the render-data rebuild.
        constexpr std::ptrdiff_t OWNER_OFFSET = 0x10;

        // Parent links followed from a part's scene object toward its character root. A part's scene object sits one
        // link below the root, so the bound only stops a walk through a corrupt or cyclic chain.
        constexpr int MAX_OWNER_HOPS = 4;

        // vis_ctrl -> character root scene object, the chain EquipVisCheck walks itself. To re-verify, read the
        // instructions after the hooked EquipVisCheck load: `mov rax, [rbx+0x88] ; mov rcx, [rax+0x130] ;
        // mov rax, [rcx] ; mov rcx, [rax+0x8]`. The handle target points 0x28 into the component that holds the part
        // manager, so that component's owner, the root, sits at target - 0x28 + OWNER_OFFSET.
        constexpr std::ptrdiff_t CCC_TO_PART_MANAGER_CELL_OFFSET = 0x130;
        constexpr std::ptrdiff_t HANDLE_TO_TARGET_OFFSET = 0x8;
        constexpr std::ptrdiff_t HANDLE_TARGET_BIAS = 0x28;
        constexpr std::array<std::ptrdiff_t, 5> VIS_CTRL_TO_ROOT_CHAIN{
            static_cast<std::ptrdiff_t>(VIS_CTRL_TO_CCC_OFFSET),
            CCC_TO_PART_MANAGER_CELL_OFFSET,
            0,
            HANDLE_TO_TARGET_OFFSET,
            OWNER_OFFSET - HANDLE_TARGET_BIAS,
        };

        // CharacterRenderProxy flag byte, pinned by every SKINNED_MESH_OPACITY_ZERO_EDGE_CANDIDATES row. The proxy
        // update calls the render-data rebuild only while bit 0x04 is set (`test byte [rbp], 0x4` ahead of the call),
        // and the rebuild clears the bit before it returns.
        constexpr std::ptrdiff_t PROXY_FLAGS_OFFSET = 0xC9;
        constexpr std::uint8_t PROXY_FLAG_REBUILD_RENDER_DATA = 0x04;

        /**
         * @brief True when @p scene_object, or a parent within MAX_OWNER_HOPS links, is the root scene object of a
         *        character this mod tracks.
         * @details The roots come from the live vis_ctrl table on every call, so a respawned character never matches
         *          a stale cached root. The comparison never dereferences a root, so a stale vis_ctrl can only miss.
         */
        [[nodiscard]] bool owned_by_tracked_character(std::uintptr_t scene_object) noexcept
        {
            auto &ps = player_state();
            const int count = ps.count.load(std::memory_order_relaxed);
            std::array<std::uintptr_t, MAX_PROTAGONISTS> roots{};
            std::size_t root_count = 0;
            for (int i = 0; i < count && i < MAX_PROTAGONISTS; ++i)
            {
                const auto vc = ps.vis_ctrls[i].load(std::memory_order_relaxed);
                if (!vc)
                    continue;
                const auto root =
                    DMK::memory::walk(DMK::Address{vc}, VIS_CTRL_TO_ROOT_CHAIN)
                        .and_then([](DMK::Address leaf) { return DMK::memory::read<std::uintptr_t>(leaf); });
                if (root && DMK::memory::is_plausible_ptr(DMK::Address{*root}))
                    roots[root_count++] = *root;
            }
            const std::span<const std::uintptr_t> live_roots{roots.data(), root_count};
            if (live_roots.empty())
                return false;

            std::uintptr_t current = scene_object;
            for (int hop = 0;; ++hop)
            {
                if (!DMK::memory::is_plausible_ptr(DMK::Address{current}))
                    return false;
                if (std::ranges::find(live_roots, current) != live_roots.end())
                    return true;
                if (hop == MAX_OWNER_HOPS)
                    return false;
                const auto parent = DMK::memory::read<std::uintptr_t>(DMK::Address{current}.offset(OWNER_OFFSET));
                if (!parent)
                    return false;
                current = *parent;
            }
        }
    } // namespace

    void on_skinned_mesh_opacity_zero_edge(DMK::hook::MidContext &ctx) noexcept
    {
        if (!flag_rt_shadow_fix().load(std::memory_order_relaxed))
            return;

        // R14 holds the component and RAX the proxy the engine just loaded from it. Every ladder row pins both through
        // the `mov rax, [r14+d32]` ahead of the hooked store.
        const auto component = DMK::hook::gpr(ctx, DMK::hook::Gpr::R14);
        if (!DMK::memory::is_plausible_ptr(DMK::Address{component}))
            return;
        const auto owner = DMK::memory::read<std::uintptr_t>(DMK::Address{component}.offset(OWNER_OFFSET));
        if (!owner || !owned_by_tracked_character(*owner))
            return;

        // The engine updates this byte with the same non-atomic read-modify-write on this thread right after the hook
        // returns, so the hook adds no race that the engine's own store does not already carry.
        const DMK::Address flags_addr =
            DMK::Address{DMK::hook::gpr(ctx, DMK::hook::Gpr::Rax)}.offset(PROXY_FLAGS_OFFSET);
        const auto flags = DMK::memory::read<std::uint8_t>(flags_addr);
        if (flags && (*flags & PROXY_FLAG_REBUILD_RENDER_DATA) == 0)
            (void)DMK::memory::write_in_place(
                flags_addr,
                static_cast<std::uint8_t>(*flags | PROXY_FLAG_REBUILD_RENDER_DATA)
            );
    }

} // namespace EquipHide
