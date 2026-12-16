# Keep the newer host in its own DLL, just as it is in ReShade. The test executable contains
# both LT font implementations, so it also detects accidental symbol sharing at link time.
add_library(test_host_19310 SHARED
    overlay_font_test.cpp
    ${imgui_19310_SOURCE_DIR}/imgui.cpp
    ${imgui_19310_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_19310_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_19310_SOURCE_DIR}/imgui_widgets.cpp
)
target_include_directories(test_host_19310 PRIVATE ../src ${imgui_19310_SOURCE_DIR})
target_compile_definitions(test_host_19310 PRIVATE IMGUI_DISABLE_OBSOLETE_FUNCTIONS)

add_executable(overlay_font_test overlay_font_test.cpp ../src/overlay_font.cpp ../src/shared_state.cpp)
target_include_directories(overlay_font_test PRIVATE ../src)
target_link_libraries(overlay_font_test PRIVATE
    test_host_19310 imgui_lib imgui_font_19310 CrimsonDesertCore::core DetourModKit
)
add_test(NAME overlay_font COMMAND overlay_font_test)
