# LCS on the owner's Windows laptop: performance handoff

Goal: LCS at a locked 60 fps with no stutter or audio crackle on the owner's laptop
(RTX 3050 Laptop, NVIDIA 617.42, internal scale 3x, frame interpolation off), like the
VCS Windows port. Updated as work lands; newest state first.

## 2026-12-01 (Claude): port the LCS enhancements to VCS (CLAIM: `ps2xRuntime/src/lib/game_overrides.cpp` VCS sections, `games/vcs/retry/`; VCS test build in the scratch copy `/mnt/2TBSSD/tmp/claude-vcs/gps-vcs-src/build` synced from this repo, excluding src/runner)

Mission retry first (screen, sounds, wasted/busted/tutorial waits), then
autosave (clock kept, door exit), map target clear, pause-map mouse and option
rows. VCS addresses found by scripted RAM diffs; each feature owner-tested
before it is called done.

## 2026-11-28 (Claude): weapon wheel (CLAIM: new `ps2xRuntime/src/lib/ps2_weapon_wheel.cpp` + `include/runtime/ps2_weapon_wheel.h`; `ps2_radio_wheel.{h,cpp}` shared name/colour/backdrop helpers; `ps2_pad.cpp` L2/R2 hold filter; `ps2_runtime.cpp` overlay draw; `ps2_stories_xtx.{h,cpp}` archive (IMG) reader; `game_overrides.cpp` VCS weapon section; `ps2_host_settings.{h,cpp}` + `ps2_debug_panel.cpp` settings; `CMakeLists.txt`)

Owner-approved design: on foot, hold the weapon-cycle button (PS2 L2/R2:
Classic L2/R2, Modern LB/RB; a tap still cycles) for a DE-style ring of
curved segments, one per weapon slot; icons from the player's GTA3PS2.IMG,
recoloured (icon colour + optional two-tone highlight; two-tone default VCS);
name in the game's radio font + clip/total ammo. VCS facts: slots at ped
+0x578 (stride 0x1C: type +0, clip +8, total +0xC), current slot +0x789,
selecting = write +0xCC8 (the game switches itself; scripted test passed).
Weapon type names: ELF list at 0x3C4548 (Unarmed .. Binoculars).

## 2026-11-28 (Claude): cheats menu + typed cheats (CLAIM: new `ps2xRuntime/src/lib/ps2_cheats.cpp` + `include/runtime/ps2_cheats.h`, one call in `Kernel/Stubs/Pad.cpp` scriptedPadButtonsDown, `ps2_debug_panel.cpp` Cheats tab, `game_overrides.cpp` cheat tables (LCS, VCS), `CMakeLists.txt` source list)

Owner request: activate the game's cheats from F2 or by typing a word (the
button combos are hard on a keyboard). The runtime plays the game's own PS2
combo into the pad (same path as PS2X_PAD_SCRIPT), so the game does the rest.
Combos: Grand Theft Wiki PS2 tables (Cheats_in_GTA_Vice/Liberty_City_Stories).

## 2026-11-28 (Claude): debug logs and report (CLAIM: new `ps2xRuntime/src/lib/ps2_log_capture.cpp` + `include/runtime/ps2_log_capture.h`, `ps2xRuntime/src/main.cpp` startup call, `ps2_debug_panel.cpp` new Debug tab, `ps2xRuntime/CMakeLists.txt` source list)

Owner request: an F2 Debug tab so players can send useful logs (a Windows
LCS player froze after leaving the bus at 3x; the GUI build drops stderr).
Plan: stdout/stderr teed into `logs/session-latest.log` (previous run kept
as `session-previous.log`), a stall watchdog, a "Save debug report" button
(system, GPU/driver, settings, mods, frame times, log tail), open-folder,
and developer helpers.
State 2026-11-28: built (LCS, VCS); Windows syntax-checked with llvm-mingw.
Tested on Linux, LCS: session log matches the terminal output; crash report
(PS2X_CRASH_TEST=1) written and copied into session-latest.log; freeze
watchdog (PS2X_FREEZE_TEST=30) logs the stall with game state (scheduler,
threads, PC/RA) at 5 s and 20 s and the resume. Owner tested the Debug tab
report in LCS. Not run on Windows yet. RecompLauncher manifests declare
`folders.logs` (the launcher sends the newest .log with a crash report).
Release plan (owner, 2026-11-28): ship the debug work alone as v0.1.13
(branch `release-v0.1.13` from `release-v0.1.12`, cherry-pick only the debug
commit), ahead of the Gameplay Enhancements release. HOLD the local README
credit commits in the launcher repos (`lcs-recomp` 91f2311, `vcs-recomp`
b77df95, clones in the Claude job scratch folder) until the enhancements
release - they credit the Custom Soundtracks logo, which ships with it.
Owner-tested: radio wheel colour pickers (6124f71) work.
PUBLISHED 2026-11-28 (owner OK): v0.1.13 releases in lcs-recomp and
vcs-recomp (Latest), bundles from branch `release-v0.1.13` (= release-v0.1.12
+ 5cce083 debug + 6a02068 SOURCE_REVISION), tag `stories-v0.1.13`, both pushed
to the vcs-recomp remote. Linux bundles tested end to end (prepare, boot, log
rotation, crash report in the .log) for LCS and VCS; Windows not yet run (the
owner's laptop build was in progress) - a hotfix release if it fails.
Owner 2026-11-28: logs work on Windows (RecompLauncher build of v0.1.13).
`stories` itself is NOT pushed.
PUBLISHED 2026-11-29 (owner OK): v0.1.14 (Latest) in lcs-recomp and vcs-recomp
- the RecompLauncher update fix only: same game source as v0.1.13 (branch
`release-v0.1.14`, tag `stories-v0.1.14`, pushed to the vcs remote) with the
new ps2x_build (ps2x-launcher 0b07d37, local): Play rebuilds when the game is
the placeholder an update leaves, or was built from other source. Tested on a
copy of the owner's VCS RecompLauncher install (rebuilt, then started).
Windows not run.

## 2026-11-26 (Claude): radio wheel (CLAIM: `ps2xRuntime/src/lib/ps2_pad.cpp` radio/L1 input, `ps2_runtime.cpp` overlay draw, `game_overrides.cpp` radio sections (LCS and VCS), `ps2_host_settings.{h,cpp}` + `ps2_debug_panel.cpp` for a radio_wheel setting; 2026-11-27 also trace-only additions in `Kernel/Stubs/Helpers/Support.h` and `ps2xIOP/src/emulator/imports/iop_cdvd.cpp` (PS2X_CD_READ_TRACE); 2026-11-27 also `ps2_radio_wheel.{h,cpp}`, new `ps2_stories_xtx.{h,cpp}`, `build.sh` custom-logo copy, `games/{lcs,vcs}/custom_logo.png`)

State 2026-11-27 (owner-tested, LCS and VCS): station logos are read from the
game's own `GAME.DTZ` at every start (VCS `PS2/`, LCS `CHK/PS2/`; ~45 ms,
background thread; `ps2_stories_xtx.cpp` documents both raster layouts), so
the wheel has them from the first launch. Texture-pack mods replace a logo
(matched on the PCSX2 CLUT hash + format bits; VCS keys checked against a
dump, LCS keys not yet). Unselected logos darkened. Custom Soundtracks logo:
`custom_logo.png` beside the runner (owner-supplied, made with Google Gemini;
README credits it). `PS2X_RADIO_WHEEL_TEST` takes a list (`5,8,custom`).
Open: one owner report of LCS choices not tuning (Head pop-up flashing, no
audio) did not reproduce, scripted or by the owner; next time run with
`PS2X_RADIO_TRACE=1`. Next: the radio script font for the centre name
(`fancytext` in the fonts dictionary), two lines for long names.

Owner-approved plan: in a vehicle, hold the next-station button (L1 / its key)
~0.3 s to open a wheel of the stations (plus Custom Soundtracks and Radio Off),
pick with the right stick or mouse, release to tune through the game's own
change path. A tap still steps as before (held back until release). No
slow motion for now.

## 2026-11-24..26 (Claude): GPS route, LCS and VCS (claim released 2026-11-26)

Owner asked for a Definitive-Edition-style GPS. Research notes in the LCS
workspace: `docs/gps-research.md`. Prototype: a hook on the LCS radar/map draw
(`0x117C08`). Status: route shows on the radar (screenshot-verified, new-game
start in Portland, `PS2X_GPS_TARGET=rel:-250,100`): 27 nodes, 457 units.
- End nodes: the game's nearest-node lookup (`0x149A28`, type 0 = cars).
- Route: host A* over the game's node graph, read only. The game's own search
  (`0x147950`) returns 0 when called again right after the game's call (it
  keeps distances in the nodes and resets them elsewhere), even with an
  identical CPU state.
- Drawing: route points converted with the game's radar transforms
  (`0x118E88` world->radar, `0x118A50` radar->screen, HUD space 480x272) and
  drawn by the host overlay (`ps2GpsOverlay`, `ps2_runtime.cpp`), clipped to
  the radar circle. 2D drawn through the game's `0x3219C0` from the hook never
  appeared.
- Test harness fix: `PS2X_PAD_SCRIPT` built in zsh as `$f:cross` was mangled
  by zsh's `:c` modifier (use `${f}`); `PS2X_PAD_SCRIPT_TRACE` now prints the
  step count once.
Open: waypoint placement on the pause map, route on the pause map, recompute
when off route, VCS. Claim still held on `game_overrides.cpp` (LCS GPS) and
Update (later 2026-11-24): routes to the mission marker (radar blip table `0x3F6360`), car only (`0x107278`), clipped in radar space (rim and player arrow), keeps the last route on a failed search. Enabled with `PS2X_GPS=1` (`PS2X_GPS_TARGET` still overrides for testing). Claim still held. Since: end node by line of sight to the marker, locked per marker (owner-confirmed at the first safehouse), road-width line, per-game colour (LCS red, VCS pink planned).
`ps2_runtime.cpp` (overlay block). Local only; not pushed.

Released 2026-11-26: GPS done for now on both games (owner-tested). Touched:
`game_overrides.cpp` (GPS section, VCS hooks), `ee_scheduler.h` /
`EeScheduler.cpp` (`beginHostCall`/`endHostCall`: guest functions called from
host hooks must not stop at checkpoints, or they return early with their work
undone), settings/panel (gps_route). Local commits only, not pushed. Note: the
scratch build `/mnt/2TBSSD/tmp/claude-vcs/stories-build` was rebuilt against the
placeholder `src/runner/register_functions.cpp` and no longer runs VCS; the VCS
test build is `/mnt/2TBSSD/tmp/claude-vcs/gps-vcs-src` (made with
`ps2x_build --prepare`). Notes: LCS workspace `docs/gps-research.md`.

## 2026-11-24 (Claude): lockstep pairing by draw order (claim released)

Files: `gs_gpu_renderer.{h,cpp}` (`GeomPairer` only). The owner saw textures and
geometry occasionally pop from one spot to another. Cause: about 30% of
primitives had a same-identity twin nearby (leaf cards, tiles), so the nearest-
position pick was ambiguous or wrong. `GeomPairer::pair` now tries the next few
previous-frame primitives after the last pairing first (the game draws in nearly
the same order each frame), then falls back to the cell search; paired entries
are flagged in `m_used`. Indoor run: 98.9% paired in draw order, ambiguous 0.07%
(was ~30%), pairing cost roughly halved, host p99 5.7 ms at 120 Hz.
`PS2X_INTERP_GEOM_NOORDER=1` restores the old behaviour for comparison. Tried
and dropped: searching around the mesh-motion prediction and rejecting
"stray" pairings (made ambiguity worse). Needs an owner check outdoors and while
driving.

Follow-up: the owner saw ground textures slide while running/driving (a tile row
appearing shifts the order, so every later tile paired with its neighbour). A
draw-order pairing is now accepted only if its motion matches the mesh's last
pairing (within 3 px + 25%); a mesh's first primitive takes draw order only if
it is not clearly farther than the nearest twin. Indoor stats unchanged (~98% in
order); needs the owner's outdoor check.

Second follow-up: sliding persisted, also with NOORDER, so not an ordering
problem. Likely cause: near-camera ground is re-cut each frame, so those pieces
have no previous-frame twin and got only a mesh-wide shift. Unpaired corners now
take the motion of a paired corner at the exact same screen position
(`m_corners`, 1/16 px key), else the mesh shift. Needs the owner's check.

Third follow-up (owner: PS1-like texture wobble behind the car and at Toni's
feet). A tinted capture (`PS2X_INTERP_GEOM_TINT=1`: unpaired pieces red/green)
outdoors showed almost no unpaired pixels, so the wobble is on paired
triangles: x/y/z were blended but q (1/w) kept this frame's value. STQ
primitives now blend q and rescale S/T (`PS2X_INTERP_GEOM_NOQ=1` reverts).
Outdoor start for tests without the owner's save: empty mc0, cross every 120
vsyncs and start every 240 until ~13400 reaches Toni by the car (~vsync 14000).

Fourth follow-up: a lighter wobble remained while moving/turning. STQ corners
are now blended in homogeneous space (x*w, y*w, z*w and w, then divided),
which is the projection of the halfway world position; a screen-space blend
is off by a different amount per corner. `PS2X_INTERP_GEOM_SCREENLERP=1`
reverts. Note: F8 host capture only writes with `PS2X_HOST_CAPTURE` set, and
writes into the working directory.

Fifth follow-up: owner captures while driving showed the road behind the car
smeared diagonally (a re-cut near-ground piece). Unpaired corners now also
take the paired corner's q ratio and depth change (or the mesh's), so their
perspective texture moves with them. Not yet checked by the owner.

Sixth follow-up: owner's TINT captures show the road behind the car red (mesh-
shift fallback) most of the time while driving. Added a per-mesh (and per-frame
fallback) least-squares camera fit: for still geometry, previous (x*w, y*w, w,
z*w) is linear in current (x*w, y*w, w, 1). Used to (a) place unpaired
perspective corners (blue in TINT), (b) additionally accept draw-order
candidates near the prediction, (c) centre the cell search and break twin ties.
Fit error on draw-order pairs: mostly <8 px, tail to 50 px, so it never vetoes.
Gentle-turn indoor run: in order 12.1M vs 11.0M, ambiguous 0.68M vs 1.6M per
120 frames; picture rate unchanged. `PS2X_INTERP_GEOM_NOFIT=1` reverts.

PARKED 2026-11-24 by the owner. Owner check: road behind the car is mostly blue
(camera fit) now; a little wobble remains while moving. Next ideas if resumed:
fit error tail (moving objects in the per-frame fit; robust/IRLS fit), clipped
near-plane vertices, non-STQ primitives, Windows shared context, VCS, and
removing leftover test env hooks. Default remains the host depth warp;
lockstep stays opt-in (`PS2X_INTERP_GEOM=1`).

## 2026-11-23 (Claude): frame interpolation by geometry (claim released, opt-in)

Files: `gs_gpu_renderer.{h,cpp}`, `gs_gpu_backend.{h,cpp}`, `ps2_runtime.cpp`,
`ps2_host_interp.cpp`. Commits `8848c01` (depth-reprojection experiment, kept for
reference), `2f4772b` (worker replay), `8e03ca0` (lockstep). Not pushed.

- `PS2X_INTERP_GEOM=1` (with `PS2X_FRAME_RATE>60`): after dreamcomp, each GS batch is
  drawn twice - real, and with every primitive halfway to its position in the previous
  frame into shadow copies of the targets. Pairing (`gsgpu::GeomPairer`) runs on a
  thread between the GS front end and the render thread. Host shows previous /
  in-between / newest picture (half a game frame of extra latency; exact at 120 Hz).
- Measured on Linux indoors: game rate unchanged (48-53/s), host p99 6.2 ms, ~half of
  host frames in-between. Not yet measured: outdoors (foliage pairing), Windows (needs
  the shared GL context), VCS, driving.
- `PS2X_INTERP_GEOM=2`: the worker replay (correct but 40-50 ms a frame, too slow).
- Default interpolation path unchanged (host depth warp).
- Pitfalls found: the overlay-mask passes change GL state right after each draw; the
  compose's texture units are bound before `interpPair`; sampling a shared texture
  before its fence stalls the host.

## 2026-11-22 (Claude): fixes for the RecompLauncher Windows reports (claim released)

From the 10 player reports (5 x "stuck at 30 / 60 but feels like 30", incl.
i9-14900K + RTX 3090; lag in dense areas; RTX 2070 at 4x). All built on Linux;
**Windows untested** - see test requests at the end.

1. **VU programs compiled for launcher players.** RecompLauncher has no Optimize
   button, so programs first met in play stayed interpreted (~10x) forever (the
   attached report log shows `[vu1:learn] ... run Optimize`). New
   `ps2x_build --play [--source dir] -- <game args>` (ps2x-launcher repo):
   compiles pending recordings (instant when none), then runs the game and
   waits (CreateProcessW on Windows). `lcs.json`/`vcs.json` `start` now go
   through it. Verified on Linux with a stub game (args with spaces/quotes,
   cwd, exit code); cross-compiles for Windows.
2. **Present pacing** (`ps2_runtime.cpp`). (a) With VSync on, the 60 fps
   software cap is gone (guard cap 2x refresh only): on 120/144/165 Hz the cap
   and the swap beat against each other. (b) Even picture holds in
   `UploadFrame`: a picture that arrives one refresh early waits one refresh
   (never more; the two shared present textures make that safe). The usual
   hold comes from arrival spacing, so 30->60 pictures is followed at once.
   `PS2X_PRESENT_PACING=0` for A/B.
3. **Auto resolution follows performance** (`ps2_host_settings.cpp`,
   `EeScheduler.cpp`): new always-on counters `g_ps2VBlankCount/LateCount`
   (late = >4 ms). Auto at 3x/4x steps down one level after two 10 s windows
   with >10 % late VBlanks (not in the first 60 s, floor 2x, never back up in a
   session). `PS2X_AUTO_SCALE_ADAPT=0` disables. Manifest help now says 2x for
   most PCs, 3x/4x need a strong desktop GPU.
4. **60 FPS (experimental, default Off)** (`game_overrides.cpp`,
   `settings.ini fps60=1`, launcher option "60 FPS (experimental)",
   `PS2X_LCS_60FPS=1/0` forces). Cause: handler `0x002D92B0` advances the
   main-loop VBlank counter (`$gp+0x8E4`) and the 8 per-VBlank callbacks only
   for cause 2 (`bne a0,2` at `0x002D92C4`); the game waits 2 counts/frame.
   Wrapper passes cause 2 for every entry = recompiled form of PCSX2's
   "60 FPS" pnach for this disc (asasega, `SLUS-21423_7EA439F5`). (A first
   attempt on the field-flip handler `0x001FC908` had no effect and was
   removed.) Desktop A/B (RX 9070 XT, apartment, 4800 VBlanks):
   `vifTicks` 1:8 2:136 (off) -> 1:148..212 2:44..76 (on), i.e. ~60-80 % of
   VBlanks get a new frame. **Game speed correct**: HUD clock advances 20 game
   minutes per 1200 VBlanks both ways (00:08->00:28 off, 00:10->00:30 on).
   **Cost**: late VBlanks 0-1/600 (off) -> 170-225/600 (on), lostMs ~1.5 s per
   10 s: the game slows in real time when the PC cannot keep up, hence opt-in.
   `PS2X_LCS_60FPS_TRACE=1` prints handler cause counts.

**Correction (2026-11-22, later): interpreted VU programs are not the downtown
lag.** Owner played downtown with `PS2X_VU_LAYOUT_LOG`: 27 uploads, all in the ELF,
all already in `games/lcs/config/vu_layout.txt` (nothing to merge). Gameplay perf
records show `vu1Interpreted=0` (~1.1-1.4 M compiled calls per record). What every
session records is boot-time code: the same 7 VU1 entries (0x30, 0x1E0, 0x250,
0x2C0, 0x3A8, 0x418, 0x478) and 1 VU0 entry (0x68), taken while VU memory is
nearly empty (some not in the ELF). `--play` compiles them on the next start;
harmless either way. Downtown lag remains VU1-worker saturation on compiled
programs plus GPU at 3x (tests 18-22). Store-build confirmation still wanted:
`vu1Interpreted=` in a Windows `PS2X_PERF_LOG`.

**Note: `drawn` fps is misleading for LCS.** It counts latched display frames,
and LCS's two-stage field flip changes the display every field, so it swings
30-60 while new geometry arrives every 2 VBlanks (`vifTicks`). Use `vifTicks` for
LCS cadence.

**Open: jitter at 180 Hz (owner, 2026-11-22, `fps60=0`).** Either the new present
pacing (no 60 cap with VSync, hold rule) or the game's interlace field offset.
`PS2X_PRESENT_PACING=0` now reverts both pacing parts for an A/B.

**Update (2026-11-22, evening): menu options, pacing off by default, VCS 60 fps.**
- Owner: the LCS 60 fps patch works (drawn = game fps, much smoother); the jitter
  on their 180 Hz display was the new present pacing (gone with it off). Pacing is
  now **off by default**, an F2 option "Frame pacing (experimental)"
  (`present_pacing=1`) with a high-refresh jitter note; `PS2X_PRESENT_PACING` forces.
- "60 FPS (experimental)" is an F2 option (live, no restart) shown when the game
  has the patch. VCS gets it too: handler `0x00370300`, `bne a0,2` at `0x00370314`
  (PCSX2 `SLUS-21590_4F32A11F`, asasega), counter `0x00488EA0`. VCS A/B (desktop,
  learn route): `vifTicks` 2:148 -> 1:295 2:3, drawnFps 30 -> 58, late VBlanks
  4-6/600 both ways after one load burst; game speed correct (HUD clock
  14:39 -> 15:37 over 3600 VBlanks). `PS2X_60FPS=0/1` forces (LCS also accepts
  `PS2X_LCS_60FPS`). Built with the documented registry procedure (real
  `register_functions.cpp` in, built, stub restored with an old timestamp).

Test requests (owner/OpenCode, Windows laptop):
- T-A: launcher install, play downtown, quit, start again: second start
  should print "Compiling the VU programs recorded during play" and no
  `[vu1:learn]` lines afterwards; compare `Vu1Worker` % in `PS2X_PERF_LOG`.
- T-B: 144 Hz display, VSync on, `PS2X_PERF_LOG`: `runs`/`picTicks` holds even;
  A/B with `PS2X_PRESENT_PACING=0`. Also a 60 Hz run for regressions.
- T-C: Auto at 1080p on the RTX 3050 laptop: expect
  `[settings] internal resolution auto: 3x -> 2x` after ~80 s downtown.
- T-D: `fps60=1` on the laptop at 2x: feel, `late=` share, audio underruns.

## Current state (2026-11-04, test 22 read: no gain, reverted; 2x stands)

- **Test 22 (owner's laptop, 2x, `lcs-test22`) -- no gain, reverted (`ce8f4d2`).**
  The perf log holds **two runs** (it appends; `port.log` keeps only the last).
  Split by the frame counter reset:
  - run 2 (warm): 2.81 late/s, `Vu1Worker` mean 73.0, max 100, against test
    19-2x 2.10 / 65.9 / 100 and test 18-2x 1.94 / 67.9 / 102. No better, and the
    worker runs 5-13 points higher at matched frames.
  - run 1 (first after the stick was plugged in): 7.70 late/s with `Vu1Worker`
    96-98 % -- that is the machine state (cold CPU/boost), not the change: same
    draws per frame as the warm run.
  Mechanism: each packet now passes through the staging deque *and* the queue
  (two container inserts, two moves) to save one uncontended mutex, so the
  profile win (lock/malloc/memcpy 12 % -> 8.3 % of samples) does not survive
  contact with the frame. Reverted; the tree is back to `bad99e4`'s renderer
  and runtime.
- **Worker micro-optimisation is exhausted for now.** The profile (desktop, 2x)
  is transform program 30 %, waiting 17-19 %, other VU1 programs ~15 %,
  `processVIF1Data` 7 %, `memcpy` 4 %, interpreter plumbing ~7 %, locks/malloc
  8-12 %. 2a/2b are measured dead ends and the plumbing tweak just measured
  neutral. The next real step would be inside the transform program or its
  callers, not in this glue.

- **Owner's decision (2026-11-04): run 2x and do the VU1 work (plan step 2);
  revisit the deep 3x renderer project later.** How to get 2x: in game press F2,
  set **Internal resolution = 2x**; it persists as `internal_scale=2` in
  `settings.ini`. `Auto` is window-driven (1080p -> 3x) and is left alone - the
  owner asked for 2x, not for a new GPU-class heuristic, and a bad heuristic
  would cap fast machines too. (Idea for later: cap Auto by measured frame time
  rather than by GPU name.)
- **Parked for later, with the evidence:** the deep 3x renderer project. It needs
  (1) transfer deferral with a dependency analysis - does the uploaded range
  overlap what pending draws read - so batches can span transfers, (2) per-draw
  parameters in one buffer bound once per frame (the step-1 failure was the
  per-batch rebind), (3) per-draw texture-source decisions. The merge test says
  (2)+(3) alone are capped at ~10%; (1) is the gate.
- **VU1 baseline (desktop, `taskset -c 3`, 10 passes, 2026-11-04):**
  `vu1_replay` on `logs/vu1-lcs-gameplay.bin` gives `mismatches=0`,
  `gifHash=38ed53807e0afe53` (10 passes), `vu1Only 4.69-4.78 us/call`;
  1 pass gives `a0beffc3f790ba6e` / 5.70 us/record.
  `vu1-lcs-baseline.bin` gives `5ddabba3f6761061` / 6.15 us/record. Program
  `0x30` (`vu1p_99ffa1fa545a1fc6`) is 93.9% of calls with 6.25 us/call.
  Program set: `/mnt/2TBSSD/tmp/claude-vcs/lcs-vu-avx`. Any generator change must
  keep every capture `mismatches=0` with the same 1-pass hash.
- **The draw count cannot be reduced by merging (desktop merge test).** With
  `PS2X_GS_MERGE_TEST=2` the batch key ignores every per-draw value *and* the
  upload-ordering flush is skipped, so consecutive draws would merge if anything
  could merge: **draws stay ~980/frame against 1086/frame normally** (apartment,
  3x). `beginTransfer` flushes the batch for every GS transfer and the game
  issues ~1000 transfers a frame (~6.4 MB of texture streaming); a transfer sits
  between the draws before it and the draws after it, and only the later ones may
  read the new data, so a batch can never span it. **Step 1b (fewer/larger
  batches via per-draw parameters or bindless) is capped at ~1 draw per transfer
  and is not worth building.**
- **Timer fix (commit `e0cafcd`).** `[gs:gputime]` opened a query pair per batch;
  at ~1000 batches a frame that inflated `draw` by about as much as the draws.
  Consecutive draws now share one span (the next category or the frame end closes
  it), so `draw` is GPU time in draw spans including the gaps between them.
  Before/after numbers are not comparable (desktop 3x apartment: 5.4 -> 6.4 ms
  `draw`, `resolve` 0.68 unchanged). The timed build is also cheaper.
- **Test 20 (owner's laptop, 3x, `lcs-test20` on the stick) — no gain, reverted.**
  Lateness 3.84/s (284 late, peak 32/60) against test 19's 3.97/s (341, peak
  34/60): within run noise. The cause is now clear from the same logs:
  - `ringStalls` went from **0 in every record (test 19)** to 1, 101, 37, 41,
    183 in the gameplay records, and the sampler's top `pendingUpload` caller
    moved from `useProgram` (test 19) to **`ringAlloc +0x1c1`** — the
    `glClientWaitSync` on segment entry. So the driver wait was replaced by a
    ring wait, not removed. RSS 1245 -> 1327 MB.
  - Read: ~400 page flushes a frame (≈6.4 MB) cannot be staged ahead of a GPU
    that is a full lap behind. **The `useProgram` stall in test 19 was
    back-pressure from the GPU, not an upload defect.** Any upload mechanism
    that must touch GPU-resident VRAM will wait when the GPU is behind.
  - Reverted in `0083613` (revert of `e0327c0`); `stories` is back to the test-18
    renderer. Test 20 is withdrawn.
- **What is left for 3x.** With batching capped by the transfers, the only
  remaining GPU levers are (a) cheaper per-draw state/shader work, which the
  measurements cannot yet separate from the draws themselves, (b) cheaper
  transfers (the ~1000 a frame at ~6.4 MB) - each one also costs a batch break -
  and (c) rendering at 2x (where the GPU has room and VU1 is the limiter).
- **In progress (2026-11-04, OpenCode): plan step 2, VU1.** Branch `stories`.
  Claimed files: `ps2xRuntime/tools/vu1_recomp.cpp`,
  `ps2xRuntime/src/lib/vu/ps2_vu1_jit.h`, `ps2xRuntime/src/lib/ps2_memory.cpp`,
  `ps2xRuntime/include/runtime/ps2_memory.h`, the regenerated VU1 program set and
  this document. 2a is measured and dropped; the GS-queue batching (`433d062`) is
  the current laptop test. Validation per change: `vu1_replay` bit-exact on all
  captures (1-pass hashes above) for generator work, a desktop run with
  screenshots for runtime work, then a laptop test at 2x.
- **Test 19 result (owner's laptop, test-18 exe + `PS2X_GS_GPU_TIMERS=1`,
  3x and 2x, `lcs-test19-3x` / `lcs-test19-2x` on the stick).** Answer to 1a:
  in gameplay the GPU time is **draw-dominated, and draw barely scales with
  resolution**; `feedback`, `transfer` and `present` are irrelevant in play.
  GPU ms/present (gameplay records):
  - 3x: draw 5.8-11.3 (~8.7), load 0.35-0.62, resolve 0.4-2.5 (~1.8),
    feedback 0.03, transfer 0.04-0.10, present 0.09-1.5, busy 11-15.
  - 2x: draw 5.6-8.8 (~7.1), load 0.33-0.76, resolve 1.4-3.0 (~2.4),
    feedback 0.02, transfer 0.13-0.31, present 0.2-1.7, busy 10-12.
  The 14-33 ms `present` figures in the early records are the boot movie/menu,
  not driving.
  Lateness: 3x 341 late over 86 records (3.97/s, peak 34/60); 2x 143 over 68
  (2.10/s, peak 28/60). **2x is better but still stutters**, and the 2x run is
  ~20 s shorter, so treat the totals as indicative.
  - 3x bursts (frames ~3595-3835 and ~4403-4604): GsGpu 91-101 %,
    GameThread 95-99 %, Vu1Worker 52-95 % → **GS thread bound**.
  - 2x bursts (frames ~2606-2658 and ~3347-3382): Vu1Worker 78-100 %,
    GsGpu 56-76 % → **VU1 bound**.
  `ringStalls=0` everywhere, so the drive-off is **not** the ring fence this
  time. GPU-thread samples in the bursts resolve to: `useProgram` inside
  `flushPendingUpload` (the deferred VRAM page `glNamedBufferSubData` blocking
  in the driver, ~2.9k of ~8.5k working samples), `uploadImage` compute uploads
  (2.25k), `clut`/`loadClut` (577), `flushBatch` (865), `submit` (843),
  `dispatch` (815), texture-replacement XXH3 (~500).
  Conclusion for the plan: 1b's `feedback` and `transfer`/`present` bullets are
  dead; **draw count and the GS-thread upload/CLUT host path are the live
  ones**. (The GPU-side draw time itself is only ~1.2x from 2x to 3x, so the
  draw cost is per-draw overhead, not fill - which is why bindless/batching is
  the only lever on the count and why the correct step-1 rebuild is still the
  gate for that route.)

## Previous state (2026-11-04, test 18 on the stick)

- Office cutscene: fixed (owner, test 15).
- Remaining: a spike when first driving off from Leone's house, and slow seconds in
  the center of downtown. In both, the **VU1 worker thread is at 88-102%** in the
  1-second perf records; the GPU thread mostly has room. This is the next target.
- Branches (all local, **nothing pushed** - the owner pushes only on explicit OK):
  - `stories` in `/mnt/2TBSSD/projects/Vice City Stories Recomp/PS2Recomp-stories`
  - release worktree `/mnt/2TBSSD/tmp/claude-vcs/rel-check`, branch
    `release-native-windows`; `git merge --no-edit stories` there after each commit.

## Next tasks (detailed plan, 2026-11-04)

### Step 1: make 3x lighter on the GPU (the drive-off at Leone's)

Why: at 3x the drive-off makes the GPU thread wait in `ringAlloc` (stream ring fence:
the GPU is a full 64 MB lap behind); at 2x it is smooth and lateness drops
8.3% -> 3.2% (test 18 vs 18-2x). So the RTX 3050 runs out of GPU time there.

1a. **Measure on the laptop which GPU work grows with scale.** `PS2X_GS_GPU_TIMERS=1`
    prints `[gs:gputime] scale=N ms/present: draw load resolve feedback transfer present busy
    ringStalls` every 300 presents to port.log (renderer `gpuTimersFrameEnd`). Run the
    test-18 exe at 3x and at 2x over the same route (`lcs-test19-3x.cmd`,
    `lcs-test19-2x.cmd`). Timers add ~2300 query calls/frame, so judge proportions, not
    absolute fps. The October run (before shared present etc.) showed transfer ~7 ms
    and present ~8 ms per present - check whether that is still so.
    Desktop (RX 9070 XT, LCS apartment scene, `lcs_drive2.sh` + `PS2X_GS_GPU_TIMERS=1`),
    ms/present: 1x draw 3.75 resolve 0.50 | 2x draw 4.15 resolve 0.55 | 3x draw 5.0
    resolve 0.67; load/feedback/transfer/present ~0. So draws dominate and are mostly
    a per-draw cost (~1000 draws/frame, `gsDraws` ~58k/s), not fill - but the timers
    add a query per batch, which inflates that. **Laptop runs (test 19 at 3x and 2x)
    are in "Current state": draw-dominated as well, draw only ~1.2x from 2x to 3x,
    resolve steady at ~2 ms, everything else negligible.** So no work on
    `feedback`/`transfer`/`present`; the draw count is the live item.
    **After test 20: the GS-thread host stalls are back-pressure, not defects**
    (see "Current state"): replacing the blocking page upload with a ring copy
    just moved the wait to a ring fence. The GPU is a lap behind at 3x, so
    upload-path work is off the table.
    **After the merge test (2026-11-04): batching is capped at ~1 draw per GS
    transfer (~1000 transfers a frame), so "fewer/larger batches" cannot pay for
    itself either.** Step 1b as written below is dead; the remaining 3x options
    are cheaper per-draw state/shader work, cheaper transfers, or 2x.
1b. **Attack the category that dominates and scales**, in this likely order (if the
    laptop also shows draw-dominated time: fewer/larger draw batches - see which
    DrawKey fields split batches with `PS2X_GS_GPU_STATS`, and the fragment shader
    cost at 3x):
    - `feedback` (`Renderer::feedbackCopy`): copies the whole render target at
      scale^2 (width*scale x usedRows*scale) every time a draw samples the framebuffer
      it renders to. Copy only the rows/rect the draw samples (the draw's UV bounds are
      already computed for `textureSourceTarget` - needY0/needY1), or reuse the copy
      while the target has not been drawn since.
    - `resolve` (`Renderer::resolveTarget`, compute shader, ~7000/s as `gsRes` in
      perf.log): writes the scaled target back into 1x local memory. Check per
      `m_statResolveReasons` (alias/texture/stale) which are avoidable - e.g. a texture
      read of a target that `textureSourceTarget` could sample directly instead of
      resolving; resolve only the rows the reader needs.
    - `draw`/`load` at scale: loads (`loadRows`) upload 1x memory into the scaled target.
    - `transfer`/`present`: scale-independent in October; if still large, see
      `uploadImage` (host->local compute) and the present path.
    Measure each change on the desktop with the same timers (LCS Linux run,
    `lcs_drive2.sh ... PS2X_GS_GPU_TIMERS=1 PS2X_GS_SCALE=3`), then a laptop test.
1c. Correctness: LCS frames vs the previous run (`compare -metric AE`, small numbers are
    timing noise) and the VCS ride; resolve/feedback changes are picture-affecting, so
    look at the frames, not just the numbers.
1d. **Done 2026-11-09 (`4b3da49`).** "Auto" now caps at 2x on mobile/integrated GPUs
    (`ps2HostSettingsEffectiveScale` + `autoScaleCap` in ps2_host_settings.cpp). The
    renderer name decides: Laptop/Mobile, Intel (not Arc), Apple silicon, AMD APUs,
    RX <n>M; anything unrecognised keeps the size-based guess, a saved scale wins,
    and `PS2X_AUTO_SCALE_MAX` overrides. Measured at 1080p: RTX 3050 Laptop, Iris Xe,
    RX 6600M, Radeon(TM) Graphics and Apple M2 -> 2x; desktop RX 9070 XT and Arc A770
    -> 3x; 4K -> 2x / 4x; `internal_scale=4` on a laptop stays 4x. `PS2X_GPU_INFO`
    supplies a name for testing. **Owner laptop run still wanted**: 3x should no
    longer be what the laptop picks, so the Leone drive-off should be smooth without
    the player touching the setting.

### Step 2: the remaining downtown stutter (VU1 worker 86-98%)

The VU1 worker runs VIF unpack, the VU1 programs and GIF packet hand-off in sequence.
Programs are ~65% of its busy time, one transform program (`vu1p_99ffa1fa545a1fc6`) most
of that. Micro-tweaks are exhausted (see "VU1 programs" below); the remaining levers
are structural changes to `tools/vu1_recomp.cpp`:

2a. **N4 CSE within a block**: keep a normalized `__m128` local per VF register from its
    first use until it is written or the block ends, instead of `J::N4(J::load4(...))`
    at every use. Upper bound for all N4 is ~8%; matrix rows and reused vertex
    registers are the repeats.
2b. **VF registers in locals within a straight-line block** (the generator already
    splits blocks at jump entries, see `generate()`): load at block entry/first use,
    write back at block exit, exits and helper calls. Removes the memcpy shuffles
    around upper/lower same-register pairs (`upperVfShadowReg`) and lets the compiler
    keep values in registers.
2c. **Measured 2026-11-09/11 and mostly closed.** `PS2X_VU1_TIMERS`
    (`f1f8d57`) splits the worker per batch. Desktop, apartment gameplay, 2x, per
    240-batch window: wait 3.0 s, `processVIF1Data` 5.0 s of which **VU1 execution
    3.8 s (76 %)** and the GS hand-off (`enqueueGsWork`) **0.3 ms - not 10 %**.
    The rest of the phase (1.2 s) moves 1.9 GB of VIF traffic, i.e. ~1.6 GB/s, and
    the traffic is 21.9 M commands at 93 B each: 28 % NOP, 24 % DIRECTHL, 16 %
    FLUSH, 6 % UNPACK, 6 % STMASK, 6 % STROW. So the non-exec time is the GIF
    payload copy at roughly memory speed, not parsing; the carry/concat path never
    fires. There is no cheap win here - the worker is program-bound, where 2a
    already lost, and 2b starts behind it.
Every step: `vu1_replay` bit-exact on all five captures (both AVX and baseline,
`PS2X_VU1_AVX=0/1`), A/B timing with `taskset -c 3`, then VCS ride + LCS run, then laptop.

## VU1 programs

One generated program, `vu1p_99ffa1fa545a1fc6` (the transform program shared by LCS and
VCS), is ~40-50% of the VU1 worker. Generated by `ps2xRuntime/tools/vu1_recomp.cpp`
(helpers in `ps2xRuntime/src/lib/vu/ps2_vu1_jit.h`). Measured on the desktop replay:

- per-instruction timing bookkeeping (markVf/markAcc/clearBranchBackup) is only ~4% -
  stripping it entirely gained that much, so it is not the lever;
- the SSE arithmetic plus operand/result normalization (`J::N4`, `fmac4` checks) is
  most of the program's time;
- AVX copy of the programs gives ~6% (done); x86-64-v3 would give ~2% more.

Measured upper bounds (replay, us/call, base 4.97): skipping the FMAC result check
-> 4.28 (14%), skipping operand normalization N4 -> 4.57 (8%); both are needed for
exactness, so only cheaper forms count.

Done (53d6e8f, test 18): one add+compare result check, zero mask only when a lane is
not normal, 9-op N4 -> 4.74 (-5%).

Tried and dropped (no gain, do not repeat): N4 branch fast path (zero lanes are common,
mispredicts); `__restrict` VU data pointer; stripping timing bookkeeping (4% upper bound);
**2a, N4 CSE per straight-line block** (2026-11-04: the generator emitted each
normalized load once per block and reused the local; bit-exact on every capture but
**+2 % slower**, 4.80-4.87 vs 4.70-4.77 us/call on the gameplay capture, 10 passes
`taskset -c 3`, three runs each. Holding the normalized values live across
instructions costs more in register pressure/spills than the loads save. Reverted -
do not rebuild it without a way to cap the live set).

Next ideas: CSE of N4 per register within a straight-line block (generator tracks a
normalized local until the register is written); per-pair instruction profile with
`addr2line -a -i` on sampled RIPs (see below) - hot loops in vu1p_99ffa1fa are
0x0a68-0x0ad0 (vertex transform, DIV per vertex) and 0x1160-0x1188.
Every change must stay **bit-exact** on the replay captures (below).

## Test loop with the owner

1. Commit on `stories`, merge into rel-check.
2. Build the Windows exe through the harness: `bash $CLAUDE_JOB_DIR/tmp/lcscycle.sh lcsNN.log`
   (script copied below in case the job dir is gone). Exe lands at
   `/mnt/2TBSSD/tmp/claude-vcs/wintest/port/lcs/build/ps2xRuntime/ps2EntryRunner.exe`.
3. Run it once under Wine before handing it over (see "Wine run").
4. Stick: `/run/media/bubba/USB STICK` (reformatted 2026-11-02; was `EAFE-A284`). Make
   `lcs-testNN/ps2EntryRunner-testNN.exe` and `lcs-testNN.cmd` (CRLF) from the previous
   one; keep a copy of the exe at `/mnt/2TBSSD/tmp/claude-vcs/testNN-ps2EntryRunner.exe`
   (needed to resolve sampler addresses with `llvm-nm -C -n`, image base 0x140000000).
5. The owner runs the cmd on the laptop and returns the stick with `perf.log` (1 s
   records), `port.log`, `gsgpu-sample.txt` and `gsgpu-sample.txt.timeline`.

Owner's laptop game folder: `C:\Users\arens\Games\GTA The Stories Collection\port\lcs\build`.
The cmd copies the test exe beside the installed one and deletes it after.

### Reading the logs

- `perf.log`: `late=N/60` (VBlanks late that second), per-thread `%` (`Vu1Worker`,
  `GsGpu`, `GsFrontend`, `GameThread`), `underrun` (audio crackle), `rss`. The
  `[host]` line carries `fps=` (presents), `gameFps=` (emulated clock) and, since
  v0.1.4, `drawnFps=` (distinct pictures): a repeat present reads 60/60 with a
  lower drawn rate, which is why "60 fps but feels like 30" can be true.
- `gsgpu-sample.txt` (Windows only, `PS2X_GSGPU_SAMPLE`): GPU-thread samples by phase
  tag, DLL leaf offsets, and `dllcaller` lines (exe return address found by a stack
  scan - this is how the memmove and ringAlloc stalls were pinned).
- `.timeline`: the same per ~1000 samples, so short bursts are visible.
- `port.log` with `PS2X_GS_TRACE_VRAMUP=1`: `[gs:vramup] call=N pages=.. bytes=..
  runsStaged=.. runsFallback=..`, one line per 128 flushes. `runsFallback` > 0
  means the ring path did not take; no lines at all means the deferred page
  upload path never ran in that scene.
- Run the cmd **once per session** or move `perf.log` aside between runs: the
  runtime appends to `PS2X_PERF_LOG`, so two runs land in one file and only
  `port.log` (`>` redirection) is truncated. Test 22's log held two runs; the
  frame counter reset is the tell.
- Wine's DLL offsets resolve with `llvm-objdump -d` on the proton DLLs
  (`/usr/share/steam/compatibilitytools.d/proton-cachyos-native/files/lib/wine/x86_64-windows/`).

## Verification tools

- VU1 replay (bit-exactness + speed): build `vu1_replay` in
  `/mnt/2TBSSD/tmp/claude-vcs/stories-lcs` (`ninja vu1_replay`), then
  `PS2X_GS_SYNC=1 ps2xRuntime/vu1_replay <capture> 10` -> `mismatches=0` and the gifHash
  must match. Captures: `/mnt/2TBSSD/projects/Liberty City Stories Recomp/logs/vu1-lcs-gameplay.bin`
  (gifHash a0beffc3f790ba6e on 1 pass), `.../vu1-lcs-baseline.bin` (5ddabba3f6761061),
  VCS `/mnt/2TBSSD/projects/Vice City Stories Recomp/scratch/vu1_capture{,2,3}.bin`.
  Time with `taskset -c 3` and A/B against a saved old binary - load varies.
- Regenerate static programs after a generator change: `stories-lcs/ps2xRuntime/vu1_recomp
  <outdir> --elf "<LCS project>/data/game/SLUS_214.23" --layout /mnt/2TBSSD/tmp/claude-vcs/lcs-layout.txt`
  (VCS: `iso/extracted/SLUS_215.90`, `vcs-layout.txt`). stories-lcs uses
  `/mnt/2TBSSD/tmp/claude-vcs/lcs-vu-avx`, stories-build uses `vcs-vu-avx`.
  The Windows harness regenerates its own programs.
- Per-VU-instruction profile: run the `-g` replay build (`/mnt/2TBSSD/tmp/claude-vcs/lcs-prof`,
  point PS2X_VU1_PROGRAMS at the program set of the capture's game, or LCS programs run
  interpreted), sample RIPs with `eu-stack -1 -n 1`, subtract the base from
  `/proc/<pid>/maps`, `addr2line -a -i`, and map the vu1p_*.cpp line to the preceding
  `// 0x....` comment.
- Profiling without perf: `eu-stack` on the replay needs `LD_PRELOAD` of a lib calling
  `prctl(PR_SET_PTRACER, -1)`; the game takes `PS2X_ALLOW_PTRACE=1`.
- LCS Linux run: `lcs_drive2.sh` (loads a save in Toni's apartment; screenshots with
  `PS2X_SCREENSHOT_EVERY`). VCS correctness ride: `ride.sh` with the stories-build
  binary; copy the real `register_functions.cpp` from
  `build-pipeline/generated/` before building and restore the 6-line stub after
  (`touch -d '2 days ago'`). **Never commit register_functions.cpp or game code.**
  Frames differ run to run in the moving section (4250-6750); compare to the previous run.

## History of this push (what worked, what did not)

| Test | Change | Result |
|---|---|---|
| 13 | 1 s perf records | VU1 worker 95-100% in every late second |
| 14 | XGKICK flush batched, DIV/SQRT/RSQRT inline, AVX program copy, VIF unpack fast path, frontend wake 256 | VU1 -13%; exposed GPU thread at 100% |
| 15 | `GSDrawState` compared member-wise (memcmp saw padding garbage on Windows: a state change per primitive) | cutscene fixed |
| 16 | sampler timeline (run twice) | drive-off = ringAlloc fence wait; not shader cache |
| 17 | grow stream rings instead of waiting | **worse**, reverted (RSS +0.8 GB, lateness same) |
| 18 | cheaper FMAC result check + N4 (53d6e8f) | still some stutter in both spots; downtown = Vu1Worker 86-98%; drive-off = ringAlloc fence wait again (GPU a lap behind) |
| 19 | test-18 exe + `PS2X_GS_GPU_TIMERS=1` at 3x and 2x (`lcs-test19-3x.cmd`, `lcs-test19-2x.cmd`) | draw-dominated; draw 8.7 ms (3x) / 7.1 ms (2x); late 3.97/s (3x) / 2.10/s (2x); 3x bursts GS-thread bound, 2x bursts VU1 bound; top GS-thread stall = `flushPendingUpload` inside `useProgram` |
| 20 | dirty VRAM pages copied through a stream ring instead of `glNamedBufferSubData` (`e0327c0`, `lcs-test20.cmd`) | **no gain, reverted** (`0083613`): late 3.84/s vs 3.97/s (noise); `ringStalls` 0 -> up to 183/300 presents; the `useProgram` stall moved to `ringAlloc`'s fence wait. The GPU is a lap behind, so this is back-pressure, not an upload defect |
| 21 | desktop merge test (`PS2X_GS_MERGE_TEST=2`) + coalesced draw timer (`e0cafcd`, `67bcf4f`) | **batching is capped**: 980 draws/frame vs 1086 with every per-draw key field ignored and the upload flush skipped, because `beginTransfer` flushes per GS transfer (~1000/frame). The bindless/per-draw-parameter route cannot pay off; also fixed the per-batch query inflation in `[gs:gputime]` |
| 2a | N4 CSE per straight-line block in `vu1_recomp.cpp` | **dropped**: bit-exact, but +2% slower (4.84 vs 4.73 us/call). Keeping the normalized values live across instructions costs more in spills than the loads save. Reverted; 2b is the same idea with more pressure |
| 22 | GS packets handed to the queue in groups of 16 (`433d062`, `lcs-test22.cmd`, 2x) | **no gain, reverted** (`ce8f4d2`): warm run 2.81 late/s vs 2.10 (test 19-2x), worker 5-13 points higher at matched frames. Two inserts per packet to save one mutex is a wash; the profile win does not reach the frame |
| 18-2x | same exe, `PS2X_GS_SCALE=2` (`lcs-test18-2x.cmd`) | drive-off smooth, slight downtown stutter; late 8.3% -> 3.2%. **The drive-off is the RTX 3050's GPU limit at 3x** (ringAlloc waits = GPU a lap behind) |

Older work (tests 1-12: GPU renderer upload/CLUT/UBO/palette pool/present, frontend
batching) is in the commit log and `docs/gpu-renderer.md`.

## Ground rules from the owner

- Don't push without explicit OK; run the Windows build under Wine end to end before
  any source release.
- Commit messages end with `Co-Authored-By: ...` per the agent's attribution rule;
  stage files explicitly.
- One game instance at a time; tests muted (`PULSE_SINK=claude_mute`), outputs on
  `/mnt/2TBSSD/tmp/claude-vcs`.
- Don't ask what to do next: pick the most important task.

## lcscycle.sh

```bash
#!/usr/bin/env bash
W=/mnt/2TBSSD/tmp/claude-vcs/wintest
WINE=/usr/share/steam/compatibilitytools.d/proton-cachyos-native/files/lib/wine/x86_64-unix/wine
rm -rf $W/port/lcs.incoming; mkdir -p $W/port/lcs.incoming
(cd /mnt/2TBSSD/tmp/claude-vcs/rel-check && git archive HEAD | tar -x -C $W/port/lcs.incoming)
cd $W
run() { env WINEPREFIX="$CLAUDE_JOB_DIR/tmp/winepfx" WINEDEBUG=-all PULSE_SINK=claude_mute GAME=lcs timeout 14400 "$WINE" harness/harness.exe "$@" 2>&1 | while IFS= read -r l; do printf '%s %s\n' "$(date +%H:%M:%S)" "$l"; done; }
{ run sync "Z:$W/port/lcs.incoming" "Z:$W/port/lcs"; run "Z:$W/port/lcs" "Z:/mnt/2TBSSD/projects/Liberty City Stories Recomp/Grand Theft Auto - Liberty City Stories.chd"; } > $W/$1
```

`WINEPREFIX` was `$CLAUDE_JOB_DIR/tmp/winepfx`; a new agent can make its own prefix.

## Wine run

```bash
W=/mnt/2TBSSD/tmp/claude-vcs/wintest; R=$W/port/lcs/build/ps2xRuntime; T=$W/lcsrunNN
mkdir -p $T/config; cp $W/lcsrun7/config/settings.ini $T/config/
cp -r "/mnt/2TBSSD/projects/Liberty City Stories Recomp/data/saves/mc0" $T/mc0; cd $T
env PS2X_GSGPU_SAMPLE="Z:$T/gsgpu-sample.txt" PS2X_CONFIG_DIR="Z:$T/config" PS2X_MC_ROOT="Z:$T/mc0" \
  WINEPREFIX=... WINEDEBUG=-all PULSE_SINK=claude_mute PS2X_HIDDEN_WINDOW=1 PS2X_NO_LAUNCH_MENU=1 \
  PS2X_PERF_LOG=perf.log PS2X_SCREENSHOT_EVERY=2500 PS2X_EXIT_AFTER_FRAME=2600 PS2X_PAD_SCRIPT_CLOCK=vsync \
  PS2X_PAD_SCRIPT="100:cross:12;250:cross:12;400:cross:12;550:cross:12;900:cross:12;1200:cross:12;2100:cross:12" \
  timeout 900 $WINE $R/ps2EntryRunner.exe "Z:$W/port/lcs/build/disc/SLUS_214.23"
```

Wine needs a monitor on (`xrandr --listmonitors` not 0), or GLFW fails with exit 5.

- 2026-11-28 Claude (weapon wheel, uncommitted, claim continues on ps2_weapon_wheel/ps2_radio_wheel/ps2_pad/
  ps2_host_settings/ps2_debug_panel/game_overrides/ps2_runtime): scroll wheel opens the wheels (auto-close
  1.5 s, setting `scroll_opens_wheel`), soft segment edges, DE edge highlight, Modern/Original name fonts
  (games/*/name_font.*), LCS weapon wheel (ped+0x594 slots, +0x6B8 current, +0xB64 selected - verified
  0->3 by PS2X_WEAPON_SLOT_TEST). LCS icons missing: colt45 screwdriver golfclub mp5lng (depth-0 rasters).
  New test switches: PS2X_WHEEL_SCROLL_TEST, PS2X_HOST_CAPTURE_VSYNC. Owner test pending.

- 2026-11-30/12-01 Claude (LCS perf + fixes): COMMITTED fec4a35 GPU upload-payload pool
  leak (LCS 292 MB -> 2.8 GB in 10 min, now flat ~800 MB); 574603e GPU renderer draws GS
  points/lines (LCS rain streaks were missing); 51bdf99 LCS slow-frame perf log. Finding:
  LCS game frames pace evenly (2998/2999 at 2 VBlanks) - the ~1/s judder is presentation
  (game VBlank timer vs display clock). UNCOMMITTED, owner test pending: display sync
  (genlock: VBlank period = N measured swap intervals, phase-steered; setting
  display_sync, PS2X_GENLOCK; ps2_runtime.cpp + EeScheduler.cpp) and map target
  auto-clear on arrival (ClearBlip 0x119408 / flag 0x3D8BC8; map_target_auto_clear).

## 2026-12-02 Codex — mission retry and VCS mouse follow-up

WORK request for OpenCode: assign the shared missionRetryFrame and VCS mouse-look sections of ps2xRuntime/src/lib/game_overrides.cpp and coordinate the existing pad/weapon-wheel claims. Owner handed over Claude's unfinished session. Static review only, no shared build in use. Claude's uncommitted retry exit times out after 300 updates and then moves the occupied vehicle. The latest VCS session log only covers the post-load flag transition. Both games need mission-start inventory restoration on accepted death/bust retry. Next: identify per-game weapon grant/model-loading paths, then implement after ownership acknowledgement.

TEST request for OpenCode: capture VCS moving-bike Confirm through a fresh mission start, death and bust through prompt/Confirm, and sprint with keyboard/mouse through an observed reversal. For both games compare weapon slots, ammo and equipped weapon before mission start and after accepted retry; check decline keeps normal hospital/police loss.

2026-12-02 owner update: OpenCode is inactive. Codex owns the VCS turn-around investigation and validation. Claim: VCS on-foot mouse camera section of ps2xRuntime/src/lib/game_overrides.cpp. Build use: isolated VCS scratch runner only. Next: collect sprint/camera trace.

Codex VCS reversal: reproduced wanted-heading reversal with W+Shift in an isolated Xvfb sprint. Expanding claim to ps2xRuntime/include/runtime/ps2_pad.h and ps2xRuntime/src/lib/ps2_pad.cpp for straight-forward keyboard sprint state. Scratch VCS build in use.

2026-12-02 Codex — VCS on-foot reversal fixed in the shared stories source and rebuilt gps-vcs-src scratch runner. Released camera/input claims and scratch build. The former vehicle lookup accepted other peds' driver seats, switching W+Shift into accelerate/lean-back during a sprint. findPlayerVehicle now checks only the focused player and that vehicle's driver. Experimental heading/pad changes removed. Existing Claude retry edits preserved. Test: isolated Xvfb W+Shift and repeated horizontal mouse sweeps; baseline 15 driving transitions and 17 >90-degree wanted-heading jumps in 101 consecutive sprint samples; final run zero of either in 89 samples. Prior RAM snapshots retained both positive driver cases. Logs and scoring script in /tmp/vcs-turn.LEnxsr (sweep.log, candidate3.log, score.py). No release package or push. Real-player feel and live vehicle transitions not separately checked. Next queued work: mission retry/weapon restoration.

2026-12-02 Codex — owner confirmed VCS sprint fix. Claim shared ps2xRuntime/src/lib/ps2_pad.cpp for Escape opening and immediately closing pause. Scratch VCS runner build reserved.

2026-12-02 Codex — Escape fix in shared ps2_pad.cpp and rebuilt VCS scratch runner. Held Pause/Back bindings are consumed across a menu-context switch until released. VCS Xvfb baseline opened and closed on its first press; rebuilt runner stayed open across release and closed on a separate press. Logs: /tmp/vcs-turn.LEnxsr/pause-before.log and pause-after.log. LCS runtime validation pending. Released pad claim and scratch build.

2026-12-02 Codex — claim missionRetryFrame in ps2xRuntime/src/lib/game_overrides.cpp for the occupied-vehicle retry failure. VCS scratch build reserved. LCS ELF verified with tools/lcs.py.

2026-12-02 Codex — expanding missionRetryFrame claim to its per-game player-state field. VCS state 0xE0 verified in 0x24C428 (reads), 0x24A670/0x24A770 (sets 1/2), and respawn writes; LCS state 0xE8 verified in 0x205640.

Codex retry claim now includes VCS native control gating in the same retry section. VCS GetPad 0x2852A8 returns 0x5147A8 + index * 0xD4, movement getter 0x285E08 checks DisablePlayerControls at +0x96, and respawn 0x24C8A0/0x24CC3C clears it. Use this to allow a stationary respawn prompt.

Codex retry claim now includes recovering mission-start weapons after death/arrest in the same shared block. Native grant/equip VCS 0x1FFE90/0x200168 and LCS 0x1E1180/0x1E13A0. Model requests follow the stock deferred grants at 0x1FFD88 and 0x1E1050.

2026-12-02 Codex — mission retry implementation staged in shared game_overrides.cpp, rebuilt both scratch runners. Released implementation/build claim. Confirm requests the game-native exit and moves only an on-foot player. A stuck exit releases the curtain and reoffers after manual exit. VCS uses player state +0xE0, native CPad controls and native occupancy. LCS keeps +0xE8 and its movement gate. Confirm after death/arrest requests models and restores mission-start weapon types, clip/total ammo and equipped slot through native grant/equip; Decline skips restoration. Short failures allow a death/arrest state that arrives after the mission flag falls.

Verification: both builds completed; VCS copied-save boot reached gameplay and sprint. LCS headless executed to VSync 1600, no gameplay assertion. Isolated scenarios passed for vehicle success/timeout, death/arrest with delayed controls, late short-mission failure, decline, equipped slot and exact ammo, model timeout, and both streaming branches. /tmp/vcs-turn.LEnxsr/retry-scenarios.log. Live VCS controlled run with a synthetic mission flag and real native death reached Little Havana hospital. The tutorial held pad lock 32 within the test window. A further run that experimentally cleared the lock did not show a retry prompt either. This leaves normal death/arrest prompt and live restoration unverified. Archived coordinates did not start a real mission on the available copied save. Logs /tmp/vcs-turn.LEnxsr/retry-vcs-repeat-hospital.log and retry-vcs-restore-integration.log. Next: capture the owner's actual mission from start through moving-bike Confirm and hospital/police respawn and compare inventory. Do not mark live retry fixed before that evidence.

2026-12-02 owner validation — VCS test runner: retry successfully restarted the mission from a vehicle, after death, and after arrest. Owner confirmed the weapons were restored correctly. This resolves the pending VCS live retry checks above. LCS live retry and restoration validation remains pending.

2026-12-02 Codex — owner reports LCS armed retry loops after Confirm; unarmed retry works. Latest LCS log confirms 7199, weapon model timeout 7500, reoffer 7680. Claim LCS retry model loading in ps2xRuntime/src/lib/game_overrides.cpp and reserve stories-lcs scratch build. Verified LCS ELF using tools/lcs.py.

2026-12-02 Codex — LCS armed retry now requests priority models and calls its stock weapon-cheat loader 0x18F648(0) once on Confirm, then rechecks model residency before native grant and teleport. VCS retains its request/poll path. LCS build and armed Confirm fixture passed, including exact clip, total ammo and equipped slot. Private LCS run reached the autosave exit but did not reach an armed Confirm (cheat timing and post-load guard). Owner save retest pending. Logs /tmp/vcs-turn.LEnxsr/lcs-armed-retry-scenarios.log and lcs-armed-check/controlled-repeat.log. Released retry source and LCS build claims.

2026-12-02 Codex — armed LCS retest still times out at 7475 after Confirm 7173 and loader lookup succeeded. Claim LCS retry/SetFarClip tail in ps2xRuntime/src/lib/game_overrides.cpp. LCS scratch build reserved. Model probe confirmed weapon info, IDs and stream table (pistol type 17/model 274). Use the existing guest-scheduled tail-call pattern for the blocking loader.

Codex armed LCS streaming trace: model 285 starts state 0 flags 4; Confirm sets flags 5 but does not queue the model (state stays 0 with no list links), even though guest loader ran. Extending same claim to dispatch the model requests as real guest calls too.

2026-12-02 Codex — Armed LCS retry verified with real guest streaming in a disposable controlled run. Running only the loader as a guest call still failed: sniper model 285 stayed at state 0 and had no queue links after the host model request. Dispatching both RequestModel and LoadAllRequestedModels as scheduler-visible guest calls moved it from state 0 to queued (2) to resident (1), then native grant restored 7/42 ammo and moved Toni to the saved marker. Repeated with two initially unloaded models (sniper and Tec-9): 7/42 and 19/123 restored on Confirm. The test seeded the mission snapshot and movement gate in a copied save; owner mission and arrest retest pending. Logs /tmp/vcs-turn.LEnxsr/lcs-armed-complete/guest-request-trace.log and guest-request-two-weapons.log. Rebuilt same LCS test runner; released retry/SetFarClip source and LCS scratch build claims. Earlier private runs used the default log folder because PS2X_CONFIG_DIR was ineffective on Linux; the verified runs used a separate XDG_CONFIG_HOME.

2026-12-02 owner validation — LCS armed mission retry works on the rebuilt runner. New Codex investigation: LCS foliage fringe and flat trees near Leone’s mansion. Read-only rendering review, no shared implementation claim. Archived opening-mission frame 48 has visible CPU/GPU foliage differences. Textured alpha-tested draws with depth writes in that frame used AFAIL=KEEP, so the generic GPU AFAIL depth-write limitation does not explain those draws.

Codex foliage investigation reserves the LCS scratch build for target gs_replay only. No shared source edits. Compare the opening-mission capture on the current shared renderer before proposing a change.

2026-12-02 Codex — Leone mansion foliage investigation. Released gs_replay build reservation. Fresh current LCS capture around the opening car (camera orbit) replayed through synchronous CPU and GPU 1x/4x. Trunks align, GPU canopy has more sky holes at both scales. Lower-cutoff diagnostic (AREF 8 to 32) changed mostly car windows and did not explain canopy. Crucial correction to archived-frame result: on the fresh capture, selectively changing TEST AREF=120/AFAIL=FB_ONLY to KEEP affects the tree canopies in both backends, isolating the foliage pass. CPU classifyAlphaTest suppresses depth on a failed FB_ONLY test but GPU shader keeps color with fixed draw depth writes, so faint/transparent foliage can occlude later draws. Evidence under /tmp/lcs-foliage.QcOvXY (tree-crop.png, afail-comparison.png, current-foliage.png). VCS comparison frame lacked equivalent foliage. Both backends receive the same projected tree geometry. The original PS2 tree orientation has not been verified, so intentional fixed planes vs an upstream billboard issue remains open. No renderer source edits.

2026-12-02 Codex — claim ps2xRuntime/src/lib/gs/gpu/gs_gpu_renderer.cpp and ps2xRuntime/include/runtime/gs/gpu/gs_gpu_renderer.h for FB_ONLY alpha-fail depth. Reserve LCS scratch build for replay and runner. Flat-tree asset research is read-only.

2026-12-02 Codex — released both foliage renderer files and the LCS scratch build. GPU FB_ONLY now depth-tests both alpha outcomes and writes depth only on alpha pass, preserving draw order where triangles can overlap. Rebuilt gs_replay and ps2EntryRunner. The 80-present opening trace passed at 1x and 4x; 1x grouped output was byte-identical to the per-triangle implementation. Across four matched 1x views the canopy mean RGB difference versus CPU fell from 26.81 to 3.17 levels. Replay elapsed per present (includes capture output) rose from 11.67 to 23.31 ms at 1x and 76.68 to 104.53 ms at 4x; live FPS impact unmeasured. Fixed LCS runner reached the opening mission and logged the mission flag transition at vsync 2466 on a private run. Archived VCS replay completed 180 presents; VCS live gameplay untested. Original verified SLUS-21423 CHD run in PCSX2 2.8.2 Software 1x showed similarly planar-looking foliage during a playable right-stick orbit at Leone’s mansion. This does not establish every tree asset’s billboard behavior. Geometry unchanged. Evidence: /tmp/lcs-foliage.QcOvXY/foliage-fix.png, fixed-live/run.log, fixed-group1.log, fixed-group4.log, fixed-vcs.log, and reference/final/play-orbit.png.

2026-12-03 Codex — owner confirms improved trees and reports drawn FPS falling from 60 to 30–40 with foliage visible. Claim ps2xRuntime/src/lib/gs/gpu/gs_gpu_renderer.cpp and ps2xRuntime/include/runtime/gs/gpu/gs_gpu_renderer.h for FB_ONLY performance. Reserve stories-lcs scratch build for gs_replay and ps2EntryRunner. Compare candidate against exact output and repeated timings.

2026-12-03 Codex — 4x owner settings and RX 9070 XT confirmed in the latest session. Final narrow source-alpha foliage batching preserves the alpha-fail depth fix and preserves ordered draws for other states. Same-binary RX 9070 XT replay, two alternating runs per mode, 1x 17.39/17.40 to 6.25/6.24 ms per present, 4x 21.70/21.05 to 8.70/9.00. Overlapping foliage can blend differently; color differences were small in matched views. PS2X_GS_ORDERED_ALPHA_FAIL=1 selects the original ordered fix for comparison. Controlled 4x live check pending. Evidence in /tmp/lcs-foliage-perf.

2026-12-03 Codex — released the foliage files and stories-lcs scratch build. Final native runner built and both 4x hidden-window runs on RX 9070 XT exited cleanly at guest vsync 3600 with the LCS 60 FPS patch enabled, separate blank test cards, and the same opening route. After the shared intro samples, drawn FPS with ordered alpha-fail was 36/43/55/60/47 and with batching 60/52/60/60/60. The vsync 3000 screenshots show the Leone mansion sequence. Both archived VCS replays completed 180 presents with identical final VRAM hashes. Owner free-roam retest pending. Logs and matched replay view under /tmp/lcs-foliage-perf (mansion-final, mansion-ordered, foliage-comparison.png).

2026-12-03 Codex — owner confirms 60 drawn FPS with occasional 58 dips and requests a default-off experimental F2 option. Claim ps2xRuntime/src/lib/gs/gpu/gs_gpu_renderer.cpp, ps2xRuntime/include/runtime/gs/gs_frontend.h, ps2xRuntime/src/lib/gs/gs_frontend.cpp, ps2xRuntime/include/runtime/ps2_host_settings.h, ps2xRuntime/src/lib/ps2_host_settings.cpp, and ps2xRuntime/src/lib/ps2_debug_panel.cpp. Reserve stories-lcs scratch for replay and runner.

2026-12-03 Codex — released shared settings/renderer files and stories-lcs build. F2 > Display now has Fix tree transparency (experimental), off by default, with a performance warning. It applies immediately and saves fix_tree_transparency. Private native F2 test confirmed unchecked with no key, saving both 1 and 0, and restored checked after relaunch. The 80-present replay matched the pre-fix final VRAM hash with the option off and the prior optimized fix hash with it on (renderer gate exercised under GDB). Evidence in /tmp/lcs-foliage-option.

2026-12-03 Codex — claim VCS autosave only in ps2xRuntime/src/lib/game_overrides.cpp and Saving copy in ps2xRuntime/src/lib/ps2_debug_panel.cpp. Reserve gps-vcs-src scratch build. SLUS-21590 SHA-256 3b43be57d60a29df35e41504d67bbf728d5ce2fc5aab6bbf928cbbc5963fe547; REA identified ELF, R5900 verification via local disassembly. Native menu 0x1081C8/0x1081DC prepares and saves using 0x276BF0/0x2778A8, storage 0x510480 and flag 0x48A664. Save serialization advances 360 minutes via 0x24D5B8 at 0x3ADF70. Previously verified gameplay fixes and foliage toggle committed locally as 549edb0 and 0c95afa.

2026-12-03 Codex — copied-card draft wrote 98304 bytes at 14:20 and kept the manual slot byte-identical in slot 2. Door trace (stock runtime) verified current area 0x489F7C changes 2 to 0 at the Viceport exit, with the same player ped throughout. Native serializer reads that field at 0x3ACA14. Final candidate queues from the native mission-passed opcode 0x184D18, requires the exterior area and 30 vsyncs of continuous control, and names the file through the native save-name hook. Isolated slot fixture passed full-card refusal, occupied next slot, duplicate slot protection, and recovery of a truncated autosave. Final VCS scratch build and isolated save/reload checks in progress.

2026-12-03 Codex — final exterior gate test wrote 1 Autosave at guest vsync 2459 after area 2 to 0, with 98304 bytes and 14:27 in the native save header. Slot 2 and its backup exactly matched the original manual slot. VCS reloaded all 98304 bytes and JER_A03, initially at 14:27. A stock startup cutscene then set the clock to 06:30. Extended the same game_overrides.cpp claim to the autosave-header load hook and native clock restore after player control returns; clock rebuild and cutscene control run are pending. Evidence /tmp/vcs-autosave-check.

2026-12-03 Codex — startup clock reset was a symptom of the Fort Baxter introduction running on reload. Controlled renamed stock save loaded Viceport normally, and changing the exterior save header area alone did not help. Adding only ScriptSpace +0x10 = 1 to the disposable exterior file and recomputing its known byte-sum checksum yielded area 0, JER_A03, a settled Viceport spawn and 14:28 then 14:39 after saving at 14:27. Superseded the delayed clock workaround. The final implementation sets and restores this flag around the scheduler-visible native save, keeping the normal load path. Native generation/reload rerun pending; artifacts /tmp/vcs-autosave-check/resume-bit and resume-controls.png.

2026-12-03 Codex — VCS autosave complete in the shared source. Final scratch build passed. Private trigger queued while Vic was inside, waited until the door exit, then native save wrote 98304 bytes at 14:27 (vsync 2477), with valid checksum, exterior area 0 and resume flag 1. The live flag returned to 0. The separately booted runner read all 98304 bytes from 1 Autosave and returned to Viceport with JER_A03 at 14:28 and 14:33, both in area 0. Slot 2, its backup and the original manual save were byte-identical. Repeat-write fixture retained the previous autosave. A real mission-completion playthrough remains an owner retest; native save and reload used the isolated scripted trigger. Released VCS source and build claims. Evidence /tmp/vcs-autosave-check/resume-save and resume-native-reload.
