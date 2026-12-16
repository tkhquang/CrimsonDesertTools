#include "overlay_font.hpp"

#pragma warning(push, 0)
#include <imgui.h>
#pragma warning(pop)

#include <cstdio>

namespace
{
    namespace fonts = Transmog::overlay_font;
    using Resolve = decltype(&fonts::atlas_api_for);
    using Load = decltype(&fonts::add_host_font);

    bool draw_frames(const fonts::AtlasApi &api, Load load)
    {
        auto &io = ImGui::GetIO();
        io.DisplaySize = {800.0f, 600.0f};
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        fonts::ForeignAtlas host{io.Fonts};
        ImGui::GetAllocatorFunctions(&host.alloc_fn, &host.free_fn, &host.alloc_user);

        // ReShade has an overlay and an editor font. Opening LT adds a third during a live frame.
        for (int pass = 0; pass < 2; ++pass)
        {
            io.Fonts->AddFontDefault();
            io.Fonts->AddFontDefault();
            ImGui::NewFrame();
            ImGui::SetNextWindowSize({400.0f, 300.0f});
            ImGui::Begin("Transmog");
            const char *const names_locale = pass == 0 ? "eng" : "zho-cn";
            const char *const ui_locale = pass == 0 ? "eng" : "kor";
            auto *const font = static_cast<ImFont *>(load(api, host, names_locale, ui_locale, 16.0f));
            if (!api.contains(io.Fonts, font) || io.Fonts->Fonts.Size != 3 || api.legacy_size(font) != 16.0f)
                return false;
            ImGui::PushFont(font, 24.0f);
            ImGui::TextUnformatted(pass == 0 ? "Live Transmog" : "Live Transmog \xe7\xae\x80\xed\x95\x9c");
            ImGui::PopFont();
            ImGui::End();
            ImGui::Render();
            if (ImGui::GetDrawData()->TotalVtxCount == 0)
                return false;
            io.Fonts->Clear();
            if (api.contains(io.Fonts, font))
                return false;
        }
        return true;
    }

    bool test_host(Resolve resolve, Load load)
    {
        std::printf("Testing ImGui %s\n", ImGui::GetVersion());
        const auto *const api = resolve(ImGui::GetVersion());
        ImGui::CreateContext();
        const bool ok = api != nullptr && draw_frames(*api, load);
        ImGui::DestroyContext();
        return ok;
    }
} // namespace

#if IMGUI_VERSION_NUM == 19310
extern "C" __declspec(dllexport) bool test_19310(Resolve resolve, Load load)
{
    return test_host(resolve, load);
}
#else
extern "C" __declspec(dllimport) bool test_19310(Resolve resolve, Load load);

int main()
{
    if (fonts::atlas_api_for(nullptr) != nullptr || fonts::atlas_api_for("1.93.10") != nullptr)
        return 1;
    if (!test_19310(fonts::atlas_api_for, fonts::add_host_font))
        return 2;
    return test_host(fonts::atlas_api_for, fonts::add_host_font) ? 0 : 3;
}
#endif
