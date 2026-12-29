# RecompLauncher status

Goal: LCS and VCS installable from RecompLauncher, with the player's own disc
image, instead of only through the Stories Collection launcher.

Manifests and packaging steps: `packaging/recomplauncher/` (README there).
SDK: <https://recomplauncher.com/sdk>.

## Done

- **v0.1.5 published** (2026-11-08): button-prompt art ships with the build.
  LCS had the prompt system from the shared runtime but no packs, so it fell back
  to runtime-drawn glyphs; both games use the same button textures, so VCS's
  AL2009man packs (MIT) apply unchanged. `games/lcs/prompts` was added, the
  builder already copies `games/<id>/prompts`, and the credit is in the prompts
  README and the release README.

- **v0.1.4 published** (2026-11-08): the FPS overlay shows `game` (emulated
  clock), `drawn` (distinct pictures) and `host` (present rate), and the perf log
  records `drawnFps=`. Added after a report of "60 fps but feels like 20-30": a
  repeat present keeps the last picture while the counter reads 60.

- **v0.1.3 published** (2026-11-08), both repos, full releases: adds
  `ps2x_build --optimize` (compiles VU programs recorded during play, which
  otherwise run interpreted ~10x slower), makes `--prepare` compile pending
  recordings too, and rewords the runtime message that pointed at the collection
  launcher's Optimize button. Release README now recommends Internal resolution
  2x when a machine feels slow.

- **Published v0.1.2** (2026-11-05), full releases:
  - <https://github.com/theurbanninja1993-sketch/lcs-recomp/releases/tag/v0.1.2>
    - `LCS-Recomp-v0.1.2-Windows-x64.zip`, `LCS-Recomp-v0.1.2-Linux-x64.tar.gz`
  - <https://github.com/theurbanninja1993-sketch/vcs-recomp/releases/tag/v0.1.2>
    - `VCS-Recomp-v0.1.2-Windows-x64.zip`, `VCS-Recomp-v0.1.2-Linux-x64.tar.gz`
  - `lcs-recomp` was created for this (public, README); `vcs-recomp` already existed.
  - Manifests offer Auto and 1x-4x internal resolution (4x was missing and made a
    player's file match no choice).

- **Both games build and play through RecompLauncher on Windows** (owner's test,
  2026-11-04, release v0.1.1): added as local dev builds, setup ran, the game was
  compiled from the player's own disc, and it ran. LCS and VCS both. The VU1
  learn passes are silent (`PS2X_NO_AUDIO=1` set by the shared builder, so the
  collection launcher's wizard gets it too).

- **Builder release shape** (`d68fd55` in `ps2x-launcher`): a release ships the
  port's source, two small drivers and the manifest - no game data, no generated
  code, no toolchain. `prepare` runs `ps2x_build --prepare --game {game} --id <lcs|vcs>`,
  which fetches the toolchain once (~200 MB), extracts the disc, recompiles and
  builds, printing the launcher's `progress` lines from the engine's steps.
  Measured here: an LCS build from the ISO took **5 min 48 s** (8 steps, exit 0),
  and the built runner reads `src/build/disc/` with settings and saves kept
  beside it (`portable.txt`).
- **Same engine as the collection launcher's wizard** (`builder.cpp`), so the two
  front ends cannot drift; the launcher keeps both games, the releases are per
  game because RecompLauncher entries are.
- **Manifests** (`lcs.json`, `vcs.json`): the disc check by serial, the build as
  `prepare`, `start` on the built runner, portable-mode settings and saves.
- **`--prepare` extraction** in the runtime (`0a48bac`) stays as the fallback /
  for a player who already has an extracted tree; the build does its own.
- **Verified**: the driver builds the game from the ISO end to end on Linux and
  on Windows (Wine), and the owner's RecompLauncher run built and played both
  games. Release folders and archives exist for both games and platforms.

## Achievements ("Recomp Achievements")

Their page: <https://github.com/elripalda/RecompAchievements> (read 2026-12-27; format
and channel version 1). Its licence lets any game use the channel with its own code.
**A launcher may not**: the collection launcher must not read the channel or show their
lists, unlocks or profiles without their written permission.

- `ps2_recomp_launcher.{h,cpp}`: our client. Active only when `RL_SESSION` is set. JSON
  lines over a named pipe (Windows) or Unix socket (Linux); it never waits, looks for a
  lost connection every 2 s, and keeps what it could not send.
- We are an "events" game: `ps2_achievements.cpp` judges the rules as always and sends
  the achievement's `event` name. **Event names never change once released.**
- `earlier` (kept, never Ranked) is sent for what `achievements.unlocked` already holds
  and for anything unlocked within 10 s of loading a save. A load is seen by the game's
  saved clock (`clock` in `[set]`) jumping. `save_loaded` goes with it.
- `casual: cheats` is sent once if cheats or patches are on; those unlock nothing anyway.
- `casual: test settings` is sent at the start when one of our test variables that change
  or play the game is set (`PS2X_ACH_POKE`, `PS2X_PAD_SCRIPT`, ...; ps2_achievements.cpp).
- While the launcher says it shows the unlocks (`quiet`), our banner stays away.
  That is the setting Pop-ups: Automatic (Extras > Achievements); Always shows ours
  too, Never shows none. They come up in the corner chosen at Pop-up position (top left unless changed). On 2026-12-28 an unlock reached the launcher (0.90 beta 12,
  Linux, list still a draft) but its own toast never appeared; cause unknown.
- The pictures (`games/<game>/achievements/*.png`, 256 px) are also made for the
  launcher's list, where they are uploaded by hand.
- `tools/recomplauncher_list.py games/<id>/achievements.toml` writes the list for their
  List Builder. Their format has no hidden flag: hidden challenges get a neutral
  description there (their titles show), and are `bonus` and `missable`.
- `launcher_id` is the game's id on their site, read 2026-12-28: `vcs-recomp` and
  **`lcs-recomp-2`** (`lcs-recomp` there is another developer's PSP port).

Tested 2026-12-27 with a stand-in launcher (`/mnt/2TBSSD/tmp/claude-vcs/ach`: `rl/rltest.cpp`,
`fakelauncher.py`): the client alone on Linux and as a Windows program under Wine; both
games on Linux, with a dropped connection, a loaded save and a cheat.

Both games are listed there under the owner's verified developer account. Owner's steps:
enter each list in the developer hub (<https://recomplauncher.com/dev>, PC recomps,
Achievements), then their team checks it. Not tried with the real RecompLauncher yet.

## Not done

- **Repositories.** `lcs-recomp` and `vcs-recomp`, one each (the launcher always
  installs the newest full release of the repo in `repo`, and picks the asset by
  platform words, so two games in one release line cross-update). The source can
  stay in one repository.
- **`game.dumps`** (verified-dump badge): needs the Redump size and CRC32 for
  each USA release.
- **Publishing.** Done for v0.1.2. Submitting the two repositories to
  RecompLauncher (recomplauncher.com/submit?platform=pc, level 3) is the owner's
  step; until then the launcher cannot list them.
- **First-run cost** moves to the player: toolchain download, then a build
  (5-6 minutes here; a laptop will be slower). Documented in the release README.

## Legal shape

Nothing derived from the game is distributed: the release is our source and
tools, and `prepare` builds from the player's own disc on their machine. That is
the model the God of War (2005) port uses, and it is why its release is an
installer rather than a prebuilt game. It also matches this project's existing
"never a built game" rule.
