#include "param_slot_guard.hpp"

#include "aob_resolver.hpp"

#include <DetourModKit.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <string>
#include <string_view>
#include <utility>

namespace Transmog::param_slot_guard
{
    namespace
    {
        /**
         * @brief ComponentParamSlot: `void *f(void **table, uint32_t slot)`.
         * @details The body reads only rcx and edx. It writes r8 and r9 before any read of them and reads no stack
         *          argument, so this two-parameter form forwards every input the engine consumes.
         */
        using SlotFn = void *(*)(void **, std::uint32_t);

        /// ComponentParamTable: `void **f(void *component)`.
        using TableFn = void **(*)(void *);

        /// ComponentParamTableCreate: `void f(void *component, void **resource_data, float scale, bool run_setup)`.
        using CreateFn = void (*)(void *, void **, float, bool);

        // The engine bodies behind the hooks. Each is published before Hook::enable(), so a detour never reads null.
        std::atomic<SlotFn> s_slot_original{nullptr};
        std::atomic<TableFn> s_table_original{nullptr};
        std::atomic<CreateFn> s_create_original{nullptr};

        /// Latches the first guarded part, which is the only one that logs.
        std::atomic<bool> s_reported{false};

        /**
         * @brief Stand-in for the table of a part that cannot have one.
         * @details Every slot reads null, the state of a slot the engine never filled, which its direct readers handle.
         *          A few callers write a flag byte past the slots. Those writes land here and reach no real table. The
         *          engine allocates 0x2B0 bytes for a real one, so the size leaves room for growth.
         */
        alignas(16) std::array<std::byte, 0x1000> s_empty_table{};

        /// The stand-in, typed as the engine types a real table.
        [[nodiscard]] void **empty_table() noexcept
        {
            return reinterpret_cast<void **>(s_empty_table.data());
        }

        /// Counted detour for ComponentParamTableCreate. Skips a part whose render resource holds no data.
        void on_create(void *component, void **resource_data, float scale, bool run_setup) noexcept
        {
            // A part with no resource at all arrives as the bare field offset, so the address needs the screen too.
            if (!DMK::memory::is_plausible_ptr(DMK::Address{resource_data}) || *resource_data == nullptr)
            {
                // The condition repeats on every interaction with the same outfit, so only the first one logs.
                if (!s_reported.exchange(true, std::memory_order_relaxed))
                {
                    (void)DMK::log().try_log(
                        DMK::LogLevel::Info,
                        "[param-slot-guard] part component {:#x} has no render resource, effect skipped",
                        reinterpret_cast<std::uintptr_t>(component)
                    );
                }
                return;
            }
            s_create_original.load(std::memory_order_acquire)(component, resource_data, scale, run_setup);
        }

        /// Counted detour for ComponentParamTable. Replaces the null table that a skipped creation leaves behind.
        void **on_table(void *component) noexcept
        {
            void **const table = s_table_original.load(std::memory_order_acquire)(component);
            return table != nullptr ? table : empty_table();
        }

        /**
         * @brief Counted detour for ComponentParamSlot.
         * @return null for a null table or the empty table, the slot miss that every caller handles. Any other call
         *         returns the engine result. The engine body must never see the empty table: it would allocate entries
         *         into it.
         */
        void *on_slot(void **table, std::uint32_t slot) noexcept
        {
            if (table == nullptr || table == empty_table())
                return nullptr;
            return s_slot_original.load(std::memory_order_acquire)(table, slot);
        }

        /// Installs and arms one counted guard hook, and publishes its trampoline to @p original first.
        template <auto Detour, typename Fn>
        [[nodiscard]] bool
        install_guard(DMK::hook::HookStack &hooks, AnchorId id, std::string_view name, std::atomic<Fn> &original)
        {
            auto &log = DMK::log();

            const auto addr = anchor_address(id);
            if (addr == 0)
            {
                (void)log.try_log(
                    DMK::LogLevel::Warning,
                    "[param-slot-guard] {} AOB failed - an interaction in transmogged Gadget_Gloves can crash the game",
                    name
                );
                return false;
            }

            // The counted form owns the teardown drain. The engine calls these functions from several threads, so a raw
            // detour gives no proof that every call left the Logic DLL before it unmaps.
            auto installed = DMK::hook::inline_at<Detour>(DMK::hook::InlineRequest{
                .name = std::string{name},
                .target = DMK::Address{addr},
            });
            if (!installed)
            {
                (void)log.try_log(
                    DMK::LogLevel::Warning,
                    "[param-slot-guard] {} hook creation failed at {:#x}: {}",
                    name,
                    addr,
                    installed.error().message()
                );
                return false;
            }

            DMK::hook::Hook &hook = hooks.push(std::move(*installed));
            original.store(hook.original<Fn>(), std::memory_order_release);
            if (auto armed = hook.enable(); !armed)
            {
                (void)log.try_log(
                    DMK::LogLevel::Warning,
                    "[param-slot-guard] {} hook could not be armed at {:#x}: {}",
                    name,
                    addr,
                    armed.error().message()
                );
                return false;
            }

            (void)log.try_log(DMK::LogLevel::Info, "[param-slot-guard] hooked {} at {:#x}", name, addr);
            return true;
        }
    } // namespace

    bool install(DMK::hook::HookStack &hooks) noexcept
    {
        try
        {
            // Consumer first. The empty table only exists once the accessor hook runs, and a skipped creation only
            // leaves a null table once the creation hook runs, so each later hook finds its consumers already guarded.
            const bool slot =
                install_guard<&on_slot>(hooks, AnchorId::ComponentParamSlot, "ComponentParamSlot", s_slot_original);
            if (!slot)
                return false;
            const bool table =
                install_guard<&on_table>(hooks, AnchorId::ComponentParamTable, "ComponentParamTable", s_table_original);
            const bool create = install_guard<&on_create>(
                hooks,
                AnchorId::ComponentParamTableCreate,
                "ComponentParamTableCreate",
                s_create_original
            );
            return table && create;
        }
        catch (const std::bad_alloc &)
        {
            // The request name and the stack slot are the only allocations. A failed push destroys the disabled hook.
            (void)DMK::log().try_log(DMK::LogLevel::Warning, "[param-slot-guard] install ran out of memory");
            return false;
        }
    }
} // namespace Transmog::param_slot_guard
