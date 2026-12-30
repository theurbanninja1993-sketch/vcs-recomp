# Builds the game on any 64-bit Linux with nothing installed on it. ps2x_build uses
# this by default; it fetches Zig (a whole clang with its C and C++ libraries in one
# folder), CMake and Ninja. By hand:
#   cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
#     -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/portable-linux-x86_64.cmake \
#     -DPS2X_ZIG_ROOT=/path/to/zig-x86_64-linux-0.14.1
#
# The result needs glibc 2.28 (2018) or newer, X11 and OpenGL, and carries the rest.
# The system's own headers and libraries are never looked at, so what happens to be
# installed (Homebrew, half a set of -devel packages) cannot change a build.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(PS2X_PORTABLE_LINUX ON)

if(NOT PS2X_ZIG_ROOT AND DEFINED ENV{PS2X_ZIG_ROOT})
    set(PS2X_ZIG_ROOT "$ENV{PS2X_ZIG_ROOT}")
endif()
if(NOT EXISTS "${PS2X_ZIG_ROOT}/zig")
    message(FATAL_ERROR "Set PS2X_ZIG_ROOT to the unpacked Zig 0.14.1 folder")
endif()
set(PS2X_ZIG_ROOT "${PS2X_ZIG_ROOT}" CACHE PATH "Zig folder")
# try_compile projects re-read this file: hand them the folder too.
set(ENV{PS2X_ZIG_ROOT} "${PS2X_ZIG_ROOT}")
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES PS2X_ZIG_ROOT)

# CMake wants one program for each job, and Zig is one program for all of them. Zig's
# cache (its C and C++ libraries, compiled at first use) stays beside it, not in ~/.cache.
set(_bin "${PS2X_ZIG_ROOT}/ps2x")
foreach(_tool IN ITEMS "cc|cc -target x86_64-linux-gnu.2.28 -Wno-date-time" "c++|c++ -target x86_64-linux-gnu.2.28 -Wno-date-time" "ar|ar" "ranlib|ranlib")
    string(REPLACE "|" ";" _tool "${_tool}")
    list(GET _tool 0 _name)
    list(GET _tool 1 _arguments)
    set(_script "#!/bin/sh
root=\"\${0%/*}/..\"
export ZIG_GLOBAL_CACHE_DIR=\"\$root/ps2x-cache\"
exec \"\$root/zig\" ${_arguments} \"\$@\"
")
    set(_there "")
    if(EXISTS "${_bin}/${_name}")
        file(READ "${_bin}/${_name}" _there)
    endif()
    if(NOT _there STREQUAL _script)
        file(WRITE "${_bin}/tmp/${_name}" "${_script}")
        file(COPY "${_bin}/tmp/${_name}" DESTINATION "${_bin}"
            FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
    endif()
endforeach()
# (Zig makes __DATE__ an error unless told; the debug report prints it.)
set(CMAKE_C_COMPILER "${_bin}/cc")
set(CMAKE_CXX_COMPILER "${_bin}/c++")
foreach(_prefix IN ITEMS CMAKE CMAKE_C_COMPILER CMAKE_CXX_COMPILER)
    set(${_prefix}_AR "${_bin}/ar" CACHE FILEPATH "" FORCE)
    set(${_prefix}_RANLIB "${_bin}/ranlib" CACHE FILEPATH "" FORCE)
endforeach()

# Zig's linker front end does not know --dependency-file.
set(CMAKE_LINK_DEPENDS_USE_LINKER OFF)
# The name-only libraries below must never be looked for when the game starts.
set(CMAKE_SKIP_RPATH ON CACHE BOOL "" FORCE)
# A player reads this build's output only when it fails; warnings would bury the reason.
# -g0: Zig adds debug information unless told, 300 MB of it.
set(CMAKE_C_FLAGS_INIT "-w -g0")
set(CMAKE_CXX_FLAGS_INIT "-w -g0")

# X11, EGL and GLX: headers from the source, and libraries that hold the names only.
set(PS2X_LINUX_HEADERS "${CMAKE_CURRENT_LIST_DIR}/../../ps2xRuntime/third_party/linux-headers")
get_filename_component(PS2X_LINUX_HEADERS "${PS2X_LINUX_HEADERS}" ABSOLUTE)
set(_kit "${_bin}/lib")
foreach(_stub IN ITEMS "X11|6" "EGL|1" "GLX|0")
    string(REPLACE "|" ";" _stub "${_stub}")
    list(GET _stub 0 _name)
    list(GET _stub 1 _version)
    set(_source "${PS2X_LINUX_HEADERS}/stubs/${_name}.c")
    # By content: two games' sources share one compiler folder.
    file(MD5 "${_source}" _hash)
    set(PS2X_${_name}_LIBRARY "${_kit}/${_hash}/lib${_name}.so")
    if(NOT EXISTS "${PS2X_${_name}_LIBRARY}")
        file(MAKE_DIRECTORY "${_kit}/${_hash}")
        execute_process(COMMAND "${CMAKE_C_COMPILER}" -shared -fPIC -w -nostdlib -fno-builtin
            "-Wl,-soname,lib${_name}.so.${_version}" -o "${PS2X_${_name}_LIBRARY}" "${_source}"
            RESULT_VARIABLE _result ERROR_VARIABLE _error)
        if(NOT _result EQUAL 0)
            message(FATAL_ERROR "The compiler in ${PS2X_ZIG_ROOT} does not work here:\n${_error}")
        endif()
    endif()
endforeach()

# Nothing is searched for on the system...
set(CMAKE_FIND_ROOT_PATH "${PS2X_LINUX_HEADERS}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(CMAKE_DISABLE_FIND_PACKAGE_ZLIB ON)
set(CMAKE_DISABLE_FIND_PACKAGE_zstd ON)
# ...so what raylib and GLFW ask FindX11 and FindOpenGL for is answered here.
foreach(_name IN ITEMS X11 Xrandr Xinerama Xkb Xcursor Xi Xshape Xlib)
    set(X11_${_name}_INCLUDE_PATH "${PS2X_LINUX_HEADERS}/include" CACHE PATH "" FORCE)
endforeach()
set(X11_X11_LIB "${PS2X_X11_LIBRARY}" CACHE FILEPATH "" FORCE)
# raylib asks the driver for every OpenGL function, so it links no OpenGL library.
set(OPENGL_INCLUDE_DIR "${PS2X_LINUX_HEADERS}/include" CACHE PATH "" FORCE)
set(OPENGL_LIBRARIES "${PS2X_GLX_LIBRARY}")
