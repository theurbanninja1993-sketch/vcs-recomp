# RecompLauncher packaging

`recomplauncher.json` lets RecompLauncher install the port, ask for the player's
own disc image, then **build the game from it on the player's machine** and
start it, without our own launcher. The release is the source and the build
driver; no game data and no generated code ship in it. Both games use the same
file shape; only `name`, `repo`, the label, the serial and the `--id` differ.

- `lcs.json` - Liberty City Stories (SLUS_214.23)
- `vcs.json` - Vice City Stories (SLUS_215.90)

The schema is at <https://recomplauncher.com/schema/recomplauncher.json>; the
guide is at <https://recomplauncher.com/sdk>. Copy the file into the root of a
release folder as `recomplauncher.json`.

## What the file does

| Part | What it does here |
| --- | --- |
| `game` | Asks for the player's `.iso` and checks it is the right release by its serial in the ISO9660 tree. |
| `prepare` | Runs `ps2x_build --prepare --game {game} --id <lcs\|vcs>`: fetches the toolchain once (Windows ~200 MB, Linux ~120 MB; nothing of the system's is used, see `cmake/toolchains/portable-linux-x86_64.cmake`), extracts the disc and **recompiles and builds the game** on the player's machine, printing the launcher's `progress` lines. |
| `start` | Starts the built `src/build/ps2xRuntime/ps2EntryRunner`, pointed at the extracted `src/build/disc/SLUS_*.23`. |
| `config` | The runner is built with `portable.txt` beside it, so settings live in `src/build/ps2xRuntime/config/settings.ini`. |
| `settings` | Internal resolution, window mode, V-Sync, motion blur, aspect and the FPS counter. |
| `saves` | `mc0/`, `mc1/` and the small files in `config/`, all beside the runner. |

The release ships **no game data and no generated code**: `prepare` reads the
player's own disc and builds from it there. That is the same model the God of War
port uses, and why its release is an installer rather than a prebuilt game.

## Building a release

```sh
packaging/recomplauncher/make_release.sh lcs windows /path/to/out
packaging/recomplauncher/make_release.sh lcs linux   /path/to/out
# and the same for vcs
```

The script puts the port's source, the driver (`ps2x_build`), the setup window
(`packaging/setup`, named after the game: disc, Build, Play for players without a
launcher), the manifest, a README and a **placeholder** at `src/build/ps2xRuntime/ps2EntryRunner` in the
folder. The placeholder is there for one reason: RecompLauncher checks that
`start.program` exists when a build is added, and the game does not exist until
the setup step has built it. The build overwrites the placeholder, and if it is
ever started early it says what to do.

Environment: `PS2X_LAUNCHER_DIR` (the launcher checkout with the built drivers),
`MINGW_PREFIX` (for the Windows placeholder's compiler; defaults to the
launcher's `toolchains/llvm-mingw-*`), `SETUP_DIR` (the built setup window, `lin/` and
`win/`), `VERSION` (folder name).

The Linux driver and setup window have to be built with
`cmake/toolchains/portable-linux-x86_64.cmake`, or they run only on systems as new as
the one that built them; `make_release.sh` checks it.

### The speed profile

`PROFILE_DIR` names the folder with `lcs.profdata` and `vcs.profdata`. A profile says
which functions and branches run most; the compiler then arranges the code for them.
It is not in git (about 11 MB each, recorded anew for a release) and holds function
names and counts only. The build finds it as `profile/windows-x64.profdata` and uses it
with clang 19, the compiler `ps2x_build` fetches on Windows; any other compiler
builds without it. The portable Linux build uses the same recording (its compiler is
clang 19 too): LCS needed 14% fewer cycles per frame with it, and matches the GCC build.

To record one: build with `-DPS2X_PGO=generate` and llvm-mingw 20241217, play the
routes with `LLVM_PROFILE_FILE` set and `PS2X_PGO_EXIT=1`, then merge the files with
`llvm-profdata merge`.

Naming is what the launcher reads: `-Windows-x64`, `-Linux-x64`,
`-Windows-arm64`. One folder at the top of the archive is fine.

## Releases and repositories

RecompLauncher installs from the GitHub releases of the repo named in `repo`,
picks the asset by platform words, and always installs **the newest full
release**. Two games' release zips in one repository therefore cross-update, so
each game gets its own repository: `lcs-recomp` and `vcs-recomp`. The source can
stay together in one repository - only the release line has to be separate.

Publish a release, then submit the two repositories at
<https://recomplauncher.com/submit?platform=pc>. A pre-release is treated as a
beta and never reaches normal players, so test builds can be published there.

## Checking it without a player

In RecompLauncher, Settings -> Developers -> enable Developer tools, then "Add
a build" and pick the assembled folder. The Developer tab lists what it found;
then set it up with an own `.iso` and watch the setup step build it.

Locally:

```sh
./ps2x_build --prepare --game /path/to/game.iso --id lcs   # same as the setup step
```

## Still to do

- `game.dumps`: add the Redump size and CRC32 for the USA release of each game
  so verified dumps get the badge. Not added because the values must come from
  Redump, not from a dump of unknown provenance.
