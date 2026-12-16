// overlay_ui.cpp - Transmog overlay UI top-level glue.
//
// This TU + the overlay_ui/ section files are compiled against the ReShade SDK's <imgui.h> (a copy of the upstream
// v1.92.5 header) plus reshade_overlay.hpp's function-table wrappers. Every `ImGui::Foo(...)` call routes through
// `imgui_function_table_instance()` - a pointer set either by ReShade (when our addon registers) or by us in
// standalone init via `lt_get_imgui_function_table()` from the populator TU.
//
// The CMake `overlay_ui_obj` OBJECT lib is the boundary: it gets ONLY the ReShade SDK include path so the
// function-table ImGui:: thunks are the only `ImGui::` symbols visible. imgui_lib's include path here lets
// the real, non-thunk ImGui:: symbols leak in and produce LNK2005 against imgui_widgets.obj (variadic format thunks
// cannot be COMDAT-folded under MSVC).
//
// Variadic ImGui helpers (Text / TextDisabled / TextColored) live in overlay_ui/helpers.{hpp,cpp} as plain extern
// functions for the same reason: a per-TU inline-variadic emission re-triggers LNK2005. Non-variadic ImGui::
// thunks are safe to call directly.
//
// Public entry points (`draw_overlay`, `init_reshade_overlay`, `shutdown_reshade_overlay`, `is_reshade_overlay_active`)
// sit at the bottom of the file outside the anonymous namespace.

#include "lang.hpp"
#include "overlay.hpp"
#include "overlay_font.hpp"
#include "overlay_ui/color_override.hpp"
#include "overlay_ui/dye_popup.hpp"
#include "overlay_ui/footer.hpp"
#include "overlay_ui/helpers.hpp"
#include "overlay_ui/item_picker_popup.hpp"
#include "overlay_ui/state.hpp"
#include "overlay_ui/transmog_tab.hpp"
#include "color_override/color_pending_overrides.hpp"
#include "color_override/color_reinit.hpp"
#include "color_override/color_swatch_table.hpp"
#include "color_override/color_token_table.hpp"
#include "prefab_wrapper_swap.hpp"
#include "constants.hpp"
#include "dye_record_inject.hpp"
#include "generated/dye_color_table.hpp"
#include "generated/material_palette_table.hpp"
#include "item_name_table.hpp"
#include "preset_manager.hpp"
#include "shared_state.hpp"
#include "slot_metadata.hpp"
#include "transmog.hpp"
#include "transmog_apply.hpp"
#include "transmog_map.hpp"

#include <DetourModKit/defines.hpp>
#include <DetourModKit/logger.hpp>

// <imgui.h> here is the ReShade SDK stub (upstream v1.92.5). <reshade.hpp> pulls in reshade_overlay.hpp, which exposes
// the function-table ImGui:: thunks plus register_addon / register_overlay. Do NOT include reshade_overlay.hpp
// directly: it has no include guard, and a second include re-defines every inline namespace-ImGui thunk.
#pragma warning(push, 0)
#include <imgui.h>
#include <reshade.hpp>
#pragma warning(pop)

#include <cstdint>
#include <cstdio>
#include <charconv>
#include <cstring>
#include <string>
#include <system_error>

namespace Transmog
{

    namespace
    {

        // ReShade's 19250 compatibility table can return a converted partial copy of ImGuiStyle. Push only the
        // spacing, padding, and rounding vars the tab needs through the SDK so the host applies and restores them
        // on its real style.
        class LocaleFontScope
        {
        public:
            explicit LocaleFontScope(OverlayFont font) noexcept
            {
                const bool scaled = s_ui_scale > 0.0f && s_ui_scale != 1.0f;
                const float scale = s_ui_scale > 0.0f ? s_ui_scale : 1.0f;
                if (scaled)
                {
                    const auto &style = ImGui::GetStyle();
                    const auto push_vec2 = [this, scale](ImGuiStyleVar var, ImVec2 value) noexcept -> void
                    {
                        ImGui::PushStyleVar(var, ImVec2(value.x * scale, value.y * scale));
                        ++m_style_count;
                    };
                    const auto push_float = [this, scale](ImGuiStyleVar var, float value) noexcept -> void
                    {
                        ImGui::PushStyleVar(var, value * scale);
                        ++m_style_count;
                    };
                    push_vec2(ImGuiStyleVar_WindowPadding, style.WindowPadding);
                    push_vec2(ImGuiStyleVar_FramePadding, style.FramePadding);
                    push_vec2(ImGuiStyleVar_ItemSpacing, style.ItemSpacing);
                    push_vec2(ImGuiStyleVar_ItemInnerSpacing, style.ItemInnerSpacing);
                    push_vec2(ImGuiStyleVar_CellPadding, style.CellPadding);
                    push_float(ImGuiStyleVar_IndentSpacing, style.IndentSpacing);
                    push_float(ImGuiStyleVar_ScrollbarSize, style.ScrollbarSize);
                    push_float(ImGuiStyleVar_GrabMinSize, style.GrabMinSize);
                    push_float(ImGuiStyleVar_FrameRounding, style.FrameRounding);
                    push_float(ImGuiStyleVar_GrabRounding, style.GrabRounding);
                }
                m_pushed = font.font != nullptr || scaled;
                if (m_pushed)
                    ImGui::PushFont(static_cast<ImFont *>(font.font), font.size_px * scale);
            }

            ~LocaleFontScope() noexcept
            {
                if (m_pushed)
                    ImGui::PopFont();
                if (m_style_count != 0)
                    ImGui::PopStyleVar(m_style_count);
            }

            LocaleFontScope(const LocaleFontScope &) = delete;
            LocaleFontScope &operator=(const LocaleFontScope &) = delete;
            LocaleFontScope(LocaleFontScope &&) = delete;
            LocaleFontScope &operator=(LocaleFontScope &&) = delete;

        private:
            bool m_pushed = false;
            int m_style_count = 0;
        };

        static void draw_overlay_content()
        {
            const LocaleFontScope locale_font_scope{prepare_overlay_font()};

            // Drive every slot's reinit state machine forward. Cheap when every slot is Idle (just atomic loads).
            Transmog::color_override::reinit::tick();

            auto &pm = PresetManager::instance();
            // Lazy retry of populate_from_persisted for any active-preset slot whose saved overrides failed to seed at
            // load time (token names not yet interned by the engine). No-op once every slot has resolved; see
            // PresetManager::reseed_unresolved_persisted_swatches.
            pm.reseed_unresolved_persisted_swatches();
            // When auto-apply is on, picks are applied immediately so there is never a meaningful "pending" state.
            // Suppress the badge and yellow button tint to reduce visual noise.
            const bool pending = !s_auto_apply && has_pending_changes();
            const bool pending_save = has_pending_save();

            draw_header(pending, pending_save);
            draw_global_toggles();

            draw_character_picker(pm);

            draw_presets_section(pm);

            // Per-slot controls

            if (ImGui::CollapsingHeader(lang::t("slots.header", "Slot Details"), ImGuiTreeNodeFlags_DefaultOpen))
            {
                auto &mappings = slot_mappings();
                const auto &table = ItemNameTable::instance();
                const bool table_ready = table.ready();

                if (!table_ready)
                    ui_text_disabled(lang::t("slots.catalog_not_ready", "Item catalog not ready - hex entry only."));

                ui_text_disabled(lang::t("slots.toggle_hint", "Toggle which slots the next Apply All will touch."));

                {
                    // "All" tracks ENABLED slots only - disabled slots (multi-prefab non-armor, duplicate-tag; see
                    // slot_metadata.hpp `enabled` doc) are forced off in the dispatcher, so including them in the "All"
                    // check keeps the box unticked forever.
                    bool all_active = true;
                    for (std::size_t i = 0; i < SLOT_COUNT; ++i)
                    {
                        if (!Transmog::slot_enabled(i))
                            continue;
                        if (!mappings[i].active)
                        {
                            all_active = false;
                            break;
                        }
                    }
                    if (ImGui::Checkbox(lang::t("slots.all", "All"), &all_active))
                    {
                        for (std::size_t i = 0; i < SLOT_COUNT; ++i)
                        {
                            if (!Transmog::slot_enabled(i))
                                continue;
                            mappings[i].active = all_active;
                        }
                        if (s_auto_apply)
                        {
                            flag_enabled().store(true, std::memory_order_relaxed);
                            manual_apply();
                        }
                    }
                    if (!s_auto_apply)
                    {
                        ImGui::SameLine();
                        ui_text_disabled(lang::t("slots.pending_note", "(pending - Apply All to commit)"));
                    }
                }

                for (std::size_t i = 0; i < SLOT_COUNT; ++i)
                {
                    // Skip disabled slots entirely, because the row, picker popup, and label-sync logic below are
                    // misleading for a slot that never reaches the dispatcher. The slot's mapping is left as-is on disk
                    // so re-enabling later restores prior selections without preset migration.
                    if (!Transmog::slot_enabled(i))
                        continue;

                    auto &m = mappings[i];
                    auto &ui = s_slot_ui[i];
                    // Two names on purpose. slot_label is the English identifier and is what the log lines
                    // below print, so a support log reads the same in every locale. slot_label_ui is what the user
                    // sees. The ImGui id is already scoped by the PushID below, so translating the text is safe.
                    const auto &slot_row = slot_meta(static_cast<TransmogSlot>(i));
                    const char *slot_label = slot_row.display_name;
                    const char *slot_label_ui = lang::t(slot_row.lang_key, slot_label);

                    // Lazy sync: when the pws module has a target selection for this slot but the UI label is empty,
                    // derive the label from the catalog. Covers boot-time auto-apply (preset's stored prefab_name
                    // resolved by pws after the heap walk completes) and any other path that mutates pws selections
                    // without going through the picker.
                    {
                        namespace pws = Transmog::prefab_wrapper_swap;
                        const auto tslot = static_cast<TransmogSlot>(i);
                        const int tgt_idx = pws::selection_tgt_index(tslot);
                        if (tgt_idx >= 0 && ui.picked_prefab_name.empty())
                        {
                            const auto &cat = pws::slot_catalog(tslot);
                            if (static_cast<std::size_t>(tgt_idx) < cat.size())
                                ui.picked_prefab_name = cat[tgt_idx].name;
                        }
                        else if (tgt_idx < 0 && !ui.picked_prefab_name.empty())
                        {
                            ui.picked_prefab_name.clear();
                        }
                    }

                    ImGui::PushID(static_cast<int>(i) + 100);

                    if (ImGui::Checkbox(slot_label_ui, &m.active))
                    {
                        // Toggling active alone may not change the staged id - e.g. an active-none slot (active=true,
                        // targetId=0) unticked back to inactive both yield staged=0, so has_pending_changes misses
                        // the toggle and the Apply All button stays grayed out. Set the force-apply flag so the UI
                        // sees a pending change and the dispatcher's slot_needs_work picks the slot up. Its
                        // has_active_none path already handles the apply semantics, and the flag only guarantees that
                        // the dispatcher considers the slot.
                        force_apply_pending()[i] = true;
                        if (s_auto_apply)
                        {
                            flag_enabled().store(true, std::memory_order_relaxed);
                            manual_apply_slot(i);
                        }
                    }

                    // Slot-label column width: pick the longest slot name ("TwoHandWeapon" plus a trailing pad) and
                    // measure it with the live font. Content-derived in BOTH overlay modes, because this mod scales
                    // its own tab under ReShade as well, and a fixed width there leaves a wide gap at a small scale
                    // and clips labels at a large one.
                    const float slot_col_w =
                        ImGui::CalcTextSize("TwoHandWeapon  ").x + ImGui::GetStyle().FramePadding.x * 2.0f;
                    ImGui::SameLine(slot_col_w);

                    // Picker button
                    {
                        std::string picker_label;
                        // When the user has picked a body-mesh prefab on this slot, surface the prefab name on the
                        // button instead of the carrier item's display name - the carrier is now an implementation
                        // detail (Kairos's gear forced behind the scenes to feed the source wrapper).
                        const bool show_prefab_label = !ui.picked_prefab_name.empty();
                        if (show_prefab_label)
                        {
                            picker_label = ui.picked_prefab_name + " [prefab]";
                        }
                        else if (m.target_item_id == 0)
                        {
                            picker_label = "(none)";
                        }
                        else if (table_ready)
                        {
                            auto internal_name = table.name_of(m.target_item_id);
                            auto disp_name = table.display_name_of(internal_name);
                            if (!disp_name.empty())
                                picker_label = disp_name;
                            else if (!internal_name.empty())
                                picker_label = internal_name;
                            else
                                picker_label = "(unknown)";
                        }
                        else
                        {
                            picker_label = "(catalog N/A)";
                        }

                        char btn_label[192];
                        if (show_prefab_label)
                            std::snprintf(btn_label, sizeof(btn_label), "%s##pick", picker_label.c_str());
                        else
                            std::snprintf(
                                btn_label,
                                sizeof(btn_label),
                                "%s  [0x%04X]##pick",
                                picker_label.c_str(),
                                m.target_item_id
                            );

                        // Content-derived so it stays tight at 4K. ImGui truncates a name that exceeds it.
                        //
                        // 26.5 'M' is the tuned width, around 48 characters in a proportional face. Measure before
                        // changing it: Segoe UI's 'M' is 14.0px at the 15.6px base, so a guessed multiplier lands
                        // wide. The column floor only binds in a MONOSPACE face, where 'M' is an ordinary advance
                        // and 26.5 of them hold too few characters for these names.
                        const float bw = (std::max)(ImGui::CalcTextSize("M").x * 26.5f, ui_text_columns(30.0f)) +
                                         ImGui::GetStyle().FramePadding.x * 2.0f;
                        ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.02f, 0.5f));
                        // Tint the button cyan when a body-mesh prefab is picked so the override is visually distinct
                        // from an ordinary carrier slot.
                        if (show_prefab_label)
                        {
                            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.30f, 0.85f, 1.00f, 1.0f));
                        }
                        if (ImGui::Button(btn_label, ImVec2(bw, 0.0f)))
                        {
                            if (table_ready)
                            {
                                if (!s_keep_search_text)
                                    ui.search_buf[0] = '\0';
                                ImGui::OpenPopup("##slot_picker");
                            }
                        }
                        if (show_prefab_label)
                            ImGui::PopStyleColor(); // Text
                        ImGui::PopStyleVar();       // ButtonTextAlign

                        // out_prefab_idx contract from the popup:
                        //   -1: popup did NOT touch the body-mesh (real item
                        //       or "(none) item" was picked) - leave any
                        //       prior body-mesh selection alone.
                        //   -2: explicit "clear body-mesh override" pick.
                        //   >=0: prefab N picked.
                        int prefab_idx = -1;
                        if (table_ready && draw_item_picker_popup(
                                               "##slot_picker",
                                               ui,
                                               static_cast<TransmogSlot>(i),
                                               m.target_item_id,
                                               s_auto_apply,
                                               i,
                                               &prefab_idx
                                           ))
                        {
                            std::snprintf(ui.hex_buf, sizeof(ui.hex_buf), "%04X", m.target_item_id);

                            namespace pws = Transmog::prefab_wrapper_swap;
                            const auto tslot = static_cast<TransmogSlot>(i);
                            const int cur_src = pws::selection_src_index(tslot);

                            if (prefab_idx >= 0 || prefab_idx == -2)
                            {
                                // Body-mesh interaction. Selection only - the swap map is rebuilt on the next apply
                                // via notify_apply_starting (apply-only lifecycle, mirroring the carrier pattern).
                                pws::set_selection(tslot, cur_src, (prefab_idx >= 0) ? prefab_idx : -1, "ui-picker");

                                // Update the per-slot UI label state. On a prefab pick (>= 0) we pull the name straight
                                // out of the catalog; on an explicit clear (-2) we drop the label so the row reverts to
                                // showing the carrier item.
                                if (prefab_idx >= 0)
                                {
                                    const auto &cat = pws::slot_catalog(tslot);
                                    if (static_cast<std::size_t>(prefab_idx) < cat.size())
                                    {
                                        ui.picked_prefab_name = cat[static_cast<std::size_t>(prefab_idx)].name;
                                    }
                                    // Force the carrier into the ACTIVE CHARACTER's carrier so the source wrapper (e.g.
                                    // cd_phw_00_ub_00_0163_index01 for
                                    // Damiane chest) becomes resident and the swap-map hook can match it. Without this
                                    // step, picking a prefab while controlling
                                    // Wellsknight leaves the engine with
                                    // Wellsknight wrappers and the hook never fires. The carrier is forced
                                    // per-character so
                                    // Damiane / Oongka use their own carriers rather than Kliff's.
                                    force_active_character_carrier_for_picked_slots();
                                }
                                else
                                {
                                    // Explicit body-mesh clear (-2): drop the label AND restore the slot's carrier to
                                    // whatever the user had before the prefab pick auto-borrowed Kliff. Without this
                                    // restore, the slot stays stuck on the
                                    // Kliff plate carrier (e.g. 0x1521 for helm) instead of reverting to the user's
                                    // underlying preset gear (e.g. Wellsknight 0x1520).
                                    ui.picked_prefab_name.clear();
                                    if (ui.prior_carrier_saved)
                                    {
                                        m.active = ui.prior_carrier_active;
                                        m.target_item_id = ui.prior_carrier_item_id;
                                        ui.prior_carrier_saved = false;
                                    }
                                }

                                // Set the force-apply flag UNCONDITIONALLY (regardless of s_auto_apply). When the new
                                // carrier id equals the prior one (e.g. re-picking a body-mesh prefab on the same
                                // Kliff carrier 0x1521), staged/last_ids match, so without this flag
                                // has_pending_changes returns false, the Apply All button stays grayed out, and a
                                // manual apply hits the dispatcher's `targetId == prev_id` early-out anyway. Setting
                                // the flag ensures (a) the Apply All button activates and (b) the dispatcher bypasses
                                // the early-out while leaving last_ids[i] intact, so Phase A `tear_down_fake` runs
                                // against 0x1521 and the engine's natural-pipeline hook substitutes src->tgt to clean
                                // up the prior body-mesh target wrapper. When ids differ (e.g. body-mesh clear that
                                // restored Wellsknight 0x1520 over the prior Kliff 0x1521), the dispatcher's own change
                                // detection covers it - the flag is harmless.
                                if (last_applied_ids()[i] == m.target_item_id)
                                    force_apply_pending()[i] = true;
                                if (s_auto_apply)
                                {
                                    flag_enabled().store(true, std::memory_order_relaxed);
                                    // Body-mesh picks require the natpipe-hook to substitute the source wrapper for the
                                    // editing character's body. That hook reads
                                    // s_swap_map_per_char[s_active_char_idx-1] at entry, and only the full multi-actor
                                    // apply path drives s_active_char_idx per CCOIA (PresetManager::apply_to_state
                                    // binds it for each character in the sweep). The single-slot path runs against the
                                    // controlled actor only - when the user edits Damiane/Oongka while controlling
                                    // Kliff, the slot path byte-patches Kliff and never triggers a body re-bind for the
                                    // editing character, so the substitution never fires and the carrier renders
                                    // natural (e.g. Demenisian Uniform).
                                    manual_apply();
                                }
                                DMK::log().info(
                                    "[picker] slot={} BODY-MESH {}={} (srcSeeded={}) - carrier=0x{:04X} auto-applied",
                                    slot_label,
                                    (prefab_idx >= 0) ? "prefab_idx" : "cleared",
                                    (prefab_idx >= 0) ? prefab_idx : 0,
                                    cur_src >= 0,
                                    m.target_item_id
                                );
                            }
                            else
                            {
                                // Real item or "(none) item" pick. The carrier item_id was already updated by the
                                // popup. We also drop any prior body-mesh prefab label for this slot - picking a real
                                // item is the user's signal to revert to plain carrier mode. The existing body-mesh
                                // swap selection is also cleared via reactivate so the two states stay mutually
                                // exclusive.
                                const bool had_prior = !ui.picked_prefab_name.empty();

                                // Drop the body-mesh selection UNCONDITIONALLY, not only when the UI label happens to
                                // be populated. The label and the pws target index can disagree: a preset load
                                // restores the selection but fills the label lazily, so a slot can carry a live prefab
                                // target with an empty label. Gating on the label then leaves the selection alive, the
                                // carrier gets re-forced on the next apply, and picking "(none)" appears to do
                                // nothing. The two states are meant to be mutually exclusive, so clearing is always
                                // correct here.
                                pws::set_selection(tslot, pws::selection_src_index(tslot), -1, "ui-clear");
                                if (had_prior)
                                {
                                    ui.picked_prefab_name.clear();
                                    // Drop the saved prior-carrier snapshot. The user explicitly picked a new real
                                    // item, so the popup-set m.target_item_id is authoritative - restoring the prior
                                    // carrier here clobbers the fresh pick.
                                    ui.prior_carrier_saved = false;
                                }
                                // Set the force-apply flag UNCONDITIONALLY so has_pending_changes also returns true
                                // when the user clears a prefab pick onto a real item that happens to share the prior
                                // auto-borrowed Kliff carrier id (e.g. helm 0x1521 -> 0x1521). Without it the Apply
                                // All button stays grayed out. The dispatcher's normal change detection covers the
                                // different-id case, so the flag is harmless there.
                                if (had_prior && last_applied_ids()[i] == m.target_item_id)
                                    force_apply_pending()[i] = true;
                                if (s_auto_apply)
                                {
                                    flag_enabled().store(true, std::memory_order_relaxed);
                                    manual_apply_slot(i);
                                }

                                const auto name =
                                    (m.target_item_id == 0) ? std::string("(none)") : table.name_of(m.target_item_id);
                                const auto cat =
                                    (m.target_item_id == 0) ? TransmogSlot::Count : table.category_of(m.target_item_id);
                                const char *cat_name = (m.target_item_id == 0)                 ? "clear"
                                                       : (cat == static_cast<TransmogSlot>(i)) ? "slot-match"
                                                                                               : "slot-MISMATCH";
                                DMK::log().info(
                                    "[picker] slot={} id=0x{:04X} name='{}' category={} ({}) - pending Apply All",
                                    slot_label,
                                    m.target_item_id,
                                    name.empty() ? "<unknown>" : name,
                                    static_cast<int>(cat),
                                    cat_name
                                );
                            }
                        }
                    }

                    // Hex input
                    ImGui::SameLine();

                    if (!ui.editing)
                        std::snprintf(ui.hex_buf, sizeof(ui.hex_buf), "%04X", m.target_item_id);

                    // When a body-mesh prefab is active on this slot the carrier item_id is auto-borrowed (Kairos
                    // plate) and the user shouldn't be editing it directly - show the hex disabled+dim with an
                    // explanatory tooltip so it is clear the body-mesh prefab is the source of truth, and the hex is a
                    // peek at the underlying carrier.
                    const bool prefab_active = !ui.picked_prefab_name.empty();
                    ImGui::BeginDisabled(prefab_active);
                    // Tight fit for 4-hex-digit ids ("FFFF"): measure the glyph run plus frame padding plus a small
                    // cursor margin. The measured width adapts to every font, DPI, and style change.
                    {
                        const float hex_w =
                            ImGui::CalcTextSize("FFFF").x + ImGui::GetStyle().FramePadding.x * 2.0f + 4.0f;
                        ImGui::SetNextItemWidth(hex_w);
                    }
                    if (ImGui::InputText(
                            "##hex",
                            ui.hex_buf,
                            sizeof(ui.hex_buf),
                            ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_CharsUppercase,
                            nullptr,
                            nullptr
                        ))
                    {
                        // Reject an edit the field cannot represent instead of writing a silent 0. The flag keeps
                        // the buffer hex-only, so the only failure left is a value wider than 16 bits, which is out
                        // of range for an item id and keeps the current one. An empty box still means (none), which
                        // is how the field has always cleared a slot.
                        const char *const hex_begin = ui.hex_buf;
                        const char *const hex_end = hex_begin + std::strlen(hex_begin);
                        if (hex_begin == hex_end)
                        {
                            m.target_item_id = 0;
                        }
                        else
                        {
                            std::uint16_t parsed = 0;
                            const auto parse = std::from_chars(hex_begin, hex_end, parsed, 16);
                            if (parse.ec == std::errc{} && parse.ptr == hex_end)
                                m.target_item_id = parsed;
                        }
                    }
                    ui.editing = !prefab_active && ImGui::IsItemActive();
                    ImGui::EndDisabled();
                    if (prefab_active && ImGui::IsItemHovered())
                    {
                        ui_tooltip(
                            lang::t(
                                "slots.carrier_id.tip",
                                "Auto-borrowed carrier id (Kairos plate). The body-mesh prefab is the visual override; "
                                "this hex is just the engine plumbing. "
                                "Clear the prefab via the picker's '(none) prefab' to edit the carrier directly."
                            )
                        );
                    }

                    // Quick-clear button.
                    ImGui::SameLine();
                    // Left untranslated on purpose: a one-glyph icon button sized to its label, which any
                    // word-length translation would widen on every slot row.
                    if (ImGui::SmallButton("X##clr") && m.target_item_id != 0)
                    {
                        m.target_item_id = 0;
                        std::snprintf(ui.hex_buf, sizeof(ui.hex_buf), "0000");
                        // X clears both carrier and any body-mesh override on this slot - the user's intent is "remove
                        // everything visible from this slot". Mirrors the (none) pick.
                        if (!ui.picked_prefab_name.empty())
                        {
                            namespace pws = Transmog::prefab_wrapper_swap;
                            const auto tslot = static_cast<TransmogSlot>(i);
                            const int cur_src = pws::selection_src_index(tslot);
                            ui.picked_prefab_name.clear();
                            pws::set_selection(tslot, cur_src, -1, "ui-clear-all");
                        }
                        if (s_auto_apply)
                        {
                            flag_enabled().store(true, std::memory_order_relaxed);
                            manual_apply_slot(i);
                        }
                    }

                    // Cross-class limitation marker for weapon slots. Each weapon prefab carries its own bone-binding +
                    // attachment-socket data (which skeleton bone it parents to, which socket transform it uses, hand
                    // offsets, sheath pose). The engine resolves those bindings from the REAL equipped item's class -
                    // not from the LT swap target - so a mismatched-class transmog renders into the wrong socket (or
                    // no socket) and goes invisible. Tooltip emphasises the practical rule: match the prefab's class to
                    // whatever weapon family the player has equipped right now.
                    {
                        const auto tslot_marker = static_cast<TransmogSlot>(i);
                        const bool is_weapon_slot =
                            tslot_marker == TransmogSlot::MainHand || tslot_marker == TransmogSlot::OffHand ||
                            tslot_marker == TransmogSlot::Ranged || tslot_marker == TransmogSlot::SubWeapon ||
                            tslot_marker == TransmogSlot::TwoHandWeapon;
                        if (is_weapon_slot)
                        {
                            ImGui::SameLine();
                            ui_text_disabled("(?)");
                            if (ImGui::IsItemHovered())
                            {
                                const bool is_two_hand = tslot_marker == TransmogSlot::TwoHandWeapon;
                                ui_tooltip(
                                    is_two_hand ? lang::t(
                                                      "slots.weapon_experimental_tools.tip",
                                                      "EXPERIMENTAL.\n"
                                                      "\n"
                                                      "Heads-up: in this game, tools (pickaxe,\n"
                                                      "mallet, etc.) share the same engine slot\n"
                                                      "as 2H weapons. Setting a transmog here\n"
                                                      "may also affect the tool you have\n"
                                                      "equipped. Investigation ongoing.\n"
                                                      "\n"
                                                      "Best practice: pick a transmog from the\n"
                                                      "SAME weapon family you have equipped.\n"
                                                      "Sword on a sword, spear on a spear, 1H\n"
                                                      "on a 1H, 2H on a 2H - always renders\n"
                                                      "correctly, drawn or sheathed.\n"
                                                      "\n"
                                                      "Why the limit exists:\n"
                                                      "Each weapon prefab carries its own\n"
                                                      "bone-binding and attachment-socket data\n"
                                                      "(which bone it parents to, which socket\n"
                                                      "transform it uses, hand offsets, sheath\n"
                                                      "pose). The engine looks those bindings\n"
                                                      "up from the REAL equipped item's class -\n"
                                                      "not from this transmog target - so a\n"
                                                      "mismatched-class swap lands in the wrong\n"
                                                      "socket and goes invisible.\n"
                                                      "\n"
                                                      "Examples:\n"
                                                      " - 2H prefab while a 1H is equipped:\n"
                                                      "   mesh shows on the back; the real 1H\n"
                                                      "   goes invisible when drawn.\n"
                                                      " - Spear/hammer prefab while a sword is\n"
                                                      "   equipped: invisible when drawn\n"
                                                      "   (sheathed on back still renders).\n"
                                                      " - Same family (sword<->sword, etc.):\n"
                                                      "   renders correctly in every pose."
                                                  )
                                                : lang::t(
                                                      "slots.weapon_experimental.tip",
                                                      "EXPERIMENTAL.\n"
                                                      "\n"
                                                      "Best practice: pick a transmog from the\n"
                                                      "SAME weapon family you have equipped.\n"
                                                      "Sword on a sword, spear on a spear, 1H\n"
                                                      "on a 1H, 2H on a 2H - always renders\n"
                                                      "correctly, drawn or sheathed.\n"
                                                      "\n"
                                                      "Why the limit exists:\n"
                                                      "Each weapon prefab carries its own\n"
                                                      "bone-binding and attachment-socket data\n"
                                                      "(which bone it parents to, which socket\n"
                                                      "transform it uses, hand offsets, sheath\n"
                                                      "pose). The engine looks those bindings\n"
                                                      "up from the REAL equipped item's class -\n"
                                                      "not from this transmog target - so a\n"
                                                      "mismatched-class swap lands in the wrong\n"
                                                      "socket and goes invisible.\n"
                                                      "\n"
                                                      "Examples:\n"
                                                      " - 2H prefab while a 1H is equipped:\n"
                                                      "   mesh shows on the back; the real 1H\n"
                                                      "   goes invisible when drawn.\n"
                                                      " - Spear/hammer prefab while a sword is\n"
                                                      "   equipped: invisible when drawn\n"
                                                      "   (sheathed on back still renders).\n"
                                                      " - Same family (sword<->sword, etc.):\n"
                                                      "   renders correctly in every pose."
                                                  )
                                );
                            }
                        }
                    }

                    // Lantern "(none)" gotcha. Unlike armor, the Lantern slot controls a light source on the engine
                    // side, not just a visual. Clearing it to (none) does not merely hide the mesh - the equipped
                    // item's light emission goes with it, leaving the player without any handheld light. Mirrors the
                    // weapon-slot (?) marker pattern.
                    {
                        const auto tslot_l = static_cast<TransmogSlot>(i);
                        if (tslot_l == TransmogSlot::Lantern && m.target_item_id == 0)
                        {
                            ImGui::SameLine();
                            ui_text_colored(ImVec4(0.95f, 0.65f, 0.20f, 1.0f), "(!)");
                            if (ImGui::IsItemHovered())
                            {
                                ui_tooltip(
                                    lang::t(
                                        "slots.lantern_warning.tip",
                                        "Heads-up: Lantern set to (none) does\n"
                                        "MORE than hide the mesh - the engine\n"
                                        "removes the light source too. Your\n"
                                        "character will emit NO light, even at\n"
                                        "night or in dungeons.\n"
                                        "\n"
                                        "If you wanted to hide the lantern\n"
                                        "visually but keep the light, pick a\n"
                                        "different lantern prefab here instead\n"
                                        "of clearing the slot."
                                    )
                                );
                            }
                        }
                    }

                    // Dye picker (per-slot per-mod color override)
                    //
                    // Dye record bytes +7/+8/+9 are literal R/G/B of the picked shade. Each slot has up to 16 ARMOR_MOD
                    // records (channels). The popup lists all 16 mods as inline-expandable rows; expanding a row
                    // reveals the color picker + repair slider for that mod alone. Selection writes to the active
                    // preset's PresetSlot::dye[idx]; the dispatch loop reads the 16-element array each apply.
                    //
                    // Only shown for armor slots (Helm/Chest/Cloak/Gloves/
                    // Boots). Weapons + accessories do not go through the ARMOR_MOD pipeline so the picker has nothing
                    // to drive.
                    draw_dye_popup(i);

                    ImGui::PopID();
                }
            }

            ImGui::Separator();

            draw_action_buttons(pending, pending_save, pm);
            draw_status_footer();
        }

    } // anonymous namespace

    // Public entry points

    void draw_overlay()
    {
        // Auto-fit window so 4K screens do not crop content on first open.
        ImGui::SetNextWindowSize(ImVec2(0.0f, 0.0f), ImGuiCond_FirstUseEver);
        // The `###TransmogMain` suffix carries the window identity, so a locale switch retitles the window
        // without resetting its position, size or docking.
        if (!ImGui::Begin(lang::t("window.title", WINDOW_TITLE)))
        {
            ImGui::End();
            return;
        }
        s_standalone_mode = true;
        draw_overlay_content();
        ImGui::End();
    }

    // ReShade addon path

    namespace
    {
        HMODULE s_reshade_module = nullptr;
        bool s_reshade_active = false;

        void draw_reshade_overlay(reshade::api::effect_runtime *)
        {
            // This draws directly inside the ReShade addon tab, so it needs no Begin/End wrapper.
            draw_overlay_content();
        }
    } // namespace

    bool init_reshade_overlay(HMODULE hModule)
    {
        if (!reshade::register_addon(hModule))
            return false;
        const char *const version = ImGui::GetVersion();
        if (overlay_font::atlas_api_for(version) == nullptr)
        {
            DMK::log().warning(
                "[overlay] No font adapter for ImGui {}, using the ReShade font",
                version != nullptr ? version : "unknown"
            );
        }
        reshade::register_overlay("Transmog", &draw_reshade_overlay);
        s_reshade_module = hModule;
        s_reshade_active = true;
        return true;
    }

    void shutdown_reshade_overlay()
    {
        if (!s_reshade_active)
            return;
        reshade::unregister_overlay("Transmog", &draw_reshade_overlay);
        reshade::unregister_addon(s_reshade_module);
        s_reshade_active = false;
        s_reshade_module = nullptr;
    }

    bool is_reshade_overlay_active()
    {
        return s_reshade_active;
    }

} // namespace Transmog
