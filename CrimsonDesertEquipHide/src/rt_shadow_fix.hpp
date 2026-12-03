#ifndef EQUIPHIDE_RT_SHADOW_FIX_HPP
#define EQUIPHIDE_RT_SHADOW_FIX_HPP

#include <DetourModKit/hook.hpp>

namespace EquipHide
{
    /**
     * @brief SkinnedMeshOpacityZeroEdge mid-hook. Requests a render-data rebuild when the opacity of a part of a
     *        tracked character reaches zero or leaves zero.
     * @details The engine registers a proxy's meshes for ray tracing only inside the render-data rebuild, and an
     *          opacity change alone never requests one. A part hidden after the last rebuild therefore keeps its
     *          ray-traced shadow and occlusion. The requested rebuild registers the meshes under their current
     *          visibility, so a hidden part loses them and a shown part gets them back. Parts of every other character,
     *          NPCs included, keep the engine behavior.
     * @note Callback-safe: guarded reads and one guarded byte write, with no allocation and no lock.
     */
    void on_skinned_mesh_opacity_zero_edge(DMK::hook::MidContext &ctx) noexcept;

} // namespace EquipHide

#endif // EQUIPHIDE_RT_SHADOW_FIX_HPP
