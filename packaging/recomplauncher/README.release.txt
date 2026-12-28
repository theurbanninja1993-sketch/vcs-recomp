Grand Theft Auto: @GAME@ Stories - recompiled for PC

This folder is the port and its build tools. It contains no game data: the game
is compiled on your machine, from your own disc image.

Start here
----------
1. Unzip the whole download into a folder of its own.
2. Open "@TITLE@" (on Windows: @TITLE@.exe).
3. Choose your disc image, then Build. It usually takes 5 to 20 minutes.
4. Choose Play. Next time, open the same program and choose Play.

To update, unzip the new download next to the old folder and open the program in
it. It finds the older version and offers to bring your saves and settings here.

On Linux, if a double click does nothing, right-click the file and choose "Run
as a program". The window also finds out which tools are missing and can install
them.

RecompLauncher does the same by itself: add this folder there as a game.

From a command line
-------------------

    ps2x_build --prepare --game "path/to/your/disc.iso" --id @ID@

It builds src/build/ps2xRuntime/ps2EntryRunner, which reads src/build/disc/.
Settings and saves stay beside it (portable mode).

On Windows the first run fetches its compiler, CMake and Ninja (about 200 MB)
into toolchains/. On Linux the system cmake, ninja and C++ compiler are used;
install them and the OpenGL / X11 development files first:

    Debian / Ubuntu:  sudo apt install build-essential cmake ninja-build git \
                        libgl-dev libglu1-mesa-dev libegl-dev mesa-common-dev \
                        libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev \
                        libxi-dev libasound2-dev libpulse-dev pkg-config \
                        libavcodec-dev libavformat-dev libavutil-dev \
                        libswresample-dev libswscale-dev
    Fedora:           sudo dnf install gcc-c++ cmake ninja-build git mesa-libGL-devel \
                        mesa-libGLU-devel mesa-libEGL-devel libX11-devel libXrandr-devel \
                        libXinerama-devel libXcursor-devel libXi-devel alsa-lib-devel \
                        pulseaudio-libs-devel pkgconf ffmpeg-free-devel
    Arch:             sudo pacman -S base-devel cmake ninja git mesa glu libx11 \
                        libxrandr libxinerama libxcursor libxi alsa-lib libpulse ffmpeg

Start the game with

    ps2x_build --play -- src/build/disc/SLUS_*

(ps2EntryRunner takes the extracted game program from src/build/disc/, not the
disc image).

Settings are in the game's pause menu: Display and PC > PC Options.

If the game feels slow, set Internal resolution to 2x there. 1x is the
console's own and the lightest; 3x and 4x cost much more. High fidelity mode is
for fast PCs.

If new areas stutter, the build has met a VU program it had not seen (it runs
interpreted, about ten times slower). Compile them with:

    ps2x_build --optimize

Mission retry screen art
------------------------
The "Mission Failed! Retry...?" screen's background picture, its two buttons
and its lettering were made with an AI image generator. If you would rather
not see AI art, replace or remove them; the screen works either way.

They are in the retry folder beside the game program
(src/build/ps2xRuntime/retry). A folder named retry in the settings folder,
if you make one, is used instead and is not touched when the port is rebuilt.

  retry_background.jpg        the picture behind everything (any size; it is
                              scaled to cover the window, cropping the edges)
  retry_button_cancel.png     the left box; a PNG with transparency
  retry_button_confirm.png    the right box (the labels are drawn over them)
  retry_font.png, retry_font.txt   the lettering (a glyph sheet and its table)

Replace any of them with your own files under the same names. To have no art
at all, delete the retry folder: the screen is then plain - black, with
simple boxes and the overlay's own font. Mission retry itself can be turned
off in PC Options > Options > Gameplay.

Credits
-------
Button-prompt art: AL2009man's Gamepad Prompt Asset Pack and Controller Asset
Pack (MIT) - https://github.com/AL2009man/Gamepad-Prompt-Asset-Pack and
https://github.com/AL2009man/Controller-Asset-Pack. The licence travels with the
packs in src/games/@ID@/prompts/LICENSE-AL2009man.txt.

The mission retry screen art is AI-generated (see "Mission retry screen art"
above for how to replace it).

The port was written with AI coding assistants under human direction, and every
change was built and run before it was kept.

Keep your own copy of the disc private; nothing derived from it is distributed.
