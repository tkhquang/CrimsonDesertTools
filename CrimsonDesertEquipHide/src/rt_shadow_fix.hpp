#ifndef EQUIPHIDE_RT_SHADOW_FIX_HPP
#define EQUIPHIDE_RT_SHADOW_FIX_HPP

#include <DetourModKit/hook.hpp>

namespace EquipHide
{
    /**
     * @brief Resolves and installs the 5 hooks that keep hidden SkinnedMeshComponents out of the character
     *        raytracing TLAS/BLAS build and sync active LOD-0 RT vertex/submesh counts.
     * @details Fails closed if any AOB signature misses or has an unexpected hit count, leaving core hiding intact.
     */
    void install_rt_shadow_fix(DMK::hook::HookStack &hooks);

    /** @brief Clears the RebuildCharRenderData trampoline slot after hooks are removed during shutdown. */
    void reset_rt_shadow_fix_trampolines() noexcept;
} // namespace EquipHide

#endif // EQUIPHIDE_RT_SHADOW_FIX_HPP
