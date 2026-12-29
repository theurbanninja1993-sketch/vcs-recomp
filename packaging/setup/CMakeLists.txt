# The setup window of a release: choose the disc, build, play. make_release.sh puts
# it beside ps2x_build, which does the work; this only draws and asks.
#
#   cmake -S packaging/setup -B build-setup -DCMAKE_BUILD_TYPE=Release && cmake --build build-setup
#   Windows: add -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/llvm-mingw-x86_64.cmake -DLLVM_MINGW_ROOT=<llvm-mingw>
cmake_minimum_required(VERSION 3.20)
project(ps2x_setup C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# gnu17: C23's strtol would ask for glibc 2.38.
set(CMAKE_C_STANDARD 17)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

get_filename_component(PORT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)

# The same versions as ps2xRuntime/CMakeLists.txt.
include(FetchContent)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_GAMES OFF CACHE BOOL "" FORCE)
FetchContent_Declare(raylib
    URL https://github.com/raysan5/raylib/archive/refs/tags/5.5.tar.gz
    URL_HASH SHA256=aea98ecf5bc5c5e0b789a76de0083a21a70457050ea4cc2aec7566935f5e258e
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_Declare(imgui
    URL https://github.com/ocornut/imgui/archive/refs/tags/v1.92.7-docking.tar.gz
    URL_HASH SHA256=2c58e28c957497eba0ed01c48a0bc5f118ec5f10a1c3721ba9436253a623bd72
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_Declare(rlImGui
    URL https://github.com/raylib-extras/rlImGui/archive/118221c8a532501a3c2c236b62950877cbefc2b4.tar.gz
    URL_HASH SHA256=8240dbe590aec8122cb0769b7c920461b1e17d5dcae029530a760fd97c2041e4
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_SUBDIR none) # its own build files are not used
FetchContent_MakeAvailable(raylib imgui rlImGui)

# rlImGui swaps Circle and Square; the game's build corrects the same.
file(READ "${rlimgui_SOURCE_DIR}/rlImGui.cpp" RLIMGUI)
string(REPLACE "GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, ImGuiKey_GamepadFaceLeft" "GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, ImGuiKey_GamepadFaceRight" RLIMGUI "${RLIMGUI}")
string(REPLACE "GAMEPAD_BUTTON_RIGHT_FACE_LEFT, ImGuiKey_GamepadFaceRight" "GAMEPAD_BUTTON_RIGHT_FACE_LEFT, ImGuiKey_GamepadFaceLeft" RLIMGUI "${RLIMGUI}")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/rlImGui_patched.cpp" CONTENT "${RLIMGUI}" @ONLY)

add_executable(ps2x_setup setup.cpp setup_ui.cpp setup_platform.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/rlImGui_patched.cpp"
    "${imgui_SOURCE_DIR}/imgui.cpp" "${imgui_SOURCE_DIR}/imgui_draw.cpp"
    "${imgui_SOURCE_DIR}/imgui_tables.cpp" "${imgui_SOURCE_DIR}/imgui_widgets.cpp")
target_compile_definitions(ps2x_setup PRIVATE PS2X_ENABLE_DEBUG_UI=1)
target_include_directories(ps2x_setup PRIVATE "${PORT}/ps2xRuntime/include" "${PORT}/ps2xIOP/include"
    "${imgui_SOURCE_DIR}" "${rlimgui_SOURCE_DIR}")
target_link_libraries(ps2x_setup PRIVATE raylib)
if(WIN32)
    set_target_properties(ps2x_setup PROPERTIES WIN32_EXECUTABLE ON)
    target_link_libraries(ps2x_setup PRIVATE comdlg32 ole32)
    target_link_options(ps2x_setup PRIVATE -static -s)
else()
    # Runs on systems with an older glibc than this one: see glibc_compat.c.
    target_sources(ps2x_setup PRIVATE glibc_compat.c)
    target_link_options(ps2x_setup PRIVATE -s -static-libstdc++ -static-libgcc
        "-Wl,--wrap=sqrtf" "-Wl,--wrap=acosf" "-Wl,--wrap=asinf" "-Wl,--wrap=atan2f"
        "-Wl,--wrap=fmod" "-Wl,--wrap=fmodf")
endif()
