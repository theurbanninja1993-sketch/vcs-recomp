cmake_minimum_required(VERSION 3.20)

project(PS2Runtime VERSION 0.1.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(PS2X_ENABLE_RUNNER_UNITY_BUILD "Build ps2EntryRunner with CMake unity build" ON)
set(PS2X_RUNNER_UNITY_BUILD_BATCH_SIZE 32 CACHE STRING "Unity build batch size for ps2EntryRunner")
option(PS2X_ENABLE_RUNNER_PCH "Precompile the heavy runtime headers for ps2EntryRunner" ON)
option(PS2X_ENABLE_SCCACHE "Use sccache as compiler launcher when available" ON)

option(PS2X_ENABLE_RUNTIME_LOGS "Enable PS2 runtime logs" ON)
option(PS2X_ENABLE_AGRESSIVE_LOGS "Enable very verbose/agressive PS2 runtime logs" ON)
option(PS2X_ENABLE_FUNCTION_LOG_TRACKER "Log every recompiled function entry/exit to ps2_log.txt (very slow, GBs per minute)" OFF)
option(PS2X_ENABLE_IOP_RPC_TRACE "Log unhandled IOP/SIF RPC trace suggestions" ON)
option(PS2X_STRICT_RETURN_DIAGNOSTICS "Route generated JR $ra returns through runtime branch diagnostics" OFF)
option(PS2X_SHOW_WINDOWS_CONSOLE "Show a console window for ps2EntryRunner on Windows release builds" ON)
option(PS2X_ENABLE_DEBUG_UI "Build the desktop runtime debug UI" ON)

if(PS2X_ENABLE_SCCACHE)
    find_program(PS2X_SCCACHE_PROGRAM sccache)

    if(PS2X_SCCACHE_PROGRAM)
        if(CMAKE_C_COMPILER)
            set(CMAKE_C_COMPILER_LAUNCHER "${PS2X_SCCACHE_PROGRAM}")
        endif()

        set(CMAKE_CXX_COMPILER_LAUNCHER "${PS2X_SCCACHE_PROGRAM}")
        message(STATUS "Using sccache: ${PS2X_SCCACHE_PROGRAM}")
    else()
        message(STATUS "sccache not found; continuing without compiler launcher")
    endif()
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/ReleaseMode.cmake")

set(PS2X_IS_VITA OFF)

if((CMAKE_C_COMPILER MATCHES "arm-vita-eabi") OR
    (CMAKE_CXX_COMPILER MATCHES "arm-vita-eabi"))
    set(PS2X_IS_VITA ON)
endif()

set(PS2X_IS_ANDROID OFF)

if(ANDROID)
    set(PS2X_IS_ANDROID ON)
endif()

option(PS2X_VITA_CREATE_PACKAGE "Create Vita eboot/vpk targets" ON)
set(PS2X_VITA_APP_NAME "PS2 Retro X" CACHE STRING "Display name for the Vita bubble")
set(PS2X_VITA_TITLEID "RANJ00001" CACHE STRING "9-character Vita title id")
set(PS2X_VITA_VERSION "01.00" CACHE STRING "Vita app version")
set(PS2X_DEFAULT_BOOT_ELF "" CACHE STRING "Guest ELF path passed directly to main() when argv is unavailable")

if(PS2X_IS_VITA)
    if(NOT DEFINED ENV{VITASDK})
        message(FATAL_ERROR "VITASDK is not defined. Configure inside the VitaSDK environment or pass the Vita toolchain file.")
    endif()

    set(PS2X_VITASDK "$ENV{VITASDK}")

    if(NOT EXISTS "${PS2X_VITASDK}/share/vita.cmake")
        message(FATAL_ERROR "Could not find vita.cmake under ${PS2X_VITASDK}/share.")
    endif()

    include("${PS2X_VITASDK}/share/vita.cmake" REQUIRED)
else()
    include(FetchContent)
    set(FETCHCONTENT_QUIET FALSE)
    set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(BUILD_GAMES OFF CACHE BOOL "" FORCE)

    if(PS2X_IS_ANDROID)
        set(PLATFORM "Android" CACHE STRING "" FORCE)
    endif()

    FetchContent_Declare(
        raylib
        URL https://github.com/raysan5/raylib/archive/refs/tags/5.5.tar.gz
        URL_HASH SHA256=aea98ecf5bc5c5e0b789a76de0083a21a70457050ea4cc2aec7566935f5e258e
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_MakeAvailable(raylib)

    if(PS2X_ENABLE_DEBUG_UI AND NOT PS2X_IS_ANDROID)
        FetchContent_Declare(
            imgui
            URL https://github.com/ocornut/imgui/archive/refs/tags/v1.92.7-docking.tar.gz
            URL_HASH SHA256=2c58e28c957497eba0ed01c48a0bc5f118ec5f10a1c3721ba9436253a623bd72
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        )
        FetchContent_GetProperties(imgui)

        if(NOT imgui_POPULATED)
            FetchContent_Populate(imgui)
        endif()

        set(PS2X_IMGUI_SOURCE_DIR "${imgui_SOURCE_DIR}")

        add_library(imgui STATIC
            "${PS2X_IMGUI_SOURCE_DIR}/imgui.cpp"
            "${PS2X_IMGUI_SOURCE_DIR}/imgui_draw.cpp"
            "${PS2X_IMGUI_SOURCE_DIR}/imgui_tables.cpp"
            "${PS2X_IMGUI_SOURCE_DIR}/imgui_widgets.cpp"
            "${PS2X_IMGUI_SOURCE_DIR}/imgui_demo.cpp"
        )
        target_include_directories(imgui PUBLIC "${PS2X_IMGUI_SOURCE_DIR}")

        FetchContent_Declare(
            rlImGui
            URL https://github.com/raylib-extras/rlImGui/archive/118221c8a532501a3c2c236b62950877cbefc2b4.tar.gz
            URL_HASH SHA256=8240dbe590aec8122cb0769b7c920461b1e17d5dcae029530a760fd97c2041e4
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        )
        FetchContent_GetProperties(rlImGui)

        if(NOT rlimgui_POPULATED)
            FetchContent_Populate(rlImGui)
        endif()

        set(PS2X_RLIMGUI_SOURCE_DIR "${rlimgui_SOURCE_DIR}")

        # rlImGui's gamepad mapping swaps Square/Circle (B and X) and Start/Back;
        # build a corrected copy so menu navigation uses Circle to go back.
        file(READ "${PS2X_RLIMGUI_SOURCE_DIR}/rlImGui.cpp" PS2X_RLIMGUI_CPP)
        string(REPLACE "GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, ImGuiKey_GamepadFaceLeft" "GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, ImGuiKey_GamepadFaceRight"
               PS2X_RLIMGUI_CPP "${PS2X_RLIMGUI_CPP}")
        string(REPLACE "GAMEPAD_BUTTON_RIGHT_FACE_LEFT, ImGuiKey_GamepadFaceRight" "GAMEPAD_BUTTON_RIGHT_FACE_LEFT, ImGuiKey_GamepadFaceLeft"
               PS2X_RLIMGUI_CPP "${PS2X_RLIMGUI_CPP}")
        string(REPLACE "GAMEPAD_BUTTON_MIDDLE_LEFT, ImGuiKey_GamepadStart" "GAMEPAD_BUTTON_MIDDLE_LEFT, ImGuiKey_GamepadBack"
               PS2X_RLIMGUI_CPP "${PS2X_RLIMGUI_CPP}")
        string(REPLACE "GAMEPAD_BUTTON_MIDDLE_RIGHT, ImGuiKey_GamepadBack" "GAMEPAD_BUTTON_MIDDLE_RIGHT, ImGuiKey_GamepadStart"
               PS2X_RLIMGUI_CPP "${PS2X_RLIMGUI_CPP}")
        # ...and read the first slot holding a real gamepad, not always slot 0.
        string(REPLACE "IsGamepadAvailable(0)" "IsGamepadAvailable(ps2xImGuiPad())" PS2X_RLIMGUI_CPP "${PS2X_RLIMGUI_CPP}")
        string(REPLACE "IsGamepadButtonPressed(0, " "IsGamepadButtonPressed(ps2xImGuiPad(), " PS2X_RLIMGUI_CPP "${PS2X_RLIMGUI_CPP}")
        string(REPLACE "IsGamepadButtonReleased(0, " "IsGamepadButtonReleased(ps2xImGuiPad(), " PS2X_RLIMGUI_CPP "${PS2X_RLIMGUI_CPP}")
        string(REPLACE "GetGamepadAxisMovement(0, " "GetGamepadAxisMovement(ps2xImGuiPad(), " PS2X_RLIMGUI_CPP "${PS2X_RLIMGUI_CPP}")
        # The left stick moves the menu's cursor (ps2_menu_style.cpp); the right one scrolls.
        string(REPLACE "GAMEPAD_AXIS_LEFT_X, ImGuiKey_GamepadLStick" "GAMEPAD_AXIS_RIGHT_X, ImGuiKey_GamepadLStick" PS2X_RLIMGUI_CPP "${PS2X_RLIMGUI_CPP}")
        string(REPLACE "GAMEPAD_AXIS_LEFT_Y, ImGuiKey_GamepadLStick" "GAMEPAD_AXIS_RIGHT_Y, ImGuiKey_GamepadLStick" PS2X_RLIMGUI_CPP "${PS2X_RLIMGUI_CPP}")
        string(REPLACE "#include \"rlImGui.h\"" "#include \"rlImGui.h\"\nint (*g_ps2xImGuiPadSelector)() = nullptr;\nstatic int ps2xImGuiPad() { if (g_ps2xImGuiPadSelector) { const int pad = g_ps2xImGuiPadSelector(); return pad < 0 ? 0 : pad; } for (int i = 0; i < 4; ++i) if (IsGamepadAvailable(i)) return i; return 0; }"
               PS2X_RLIMGUI_CPP "${PS2X_RLIMGUI_CPP}")
        set(PS2X_RLIMGUI_PATCHED "${CMAKE_CURRENT_BINARY_DIR}/rlImGui_patched.cpp")
        file(CONFIGURE OUTPUT "${PS2X_RLIMGUI_PATCHED}" CONTENT "${PS2X_RLIMGUI_CPP}" @ONLY)

        add_library(rlImGui STATIC
            "${PS2X_RLIMGUI_PATCHED}"
        )
        target_include_directories(rlImGui PUBLIC "${PS2X_RLIMGUI_SOURCE_DIR}")
        target_link_libraries(rlImGui PUBLIC raylib imgui)
    endif()
endif()

add_library(ps2_host_backend INTERFACE)

set(PS2X_DEFAULT_BOOT_ELF_DEFINE "")

if(PS2X_DEFAULT_BOOT_ELF)
    set(PS2X_DEFAULT_BOOT_ELF_DEFINE "${PS2X_DEFAULT_BOOT_ELF}")
    string(REPLACE "\\" "\\\\" PS2X_DEFAULT_BOOT_ELF_DEFINE "${PS2X_DEFAULT_BOOT_ELF_DEFINE}")
    string(REPLACE "\"" "\\\"" PS2X_DEFAULT_BOOT_ELF_DEFINE "${PS2X_DEFAULT_BOOT_ELF_DEFINE}")
endif()

if(PS2X_IS_VITA)
    set(PS2X_VITA_PREFIX "${PS2X_VITASDK}/arm-vita-eabi")
    set(PS2X_VITA_EXTRA_INCLUDE_DIRS "" CACHE STRING "Extra include directories for Vita host dependencies")
    set(PS2X_VITA_LIBRARY_DIR "${PS2X_VITA_PREFIX}/lib")
    set(PS2X_VITA_REQUIRED_LIBRARY_NAMES
        raylib
        SDL2
        OpenSLES
        taihen_stub
        SceAppMgr_stub
        SceCtrl_stub
        SceGxm_stub
        SceCommonDialog_stub
        SceLibKernel_stub
        SceAudio_stub
        SceTouch_stub
        SceHid_stub
        SceMotion_stub
        SceSysmodule_stub
        SceIofilemgr_stub
        SceNetCtl_stub
        SceNet_stub
        SceDisplay_stub
        SceAppUtil_stub
        SceAudioIn_stub
        ScePower_stub
        SceProcessmgr_stub
        SceIme_stub
        libIMGEGL_stub_weak
        libgpu_es4_ext_stub_weak
        libGLESv2_stub_weak
        libGL_stub_weak
        libGLESv1_CM_stub_weak
    )

    set(PS2X_VITA_INCLUDE_DIRS
        "${PS2X_VITA_PREFIX}/include"
    )

    foreach(PS2X_VITA_OPTIONAL_INCLUDE_DIR IN ITEMS
        "${PS2X_VITA_PREFIX}/include/raylib"
        "${PS2X_VITA_PREFIX}/include/SDL2")
        if(EXISTS "${PS2X_VITA_OPTIONAL_INCLUDE_DIR}")
            list(APPEND PS2X_VITA_INCLUDE_DIRS "${PS2X_VITA_OPTIONAL_INCLUDE_DIR}")
        endif()
    endforeach()

    if(PS2X_VITA_EXTRA_INCLUDE_DIRS)
        list(APPEND PS2X_VITA_INCLUDE_DIRS ${PS2X_VITA_EXTRA_INCLUDE_DIRS})
    endif()

    if(NOT EXISTS "${PS2X_VITA_PREFIX}/include/SDL2/SDL.h")
        message(FATAL_ERROR
            "Missing SDL2 headers under ${PS2X_VITA_PREFIX}/include/SDL2. "
            "Quenom/raylib-5.5-vita requires SDL2 with PVR support installed into VitaSDK.")
    endif()

    if(NOT EXISTS "${PS2X_VITA_LIBRARY_DIR}")
        message(FATAL_ERROR "Missing Vita library directory: ${PS2X_VITA_LIBRARY_DIR}")
    endif()

    function(ps2x_find_vita_library out_var library_name)
        string(MAKE_C_IDENTIFIER "${library_name}" library_id)
        set(cache_var "PS2X_VITA_LIB_${library_id}")

        find_library(${cache_var}
            NAMES "${library_name}" "${library_name}.a" "lib${library_name}.a"
            PATHS "${PS2X_VITA_LIBRARY_DIR}"
            NO_DEFAULT_PATH
        )

        if(NOT ${cache_var})
            message(FATAL_ERROR
                "Could not find Vita library '${library_name}' under ${PS2X_VITA_LIBRARY_DIR}. "
                "Install Quenom/raylib-5.5-vita and its SDL2/PVR dependencies into VitaSDK first.")
        endif()

        set(${out_var} "${${cache_var}}" PARENT_SCOPE)
    endfunction()

    set(PS2X_VITA_RESOLVED_LIBRARIES "")

    foreach(PS2X_VITA_LIBRARY_NAME IN LISTS PS2X_VITA_REQUIRED_LIBRARY_NAMES)
        ps2x_find_vita_library(PS2X_VITA_LIBRARY_PATH "${PS2X_VITA_LIBRARY_NAME}")
        list(APPEND PS2X_VITA_RESOLVED_LIBRARIES "${PS2X_VITA_LIBRARY_PATH}")
    endforeach()

    target_compile_definitions(ps2_host_backend INTERFACE PLATFORM_VITA)
    target_include_directories(ps2_host_backend INTERFACE ${PS2X_VITA_INCLUDE_DIRS})
    target_link_libraries(ps2_host_backend INTERFACE
        ${PS2X_VITA_RESOLVED_LIBRARIES}
        m
        c
        pthread
    )
else()
    target_link_libraries(ps2_host_backend INTERFACE raylib)

    if(PS2X_IS_ANDROID)
        target_link_libraries(ps2_host_backend INTERFACE log android)
    endif()
endif()

if(PS2X_IS_ANDROID)
    set(PS2X_ENABLE_FFMPEG_DEFAULT OFF)
else()
    set(PS2X_ENABLE_FFMPEG_DEFAULT ON)
endif()

option(PS2X_ENABLE_FFMPEG "Enable FFmpeg-backed MPEG video decoding" ${PS2X_ENABLE_FFMPEG_DEFAULT})

if(NOT PS2X_ENABLE_FFMPEG)
    message(STATUS "FFmpeg disabled; MPEG video decode falls back to stub frames")
    add_library(ffmpeg INTERFACE)
elseif(WIN32)
    include(ExternalProject)

    set(FFMPEG_PREBUILT_TAG "n7.1-241205")
    set(FFMPEG_PREBUILT_URL
        "https://github.com/System233/ffmpeg-msvc-prebuilt/releases/download/${FFMPEG_PREBUILT_TAG}/ffmpeg-${FFMPEG_PREBUILT_TAG}-lgpl-amd64-shared.zip")

    set(FFMPEG_PREFIX_DIR "${CMAKE_BINARY_DIR}/ThirdParty/ffmpeg-prefix")
    set(FFMPEG_SOURCE_DIR "${FFMPEG_PREFIX_DIR}/src/ffmpeg_external")
    set(FFMPEG_INCLUDE_DIR "${FFMPEG_SOURCE_DIR}/include")
    set(FFMPEG_LIB_DIR "${FFMPEG_SOURCE_DIR}/bin")
    set(FFMPEG_BIN_DIR "${FFMPEG_SOURCE_DIR}/bin")

    ExternalProject_Add(ffmpeg_external
        URL "${FFMPEG_PREBUILT_URL}"
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        PREFIX "${FFMPEG_PREFIX_DIR}"
        CONFIGURE_COMMAND ""
        BUILD_COMMAND ""
        INSTALL_COMMAND ""
        BUILD_BYPRODUCTS
        "${FFMPEG_LIB_DIR}/avcodec.lib"
        "${FFMPEG_LIB_DIR}/avformat.lib"
        "${FFMPEG_LIB_DIR}/avutil.lib"
        "${FFMPEG_LIB_DIR}/swresample.lib"
        "${FFMPEG_LIB_DIR}/swscale.lib"
    )

    # Link against the import libraries shipped with the Windows DLLs.
    add_library(ffmpeg_avcodec STATIC IMPORTED GLOBAL)
    set_target_properties(ffmpeg_avcodec PROPERTIES
        IMPORTED_LOCATION "${FFMPEG_LIB_DIR}/avcodec.lib"
        INTERFACE_INCLUDE_DIRECTORIES "${FFMPEG_INCLUDE_DIR}"
    )
    add_dependencies(ffmpeg_avcodec ffmpeg_external)

    add_library(ffmpeg_avformat STATIC IMPORTED GLOBAL)
    set_target_properties(ffmpeg_avformat PROPERTIES
        IMPORTED_LOCATION "${FFMPEG_LIB_DIR}/avformat.lib"
        INTERFACE_INCLUDE_DIRECTORIES "${FFMPEG_INCLUDE_DIR}"
    )
    add_dependencies(ffmpeg_avformat ffmpeg_external)

    add_library(ffmpeg_avutil STATIC IMPORTED GLOBAL)
    set_target_properties(ffmpeg_avutil PROPERTIES
        IMPORTED_LOCATION "${FFMPEG_LIB_DIR}/avutil.lib"
        INTERFACE_INCLUDE_DIRECTORIES "${FFMPEG_INCLUDE_DIR}"
    )
    add_dependencies(ffmpeg_avutil ffmpeg_external)

    add_library(ffmpeg_swresample STATIC IMPORTED GLOBAL)
    set_target_properties(ffmpeg_swresample PROPERTIES
        IMPORTED_LOCATION "${FFMPEG_LIB_DIR}/swresample.lib"
        INTERFACE_INCLUDE_DIRECTORIES "${FFMPEG_INCLUDE_DIR}"
    )
    add_dependencies(ffmpeg_swresample ffmpeg_external)

    add_library(ffmpeg_swscale STATIC IMPORTED GLOBAL)
    set_target_properties(ffmpeg_swscale PROPERTIES
        IMPORTED_LOCATION "${FFMPEG_LIB_DIR}/swscale.lib"
        INTERFACE_INCLUDE_DIRECTORIES "${FFMPEG_INCLUDE_DIR}"
    )
    add_dependencies(ffmpeg_swscale ffmpeg_external)

    add_library(ffmpeg INTERFACE)
    target_link_libraries(ffmpeg INTERFACE
        ffmpeg_avcodec
        ffmpeg_avformat
        ffmpeg_avutil
        ffmpeg_swresample
        ffmpeg_swscale
        bcrypt
        secur32
        ws2_32
        user32
        advapi32
        ole32
        shell32
    )

    set(PS2X_FFMPEG_BIN_DIR "${FFMPEG_BIN_DIR}" CACHE INTERNAL "Directory containing FFmpeg runtime DLLs")
    set(PS2X_COPY_FFMPEG_DLLS_SCRIPT
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CopyFfmpegDlls.cmake"
        CACHE INTERNAL
        "Script used to stage FFmpeg runtime DLLs beside executables")
else()
    # The system's FFmpeg when it is asked for and there; else the part the games need,
    # from its source (cmake/ffmpeg-min).
    if(PS2X_PORTABLE_LINUX OR PS2X_IS_ANDROID)
        set(PS2X_SYSTEM_FFMPEG_DEFAULT OFF)
    else()
        set(PS2X_SYSTEM_FFMPEG_DEFAULT ON)
    endif()
    option(PS2X_SYSTEM_FFMPEG "Use the system's FFmpeg when it is installed" ${PS2X_SYSTEM_FFMPEG_DEFAULT})
    if(PS2X_SYSTEM_FFMPEG)
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(FFMPEG QUIET IMPORTED_TARGET GLOBAL libavcodec libavutil libswscale)
        endif()
    endif()

    add_library(ffmpeg INTERFACE)
    if(TARGET PkgConfig::FFMPEG)
        target_link_libraries(ffmpeg INTERFACE PkgConfig::FFMPEG)
    elseif(UNIX AND NOT APPLE)
        message(STATUS "FFmpeg: the MPEG-2 decoder is built from its source")
        add_subdirectory(cmake/ffmpeg-min)
        target_link_libraries(ffmpeg INTERFACE ps2x_avcodec ps2x_swscale)
    else()
        message(FATAL_ERROR "FFmpeg (libavcodec, libavutil, libswscale) was not found through pkg-config")
    endif()
endif()

function(ps2x_stage_ffmpeg_runtime_dlls target_name)
    if(NOT WIN32)
        return()
    endif()

    if(NOT PS2X_FFMPEG_BIN_DIR OR NOT PS2X_COPY_FFMPEG_DLLS_SCRIPT)
        return()
    endif()

    if(TARGET ffmpeg_external)
        add_dependencies(${target_name} ffmpeg_external)
    endif()

    add_custom_command(
        TARGET ${target_name} POST_BUILD
        COMMAND "${CMAKE_COMMAND}"
        "-Dsource_dir=${PS2X_FFMPEG_BIN_DIR}"
        "-Ddest_dir=$<TARGET_FILE_DIR:${target_name}>"
        -P "${PS2X_COPY_FFMPEG_DLLS_SCRIPT}"
        VERBATIM
    )
endfunction()

# ---------------------------------------------------------------- achievements
# A local achievement set, evaluated against the guest's own memory. rcheevos is
# the evaluator and only its runtime half is wanted - the api and client halves
# are for talking to RetroAchievements, which a set that lives beside the port
# does not do. See docs/vcs-handoff.md, open work item 16, for why it is local.
option(PS2X_ACHIEVEMENTS "Evaluate a local achievement set" ON)

if(PS2X_ACHIEVEMENTS)
    include(FetchContent)

    set(PS2X_RCHEEVOS_REV "dfdc64ea035c34aa168cf13bbda72b71ca4eba1e" CACHE STRING
        "rcheevos revision the achievement engine is built from")
    FetchContent_Declare(
        rcheevos
        URL https://github.com/RetroAchievements/rcheevos/archive/${PS2X_RCHEEVOS_REV}.tar.gz
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_GetProperties(rcheevos)
    if(NOT rcheevos_POPULATED)
        FetchContent_Populate(rcheevos)
    endif()

    set(PS2X_RCHEEVOS_SOURCE_DIR "${rcheevos_SOURCE_DIR}")

    # The runtime half, plus the helpers it needs: the same sources the library's
    # own Makefile.common lists as RC_RUNTIME_OBJS and RC_UTIL_OBJS.
    add_library(ps2x_rcheevos STATIC
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/runtime/rc_alloc.c"
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/runtime/rc_condition.c"
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/runtime/rc_condset.c"
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/runtime/rc_consoleinfo.c"
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/runtime/rc_format.c"
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/runtime/rc_lboard.c"
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/runtime/rc_memref.c"
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/runtime/rc_operand.c"
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/runtime/rc_richpresence.c"
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/runtime/rc_runtime.c"
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/runtime/rc_runtime_progress.c"
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/runtime/rc_trigger.c"
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/runtime/rc_typed_value.c"
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/runtime/rc_value.c"
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/util/md5.c"
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/util/rc_compat.c"
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/util/rc_util.c"
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/util/rc_version.c"
    )
    target_include_directories(ps2x_rcheevos PUBLIC "${PS2X_RCHEEVOS_SOURCE_DIR}/include")
    target_include_directories(ps2x_rcheevos PRIVATE
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/runtime"
        "${PS2X_RCHEEVOS_SOURCE_DIR}/src/util"
    )
    set_target_properties(ps2x_rcheevos PROPERTIES C_STANDARD 99)
endif()

add_library(ps2_runtime STATIC
    src/lib/ps2_platform.cpp
    src/lib/ps2_music_station.cpp
    src/lib/ps2_radio_wheel.cpp
    src/lib/ps2_weapon_wheel.cpp
    src/lib/ps2_stories_xtx.cpp
    src/lib/stories_tiles.cpp
    src/lib/ps2_log_capture.cpp
    src/lib/ps2_cheats.cpp
    src/lib/game_overrides.cpp
    src/lib/gs/ps2_gif_arbiter.cpp
    src/lib/ps2_audio.cpp
    src/lib/ps2_audio_vag.cpp
    src/lib/gs/ps2_gs_memory.cpp
    src/lib/gs/gs_frontend.cpp
    src/lib/gs/gs_default_backend.cpp
    src/lib/gs/gs_cpu_backend.cpp
    src/lib/gs/gs_threaded_backend.cpp
    src/lib/gs/gs_gpu_backend.cpp
    src/lib/gs/gs_thread_sampler.cpp
    src/lib/gs/gpu/gl_context.cpp
    src/lib/gs/vk/vk_context.cpp
    src/lib/gs/vk/vk_gs.cpp
    src/lib/gs/vk/vk_share.cpp
    src/lib/gs/vk/vk_tests.cpp
    src/lib/gs/vk/vk_backend.cpp
    src/lib/gs/gs_swizzle_tables.cpp
    src/lib/gs/gpu/gs_gpu_renderer.cpp
    src/lib/gs/gs_texture_replacements.cpp
    src/lib/gs/gs_texture_matcher.cpp
    src/lib/ps2_iop_host.cpp
    src/lib/ps2_iop_worker.cpp
    src/lib/ps2_memory.cpp
    src/lib/ps2_host_settings.cpp
    src/lib/ps2_host_ring.cpp
    src/lib/ps2_host_interp.cpp
    src/lib/ps2_perf_overlay.cpp
    src/lib/ps2_camera.cpp
    src/lib/ps2_mods.cpp
    src/lib/ps2_pad.cpp
    src/lib/ps2_pad_rumble.cpp
    src/lib/ps2_pad_gyro.cpp
    src/lib/ps2_prompt_art.cpp
    src/lib/ps2_rom_device.cpp
    src/lib/ps2_vfs.cpp
    src/lib/ps2_runtime.cpp
    src/lib/ps2_vif1_interpreter.cpp
    src/lib/ps2_vif1_inbetween.cpp
    src/lib/ps2_vif1_parallel.cpp
    src/lib/vu/ps2_vu1_core.cpp
    src/lib/vu/ps2_vu1_upper.cpp
    src/lib/vu/ps2_vu1_lower.cpp
    src/lib/vu/ps2_vu1_programs.cpp
    src/lib/games_database.cpp
    src/lib/ps2_achievements.cpp
    src/lib/ps2_recomp_launcher.cpp
    src/lib/ps2_retry_screen.cpp
)

# The source revision for debug reports (F2 > Debug): the git commit when the
# build was configured; in a release bundle (no .git), the SOURCE_REVISION
# file make_release.sh writes; else "unknown".
set(PS2X_SOURCE_REVISION "unknown")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../SOURCE_REVISION")
    file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../SOURCE_REVISION" PS2X_SOURCE_REVISION LIMIT_COUNT 1)
endif()
find_package(Git QUIET)
if(GIT_FOUND)
    execute_process(COMMAND "${GIT_EXECUTABLE}" describe --always --dirty --tags
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE PS2X_GIT_DESCRIBE OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET
        RESULT_VARIABLE PS2X_GIT_RESULT)
    if(PS2X_GIT_RESULT EQUAL 0 AND PS2X_GIT_DESCRIBE)
        set(PS2X_SOURCE_REVISION "${PS2X_GIT_DESCRIBE}")
    endif()
endif()
set_source_files_properties(src/lib/ps2_log_capture.cpp src/lib/ps2_achievements.cpp PROPERTIES
    COMPILE_DEFINITIONS "PS2X_SOURCE_REVISION=\"${PS2X_SOURCE_REVISION}\"")

# Host-CPU code generation for the runtime/IOP libraries (VU1 interpreter, GS
# rasterizer, SPU2). FP contraction stays off so FMA can't change emulated
# float results (verified with tools/vu1_replay).
option(PS2X_NATIVE_ARCH "Compile the runtime libraries for the build machine's CPU" OFF)
if(PS2X_NATIVE_ARCH AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(ps2_runtime PRIVATE -march=native -ffp-contract=off)
    if(TARGET ps2_iop)
        target_compile_options(ps2_iop PRIVATE -march=native -ffp-contract=off)
    endif()
endif()

# Profile-guided optimisation of the runtime and IOP libraries, the generated game
# code and the compiled VU1 programs (applied at the end of this file, when all of
# those targets exist).
#   PS2X_PGO=generate -> run tools/vu1_replay + a gameplay session, then
#   PS2X_PGO=use      -> rebuild with the collected profile in PS2X_PGO_DIR.
set(PS2X_PGO "off" CACHE STRING "Runtime PGO mode: off, generate or use")
set(PS2X_PGO_DIR "${CMAKE_BINARY_DIR}/pgo" CACHE PATH "Runtime PGO profile directory")
# PGO for both compilers this project builds with. The gate here used to be GCC-only,
# which meant the one platform with a performance problem - Windows, built with clang -
# was the one platform that could not be profiled at all.
#
#   GCC   : -fprofile-generate=<dir> writes .gcda into the directory and
#           -fprofile-use=<dir> reads them.
#   clang : -fprofile-instr-generate writes .profraw where LLVM_PROFILE_FILE points at
#           run time; -fprofile-instr-use wants the merged file, so collect with
#           LLVM_PROFILE_FILE=<PS2X_PGO_DIR>/%p.profraw, run tools/make_pgo_profile.sh,
#           then rebuild. llvm-mingw ships both the profile runtime and llvm-profdata.
#
# A profile is platform specific. The clang route usually transfers between an x86-64
# host build and the llvm-mingw cross build of the same source, but the honest profile
# is the one collected by running the game on the machine being built for.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set(PS2X_PGO_GENERATE_FLAGS -fprofile-generate=${PS2X_PGO_DIR} -fprofile-update=single)
    set(PS2X_PGO_GENERATE_LINK_FLAGS -fprofile-generate=${PS2X_PGO_DIR})
    set(PS2X_PGO_USE_FLAGS -fprofile-use=${PS2X_PGO_DIR} -fprofile-correction -fprofile-partial-training -Wno-missing-profile -Wno-coverage-mismatch)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # -fprofile-generate, not -fprofile-instr-generate. The front-end mode registers
    # its counters object by object through constructors, and on the llvm-mingw cross
    # build those registrations do not survive into the executable: the profile
    # runtime links, initialises, creates the file, and then reports "Total
    # functions: 0". The IR mode puts its counters in a section the runtime walks
    # directly, so it does not depend on any of that. Same LLVM_PROFILE_FILE, same
    # llvm-profdata merge, same default.profdata.
    set(PS2X_PGO_GENERATE_FLAGS -fprofile-generate)
    set(PS2X_PGO_GENERATE_LINK_FLAGS -fprofile-generate)
    set(PS2X_PGO_PROFILE "${PS2X_PGO_DIR}/default.profdata")
    # A release carries a profile recorded for its game (on Windows, hence the name; the
    # portable Linux build uses it too). Only the compiler generation that recorded it
    # hashes functions the same way.
    option(PS2X_RELEASE_PROFILE "Use the profile a release carries (profile/windows-x64.profdata)" ON)
    set(PS2X_RELEASE_PROFILE_FILE "${CMAKE_SOURCE_DIR}/profile/windows-x64.profdata")
    if(PS2X_RELEASE_PROFILE AND PS2X_PGO STREQUAL "off" AND (WIN32 OR PS2X_PORTABLE_LINUX) AND EXISTS "${PS2X_RELEASE_PROFILE_FILE}")
        if(CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 19 AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 20)
            set(PS2X_PGO "use")
            set(PS2X_PGO_PROFILE "${PS2X_RELEASE_PROFILE_FILE}")
            message(STATUS "Speed profile: ${PS2X_PGO_PROFILE}")
        else()
            message(STATUS "Speed profile not used: it is for clang 19, this is ${CMAKE_CXX_COMPILER_VERSION}")
        endif()
    endif()
    # Static functions are named with their source file. Without its folder, or a
    # profile fits only builds in the folder it was recorded from.
    set(PS2X_PGO_NAME_FLAGS "SHELL:-mllvm -static-func-full-module-prefix=false")
    list(APPEND PS2X_PGO_GENERATE_FLAGS ${PS2X_PGO_NAME_FLAGS})
    set(PS2X_PGO_USE_FLAGS "-fprofile-use=${PS2X_PGO_PROFILE}" ${PS2X_PGO_NAME_FLAGS} -Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled)
endif()
if(PS2X_ENABLE_RUNTIME_LOGS)
    target_compile_definitions(ps2_runtime PUBLIC
        PS2_RUNTIME_LOGS=1
    )
endif()

if(PS2X_ENABLE_AGRESSIVE_LOGS)
    target_compile_definitions(ps2_runtime PUBLIC
        AGRESSIVE_LOGS=1
    )
endif()

if(PS2X_ENABLE_FUNCTION_LOG_TRACKER)
    target_compile_definitions(ps2_runtime PUBLIC
        PS2_FUNCTION_LOG_TRACKER=1
    )
endif()

if(PS2X_ENABLE_IOP_RPC_TRACE)
    target_compile_definitions(ps2_runtime PUBLIC
        PS2X_ENABLE_IOP_RPC_TRACE=1
    )
else()
    target_compile_definitions(ps2_runtime PUBLIC
        PS2X_ENABLE_IOP_RPC_TRACE=0
    )
endif()

if(PS2X_STRICT_RETURN_DIAGNOSTICS)
    target_compile_definitions(ps2_runtime PUBLIC
        PS2X_STRICT_RETURN_DIAGNOSTICS=1
    )
endif()

# Verbose guest/runtime logging for bring-up (scePrintf echo, stub traces).
# Set to 0 (or remove) for release builds.
target_compile_definitions(ps2_runtime PRIVATE
    PS2X_HAS_FFMPEG=$<BOOL:${PS2X_ENABLE_FFMPEG}>
)

file(GLOB_RECURSE KERNEL_SRC_FILES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/lib/Kernel/*.cpp"
)

target_sources(ps2_runtime PRIVATE
    ${KERNEL_SRC_FILES}
)

set(PS2X_GENERATED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/runner" CACHE PATH "Generated game sources")
file(GLOB RUNNER_SRC_FILES CONFIGURE_DEPENDS "${PS2X_GENERATED_DIR}/*.cpp")

set(RUNNER_MAIN_CPP "${CMAKE_CURRENT_SOURCE_DIR}/src/runner/main.cpp")
set(ROOT_MAIN_CPP "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")

if(EXISTS "${RUNNER_MAIN_CPP}")
    list(APPEND RUNNER_SRC_FILES "${RUNNER_MAIN_CPP}")
elseif(EXISTS "${ROOT_MAIN_CPP}")
    list(APPEND RUNNER_SRC_FILES "${ROOT_MAIN_CPP}")
endif()

if(PS2X_IS_ANDROID)
    add_library(ps2EntryRunner SHARED
        ${RUNNER_SRC_FILES}
    )

    target_link_options(ps2EntryRunner PRIVATE "-Wl,--undefined=ANativeActivity_onCreate")
else()
    add_executable(ps2EntryRunner
        ${RUNNER_SRC_FILES}
    )

    # RecompLauncher's setup step (`--prepare`): unpack the player's own disc
    # image into game/ before the first start. Reuses the builder's ISO9660
    # reader, so an .iso, .bin/.cue or (when built with it) .chd both work.
    target_sources(ps2EntryRunner PRIVATE
        src/lib/ps2_disc_prepare.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../ps2xBuilder/src/ps2x_iso9660.cpp
    )
    target_include_directories(ps2EntryRunner PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../ps2xBuilder/include
    )
    # The ISO reader pulls in windows.h on Windows, whose wingdi Rectangle
    # collides with raylib's when a unity build puts them in one translation unit.
    set_source_files_properties(
        src/lib/ps2_disc_prepare.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../ps2xBuilder/src/ps2x_iso9660.cpp
        PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
endif()

if(PS2X_ENABLE_RUNNER_UNITY_BUILD)
    set_target_properties(ps2EntryRunner PROPERTIES
        UNITY_BUILD ON
        UNITY_BUILD_BATCH_SIZE "${PS2X_RUNNER_UNITY_BUILD_BATCH_SIZE}"
    )
endif()

if(PS2X_ENABLE_RUNNER_PCH)
    set(PS2X_RUNNER_PCH_HEADERS
        "${CMAKE_CURRENT_SOURCE_DIR}/include/ps2_runtime_macros.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/ps2_runtime.h"
    )

    foreach(PS2X_RUNNER_GENERATED_HEADER IN ITEMS
        "${PS2X_GENERATED_DIR}/ps2_recompiled_functions.h"
        "${PS2X_GENERATED_DIR}/ps2_recompiled_stubs.h")
        if(EXISTS "${PS2X_RUNNER_GENERATED_HEADER}")
            list(APPEND PS2X_RUNNER_PCH_HEADERS "${PS2X_RUNNER_GENERATED_HEADER}")
        endif()
    endforeach()

    list(APPEND PS2X_RUNNER_PCH_HEADERS
        "${CMAKE_CURRENT_SOURCE_DIR}/include/ps2_syscalls.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/ps2_stubs.h"
    )

    target_precompile_headers(ps2EntryRunner PRIVATE ${PS2X_RUNNER_PCH_HEADERS})
endif()

if(PS2X_DEFAULT_BOOT_ELF_DEFINE)
    target_compile_definitions(ps2EntryRunner PRIVATE
        PS2X_DEFAULT_BOOT_ELF="${PS2X_DEFAULT_BOOT_ELF_DEFINE}"
    )
endif()

if(MSVC)
    target_compile_options(ps2EntryRunner PRIVATE /FS)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    # The generated game TUs are enormous; at -O3 single unity files can eat
    # 10GB+ of RAM each and OOM the build. -O2 compiles them with a fraction
    # of the memory at negligible runtime cost for this code shape.
    target_compile_options(ps2EntryRunner PRIVATE -O2)
endif()

target_include_directories(ps2_runtime PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src/lib/Kernel
)

# xxHash (header-only, XXH_INLINE_ALL): XXH3-64 texture hashes as PCSX2
# computes them (texture-pack replacement names).
include(FetchContent)
FetchContent_Declare(
    xxhash
    URL https://github.com/Cyan4973/xxHash/archive/refs/tags/v0.8.3.tar.gz
    URL_HASH SHA256=aae608dfe8213dfd05d909a57718ef82f30722c392344583d3f39050c7f29a80
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_GetProperties(xxhash)
if(NOT xxhash_POPULATED)
    FetchContent_Populate(xxhash)
endif()
target_include_directories(ps2_runtime PRIVATE "${xxhash_SOURCE_DIR}")

# bcdec (MIT / Unlicense, single header): texture-pack DDS images decoded to
# RGBA on the CPU for the wheels' icons (gsrepl::decodeRgba).
FetchContent_Declare(
    bcdec
    URL https://github.com/iOrange/bcdec/archive/80859ed3b7afb1c527a2a99d70c61457bea72d0c.tar.gz
    URL_HASH SHA256=c54b589fd1db768994c8bb4bbe9dbd658fb9401ce56cb7a1c544cb1ca2c0a033
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_GetProperties(bcdec)
if(NOT bcdec_POPULATED)
    FetchContent_Populate(bcdec)
endif()
target_include_directories(ps2_runtime PRIVATE "${bcdec_SOURCE_DIR}")

# Vulkan GS renderer (docs/vulkan-renderer-plan.md). Headers and the volk
# loader are fetched (pinned), so no Vulkan SDK is needed to build; Vulkan is
# loaded at run time, so a machine without a driver still runs (OpenGL).
option(PS2X_VULKAN "Build the Vulkan GS renderer code" ON)
if(PS2X_VULKAN AND NOT PS2X_IS_ANDROID AND NOT PLATFORM_VITA)
    FetchContent_Declare(
        vulkan_headers
        URL https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v1.4.304.tar.gz
        URL_HASH SHA256=5e1a06b3f27e7581b55d1dea176fd97ee0a2f299406db2f437c1d2f297ceba5b
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_Declare(
        volk
        URL https://github.com/zeux/volk/archive/refs/tags/1.4.304.tar.gz
        URL_HASH SHA256=ab3d4a8ccaeb32652259cdd008399504a41792675b0421d90b67729ee274746f
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_GetProperties(vulkan_headers)
    if(NOT vulkan_headers_POPULATED)
        FetchContent_Populate(vulkan_headers)
    endif()
    FetchContent_GetProperties(volk)
    if(NOT volk_POPULATED)
        FetchContent_Populate(volk)
    endif()
    add_library(ps2x_volk STATIC "${volk_SOURCE_DIR}/volk.c")
    target_include_directories(ps2x_volk PUBLIC "${volk_SOURCE_DIR}" "${vulkan_headers_SOURCE_DIR}/include")
    target_compile_definitions(ps2x_volk PUBLIC VK_NO_PROTOTYPES)
    if(WIN32)
        target_compile_definitions(ps2x_volk PUBLIC VK_USE_PLATFORM_WIN32_KHR)
    endif()
    set_target_properties(ps2x_volk PROPERTIES POSITION_INDEPENDENT_CODE ON)
    if(UNIX)
        target_link_libraries(ps2x_volk PUBLIC ${CMAKE_DL_LIBS})
    endif()
    target_link_libraries(ps2_runtime PUBLIC ps2x_volk)
    target_compile_definitions(ps2_runtime PUBLIC PS2X_HAS_VULKAN=1)
endif()

target_link_libraries(ps2_runtime PUBLIC ps2_host_backend ffmpeg ps2_iop)
if(PS2X_ACHIEVEMENTS)
    target_link_libraries(ps2_runtime PUBLIC ps2x_rcheevos)
    target_compile_definitions(ps2_runtime PRIVATE PS2X_ACHIEVEMENTS=1)
endif()
# GPU GS renderer: GL 4.5+ via EGL surfaceless (tools) or a GLX context sharing
# the host window's (the game, so the composed display texture can be drawn
# directly) on Linux / a hidden window's WGL context on Windows.
if(UNIX AND NOT APPLE AND NOT PS2X_IS_ANDROID)
    if(PS2X_PORTABLE_LINUX)
        target_include_directories(ps2_runtime PRIVATE "${PS2X_LINUX_HEADERS}/include")
        target_link_libraries(ps2_runtime PUBLIC "${PS2X_EGL_LIBRARY}" "${PS2X_X11_LIBRARY}" "${PS2X_GLX_LIBRARY}")
    else()
        target_link_libraries(ps2_runtime PUBLIC EGL X11 GLX)
    endif()
elseif(WIN32)
    target_link_libraries(ps2_runtime PUBLIC opengl32 gdi32 setupapi hid)
endif()
target_include_directories(ps2_runtime PUBLIC "${PS2X_GENERATED_DIR}")
# raylib first on Windows: its CloseWindow and ShowCursor share names with USER32's,
# lld takes the first archive on the line that offers a symbol, and FFmpeg's system
# libraries otherwise put -luser32 ahead of raylib.
if(WIN32)
    target_link_libraries(ps2EntryRunner PRIVATE raylib)
endif()
target_link_libraries(ps2EntryRunner
    PRIVATE
    ps2_runtime
)

if(PS2X_ENABLE_DEBUG_UI AND NOT PS2X_IS_VITA AND NOT PS2X_IS_ANDROID)
    target_sources(ps2EntryRunner PRIVATE
        src/lib/ps2_debug_panel.cpp
        src/lib/ps2_menu_style.cpp
    )
    target_link_libraries(ps2EntryRunner PRIVATE rlImGui imgui)
    target_compile_definitions(ps2EntryRunner PRIVATE PS2X_ENABLE_DEBUG_UI=1)
endif()

ps2x_stage_ffmpeg_runtime_dlls(ps2EntryRunner)

if(PS2X_IS_VITA)
    set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -d PARENTAL_LEVEL=1") 
    set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -d ATTRIBUTE2=12")

    if(PS2X_VITA_CREATE_PACKAGE)
        set(PS2X_VITA_VPK_FILES "")

        foreach(PS2X_VITA_MODULE IN ITEMS
            libgpu_es4_ext.suprx
            libIMGEGL.suprx
            libGLESv2.suprx
            libpvrPSP2_WSEGL.suprx
            libGL.suprx)
            set(PS2X_VITA_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/vita/module/${PS2X_VITA_MODULE}")

            if(EXISTS "${PS2X_VITA_MODULE_PATH}")
                list(APPEND PS2X_VITA_VPK_FILES FILE "${PS2X_VITA_MODULE_PATH}" "module/${PS2X_VITA_MODULE}")
            else()
                message(WARNING
                    "Missing ${PS2X_VITA_MODULE_PATH}; the vpk will rely on ur0:data/external/ for it")
            endif()
        endforeach()

        vita_create_self(eboot.bin ps2EntryRunner UNSAFE)
        vita_create_vpk(ps2EntryRunner.vpk ${PS2X_VITA_TITLEID} eboot.bin
            VERSION ${PS2X_VITA_VERSION}
            NAME ${PS2X_VITA_APP_NAME}
            ${PS2X_VITA_VPK_FILES}
        )
    endif()
endif()

if(CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
    EnableFastReleaseMode(ps2_runtime)
    EnableFastReleaseMode(ps2EntryRunner)

    if(WIN32 AND NOT PS2X_SHOW_WINDOWS_CONSOLE)
        if(MSVC)
            target_link_options(ps2EntryRunner PRIVATE
                $<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:/SUBSYSTEM:WINDOWS>
                $<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:/ENTRY:mainCRTStartup>
            )
        elseif(MINGW)
            target_link_options(ps2EntryRunner PRIVATE
                $<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:-mwindows>
            )
        endif()
    endif()
endif()

# Work around WinAPI vs raylib symbol clash for CloseWindow on x64
if(MSVC)
    target_link_options(ps2EntryRunner PRIVATE "/FORCE:MULTIPLE")
endif()

# Vita: Work around for GCC 10's LTO plugin
if(PS2X_IS_VITA)
    target_link_options(ps2EntryRunner PRIVATE "-Wl,--allow-multiple-definition")
    target_sources(ps2EntryRunner PRIVATE src/lib/ps2_vita_runtime.cpp)
    set_source_files_properties(src/lib/ps2_vita_runtime.cpp PROPERTIES
        SKIP_UNITY_BUILD_INCLUSION TRUE
        COMPILE_OPTIONS "-fno-lto"
    )
endif()

if(PS2X_IS_ANDROID)
    target_sources(ps2EntryRunner PRIVATE src/lib/ps2_android_runtime.cpp)
endif()

install(TARGETS ps2_runtime ps2EntryRunner
    RUNTIME DESTINATION bin
    LIBRARY DESTINATION lib
    ARCHIVE DESTINATION lib
)

if(WIN32 AND PS2X_ENABLE_FFMPEG)
    install(DIRECTORY "${FFMPEG_BIN_DIR}/"
        DESTINATION bin
        FILES_MATCHING
        PATTERN "*.dll"
    )
endif()

install(DIRECTORY include/
    DESTINATION include
)

# Offline VU1 replay benchmark (see tools/vu1_replay.cpp); not built by default.
if(NOT PS2X_IS_ANDROID AND NOT PS2X_IS_VITA)
    add_executable(vu1_replay EXCLUDE_FROM_ALL tools/vu1_replay.cpp)
    target_link_libraries(vu1_replay PRIVATE ps2_runtime)
    add_executable(vif1_replay EXCLUDE_FROM_ALL tools/vif1_replay.cpp)
    target_link_libraries(vif1_replay PRIVATE ps2_runtime)

    # VU1 microprogram recompiler (tools/vu1_recomp.cpp): generates C++ for
    # the programs in VU1 captures. PS2X_VU1_PROGRAMS names the generated
    # file to link into the runner and vu1_replay.
    add_executable(vu1_recomp EXCLUDE_FROM_ALL tools/vu1_recomp.cpp)
    target_link_libraries(vu1_recomp PRIVATE ps2_runtime)
    # A first install runs it before the game, which brings the DLLs, is built.
    # Without them it cannot start, and the setup falls back to the slow learn passes.
    ps2x_stage_ffmpeg_runtime_dlls(vu1_recomp)
    set(PS2X_VU1_PROGRAMS "" CACHE PATH "Directory of generated VU1 programs (vu1_recomp output)")
    if(PS2X_VU1_PROGRAMS AND EXISTS "${PS2X_VU1_PROGRAMS}/vu1_programs.cpp")
        file(GLOB PS2X_VU1_PROGRAM_SOURCES CONFIGURE_DEPENDS "${PS2X_VU1_PROGRAMS}/*.cpp")
        add_library(ps2_vu1_programs OBJECT ${PS2X_VU1_PROGRAM_SOURCES})
        target_include_directories(ps2_vu1_programs PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/lib/vu)
        target_link_libraries(ps2_vu1_programs PRIVATE ps2_runtime)
        # Same float semantics as the interpreter (FE_TOWARDZERO at run time).
        target_compile_options(ps2_vu1_programs PRIVATE -ffp-contract=off -frounding-math -O2)
        target_link_libraries(vu1_replay PRIVATE ps2_vu1_programs)
        target_link_libraries(vif1_replay PRIVATE ps2_vu1_programs)
        if(TARGET ps2EntryRunner)
            target_link_libraries(ps2EntryRunner PRIVATE ps2_vu1_programs)
        endif()
        # The same programs again as AVX code in their own namespace, used when the
        # CPU has AVX (see PS2X_VU1_BEGIN in ps2_vu1_jit.h). Only for generated
        # files that carry the markers: older ones would define every symbol twice.
        file(STRINGS "${PS2X_VU1_PROGRAMS}/vu1_programs.cpp" PS2X_VU1_MARKED REGEX "^PS2X_VU1_BEGIN" LIMIT_COUNT 1)
        if(PS2X_VU1_MARKED AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64" AND
           CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            add_library(ps2_vu1_programs_avx OBJECT ${PS2X_VU1_PROGRAM_SOURCES})
            target_include_directories(ps2_vu1_programs_avx PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/lib/vu)
            target_link_libraries(ps2_vu1_programs_avx PRIVATE ps2_runtime)
            target_compile_definitions(ps2_vu1_programs_avx PRIVATE PS2X_VU1_AVX)
            target_compile_options(ps2_vu1_programs_avx PRIVATE -ffp-contract=off -frounding-math -O2)
            target_link_libraries(vu1_replay PRIVATE ps2_vu1_programs_avx)
            target_link_libraries(vif1_replay PRIVATE ps2_vu1_programs_avx)
            if(TARGET ps2EntryRunner)
                target_link_libraries(ps2EntryRunner PRIVATE ps2_vu1_programs_avx)
            endif()
        endif()
    endif()

    # PS2X_VU1_PLUGIN_PROGRAMS: vu1_recomp output built as a plugin
    # (vu1_programs.so / .dll next to the runner) that the game loads at
    # startup - for programs learned with PS2X_VU1_LEARN, no relink needed.
    set(PS2X_VU1_PLUGIN_PROGRAMS "" CACHE PATH "Directory of generated VU1 programs to build as the startup plugin")
    if(PS2X_VU1_PLUGIN_PROGRAMS AND EXISTS "${PS2X_VU1_PLUGIN_PROGRAMS}/vu1_programs.cpp")
        file(GLOB PS2X_VU1_PLUGIN_SOURCES CONFIGURE_DEPENDS "${PS2X_VU1_PLUGIN_PROGRAMS}/*.cpp")
        add_library(ps2_vu1_plugin SHARED ${PS2X_VU1_PLUGIN_SOURCES} src/lib/vu/ps2_vu1_plugin_shim.cpp)
        # Headers only: the interpreter methods come from the game (shim).
        target_include_directories(ps2_vu1_plugin PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/lib/vu
            $<TARGET_PROPERTY:ps2_runtime,INTERFACE_INCLUDE_DIRECTORIES>
            $<TARGET_PROPERTY:ps2_runtime,INCLUDE_DIRECTORIES>)
        target_compile_definitions(ps2_vu1_plugin PRIVATE $<TARGET_PROPERTY:ps2_runtime,INTERFACE_COMPILE_DEFINITIONS>)
        target_compile_options(ps2_vu1_plugin PRIVATE -ffp-contract=off -frounding-math -O2)
        set_target_properties(ps2_vu1_plugin PROPERTIES
            OUTPUT_NAME vu1_programs PREFIX ""
            CXX_VISIBILITY_PRESET hidden
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
    endif()
endif()

# Offline GS rasterizer benchmark (see tools/gs_replay.cpp); not built by default.
if(NOT PS2X_IS_ANDROID AND NOT PS2X_IS_VITA)
    add_executable(gs_replay EXCLUDE_FROM_ALL tools/gs_replay.cpp)
    target_link_libraries(gs_replay PRIVATE ps2_runtime)
endif()

# PS2X_PGO (see above). The generated game code has no hot spots, thousands of
# functions share its time, so it gains the most from knowing which paths run.
if(NOT PS2X_PGO STREQUAL "off" AND DEFINED PS2X_PGO_GENERATE_FLAGS)
    foreach(PS2X_PGO_TARGET ps2_runtime ps2_iop ps2EntryRunner ps2_vu1_programs ps2_vu1_programs_avx)
        if(TARGET ${PS2X_PGO_TARGET})
            # Compiler caches don't hash profile data; always compile these.
            set_target_properties(${PS2X_PGO_TARGET} PROPERTIES CXX_COMPILER_LAUNCHER "" C_COMPILER_LAUNCHER "")
            if(PS2X_PGO STREQUAL "generate")
                target_compile_options(${PS2X_PGO_TARGET} PRIVATE ${PS2X_PGO_GENERATE_FLAGS})
                target_link_options(${PS2X_PGO_TARGET} INTERFACE ${PS2X_PGO_GENERATE_LINK_FLAGS})
            elseif(PS2X_PGO STREQUAL "use")
                target_compile_options(${PS2X_PGO_TARGET} PRIVATE ${PS2X_PGO_USE_FLAGS})
            endif()
        endif()
    endforeach()
endif()
