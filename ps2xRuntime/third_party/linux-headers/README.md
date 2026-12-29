# X11, GLX and EGL headers for the Linux build

What GLFW (in raylib) and `gl_context.cpp` include, so that a player needs no
`-devel` packages. Unchanged files from X.Org (libX11 1.8.14, xorgproto 2026.1,
libXrandr 1.5.5, libXrender 0.9.13, libXcursor 1.2.3, libXi 1.8.4, libXext 1.3.7,
libXinerama 1.1.6, libXfixes 6.0.2) and libglvnd 1.7.0 (Khronos). Their licences
are in `licenses/`.

`stubs/` holds empty functions with the names the game imports. They are compiled
to `libX11.so`, `libEGL.so` and `libGLX.so`, which only tell the linker that the
real library has them; the game loads the system's own. Add a name there when the
link reports it undefined.

Used by `cmake/toolchains/portable-linux-x86_64.cmake`, not by a build with the
system's compiler.
