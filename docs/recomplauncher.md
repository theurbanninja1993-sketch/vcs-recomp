# RecompLauncher status

Goal: LCS and VCS installable from RecompLauncher, with the player's own disc
image, instead of only through the Stories Collection launcher.

Manifests and packaging steps: `packaging/recomplauncher/` (README there).
SDK: <https://recomplauncher.com/sdk>.

## Done

- **`--prepare` setup step** (`0a48bac`): `ps2EntryRunner --prepare --game
  <image> [--out <dir>]` unpacks the player's disc into `game/` beside the port
  and prints the launcher's `progress` lines. `--check` identifies the image
  without writing. Reuses the builder's ISO9660 reader (`.iso`, `.bin`/`.cue`,
  CHD builds).
- **Verified**: LCS (SLUS_214.23, 1850 MiB) and VCS (SLUS_215.90, 2060 MiB) both
  identify and unpack; an unpacked LCS tree boots to gameplay in the runtime;
  the Windows build's `--prepare --check` works under Wine.
- **Manifests** (`lcs.json`, `vcs.json`): level 3 - disc check by serial, the
  setup step, portable-mode settings (resolution, window, V-Sync, motion blur,
  aspect, FPS) and saves.
- **Unity-build fix**: the ISO reader is kept out of the runner's unity build
  (`windows.h`'s `Rectangle` vs raylib's).

## Not done

- **Repositories.** Each game needs its own GitHub repository (or at least its
  own release line): RecompLauncher picks the release asset by platform words,
  so two games' zips in one repository can cross-update. The manifests name
  `theurbanninja1993-sketch/lcs-recomp` and `.../vcs-recomp` as a placeholder -
  change them to the real ones.
- **`game.dumps`** (verified-dump badge): needs the Redump size and CRC32 for
  each USA release. Not filled in from a local dump, because the point of the
  field is to match a known-good reference.
- **Publishing.** The release zips are made with
  `tools/make_portable_build.sh --no-game-data` (no `game/`, no saves) plus the
  manifest; publishing is the owner's step.
- **Distribution policy.** This project has distributed source only, with the
  game built from the player's own disc on their machine ("never a built game",
  `ps2x-launcher/README.md`). RecompLauncher installs built releases, so
  publishing for it means publishing binaries that contain the recompiled game
  code. That is the owner's call; the release still ships no disc files, and
  `prepare` unpacks the player's own image.
