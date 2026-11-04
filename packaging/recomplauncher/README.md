# RecompLauncher packaging

`recomplauncher.json` lets RecompLauncher install the port, ask for the player's
own disc image, unpack it and start the game, without our own launcher. Both
games use the same file shape; only `name`, `repo`, the label and the serial
differ.

- `lcs.json` - Liberty City Stories (SLUS_214.23)
- `vcs.json` - Vice City Stories (SLUS_215.90)

The schema is at <https://recomplauncher.com/schema/recomplauncher.json>; the
guide is at <https://recomplauncher.com/sdk>. Copy the file into the root of a
release folder as `recomplauncher.json`.

## What the file does

| Part | What it does here |
| --- | --- |
| `game` | Asks for the player's `.iso` and checks it is the right release by its serial in the ISO9660 tree. |
| `prepare` | Runs `ps2EntryRunner --prepare --game {game}`, which unpacks the disc into `game/` beside the port (about 2 GB, a minute on a laptop). The launcher shows its `progress` lines as "Unpacking your disc". |
| `start` | Starts the port with no arguments; it finds `game/SLUS_*.23` by name. |
| `config` | Points at `{install}/config/settings.ini` in portable mode (`config/ps2recomp/settings.ini` otherwise), with the port's own defaults. |
| `settings` | Internal resolution, window mode, V-Sync, motion blur, aspect and the FPS counter. |
| `saves` | `mc0/`, `mc1/` and the small files in `config/`. |

The port needs the disc **unpacked**, not the image: the runtime serves the
game's file syscalls from a host folder. `--prepare` reuses the builder's
ISO9660 reader, so an `.iso`, a `.bin` + `.cue`, or a `.chd` (when built with
CHD support) all work; the launcher hands us the `.iso` it checked.

## Building a release

The release must **not** contain `game/`, `mc0/`, `mc1/`, `config/` or any
other disc data: the player's own copy is unpacked by `prepare`. The portable
build script already has the switch:

```sh
# Windows (the release players install)
tools/make_portable_build.sh --windows --no-game-data --out dist-rel
mv dist-rel/windows "dist-rel/LCS-Recomp-v0.1.0-Windows-x64"
cp packaging/recomplauncher/lcs.json "dist-rel/LCS-Recomp-v0.1.0-Windows-x64/recomplauncher.json"
(cd dist-rel && zip -r "LCS-Recomp-v0.1.0-Windows-x64.zip" "LCS-Recomp-v0.1.0-Windows-x64")

# Linux
tools/make_portable_build.sh --linux --no-game-data --out dist-rel
mv dist-rel/linux "dist-rel/LCS-Recomp-v0.1.0-Linux-x64"
cp packaging/recomplauncher/lcs.json "dist-rel/LCS-Recomp-v0.1.0-Linux-x64/recomplauncher.json"
(cd dist-rel && tar czf "LCS-Recomp-v0.1.0-Linux-x64.tar.gz" "LCS-Recomp-v0.1.0-Linux-x64")
```

Naming is what the launcher reads: `-Windows-x64`, `-Linux-x64`, `-Windows-arm64`
and so on. One folder at the top of the zip is fine - the launcher unwraps it.

`portable.txt` must stay in the release: it is what makes the port keep its
settings, saves and generated prompt art beside itself, which is the layout the
manifest's `config` and `saves` describe.

## Releases and repositories

RecompLauncher installs from the GitHub releases of the repo named in `repo`,
and picks the asset by platform words in its name. **Give each game its own
repository** (or at least its own release line): with both games' zips in one
repo's releases, an update check can offer the other game's build.

Publish a release, then submit the two repositories at
<https://recomplauncher.com/submit?platform=pc> with "level 3" (setup step and
dump check). A pre-release is treated as a beta and never reaches normal
players, so test builds can be published there safely.

## Checking it without a player

In RecompLauncher, Settings -> Developers -> enable Developer tools, then "Add
a build" and pick the assembled folder (the one with `ps2EntryRunner.exe` and
`recomplauncher.json`). The Developer tab lists what it found: where Play
starts, what the setup screen asks for, and every settings file and row. Then
set it up with an own `.iso` and press Play - it must start without our own
launcher.

Locally, the setup step can be run by hand:

```sh
./ps2EntryRunner --prepare --check --game /path/to/game.iso   # identify only
./ps2EntryRunner --prepare --game /path/to/game.iso           # unpack to ./game
```

`--check` prints the boot file and the unpacked size and writes nothing; useful
for the `iso9660` serial in the manifest.

## Still to do

- `game.dumps`: add the Redump size and CRC32 for the USA release of each game
  so verified dumps get the badge. Not added yet because the values must come
  from Redump, not from a dump of unknown provenance.
- `exit_codes`: the runtime exits 1 for an initialization failure and 0
  otherwise; there is nothing useful to map yet.
