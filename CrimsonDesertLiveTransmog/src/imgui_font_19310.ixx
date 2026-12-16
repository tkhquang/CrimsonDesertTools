module;

#include "overlay_font.hpp"

// Keep platform and CRT headers in the global module fragment so they do not attach to this named module.
#include <Windows.h>
#include <cassert>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <immintrin.h>

export module transmog.imgui_font_19310;

// ReShade 6.9 builds ImGui 1.93.1 with obsolete members disabled (including ImFontConfig::PixelSnapV).
// Module linkage isolates these symbols from the standalone ImGui 1.92.5 static library so only the atlas
// operations escape.
#define IMGUI_DISABLE_OBSOLETE_FUNCTIONS
#define IMGUI_DISABLE_DEMO_WINDOWS
#define IMGUI_DISABLE_DEBUG_TOOLS
#define IMGUI_DISABLE_DEFAULT_FONT
#define IMGUI_DISABLE_WIN32_DEFAULT_CLIPBOARD_FUNCTIONS
#define IMGUI_DISABLE_WIN32_DEFAULT_IME_FUNCTIONS
#define IMGUI_DISABLE_DEFAULT_SHELL_FUNCTIONS
// MSVC emits the static member ImGuiTextBuffer::EmptyString without a module suffix, colliding at link time.
#define ImGuiTextBuffer ImGuiTextBuffer19310
#define IMGUI_IMPLEMENTATION
#pragma warning(push, 0)
#include <misc/single_file/imgui_single_file.h>
#pragma warning(pop)

static_assert(IMGUI_VERSION_NUM == 19310);
static_assert(sizeof(ImTextureID) == 8);

#include "overlay_font_atlas.hpp"

namespace Transmog::overlay_font
{
    /**
     * @brief Returns the ImFontAtlas adapter compiled against ImGui 1.93.1.
     * @return Reference to the static ImGui 1.93.1 AtlasApi table.
     */
    export [[nodiscard]] const AtlasApi &atlas_api_19310() noexcept
    {
        return atlas_api;
    }
} // namespace Transmog::overlay_font
