#include "rt_shadow_fix.hpp"
#include "shared_state.hpp"

#include <DetourModKit/error.hpp>
#include <DetourModKit/hook.hpp>
#include <DetourModKit/logger.hpp>
#include <DetourModKit/memory.hpp>
#include <DetourModKit/region.hpp>
#include <DetourModKit/scan.hpp>

#include <Windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace EquipHide
{
    namespace
    {
        inline constexpr std::ptrdiff_t SKINNED_MESH_VISIBLE_OFFSET = 0x58;
        inline constexpr std::ptrdiff_t SKINNED_MESH_OPACITY_OFFSET = 0xF4;
        inline constexpr std::ptrdiff_t PROXY_DIRTY_FLAGS_OFFSET = 0xC9;
        inline constexpr std::ptrdiff_t PROXY_RENDER_DATA_OFFSET = 0x1D8;
        inline constexpr std::ptrdiff_t RENDER_DATA_ACTIVE_RT_VERTS_OFFSET = 0x268;
        inline constexpr std::ptrdiff_t RENDER_DATA_ACTIVE_RT_SUBMESHES_OFFSET = 0x26C;
        inline constexpr std::ptrdiff_t RENDER_DATA_TOTAL_RT_VERTS_OFFSET = 0x2A8;
        inline constexpr std::ptrdiff_t RENDER_DATA_TOTAL_RT_SUBMESHES_OFFSET = 0x2AC;
        inline constexpr std::ptrdiff_t RENDER_DATA_LOD_OFFSET = 0x2B8;

        inline constexpr std::uint8_t DIRTY_BIT_REBUILD_CHAR_DATA = 0x04u;
        inline constexpr std::uint8_t DIRTY_BIT_RT_COUNT_SYNC = 0x08u;

        // Zeroed dummy material descriptor: offset 0x28 reads 0, steering RtSubmeshMatCheck onto the engine's own
        // non-RT exclusion branch without mutating shared game material structures.
        alignas(16) constexpr std::array<std::uint8_t, 64> s_zero_material{};

        using RebuildCharRenderDataFn = void(__fastcall *)(void *actor, void *proxy);
        std::atomic<RebuildCharRenderDataFn> s_original_rebuild_char_render_data{nullptr};

        std::atomic<bool> s_logged_excluded{false};
        std::atomic<bool> s_logged_dirty_mark{false};
        std::atomic<bool> s_logged_sync{false};

        constexpr auto PAT_RT_SUBMESH_MAT_CHECK =
            DMK::scan::Pattern::literal("E8 ?? ?? ?? ?? | 4D 8B 07 80 78 28 00 41 8B 40 30 8D 0C C0 0F 84");

        constexpr auto PAT_OPACITY_ZERO_CROSS = DMK::scan::Pattern::literal(
            "84 DB 0F 94 C1 45 84 ED 0F 94 C0 3A C1 74 1C 49 8B 86 C8 01 00 00 | "
            "80 88 C9 00 00 00 40 49 8B 86 C8 01 00 00 80 88 C9 00 00 00 80"
        );

        constexpr auto PAT_SKINNED_MESH_SHOW_HIDE = DMK::scan::Pattern::literal(
            "40 53 48 83 EC 20 48 8B 81 C8 01 00 00 48 8B D9 48 85 C0 74 29 80 78 15 01 74 23 | "
            "80 88 C9 00 00 00 02 ?? ?? ?? ?? ?? ?? ?? 80 88 C9 00 00 00 80 ?? ?? ?? ?? ?? ?? ?? "
            "80 88 C9 00 00 00 40"
        );

        constexpr auto PAT_REBUILD_CHAR_RENDER_DATA = DMK::scan::Pattern::literal(
            "48 8B C4 48 89 50 10 48 89 48 08 55 53 56 57 41 54 41 55 41 56 41 57 "
            "48 8D 68 A8 48 81 EC 18 01 00 00 C5 F8 ?? ?? ?? C5 F8 ?? ?? ?? 4C 8B FA 4C 8B E9 "
            "80 3D ?? ?? ?? ?? 00 75 0D F6 82 C9 00 00 00 04"
        );

        [[nodiscard]] bool is_valid_code_site(std::uintptr_t addr, const DMK::Region &host_image) noexcept
        {
            if (addr == 0 || !host_image.contains(DMK::Address{addr}))
                return false;
            return DMK::scan::is_likely_function_prologue(DMK::Address{addr});
        }

        [[nodiscard]] bool is_valid_function_entry(std::uintptr_t addr, const DMK::Region &host_image) noexcept
        {
            if (!is_valid_code_site(addr, host_image))
                return false;
            DWORD64 image_base = 0;
            const RUNTIME_FUNCTION *entry = RtlLookupFunctionEntry(static_cast<DWORD64>(addr), &image_base, nullptr);
            if (entry == nullptr)
                return true;
            return image_base + entry->BeginAddress == static_cast<DWORD64>(addr);
        }

        [[nodiscard]] std::uintptr_t
        scan_unique(const DMK::scan::Pattern &pat, const DMK::Region &host_image, const char *label)
        {
            auto &logger = DMK::log();
            const auto first = DMK::scan::scan(pat, host_image, 1, DMK::scan::Pages::Executable);
            if (!first)
            {
                logger.warning("RaytracingShadowFix: {} AOB scan failed ({})", label, first.error().message());
                return 0;
            }
            const auto second = DMK::scan::scan(pat, host_image, 2, DMK::scan::Pages::Executable);
            if (second)
            {
                logger.warning("RaytracingShadowFix: {} AOB matched multiple locations (expected 1)", label);
                return 0;
            }
            if (second.error().code != DMK::ErrorCode::NoMatch)
            {
                logger.warning(
                    "RaytracingShadowFix: {} uniqueness check failed ({})",
                    label,
                    second.error().message()
                );
                return 0;
            }
            return first->raw();
        }

        [[nodiscard]] bool scan_exact_pair(
            const DMK::scan::Pattern &pat,
            const DMK::Region &host_image,
            const char *label,
            std::uintptr_t &out1,
            std::uintptr_t &out2
        )
        {
            auto &logger = DMK::log();
            const auto first = DMK::scan::scan(pat, host_image, 1, DMK::scan::Pages::Executable);
            if (!first)
            {
                logger.warning("RaytracingShadowFix: {} hit #1 scan failed ({})", label, first.error().message());
                return false;
            }
            const auto second = DMK::scan::scan(pat, host_image, 2, DMK::scan::Pages::Executable);
            if (!second)
            {
                logger.warning("RaytracingShadowFix: {} hit #2 scan failed ({})", label, second.error().message());
                return false;
            }
            const auto third = DMK::scan::scan(pat, host_image, 3, DMK::scan::Pages::Executable);
            if (third)
            {
                logger.warning("RaytracingShadowFix: {} AOB matched >2 locations (expected 2)", label);
                return false;
            }
            if (third.error().code != DMK::ErrorCode::NoMatch)
            {
                logger.warning(
                    "RaytracingShadowFix: {} pair uniqueness check failed ({})",
                    label,
                    third.error().message()
                );
                return false;
            }
            out1 = first->raw();
            out2 = second->raw();
            return true;
        }

        void on_rt_submesh_mat_check(DMK::hook::MidContext &ctx)
        {
            if (!flag_rt_shadow_fix().load(std::memory_order_relaxed))
                return;

            const auto comp = DMK::hook::gpr(ctx, DMK::hook::Gpr::Rbp);
            if (!DMK::memory::is_plausible_ptr(DMK::Address{comp}))
                return;

            const auto vis = DMK::memory::read<std::uint8_t>(DMK::Address{comp}.offset(SKINNED_MESH_VISIBLE_OFFSET));
            const auto opacity = DMK::memory::read<float>(DMK::Address{comp}.offset(SKINNED_MESH_OPACITY_OFFSET));
            if (!vis || !opacity)
                return;

            if (*vis == 0u || *opacity <= 0.0f)
            {
                DMK::hook::gpr(ctx, DMK::hook::Gpr::Rax) = reinterpret_cast<std::uintptr_t>(s_zero_material.data());
                if (!s_logged_excluded.exchange(true, std::memory_order_relaxed))
                {
                    (void)DMK::log().try_log(
                        DMK::LogLevel::Info,
                        "RaytracingShadowFix: excluded hidden SkinnedMeshComponent from RT TLAS (comp=0x{:X}, vis={}, opacity={:.3f})",
                        comp,
                        static_cast<unsigned>(*vis),
                        *opacity
                    );
                }
            }
        }

        void mark_proxy_rebuild_dirty(std::uintptr_t proxy) noexcept
        {
            if (!DMK::memory::is_plausible_ptr(DMK::Address{proxy}))
                return;

            const auto flags_addr = DMK::Address{proxy}.offset(PROXY_DIRTY_FLAGS_OFFSET);
            const auto cur = DMK::memory::read<std::uint8_t>(flags_addr);
            if (!cur)
                return;

            if ((*cur & DIRTY_BIT_REBUILD_CHAR_DATA) == 0u)
            {
                const auto next = static_cast<std::uint8_t>(*cur | DIRTY_BIT_REBUILD_CHAR_DATA);
                (void)DMK::memory::write_in_place<std::uint8_t>(flags_addr, next);
                if (!s_logged_dirty_mark.exchange(true, std::memory_order_relaxed))
                {
                    (void)DMK::log().try_log(
                        DMK::LogLevel::Info,
                        "RaytracingShadowFix: marked CharacterRenderProxy dirty for rebuild (proxy=0x{:X}, flags 0x{:02X} -> 0x{:02X})",
                        proxy,
                        static_cast<unsigned>(*cur),
                        static_cast<unsigned>(next)
                    );
                }
            }
        }

        void on_opacity_zero_cross(DMK::hook::MidContext &ctx)
        {
            if (!flag_rt_shadow_fix().load(std::memory_order_relaxed))
                return;
            mark_proxy_rebuild_dirty(DMK::hook::gpr(ctx, DMK::hook::Gpr::Rax));
        }

        void on_skinned_mesh_show_hide(DMK::hook::MidContext &ctx)
        {
            if (!flag_rt_shadow_fix().load(std::memory_order_relaxed))
                return;
            mark_proxy_rebuild_dirty(DMK::hook::gpr(ctx, DMK::hook::Gpr::Rax));
        }

        void __fastcall on_rebuild_char_render_data(void *actor, void *proxy)
        {
            const auto trampoline = s_original_rebuild_char_render_data.load(std::memory_order_acquire);
            if (!trampoline)
                return;
            trampoline(actor, proxy);

            if (!flag_rt_shadow_fix().load(std::memory_order_relaxed))
                return;

            const auto proxy_addr = reinterpret_cast<std::uintptr_t>(proxy);
            if (!DMK::memory::is_plausible_ptr(DMK::Address{proxy_addr}))
                return;

            const auto rd_opt =
                DMK::memory::read<std::uintptr_t>(DMK::Address{proxy_addr}.offset(PROXY_RENDER_DATA_OFFSET));
            if (!rd_opt || !DMK::memory::is_plausible_ptr(DMK::Address{*rd_opt}))
                return;

            const DMK::Address rd{*rd_opt};
            const auto lod = DMK::memory::read<std::uint8_t>(rd.offset(RENDER_DATA_LOD_OFFSET));
            const auto total_verts = DMK::memory::read<std::uint32_t>(rd.offset(RENDER_DATA_TOTAL_RT_VERTS_OFFSET));
            const auto total_submeshes =
                DMK::memory::read<std::uint32_t>(rd.offset(RENDER_DATA_TOTAL_RT_SUBMESHES_OFFSET));
            const auto cur_verts = DMK::memory::read<std::uint32_t>(rd.offset(RENDER_DATA_ACTIVE_RT_VERTS_OFFSET));
            const auto cur_submeshes =
                DMK::memory::read<std::uint32_t>(rd.offset(RENDER_DATA_ACTIVE_RT_SUBMESHES_OFFSET));

            if (!lod || !total_verts || !total_submeshes || !cur_verts || !cur_submeshes)
                return;

            const std::uint32_t want_verts = (*lod == 0u) ? *total_verts : 0u;
            const std::uint32_t want_submeshes = (*lod == 0u) ? *total_submeshes : 0u;

            if (*cur_verts != want_verts || *cur_submeshes != want_submeshes)
            {
                (void)DMK::memory::write_in_place<std::uint32_t>(
                    rd.offset(RENDER_DATA_ACTIVE_RT_VERTS_OFFSET),
                    want_verts
                );
                (void)DMK::memory::write_in_place<std::uint32_t>(
                    rd.offset(RENDER_DATA_ACTIVE_RT_SUBMESHES_OFFSET),
                    want_submeshes
                );

                const auto flags_addr = DMK::Address{proxy_addr}.offset(PROXY_DIRTY_FLAGS_OFFSET);
                if (const auto flags = DMK::memory::read<std::uint8_t>(flags_addr); flags)
                {
                    (void)DMK::memory::write_in_place<std::uint8_t>(
                        flags_addr,
                        static_cast<std::uint8_t>(*flags | DIRTY_BIT_RT_COUNT_SYNC)
                    );
                }

                if (!s_logged_sync.exchange(true, std::memory_order_relaxed))
                {
                    (void)DMK::log().try_log(
                        DMK::LogLevel::Info,
                        "RaytracingShadowFix: synced active RT counts (lod={}, verts {} -> {}, submeshes {} -> {})",
                        static_cast<unsigned>(*lod),
                        *cur_verts,
                        want_verts,
                        *cur_submeshes,
                        want_submeshes
                    );
                }
            }
        }
    } // namespace

    void install_rt_shadow_fix(DMK::hook::HookStack &hooks)
    {
        auto &logger = DMK::log();
        const DMK::Region host_image = DMK::Region::host();

        const auto rt_submesh_addr = scan_unique(PAT_RT_SUBMESH_MAT_CHECK, host_image, "RtSubmeshMatCheck");
        const auto opacity_cross_addr = scan_unique(PAT_OPACITY_ZERO_CROSS, host_image, "OpacityZeroCross");
        std::uintptr_t show_addr = 0;
        std::uintptr_t hide_addr = 0;
        const bool show_hide_ok =
            scan_exact_pair(PAT_SKINNED_MESH_SHOW_HIDE, host_image, "SkinnedMeshShowHide", show_addr, hide_addr);
        const auto rebuild_addr = scan_unique(PAT_REBUILD_CHAR_RENDER_DATA, host_image, "RebuildCharRenderData");

        if (!is_valid_code_site(rt_submesh_addr, host_image) ||
            !is_valid_code_site(opacity_cross_addr, host_image) || !show_hide_ok ||
            !is_valid_code_site(show_addr, host_image) || !is_valid_code_site(hide_addr, host_image) ||
            !is_valid_function_entry(rebuild_addr, host_image))
        {
            logger.warning("RaytracingShadowFix: AOB resolution failed, RT shadow fix disabled");
            return;
        }

        auto rt_submesh_hook = DMK::hook::mid_at(
            DMK::hook::MidRequest{
                .name = "RtSubmeshMatCheck",
                .target = DMK::Address{rt_submesh_addr},
            },
            &on_rt_submesh_mat_check
        );
        if (!rt_submesh_hook)
        {
            logger.warning("RaytracingShadowFix: RtSubmeshMatCheck hook failed: {}", rt_submesh_hook.error().message());
            return;
        }

        auto rebuild_hook = DMK::hook::inline_at(
            DMK::hook::InlineRequest{
                .name = "RebuildCharRenderData",
                .target = DMK::Address{rebuild_addr},
            },
            &on_rebuild_char_render_data
        );
        if (!rebuild_hook)
        {
            logger.warning("RaytracingShadowFix: RebuildCharRenderData hook failed: {}", rebuild_hook.error().message());
            return;
        }

        auto opacity_cross_hook = DMK::hook::mid_at(
            DMK::hook::MidRequest{
                .name = "OpacityZeroCross",
                .target = DMK::Address{opacity_cross_addr},
            },
            &on_opacity_zero_cross
        );
        if (!opacity_cross_hook)
        {
            logger.warning("RaytracingShadowFix: OpacityZeroCross hook failed: {}", opacity_cross_hook.error().message());
            return;
        }

        auto show_hook = DMK::hook::mid_at(
            DMK::hook::MidRequest{
                .name = "SkinnedMeshOnShow",
                .target = DMK::Address{show_addr},
            },
            &on_skinned_mesh_show_hide
        );
        if (!show_hook)
        {
            logger.warning("RaytracingShadowFix: SkinnedMeshOnShow hook failed: {}", show_hook.error().message());
            return;
        }

        auto hide_hook = DMK::hook::mid_at(
            DMK::hook::MidRequest{
                .name = "SkinnedMeshOnHide",
                .target = DMK::Address{hide_addr},
            },
            &on_skinned_mesh_show_hide
        );
        if (!hide_hook)
        {
            logger.warning("RaytracingShadowFix: SkinnedMeshOnHide hook failed: {}", hide_hook.error().message());
            return;
        }

        s_original_rebuild_char_render_data.store(
            rebuild_hook->original<RebuildCharRenderDataFn>(),
            std::memory_order_release
        );

        std::vector<DMK::hook::Hook> armed_hooks;
        armed_hooks.reserve(5);

        auto try_arm = [&](DMK::hook::Hook &&hook, const char *label) -> bool
        {
            if (auto armed = hook.enable(); !armed)
            {
                logger.warning("RaytracingShadowFix: {} could not be armed: {}", label, armed.error().message());
                while (!armed_hooks.empty())
                    armed_hooks.pop_back();
                s_original_rebuild_char_render_data.store(nullptr, std::memory_order_release);
                return false;
            }
            armed_hooks.push_back(std::move(hook));
            return true;
        };

        if (!try_arm(std::move(*rt_submesh_hook), "RtSubmeshMatCheck") ||
            !try_arm(std::move(*rebuild_hook), "RebuildCharRenderData") ||
            !try_arm(std::move(*opacity_cross_hook), "OpacityZeroCross") ||
            !try_arm(std::move(*show_hook), "SkinnedMeshOnShow") ||
            !try_arm(std::move(*hide_hook), "SkinnedMeshOnHide"))
        {
            return;
        }

        for (auto &armed : armed_hooks)
            hooks.push(std::move(armed));

        logger.info(
            "RaytracingShadowFix: installed (5/5 hooks active: RtSubmeshMatCheck=0x{:X}, "
            "RebuildCharRenderData=0x{:X}, OpacityZeroCross=0x{:X}, OnShow=0x{:X}, OnHide=0x{:X})",
            rt_submesh_addr,
            rebuild_addr,
            opacity_cross_addr,
            show_addr,
            hide_addr
        );
    }

    void reset_rt_shadow_fix_trampolines() noexcept
    {
        s_original_rebuild_char_render_data.store(nullptr, std::memory_order_release);
    }

} // namespace EquipHide
