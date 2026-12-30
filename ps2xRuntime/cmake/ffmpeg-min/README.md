# The part of FFmpeg the game uses

The games' movies are MPEG-2 video. `CMakeLists.txt` compiles that decoder, its
parser and the pixel converter from FFmpeg 7.1.1's own source (fetched, pinned by
hash), in plain C, for a Linux build that does not take the system's FFmpeg. No
FFmpeg package, assembler or `configure` run is needed, and the game does not depend
on the FFmpeg version of the system that built it.

`config/` is what FFmpeg's `configure` wrote for

    configure --target-os=linux --disable-everything --disable-autodetect \
        --disable-programs --disable-avdevice --disable-avfilter --disable-avformat \
        --disable-swresample --disable-network --disable-asm --enable-pic \
        --enable-decoder=mpeg2video --enable-parser=mpegvideo

with HAVE_SYSCTL off (newer glibc has no `sys/sysctl.h`). The file list is what `make`
compiled. FFmpeg is under the LGPL 2.1 or later; this configuration has no GPL parts.
