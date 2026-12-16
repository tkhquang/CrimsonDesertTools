#ifndef TRANSMOG_OVERLAY_FONT_ATLAS_HPP
#define TRANSMOG_OVERLAY_FONT_ATLAS_HPP

#include "overlay_font.hpp"

#pragma warning(push, 0)
#include <imgui.h>
#pragma warning(pop)

namespace Transmog::overlay_font
{
    // Keep the callbacks local to each translation unit. MSVC can coalesce external template instantiations
    // when two ImGui versions define types with identical names, even across a C++20 module boundary.
    namespace
    {
        constexpr AtlasApi atlas_api{
            .version = IMGUI_VERSION,
            .contains = [](const void *atlas, const void *font) noexcept -> bool
            {
                if (atlas == nullptr || font == nullptr)
                    return false;
                for (const auto *candidate : static_cast<const ImFontAtlas *>(atlas)->Fonts)
                {
                    if (candidate == font)
                        return true;
                }
                return false;
            },
            .legacy_size = [](const void *font) noexcept -> float
            { return font != nullptr ? static_cast<const ImFont *>(font)->LegacySize : 0.0f; },
            .add_file = [](const ForeignAtlas &host, const char *path, float size_px, void *merge_into) -> void *
            {
                auto *const atlas = static_cast<ImFontAtlas *>(host.atlas);
                if (atlas == nullptr || path == nullptr || atlas->Locked || atlas->Fonts.empty() ||
                    host.alloc_fn == nullptr || host.free_fn == nullptr)
                {
                    return nullptr;
                }

                // Point this ImGui instance at the host allocator before loading so the host frees the copied
                // font data and ImFont objects with the matching allocator when it clears the atlas.
                ImGui::SetAllocatorFunctions(host.alloc_fn, host.free_fn, host.alloc_user);
                ImFontConfig cfg;
                cfg.PixelSnapH = true;
                cfg.SizePixels = size_px;
                cfg.MergeMode = merge_into != nullptr;
                cfg.DstFont = static_cast<ImFont *>(merge_into);
                return atlas->AddFontFromFileTTF(path, size_px, &cfg);
            },
        };
    } // namespace
} // namespace Transmog::overlay_font

#endif // TRANSMOG_OVERLAY_FONT_ATLAS_HPP
