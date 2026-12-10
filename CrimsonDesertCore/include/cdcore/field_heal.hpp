#ifndef CDCORE_FIELD_HEAL_HPP
#define CDCORE_FIELD_HEAL_HPP

#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>

namespace CDCore
{
    /**
     * @brief Find the live offset of a pointer-sized struct field whose nominal offset drifted on a patch.
     * @details DetourModKit::rtti::heal_landmark proves a field by its class name. The engine image carries no RTTI for
     *          its own classes, so here the caller proves the field by what it reaches. The search keeps the rules of
     *          heal_landmark: the nominal offset wins outright, then the nearest match wins, and two matches at the same
     *          distance fail closed.
     * @param nominal  Last verified offset, never negative.
     * @param window   Search radius per side, in bytes.
     * @param is_match Predicate over a candidate offset. It must guard its own reads.
     * @return The matching offset, or an empty optional when nothing in the window passes or the nearest match is
     *         ambiguous.
     * @warning A weak predicate lets a nearer decoy win. Follow the field far enough to make it unique.
     */
    template <typename Predicate>
        requires std::is_nothrow_invocable_r_v<bool, Predicate &, std::ptrdiff_t>
    [[nodiscard]] constexpr std::optional<std::ptrdiff_t>
    find_field_offset(std::ptrdiff_t nominal, std::size_t window, Predicate is_match) noexcept
    {
        if (is_match(nominal))
            return nominal;

        constexpr auto step = static_cast<std::ptrdiff_t>(sizeof(std::uintptr_t));
        const auto radius = static_cast<std::ptrdiff_t>(window);
        for (std::ptrdiff_t distance = step; distance <= radius; distance += step)
        {
            const bool above = is_match(nominal + distance);
            const bool below = distance <= nominal && is_match(nominal - distance);
            if (above && below)
                return std::nullopt;
            if (above)
                return nominal + distance;
            if (below)
                return nominal - distance;
        }
        return std::nullopt;
    }
} // namespace CDCore

#endif // CDCORE_FIELD_HEAL_HPP
