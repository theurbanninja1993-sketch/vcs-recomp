#!/usr/bin/env bash
# Assembles one RecompLauncher release folder for one game and platform.
#
#   packaging/recomplauncher/make_release.sh <lcs|vcs> <windows|linux> [outdir]
#
# A release is the port's source, the headless build driver, a placeholder where
# the built game will land, and the manifest - no game data, no generated code,
# no toolchain. RecompLauncher runs `prepare` on the player's machine, and that
# build overwrites the placeholder.
#
# Environment:
#   PS2X_LAUNCHER_DIR  checkout of ps2x-launcher (default: ../../../ps2x-launcher)
#   MINGW_PREFIX       directory holding x86_64-w64-mingw32-clang (Windows only;
#                      default: the llvm-mingw in the launcher's toolchains/)
#   PROFILE_DIR        directory with lcs.profdata / vcs.profdata, the recorded speed
#                      profiles (see README.md). Required;
#                      NO_PROFILE=1 makes a release without.
#   SETUP_DIR          directory with the built setup window, lin/ and win/ (see
#                      packaging/setup/CMakeLists.txt). Required.
#   VERSION            version in the folder name (default: 0.1.0)
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
GAME="${1:-}"; PLATFORM="${2:-}"
OUT="${3:-$PWD/dist-recomplauncher}"
VERSION="${VERSION:-0.1.0}"

case "$GAME" in lcs|vcs) ;; *) echo "usage: $0 <lcs|vcs> <windows|linux> [outdir]" >&2; exit 2;; esac
case "$PLATFORM" in windows|linux) ;; *) echo "usage: $0 <lcs|vcs> <windows|linux> [outdir]" >&2; exit 2;; esac

LAUNCHER="${PS2X_LAUNCHER_DIR:-$REPO/../ps2x-launcher}"
NAME="$(echo "$GAME" | tr 'a-z' 'A-Z')"
DIR="$OUT/$NAME-Recomp-v$VERSION-$( [ "$PLATFORM" = windows ] && echo Windows || echo Linux )-x64"

[ -d "$LAUNCHER" ] || { echo "ps2x-launcher not found at $LAUNCHER (set PS2X_LAUNCHER_DIR)" >&2; exit 1; }

say() { printf '%s\n' "$*"; }
say "Assembling $DIR"

rm -rf "$DIR"; mkdir -p "$DIR"
# The port's source, exactly as committed.
(cd "$REPO" && git archive HEAD) | tar -x -C "$DIR" --one-top-level=src
# Which commit this is, for the debug reports (the archive has no .git).
(cd "$REPO" && git describe --always --dirty --tags) > "$DIR/src/SOURCE_REVISION"

# The setup window, named after the game: what a player without a launcher opens.
TITLE="$( [ "$GAME" = lcs ] && echo "Liberty City Stories" || echo "Vice City Stories" )"
if [ "$PLATFORM" = windows ]; then SETUP="${SETUP_DIR:-}/win/ps2x_setup.exe" EXE=.exe; else SETUP="${SETUP_DIR:-}/lin/ps2x_setup" EXE=; fi
[ -f "$SETUP" ] || { echo "no setup window at $SETUP: build packaging/setup and set SETUP_DIR" >&2; exit 1; }
cp "$SETUP" "$DIR/$TITLE$EXE"

# The driver, and the placeholder the build replaces.
if [ "$PLATFORM" = windows ]; then
    [ -f "$LAUNCHER/build-driver-win/ps2x_build.exe" ] || {
        echo "build it first: cmake -S $LAUNCHER -B $LAUNCHER/build-driver-win \\" >&2
        echo "  -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/llvm-mingw-x86_64.cmake \\" >&2
        echo "  -DLLVM_MINGW_ROOT=<llvm-mingw> && cmake --build $LAUNCHER/build-driver-win --target ps2x_build" >&2
        exit 1; }
    cp "$LAUNCHER/build-driver-win/ps2x_build.exe" "$DIR/"
    CC_MINGW="${MINGW_PREFIX:-}"
    if [ -z "$CC_MINGW" ]; then
        CC_MINGW="$(ls -d "$LAUNCHER"/toolchains/llvm-mingw-*/bin 2>/dev/null | head -1 || true)"
    fi
    [ -n "$CC_MINGW" ] && [ -x "$CC_MINGW/x86_64-w64-mingw32-clang" ] || {
        echo "no x86_64-w64-mingw32-clang (set MINGW_PREFIX to its bin/)" >&2; exit 1; }
    mkdir -p "$DIR/src/build/ps2xRuntime"
    "$CC_MINGW/x86_64-w64-mingw32-clang" -O2 -s -DGAME_ID="\"$GAME\"" \
        "$REPO/packaging/recomplauncher/stub/not_built.c" \
        -o "$DIR/src/build/ps2xRuntime/ps2EntryRunner.exe"
else
    [ -x "$LAUNCHER/build-driver/ps2x_build" ] || {
        echo "build it first: cmake -S $LAUNCHER -B $LAUNCHER/build-driver && \\" >&2
        echo "  cmake --build $LAUNCHER/build-driver --target ps2x_build" >&2; exit 1; }
    # Old systems must be able to start them: both are built with the portable compiler.
    for PROGRAM in "$LAUNCHER/build-driver/ps2x_build" "$SETUP"; do
        if readelf -d "$PROGRAM" | grep -q 'libstdc++' ||
           [ "$(readelf -V "$PROGRAM" | grep -oE 'GLIBC_[0-9.]+' | sort -Vu | tail -1 | sort -V - <(echo GLIBC_2.28) | tail -1)" != GLIBC_2.28 ]; then
            echo "$PROGRAM needs this PC's libraries: build it with cmake/toolchains/portable-linux-x86_64.cmake" >&2; exit 1
        fi
    done
    cp "$LAUNCHER/build-driver/ps2x_build" "$DIR/"
    strip "$DIR/ps2x_build" "$DIR/$TITLE" # debug data names the folders of this PC
    mkdir -p "$DIR/src/build/ps2xRuntime"
    "${CC:-cc}" -O2 -s -DGAME_ID="\"$GAME\"" \
        "$REPO/packaging/recomplauncher/stub/not_built.c" \
        -o "$DIR/src/build/ps2xRuntime/ps2EntryRunner"
fi

# The speed profile: which code of the game runs most (function names, counts). Recorded
# on Windows; the Linux build uses a compiler of the same generation, so it fits both.
if [ -z "${NO_PROFILE:-}" ]; then
    PROFILE="${PROFILE_DIR:-}/$GAME.profdata"
    [ -n "${PROFILE_DIR:-}" ] && [ -f "$PROFILE" ] || {
        echo "no speed profile: set PROFILE_DIR, or NO_PROFILE=1 to go without" >&2; exit 1; }
    PROFDATA="$(ls "$LAUNCHER"/toolchains/llvm-mingw-*/bin/llvm-profdata 2>/dev/null | head -1 || true)"
    [ -x "$PROFDATA" ] || PROFDATA="${MINGW_PREFIX:-}/llvm-profdata"
    [ -x "$PROFDATA" ] || { echo "no llvm-profdata to check the speed profile with (set MINGW_PREFIX)" >&2; exit 1; }
    # A name with a folder in it came from a recording that fits only that folder.
    NAMES="$(mktemp)"
    "$PROFDATA" show --all-functions "$PROFILE" > "$NAMES"
    if grep -qE '^ +[^ ]*[/\\][^ ]*;' "$NAMES"; then
        rm -f "$NAMES"; echo "$PROFILE names this PC's folders; record it again" >&2; exit 1
    fi
    rm -f "$NAMES"
    mkdir -p "$DIR/src/profile"
    cp "$PROFILE" "$DIR/src/profile/windows-x64.profdata"
fi

# The game looks for its achievements and art beside itself, and ps2x_build brings only
# the button prompts there. The build leaves these alone.
for FILE in achievements.toml achievements menu retry weapon_icons custom_logo.png name_font.png name_font.txt; do
    cp -r "$DIR/src/games/$GAME/$FILE" "$DIR/src/build/ps2xRuntime/"
done

cp "$REPO/packaging/recomplauncher/$GAME.json" "$DIR/recomplauncher.json"
sed "s/@GAME@/$NAME/g; s/@ID@/$GAME/g; s/@TITLE@/$TITLE/g" "$REPO/packaging/recomplauncher/README.release.txt" > "$DIR/README.txt"

say "Done: $DIR"
du -sh "$DIR"
