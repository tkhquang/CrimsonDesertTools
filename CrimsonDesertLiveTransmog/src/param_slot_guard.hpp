#ifndef TRANSMOG_PARAM_SLOT_GUARD_HPP
#define TRANSMOG_PARAM_SLOT_GUARD_HPP

#include <DetourModKit/hook.hpp>

/**
 * @file param_slot_guard.hpp
 * @brief Guards the parameter-slot table of a scene component, the null read that crashes an interaction in transmogged
 *        Gadget_Gloves.
 *
 * An interaction effect finds a part on the player body by key and asks the part component for its parameter-slot
 * table. ComponentParamTable creates a missing table on demand, and the creation reads the part's render resource
 * without a null check. A part that LT built from another item's prefab can sit on the shared placeholder resource,
 * which holds no such data, so the read faults on the main thread.
 *
 * Three hooks close that path:
 *   - ComponentParamTableCreate does nothing for a part whose resource holds no data. The table field stays null.
 *   - ComponentParamTable returns a shared empty table in place of null, because some callers read it directly.
 *   - ComponentParamSlot reports a slot miss for a null table and for the empty table. Every caller handles that miss
 *     and skips its effect.
 *
 * A part with a resource of its own reaches the engine bodies unchanged.
 */

namespace Transmog::param_slot_guard
{
    /**
     * @brief Resolves the three functions and installs a counted guard hook on each entry.
     * @return true when every hook is armed. A false return leaves part of the path unguarded and logs the cause.
     * @note Setup/control-plane only: each install allocates a trampoline. Call it once per Logic DLL generation.
     */
    [[nodiscard]] bool install(DetourModKit::hook::HookStack &hooks) noexcept;
} // namespace Transmog::param_slot_guard

#endif // TRANSMOG_PARAM_SLOT_GUARD_HPP
