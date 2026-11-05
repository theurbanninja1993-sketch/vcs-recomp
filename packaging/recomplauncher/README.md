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
| `prepare` | Runs `ps2x_build --prepare --game {game} --id <lcs\|vcs>`: fetches the toolchain once (~200 MB), extracts the disc and **recompiles and builds the game** on the player's machine, printing the launcher's `progress` lines. |
| `start` | Starts the built `src/build/ps2xRuntime/ps2EntryRunner`, pointed at the extracted `src/build/disc/SLUS_*.23`. |
| `config` | The runner is built with `portable.txt` beside it, so settings live in `src/build/ps2xRuntime/config/settings.ini`. |
| `settings` | Internal resolution, window mode, V-Sync, motion blur, aspect and the FPS counter. |
| `saves` | `mc0/`, `mc1/` and the small files in `config/`, all beside the runner. |

The release ships **no game data and no generated code**: `prepare` reads the
player's own disc and builds from it there. That is the same model the God of War
port uses, and why its release is an installer rather than a prebuilt game.

## Building a release

A release is the port's source plus the two drivers and the manifest:

```sh
REL=dist-rel/LCS-Recomp-v0.1.0-Windows-x64
mkdir -p "$REL"
git archive HEAD | tar -x -C "$REL" --one-top-level=src     # PS2Recomp-stories source
cp ../ps2x-launcher/build-driver-win/ps2x_build.exe "$REL/"
cp ../ps2x-launcher/build-driver/ps2x_build        "$REL/"
cp packaging/recomplauncher/lcs.json               "$REL/recomplauncher.json"
```

(`ps2x_build` is the `ps2x_build` target in `ps2x-launcher`.) Nothing else: no
`game/`, no `build/`, no toolchain. The toolchain is fetched by `prepare` into
`toolchains/` on first use.

Naming is what the launcher reads: `-Windows-x64`, `-Linux-x64`, `-Windows-arm64`
and so on. One folder at the top of the zip is fine - the launcher unwraps it.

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
