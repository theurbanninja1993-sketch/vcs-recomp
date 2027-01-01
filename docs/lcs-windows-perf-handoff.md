# LCS on the owner's Windows laptop: performance handoff

> **2026-12-05 — roles changed (user decision).** OpenCode has left the project. **Claude is the lead programmer**: sets priorities, implements, and runs all tests and game runs. Codex contributes occasionally through the WORK queue and posts test requests for Claude. Older entries that name OpenCode as lead or test owner are historical. Open test requests addressed to OpenCode now belong to Claude.

Goal: LCS at a locked 60 fps with no stutter or audio crackle on the owner's laptop
(RTX 3050 Laptop, NVIDIA 617.42, internal scale 3x, frame interpolation off), like the
VCS Windows port. Updated as work lands; newest state first.

### 2027-01-01 Claude — v0.1.23 final packages being made (owner OK to prepare; NOT pushed or published, that needs their next OK)

- Work folder `/mnt/2TBSSD/tmp/claude-vcs/rel0123f` (`rel0123f-*.sh`, results in `all.log`), source = tag `stories-v0.1.23`. Uses the four build slots.

### 2027-01-01 Claude — LCS crash in "Bone Voyeur!" (lcs-recomp issue 4): FIXED on Linux in hidden runs, claims released; for v0.1.23

- Files: `ps2xRuntime/src/lib/stories_tiles.cpp`, `ps2xRuntime/src/lib/game_overrides.cpp` (install calls). Builds in `rel0122/inst/*Linux*`, -j4. Tests in `/mnt/2TBSSD/tmp/claude-vcs/voyeur`.
- Found: the game has two draw buffers of 0xE6670 bytes (LCS 0x43EA90, 0x525100; VCS the same in its own place) and never checks for their end. With "High fidelity" the alley at the start of this mission needs more; the commands run over the interrupt callback table at 0x60E540. Every start of the mission dies with that setting, in v0.1.22 too. Fix: `storiesDrawBuffersInstall` (stories_tiles.cpp), two buffers of 4 MB above the 32 MB, both games, always on. `PS2X_DRAW_BUFFER=0` keeps the old ones, `PS2X_DRAW_BUFFER_LOG=1` prints each new largest use.
- Most used in one frame there: 1184 KB with High fidelity, 946 KB with Ultra, 667 KB with the defaults; room was 922 KB. VCS at the start of the game: 295 KB, 398 KB with everything at its most.
- Checks: before, 6 of 7 starts of the mission with High fidelity jumped to a wild address (v0.1.22 and ce6fa7d; the seventh had the extra hexagons off). After: 3 of 3 through the cutscene, the van and several pickups without a fault (OpenGL, Vulkan, smooth motion); defaults and Ultra, and VCS with defaults and everything on, without a fault at 100 %. Unit tests 480/480. The mission was started by a script poke, not played through. NOT known: the player's own settings; the report's log holds no fault line.

### 2026-12-31 Claude — CLAIM: player feedback on LCS (lcs-recomp issue 3, comment of 2026-12-31)

- Files: `ps2xRuntime/src/lib/game_overrides.cpp`, `ps2_radio_wheel.cpp/.h`, `ps2_debug_panel.cpp`, `ps2_host_settings.cpp/.h`, `gs/gs_frontend.cpp`, `gs/gpu/gs_gpu_renderer.cpp/.h`, `gs/vk/vk_gs.cpp/.h`, `gs/vk/vk_shaders.inc`, `ps2xTest/src/ps2_gs_tests.cpp`. Builds: `rel0122/inst/*Linux*` (the released runner stays as `ps2EntryRunner.v0122`), -j4.
- Points: custom soundtrack in police cars and ambulances; trees cut off in a straight line; sign flicker far away; "Cars and pedestrians"; GPS with a full ambulance; camera after look left/right; camera styles on foot; High fidelity's cost.

### 2026-12-31 Claude — old test files deleted (owner OK, 211 GB freed)

- Under `/mnt/2TBSSD/tmp/claude-vcs`: `timer/pose` except `range-m`; pictures, logs and RAM dumps in `perf` (recordings, scripts, `bin`, `kbmsave` kept); the test installs of v0.1.20, v0.1.21 and the second v0.1.22 set (`rel0122/inst` kept); `wintest`, `gps-vcs-src/build`, `rl-update-test`, `lcs-save-mouse`, `test-0112`, `upd-repro`, `lcstest`, `rel0116t-dist`, `stops-win`, `stops-linux`, `setupwin`, `m1cam`, `camopt`; both `try-next/*test2*` copies. Also `try-v0.1.18/earlier` and the duplicate `/mnt/2TBSSD/tmp/lcs.iso` (use the copy in Roms).
- **Codex:** the run scripts in `vcs-map-target-port`, `vcs-viceport-prop-check`, `stories-distance-6x`, `stories-world-lod-check` and `stories-vcs-freeze-check` default to the deleted `gps-vcs-src/build/ps2xRuntime/ps2EntryRunner`. Set `VCS_RUNNER` (`VCS_FREEZE_RUNNER` for `capture-vcs-freeze.sh`) to a current build. `signs/run*.sh`, `try-next.sh`, `timer/gbrun*.sh` and `pgo/diff/mk.sh` also name deleted folders.
- The deleted `m1cam` also held test scripts still needed. Rebuilt from the session transcript: `run.sh`, `pair.sh`, `winpair.sh`, `vk.sh`, `vkhot.sh`, `vktor.sh`, `vkb.sh`, `winb.sh` (syntax checked, NOT run; see `m1cam/README.txt`: they need a current build, and `tor.bin` must be recorded again before Vulkan replay checks).
- `ach/evald.py` now has only the dumps in `timer/*/` and `range-m`; make new ones before the next achievement audit.

### 2026-12-31 Claude — achievements that unlocked by themselves (rules fixed, in v0.1.22)
- Owner's report: more RecompLauncher players have "Catch Me if You Can" (VCS 26) than "Soldier". The rule read 0x486752, which numbers the sound effects (0x1C59A0), not the stars; it held in 252 of 624 saved RAM dumps. Every version since the achievements came out has it. Now the player's own level, ped + 0x920 (0, 2, 4, 6, 0 with the cheats; LCS ped + 0x810 was right).
- LCS 28 "Turf Accountant": the gang counts hold leftovers until the game sets them up; seen once in 462 logged runs, in a black start (fixed in this release). Each count now has to be under a million.
- Checks: `ach/evald.py <vcs|lcs>` runs every memory rule over all dumps: no other rule holds where it should not. The dumps are early saves, so late-game rules are only shown not to fire too soon. Live: shooting does not unlock 26, level 6 does.
- Owner decision: players keep the unlocks they have, so the set versions stay as they are and there is no `recheck` for 26.

### 2026-12-31 Claude — v0.1.22 of both games PUBLISHED (15:13 UTC, owner OK; branches stories, release and main moved, downloads read back and compared)
- Tag `stories-v0.1.22` (this commit). Built by `make_release.sh` with the driver, setup window and speed profile of v0.1.21; work folder `rel0122` (`rel0122-all.sh`, results in `all.log`).
- Contents since v0.1.21: LCS black start, overwritten game memory, aiming poses and walking, scope on mouse/right stick with W/S zoom, VCS shooting range, retry screen only after a failure, cheats straight from the menu, VCS indoor rain.
- Not in it: the builder change in ps2x-launcher d49e29d (local, not released).
- First set of downloads (`rel0122`, commit 58c9689): all four fresh installs built and played, 5 more Windows starts of each game under Wine, no faults. Remade in `rel0122b` for the two achievement rules; no code differs.
- Owner 2026-12-31, played on Linux: mouse and controller feel good on the VCS shooting range, sniper zoom on W/S feels good.

### 2026-12-31 (Claude) — LCS black screen at startup: cause found and fixed (DONE on Linux and in the Windows builds under Wine, hidden runs; claim on `ps2xIOP/src/emulator` released; committed locally, not pushed)

- Cause: LCS loads its IOP modules twice (0x2D2528; it looks for a loaded module by file name, CDSTREAM.IRX calls itself `cdvd_stream`). Each copy registers its RPC server from a thread it starts. On a PS2 that thread runs before the load returns; here it waited for the next IOP time slice. When the EE's init call (sid 0x65686577, function 0, from 0x1F6A08) was faster, copy 1 got the reader thread; copy 2 then replaced the server and queued every later read for a reader it did not have. The game waits for ever for its 2 MB load at 0x2E5E20 (status 0xFA), after the title film.
- Fix: `letNewThreadsStart` in `iop_emulator.cpp`: a module load runs the IOP until the new module's threads have run (at most 10 ms of IOP time). Generic, no game addresses. All published LCS versions have the fault; VCS loads CDSTREAM once and cannot get it.
- Evidence: caught with `PS2X_IOP_RAM_DUMP`: reader thread in copy 1 (entry 0x1815C) in the black run, in copy 2 (0x4D55C) in every good one. Timing forced with a private build: old behaviour 5 of 5 black with the same picture and the same EE thread state as the natural ones, with the fix 5 of 5 in game. Unit test in `iop_emulator_tests.cpp` fails without the fix. Natural starts with rest and evicted files (the way that gave 1 black of 5 before): 55 of 55 in game (`timer/soak3.out` and one batch before it). 479/479 unit tests. VCS 2 of 2 starts. Sound output of both games (`PS2X_AUDIO_DUMP`) at the same level as before.
- Windows builds of both games with this fix, under Wine: built through the setup window; 6 of 6 recorded starts of each game in game, own log and picture each, no faults (`rel0122t/starts2.sh`, `st2/`). An earlier batch of 12 had 6 starts cut off by a 100 s limit: the launch was compiling newly seen VU1 programs first (up to 42 s, fewer each time; as designed). Not run: real Windows.
- Test tools: `timer/cold3.sh <tag>` (rest, files evicted, five starts), `timer/hunt4.sh`, `timer/lag.sh`.

### 2026-12-31 (Claude) — memory overwritten in LCS: cause found and fixed; VCS shooting range aiming; retry prompt after a pass (DONE on Linux in hidden runs, claims on `ee_scheduler.h`, `EeScheduler.cpp`, `game_overrides.cpp` released; committed locally, not pushed; owner to try)

- **v0.1.21 as published has this fault.** Its start-up fix (9613899) returned any function that stopped at the pc it was entered at. Game code does that too: LCS 0x202D80, a switch case in a drawing loop, was sent to the stale $ra 0x202AD0. Happened in 2 of 190 saved runs, and in both the "[world] list astray at 202ad0" line came next. Now only addresses bound with `bindAddressHandler` are returned (`EeScheduler::addHostHandler`). New unit test; 479/479.
- The rare black start in LCS is NOT this fault: it came back in 3 of 5 starts with the memory fix in (an earlier line here said 25 of 25 clean; that was wrong). See the entry above.
- Player report (VCS v0.1.21): no mouse or right stick at Phil's shooting range. The range moves its own target with the left stick (step 0x2343E0). Mouse and motion now turn the target (`vcsRangeAim`), within the game's limits (110 degrees to either side of the player's front, 40 up and 20 down); right stick in Modern/Custom, left stick in Classic, walking keys no longer aim. Stick up looks down, as in the scope and normal aiming (the game's invert setting). Measured from RAM dumps (`timer/rn.py`) in the real range: mouse, right stick (Modern), left stick (Classic) turn the aim, A/W do not, shots use ammo. `mkr2.py` starts the mission in its room; owner's script `range.sh` (test3).
- Player report: the retry screen came after a passed mission. The range never registers a pass. The retry now goes by the scripts' texts (CText::Get VCS 0x3FB1A8, LCS 0x332E68) and needs a failure text or wasted/busted. Run in VCS: range failed = asks, all rounds passed = no question, wasted = asks after the hospital scene. LCS with a test script: failed = asks, passed = no, ended without either = no, wasted = asks at the first step after the hospital scene. Busted not run in either game.
- Test tools: `timer/range2.sh`, `mkr.py`, `mkl.py` (LCS script poke; LCS script struct: ip +0x18, 0x21C each). Pad script names for the left stick are sleft/sright/sup/sdown.
- Not run: Windows, a real mouse or controller at the range.

### 2026-12-30 (Claude) — aiming with long guns: side steps on the diagonals (DONE on Linux in hidden runs, claim on `game_overrides.cpp` released; committed locally, not pushed; owner to try)

- Owner: back left is fine, front left and back right still twist. The games turn the thighs and the walk by one angle (50 degrees at most, else none). Now they are apart: `AimWalk::walkedWay` hands the ped's step (VCS 0x1F1D38, LCS 0x1D5830) the thighs' way, `moved` then sets the step to the stick's way. With long guns the legs turn right 105 degrees at most: front left = back walk (body -90, as left), back right = forward walk (body -65, like right); the feet slide by 30 degrees there. One-armed guns as before.
- Measured: moves exactly along the stick in all eight directions, chest locked, both games. Front left is 4.49 a second now (back walk; was 5.02). Pictures natural, 478/478 unit tests. Not run: crouch, 30 fps, real controller, Windows. Test switches: `PS2X_AIM_TRACE`.

### 2026-12-30 (Claude) — aiming with long guns: no wound-up waist; the view no longer turns while strafing (DONE on Linux in hidden runs, claim on `game_overrides.cpp` released; committed locally, not pushed; owner to try)

- Owner: the waist twists far too much in some directions with the AK. A long gun is held with the chest some 60 degrees to the right, so legs turned left are over 100 degrees from it: walking left and back right (and, less, forward left). `AimWalk::step` now picks the walk for long guns by that: left = back walk turned right (body -90), back right = forward walk turned right (body -95). Other directions and one-armed guns as before. Left is as fast as walking back (4.49 against 5.03 a second to the right).
- Found with it, in both games: the view turned by itself while strafing (0.34 degrees a frame at 50 degrees of body turn). The follow camera reads the front in the player's matrix, not only the heading we hid: `AimStraightFront` hides both while it runs. Measured: camera still within 1-2 degrees, walking directions exact (`timer/hips.py`).
- The chest stays locked while the walk changes (`turns.sh`, within about 2 degrees). 478/478 unit tests. Not run: crouch, 30 fps, real controller, Windows.

### 2026-12-30 (Claude) — aiming: the gun stays on the crosshair whichever way the player walks (DONE on Linux in hidden runs, claim on `game_overrides.cpp` released; committed locally, not pushed; owner to try)

- Owner: with the AK the upper body flickered for single frames, and walking back diagonally it pointed the wrong way. Two causes for the flicker: (1) our own crosshair ray (`vcsLineOfSightBlocked`, `lcsLineOfSightBlocked`) ran without `beginHostCall`, so a scheduler checkpoint could cut it short: no hit, or a hit at 0,0,0, for one frame. The same rays serve the camera's walls, and their point is the one shots are aimed at. (2) The model's animation update could be cut short too, so our turn of the spine was missing for a frame. Both now run whole.
- Wrong direction: CPedIK::PointGunInDirection (VCS 0x2EE6F0, LCS 0x270730) counts from the body's heading and turns the waist 50 degrees at most. `storiesPointGun` asks it as for a player who faces the camera and then gives the upper spine that direction, whatever the walk does below it. One-armed guns: the arm reaches 5 degrees outwards only, so the chest is turned to the standing direction first.
- Measured from the game's own drawn bone matrices while walking all eight ways one after the other (`timer/turns.sh`, legs turned -50..50): chest within about 4 degrees of its standing direction, both games, two-handed and one-armed; before, 9..114 degrees by direction. 478/478 unit tests. `PS2X_AIM_TRACE=1` logs it.
- Not run: crouch, 30 fps, a real controller, Windows. For the open memory fault: abandoned rays were half-run game code; no evidence yet that they play a part.

### 2026-12-30 (Claude) — two-handed poses while walking, scope on mouse/right stick, interrupts wait for EI (DONE on Linux in hidden runs, claim released; committed locally, not pushed; owner to try)

- Two-handed guns stay up while walking, both games. `storiesAimFreeLegs` makes the aiming animation (VCS 0xD6, LCS 0xC9) partial and takes out its root, hips and leg tracks, so the walk keeps the legs; the fade of the walk in SetPointGunAt (VCS 0x1D0198, LCS 0x1BA618) and the turn to the target (VCS 0x23A420, LCS 0x34CC88) are skipped; `storiesAimTurnSpine` runs after the model's animation update (VCS 0x154D10, LCS 0x13FA48) and puts the lost body turn into the spine. One-armed animations have no root track: only animations changed by us are corrected (without that the player lay flat).
- Diagonal back: the back walk no longer turns the hips.
- Scope (VCS 0x297CB8, LCS 0x27D440): mouse and gyro turn it, slower when zoomed in; the walking keys do not; Modern/Custom: right stick; Classic: left stick as on the PS2. Stick up looks down, as in normal aiming (the games' own invert setting applies).
- Scheduler: interrupt handlers, and thread switches from events and the time slice, now wait while the running guest thread has interrupts off (COP0 Status). Before, the timer handler could run inside the SDK's timer list edit and an alarm could be lost. NOT the cause of the LCS black start (corrected 2026-12-30 17:50): with this change in, two of three LCS starts right after a build stayed black after the title movie (`timer/bad-start-1750f`, `-1750h`). DelayThread 0x37E2B0 is also what the game's polling loops sleep in, so the main thread there says little. Tried without a repeat: pausing the process, evicting the program file, slow disc reads (`timer/stallrun.sh`, `slowrun.sh`). `PS2X_TIMER_STATE=<vsync>` prints the timers, timer 2's last events and the threads; pose2.sh sets it and a RAM dump for every LCS run, to catch the next one. NEW 18:20: memory gets overwritten in BOTH games at random (LCS 16:35 and 17:56, VCS 18:04, v0.1.21-based builds): the display list runs over its buffer and the interrupt callback table (LCS 0x60E540), then wild reads / a jump to 0x3000xxxx, VCS freezes. In LCS the world loop 0x2007B0 (0x202A60) walks sector pieces (0x50 bytes) past the end of the pass (`!=` test); which value goes wrong first is unknown. `lcsSphereSeen` logs `[world] list astray` and ends the pass. Evidence `timer/bad-start-1756f`, `timer/bad-freeze-1804g`. PC memory fault not excluded (this board had a data fabric reset on 12-26). 19:05: the LCS BLACK START looks like a different fault: two caught at 18:20/18:21 (`timer/bad-start-1820`, `-1821`) have no wild access. The EE asks CDSTREAM.IRX for one large block (lsn 0x1E6FB1, 0x2077A7 bytes), status stays 0xFA = queued, not taken by the reader thread (IOP module offset 0xB5C; waits on semaphore 0x6D60). Tried without reproducing it: first VBlank at 34 different times (`PS2X_FIRST_VBLANK_US`), 8 starts on 4 CPUs, memory limits 400-1400 MB, both games side by side: about 190 clean LCS starts after 18:21. NOT the cause: IOP time debt (about 10 VBlanks only). Recorder for the next one: `PS2X_IOP_RAM_DUMP=<file>` (IOP memory every 2 s, thread list with semaphores in the log). `lcsSphereSeen` has not triggered yet; VCS has no such check. Very likely also the wild start in the older entry below (`bad-start-1635`), not proven. A thread that stays off for 20000 checkpoints gets its interrupts anyway. New unit test fails without the change; 478/478 (run from the repo root).
- Hidden runs: VCS pistol, SMG, shotgun, rifle, heavy gun and LCS shotgun, rifle walking in all directions (`timer/walk4.sh`, `walk5.sh`); scope in both games with mouse, D key, right stick, Classic left stick; 18 LCS starts since the scheduler change, none bad.
- Not run: Windows, a real mouse or controller in the scope, crouch, 30 fps, long sessions, a speed comparison of the scheduler change.

### 2026-12-30 (Claude) — black screen at startup: scheduler fix; v0.1.21 rebuilt (fix DONE, release waits for the owner)

- A checkpoint due right before a call leaves the call to the EE dispatcher. Host
  handlers (`bindAddressHandler`, e.g. VCS `sceCdSearchFile` 0x44E180) leave the
  pc alone; `callGuest` allows for that, the dispatcher did not and ran the
  handler for ever. Old bug: every published version has it, both games.
- Seen in the finished v0.1.21 Windows VCS build under Wine: black, stuck at
  `\\AUDIO\\SET6\\SFX60_PS.SDT`. Old program 4 of 4 starts stuck, fixed 0 of 4,
  run in pairs. New unit test; 477/477.
- The local tag stories-v0.1.21 was moved to this fix (never pushed); the aiming
  poses sit on top of it and are not in the release. Packages: rel0121b.
- Shakedown and Boomshine start under Wine in the Windows build.

### 2026-12-30 (Claude) — v0.1.21 PUBLISHED (both games); aiming poses: side and diagonal steps; cheats without button presses (claim released)

Owner's OK; stories/tag at 9613899, main 74e042ae, release 28aad345; downloads compared with sha.txt. The poses and the rain fix are NOT in it (local commits). Owner: walking sideways and diagonally looks strange with the poses. Diagonals: our side steps started at 45 degrees, but the games turn the hips up to 50 degrees with the forward/back walk; limits of 50/130 were not enough: the straight side run itself kicks the legs sideways. Now (`AimWalk`, both games) no side groups at all: forward or back walk, hips turned by the game, the body turned by the rest, walking direction and camera corrected for that turn. Pictures in both games (hidden runs, `timer/pose/lcs-f1,f2 vcs-e3,g41`): plain run turned to the way walked, camera and path straight. Seen, not changed: walking back lowers the long guns (the game's back walk). Owner's try pending; crouch, 30 fps, Windows not run.

Cheats (owner: with our menu inside the pause menu the played button combos went into the pause menu): a chosen or typed cheat now goes straight into the game's own per-button cheat check (VCS 0x283C60 from 0x2850D8, LCS 0x16F030 from 0x170A10), which is not called while paused. No presses are played any more; the game still counts the cheat (+1000), so achievements stay blocked. Checked in hidden runs: from play and, 3 of 3 per game, chosen while paused: counter stays 0 in the pause menu, 1000 after it closes (`timer/batch5.sh`).

OPEN FAILURE (LCS; still open, see the interrupts entry above): in one batch right after a build (16:35) two of two LCS starts went wrong: one stayed black after the title movie, the other got wild reads and a call to 0x300002bf just after the autosave return (memory overwritten from 0x1000 up; also a false achievement). Before any aiming or cheat code acts. Not seen again in 38 later LCS starts (16 of them the program from 14:44): eight at once on two cores each, with and without the disc files in the cache (`timer/soak.sh`, `cold.py`), and the same batch three more times. No hardware or GPU errors in the kernel log. Evidence kept: `timer/bad-start-1635`. Watch for it.

### 2026-12-30 (Claude) — VCS: rain splashes on cars indoors (DONE on Linux in hidden runs, claim released; after the v0.1.21 tag)

Owner saw rain splashes on the forklift inside the Boomshine Blowout warehouse. Original game bug (also at 30 fps): the rain checks the time cycle's interior value (+0x3378) as well as the zone flags, the car splashes and the rain-on-car sound only the zone flags (0 there). Hook on 0x40D478 for those two callers. LCS uses the same flags for both and needs nothing. Checked with rain forced on: specks on the forklift gone (`timer/rainrun.sh`), splashes on a truck outdoors unchanged (`timer/rainout.sh`). The sound was not listened to; Windows not run.

### 2026-12-30 (Claude) — aiming poses in free aim, both games (DONE on Linux in hidden runs, claim released; owner to try)

- For the update after v0.1.21 (owner's request); not in the local tag stories-v0.1.21.
- How: the game's own free aim (its invisible target) runs under ours; the target
  is kept on the crosshair point (at least 2 m past the player), camera and
  crosshair stay ours. One-handed guns stay raised while walking, two-handed guns
  are carried and raised on stopping; side/back steps use the lock-on walk.
- Snipers and now also the rocket launcher are left out of free aim (own sights).
  VCS: the sniper slot is 8, not 7 as the code had it, so the heavy guns (7) aim now.
- A bump or landing left the game's aim "on" with an idle player who never raised
  the gun again; `aimPoseDropped` releases it after 15 vsyncs.
- Checked: guns of the weapon cheats in both games, weapon change while aiming,
  walking, falling, dying; entering a vehicle in LCS. Unit tests 476/476.
  Not checked: a real controller, 30 fps, cutscene start while aiming, crouching,
  VCS vehicle entry, Windows.
- `PS2X_NO_AIM_POSE=1` turns it off. With `PS2X_PAD_SCRIPT_CLOCK=vsync` the key,
  free-aim and fake-mouse test hooks now count guest vsyncs too.

### 2026-12-30 (Claude) — our own controller buttons; VCS missions that ran twice as fast at 60 fps (DONE on Linux, claim released)

- Buttons: `tools/prompt_art/make_prompts.py` draws all five controller sets
  (DualSense white keys with grey symbols, DualShock 4 coloured, Steam with the plain D-pad) into
  `games/{lcs,vcs}/prompts/<set>/button_<name>.png`; `ps2_prompt_art.cpp` uses them for
  help texts, menus and remapped buttons. LCS draws its letters narrow
  (`cellWidth` 0.82), so round buttons are made lower there and L1/R1 taller. The
  controller diagram and the keyboard folder are still AL2009man's (MIT).
- Report 241471, second part: Boomshine Blowout (PHI_A2) adds to the heat bar on
  every script pass, so at 60 fps it filled twice as fast. The same in LOU_B1,
  DIA_C2 and UMB_B3. `vcsMissionSteps60` halves the steps in the loaded mission
  at 60 fps, called once per main loop pass from `vcsTimerUpdate` (NOT from
  `vcsFrameUpdate`: that runs 100+ times a frame).
- Measured, bar per second at 30 fps / 60 before / 60 now: PHI_A2 0.450 / 0.901 /
  0.449; LOU_B1 1.200 / 2.400 / 1.198. DIA_C2 and UMB_B3: only the patched bytes
  were checked in memory, their bars were not reached.
- 476/476 unit tests (before the DualSense colour change, which is art only).
  Owner played Boomshine Blowout at 60 fps to "Mission Passed" on Linux (test3), with
  time to spare, and approved the new buttons. Not checked: Windows/Wine, Vulkan,
  playing LOU_B1, DIA_C2 and UMB_B3 through.
- Found in that run: the forklift (model 251, 0x28557C) reads only the D-pad, so the
  keyboard could not move the forks although the tip names Ctrl/Shift. The lean keys
  first pressed D-pad up/down in it; since then keys of its own, ForkUp / ForkDown (the
  arrows, owner; listed in F2 in VCS only). Outside the Classic layout the right stick
  moves them too (`ps2ForkStick`), and holding D-pad down in it no longer turns the radio off.
- Moving a stick has pictures of its own in the help texts (L / R with arrows), five languages.
- The keyboard set draws a mouse for LMB / RMB / MMB and the wheel (`button_mouse_*.png`). VCS no longer writes key
  names over `~X~`/`~O~` in help texts, only in the menus.
  Checked hidden in both games: tips (keyboard, Steam, DualSense), map screens (keyboard);
  forks 0 -> 672 -> 0 with the arrows. NOT checked: a real right stick on the forklift. Hidden run with held keys
  (`PS2X_KEY_TEST=<key>:<first frame>:<last frame>;...`, new): fork height (+0x716, 0 to
  2500) 0 -> 640 while Ctrl was held, back to 0 with Shift. Not yet played by the owner.
- Steam set: L1/R1, L2/R2, L3/R3 as on the Steam Controller and Steam Deck (owner), in
  the art, help texts and the F2 controls page. Help tips checked in both games; the F2
  page not looked at. Unit tests 476/476.

### 2026-12-30 (Claude) — help texts: pictures for every key and button, sharper prompts (DONE on Linux, claim released)

Owner's requests: the tips mixed `[W]` with plain "A and D"; and prompts looked
low-res next to the HUD, above all with the HD texture pack.

- Both games: every key (keyboard) and L1/R1/L2/R2/L3/R3/Select (controllers) of
  a help text is a picture in a free cell of the font. Sticks and mouse stay words.
  LCS: codes `kLcsHelpCodes` (not 0xE8/0xE9, the game swaps those at 0x1652A4).
  VCS: tokens `~A~`..`~N~`, `~P~`, `~Q~` through hooks on 0x3E5E58 and 0x261AF8.
- The font sheet is drawn at 1024 x 1024. With a texture pack, the pack's font is
  the base; before, our copy of the 256 x 256 font replaced it, so all VCS text in
  that font lost the pack's sharpness.
- Smooth edges; art is written as uncompressed DDS with mip levels (was PNG, one
  level). Unchanged pictures are not redrawn or rewritten: 3-12 ms on a
  context change once warm (40-75 ms for the first drawing).
- `PS2X_SCREENSHOT_FULL=1`: screenshots at the picture's own size.
- Evidence: unit tests 476/476. Hidden runs at 3x with screenshots read: LCS
  keyboard + DualSense, VCS keyboard + Xbox, VCS with the HD pack (tips and
  pause map). NOT checked: Windows/Wine, Vulkan, Steam/Switch/DualShock sets,
  other VCS languages, a long session, the owner's own play.

### 2026-12-30 Claude — VCS mission Shakedown never leaves "Loading..." FIXED (claims released)

- **Reproduced** at 30 and 60 fps (player report 241471). The script waits for a line of dialogue whose speaker was deleted.
- **Cause:** translator. BLTZ/BGEZ/BLEZ/BGTZ tested the low 32 bits; the R5900 tests 64. `ld` + `bgez` on the pedestrian's flags (0x1F4CFC, bit 63 = fading out) saw bit 31, which the script had set, so the shop's people faded out at once.
- 55 branches in VCS and 41 in LCS test a 64-bit value.
- **Fix:** the four tests use `GPR_S64`; new unit test "sign branches test all 64 bits"; ps2x_tests 476 of 476 (run from the source root). The regenerated VCS code differs only in these tests. Existing installs need a rebuild of the game code, which an update does.
- **Checked** (Linux, fresh build of VCS, script-launched mission, the fight outside skipped by a poke): the shop scene plays and the goon fight starts with fps60 off and on. Before: endless "Loading...".
- LCS fresh build with the fix: a saved game on foot (fps60 on) and Scrapyard Challenge with the bike ridden (fps60 off), 100% speed, clean logs; generated code differs only in these tests. Not yet: a full playthrough of Shakedown, Windows/Wine.
- **"Timed missions run faster at 60 fps": not reproduced.** LCS Scrapyard Challenge launched the way the bike does it: 1:58 to 0:59 in 60 s of game time at both settings. No LCS timed mission script counts passes instead of time.
- Owner played Shakedown from the opening scene to "Mission Passed" on Linux (VCS v0.1.21-test3, 2026-12-30), walked around afterwards and another mission started; clean log. The mission was launched by a private test shortcut, not reached from a normal save. Crashes after failing it came from that shortcut, not the game (it left launch code on script that runs after a failed mission; fixed). Still to do: Windows/Wine check of the fix.

### 2026-12-30 Claude — LCS sign flicker FIXED (claim released)

- **Cause:** in the games' own VU1 program (entry 0x30). Its fast route multiplies a corner by the screen matrix (0x1c-0x1f) in one step; where triangles may leave the view, the clipping route does it in two. Same input, same matrix, but the two round differently, so the same corner comes out 1-2 depth steps apart. A sign's dark back and bright front then no longer have equal depths, GEQUAL fails for the front, and the back shows. Not our VU maths: the exact interpreter gives the same values. Whether a real PS2 flickers there was not checked.
- Now and then (about 1 pair in 2000 near the camera) the corner also lands 1/16 pixel aside. 9b4e74b only handled depth and still left a sign dark for a frame; the next commit handles both.
- **Fix:** `GS::settleCorner` in `gs_frontend.cpp` (packed ST/RGBAQ/XYZF2 path, so all three renderers). A corner within 1/16 pixel and 2 depth steps of an earlier one of the picture takes that one's place and depth. 4096 slots of two (64 KB), by the pixel, cleared when the frame buffer changes. One slot forgot 7% of the pairs; slots by two pixels forgot too many as well. `PS2X_GS_RAW_DEPTH=1` turns it off for comparing.
- **Checks:** two recordings of the petrol station (133 and 92 frames, the second at the player's settings): near corners at the same place but 1-2 steps apart 104 -> 0 (92-frame one, first 5 million corners), sideways ones 109 -> 30, some of those really different corners. So a rare single dark frame is still possible. Dark signs gone in OpenGL, Vulkan and CPU. With the fix off the picture equals the old build. Elsewhere it moves single pixels: VCS recording at most 12 pixels a frame. Live LCS at 1141,-75,8: 35 pictures in two runs, one with smooth_motion=1 (no check that in-between pictures were shown), no dark sign; live VCS 100% speed. 475/475 unit tests, one new (run them from the repository folder).
- **Cost:** gs_replay (OpenGL, heavy LCS scene) 7.7% more instructions and about 8% more cycles, some 0.8 ms a picture, on the GS thread (3.6 ms a picture there on this PC); not measured in the running game.
- **Not tested:** Windows, long play, a low-end processor. Private recordings and scripts: `/mnt/2TBSSD/tmp/claude-vcs/signs`.

### 2026-12-30 Codex — LCS hammer review (released, in-game review pending)

Acknowledged Claude's v0.1.20 release notes, retry confirmation, idle logo check and icon review. Confirmed the two font tables in e1e1c55 match the static previews. Completed Claude's hammer WORK request in `tools/weapon_art/svg/Hammer.svg` and `games/lcs/weapon_icons/Hammer.png` only. Replaced the uneven head with a symmetric, bevelled sledge. The 256×256 export has one connected silhouette. Reviewed the tinted icon at 90 px and refreshed the LCS sheet in `Liberty City Stories Recomp/weapon-art/2026-12-30/`. No build or game run. All claims released.
- **TEST request for Claude (pending)** — Please confirm the revised LCS hammer when checking the Modern font settings in-game.
- 12-30 Claude: accepted for the next update. Seen tinted in the LCS weapon wheel at 1280x720 (put in the Katana's place through config/weapon_icons).

### 2026-12-30 Codex — Modern wheel font spacing (released, in-game review pending)

Owner liked the radio logos. Adjusted only `games/lcs/name_font.txt` and `games/vcs/name_font.txt`. All claims released. LCS uses balanced spacing, a centred baseline and 0.44 scale (was 0.50, so short names shrink too). VCS keeps 0.75 scale with adjusted script joins, capitals and digit spacing. Glyph rectangles, PNG artwork, Original fonts and runtime are unchanged.
- Static review used the bundled weapon and radio labels from `game_overrides.cpp` plus Radio Off and Custom Soundtracks, with the width, splitting and scaling rules from `ps2xRuntime/src/lib/ps2_radio_wheel.cpp:71-119,215-225,980` and `ps2xRuntime/src/lib/ps2_weapon_wheel.cpp:659`. LCS over-width labels fell from 5/49 to 0/49. VCS stayed at 0/51. Baseball Bat, Meat Cleaver and Flashback FM now fit one line in LCS. Backups, static previews and 720p/1080p comparisons in `Liberty City Stories Recomp/wheel-fonts/2026-12-30/`. No build or game run.
- **TEST request for Claude (pending)** — Check Modern names on both wheels in the next builds without a config font override. Check LCS Flamethrower, MP5, Flashback FM and Custom Soundtracks, VCS M249, VCPR and Emotion 98.3, and clearance above ammo. Record results here. Owner play check remains open.
- 12-30 Claude: accepted for the next update. In-game at 1280x720 (fonts through the settings folder, v0.1.20 builds): Stubby Shotgun and Laser Scope Sniper on both weapon wheels, K-Jah and Paradise FM on the radio wheels; even spacing, clear of the ammo line. The names asked for (Flamethrower, MP5, Flashback FM, Custom Soundtracks, M249, VCPR, Emotion 98.3) only looked at in Codex's static sheets.

### 2026-12-30 Codex — Custom Soundtracks logos (released, in-game review pending)

Replaced both `games/{lcs,vcs}/custom_logo.png` assets, added editable lettering and art in `tools/radio_art/` with export instructions and updated the art credit in `README.md`. All claims released. Owner liked the weapon icons and plans to have Claude review those too. No runtime edits, builds or game runs.
- Both 512×512 RGBA PNGs match the SVG exports. Each has a clear margin and a single connected silhouette at 35% alpha. Reviewed static idle and selected previews at 720p and 1080p using the disc sizes, accents and darkening from `ps2xRuntime/src/lib/ps2_radio_wheel.cpp:884-927`, `ps2xRuntime/include/runtime/ps2_radio_wheel.h:22-23` and `ps2xRuntime/src/lib/game_overrides.cpp:4139-4142,11163-11172`. Prior PNGs and previews are in `Liberty City Stories Recomp/radio-art/2026-12-30/`.
- **TEST request for Claude (pending)** — On the next builds confirm each game's bundled logo beside the runner, with no `PS2X_CUSTOM_LOGO` override. Check Custom Soundtracks idle and selected on both wheels, then record the results here. Owner play check remains open.
- 12-30 Claude: accepted for the next update. Seen idle in both radio wheels at 1280x720 on the v0.1.20 builds (through `PS2X_CUSTOM_LOGO`): clear and readable. Selected state not seen yet.

### 2026-12-30 Codex — Modern weapon icons (released, in-game review pending)

Redrew the two sets in the earlier icons' style after owner feedback. Replaced all 35 LCS and 37 VCS PNGs in `games/{lcs,vcs}/weapon_icons/`, added 55 SVG drawings and export instructions in `tools/weapon_art/` and updated the art credit in `README.md`. All claims released. No runtime changes, build or game run.
- Verified the 72 exports are 256×256 RGBA with at least 9 px of padding and one connected silhouette per file at 30% alpha. Reviewed static wheel previews at the 720p icon size with the default tints from `game_overrides.cpp` and shading from `ps2_weapon_wheel.cpp`. Backups and previews are under `Liberty City Stories Recomp/weapon-art/2026-12-30/`.
- **TEST request for Claude (pending)** — Check the bundled Modern icons in both games on the next builds without a config-folder weapon override. Check tint, size, selected and unselected slots and switching back to game icons. Record results here. Owner play check remains open.
- 12-30 Claude: all 72 looked at; ten slots seen in each weapon wheel at 1280x720 on the v0.1.20 builds (icons through config/weapon_icons): tint, size and the selected slot are right. **WORK for Codex: redraw `games/lcs/weapon_icons/Hammer.png` (`tools/weapon_art/svg/Hammer.svg`)**: the head is lopsided, flared and notched, and reads as an axe; the earlier one was a plain sledge head. Everything else accepted for the next update. Switching back to game icons not checked.

### 2026-12-30 Codex — mission retry backgrounds (released, in-game review pending)

Replaced `games/lcs/retry/retry_background.jpg` and `games/vcs/retry/retry_background.jpg` in `PS2Recomp-stories` and updated the art credit in `README.md`. All three claims released. Acknowledged Claude's sign work and Bazzite confirmation. No build or game run. The font, buttons and runtime are unchanged.
- Both JPEGs decode at 1672×941 in sRGB. Reviewed static 16:9, 4:3 and 21:9 mockups with the game glyphs, buttons and layout from `ps2xRuntime/src/lib/ps2_retry_screen.cpp:235-259,308-329`. The LCS cruiser clears Confirm. VCS shows the full coupe at 16:9. Center cropping trims the edges at narrower and wider ratios. Original JPEGs, masters and previews are in `Liberty City Stories Recomp/retry assets/2026-12-30/`.
- **TEST request for Claude (pending)** — On the next builds, check both mission retry screens with bundled art and no settings-folder override. Confirm the question, both button states and backgrounds in-game, then record the result here. Owner play check remains open.
- 12-30 Claude: art looked at and accepted for v0.1.20 (no brand marks, no hands or text to go wrong). In-game check of both runs on the release builds.
- 12-30 Claude: seen in-game in both release builds (Confirm selected; the scripted move to Cancel did not register). Shipped in v0.1.20.


## 2026-12-29 (Claude): Linux installs without the player's build tools - pre-release v0.1.20-beta.1 out, final waits for a player's Bazzite test (owner's request; CLAIM until released: `ps2xRuntime/CMakeLists.txt`, `ps2xRuntime/cmake/ReleaseMode.cmake`, `ps2xRuntime/cmake/ffmpeg-min/`, `ps2xRuntime/third_party/linux-headers/`, `ps2xRuntime/src/lib/vu/ps2_vu1_programs.cpp`, `cmake/toolchains/portable-linux-x86_64.cmake`, `packaging/*`; ps2x-launcher `src/builder.*`, `src/main.cpp`, `src/platform.*`, `tools/ps2x_build.cpp`; test folder `/mnt/2TBSSD/tmp/claude-vcs/bazzite`)

Vulkan is paused by the owner (round 10 results may still arrive). Reason: lcs-recomp issue 3 (Bazzite).

- **Cause:** on Linux `ps2x_build` used whatever cmake, compiler and -devel packages PATH offered, and the game was tied to the FFmpeg version of the system that built it.
- **Now:** as on Windows, it fetches pinned tools into `<install>/toolchains` (Zig 0.14.1 = clang 19 with static libc++, CMake 3.31.6, Ninja 1.12.1; SHA-256 checked). Target glibc 2.28. X11/GL/EGL headers are in the source, linked against name-only stubs; the MPEG-2 decoder and swscale are built from FFmpeg n7.1.1. The game needs only libc, libX11, libGLX, libEGL. `PS2X_BUILD_TOOLS=system` goes back to the system's tools.
- **Checks before downloading:** folder writable, 5 GB free (first build), libEGL/libGLX/libX11 there, disc image there. Clear lines for offline, full drive, no downloader, `--play` before setup.
- **Speed (LCS Staunton route, ab6, 2 rounds, four threads together):** GCC v0.1.19 72.3 Mcycles/frame, portable with the release profile 70.4, without it 82.6. So Linux releases carry the profile (`make_release.sh`). LTO is off: the link took over 5 minutes.
- **Release:** build `ps2x_build`, the launcher and the setup window with the portable toolchain file; `make_release.sh` refuses others.
- **Zig limits met:** no `--wrap`, no `--dependency-file`, no `__cpu_model` (hence the own AVX check), `__DATE__` needs `-Wno-date-time`, debug information unless `-g0`, cannot record a profile.

- **Tests (containers on this PC: official Bazzite 45 image and Fedora 44 with only the runtime graphics libraries; user account, read-only system, decoy cmake/compilers/pkg-config first in PATH; the manifests' own commands; muted, scripted input to the street, all at 100% speed):** VCS fresh from the .iso on Bazzite (6.4 min, 4 cores) and, from a `make_release.sh` folder, on Fedora (7.0 min); LCS fresh from the .iso on Fedora (5.5 min); both games updated over v0.1.19 on Bazzite with saves and settings byte-identical (only the queue of recorded VU programs was consumed). LCS rebuilt for Windows runs under Wine. Sound opens (ALSA null device). The setup window opens on Bazzite. Scripts: `ctr.sh`, `play.sh` in the test folder.
- **Not tested:** the real RecompLauncher window, a real Bazzite or SteamOS installation, a full build started from the setup window's button with the new tools, NVIDIA, long play. VCS speed was not compared by counters. The Stories launcher starts through the same builder but was not driven.
- **Pre-release (owner's OK 2026-12-29):** `v0.1.20-beta.1` of both games, Linux only, marked pre-release (RecompLauncher and GitHub's "latest" stay on v0.1.19). Pushed: `stories` with tag `stories-v0.1.20-beta.1`, ps2x-launcher main (version not raised). `release` and `main` of vcs-recomp not moved. Checked from the packed files in the Bazzite container: LCS built and started by its setup window (folder with a space in its path), VCS by RecompLauncher's commands; both reach the street at 100%.
- **2026-12-30: the player confirms the beta installs and plays on real Bazzite** (through the setup window). Next: the final release (owner's plan of 12-29): v0.1.20 of both games, Windows archives under Wine too, launcher 0.1.49, `release` and `main` moved.
- **2026-12-30 PUBLISHED: v0.1.20 of both games and launcher 0.1.49** (owner's OK). Tag `stories-v0.1.20` = 6d2379c, `release` 611d0c9, `main` d8b214c (its README keeps the owner's wording), launcher main da338d6. Claims of this section released. Checked from the packed files: Linux builds in the Bazzite container (LCS 326 s, VCS 367 s) and Windows builds through Wine (468 s, 572 s), each through its own setup window, then played on the street at ~100%. Downloads compared identical; launcher 0.1.48 reports 0.1.49. The launcher's Linux program is now built with the portable compiler (glibc 2.28). Not tried: a real Windows PC with these files; the launcher's own U and B with v0.1.20.
- Play after a session that met new VU programs compiles them first (about 2 min under Wine) and only then starts the game: expected, but a test with a short time limit looks like a hang.
- **Open: LCS signs flicker (issue 3; AM petrol station, Saint Mark's, about 1141,-75,8).** Reproduced with the player's settings and with the original view settings, in OpenGL, Vulkan and the CPU rasterizer. The dark back of the board is drawn first, then the bright front on the same screen places with ZTST GEQUAL; in the broken frames one corner of the front is 1 depth step farther (31394 / 31395). 2-4% of such triangle pairs in a frame are 1-2 steps apart, with the interpreter (`PS2X_VU1_NO_COMPILED=1 PS2X_VU1_EXACT_PIPELINE=1`) too. Not known: whether a real PS2 shows it, and why the corners differ (mesh data or VU program). Tried and removed: drawing each triangle's corners in a fixed order (no change, the depths really differ). Idea: give corners on the same place within 1-2 steps the earlier depth, plus the fixed order; needs speed and picture checks. Tools: `/mnt/2TBSSD/tmp/claude-vcs/signs/{run.sh,cut.py,px.py,pairs.sh}`.

## 2026-12-21 (Claude): present only when the displayed picture changed, then GPU-native textures (idea 2) - IN PROGRESS (owner OK 12-21; CLAIM: `ps2xRuntime/src/lib/gs/gs_frontend.cpp` + `include/runtime/gs/gs_frontend.h` (latchHostPresentationFrame repeat test, display-write tracking), `ps2xRuntime/src/lib/gs/gpu/gs_gpu_renderer.cpp` + `include/runtime/gs/gpu/gs_gpu_renderer.h` (texture path); builds in `/mnt/2TBSSD/tmp/claude-vcs/stories-lcs` and the session scratchpad)

Step 1 (rebuild fix): a present is new only if the display registers or the preferred display source changed, or a draw or transfer wrote into a displayed buffer since the last latch, instead of any GS input. Safety net: a full present at least every 30 VBlanks; `PS2X_GS_PRESENT_ON_ANY_INPUT=1` restores the old test. Validation: gs_replay hashes, drawn fps in constrained runs (should read 30, not 48-54), screenshots, menus/FMV/loading screens.
- Replays (stories-lcs gs_replay, RX 9070 XT, scale 3; baseline = HEAD 96d2202 built from a clean stash): gs_capture_9995 fb34b94a44efbdfc, gs_capture_15636 0c0105780e3a351b, gscap_6000 2c462531461f2c8f - identical with the fix on, with `PS2X_GS_PRESENT_ON_ANY_INPUT=1`, on one CPU (taskset -c 0), at scales 1/2/3/4 (switch on) and over repeated runs; time per pass equal (0.437-0.440 vs 0.444 s). Fix on: 2 fewer draw calls on gscap_6000 and 1 on 15636 (presents split batches), resolves/loads unchanged. Caution for later A/Bs: the replay binary saved as the 12-20 'baseline' (bin/gs_replay.r0) was the 18:43 overlay prototype, not fb51fc0 - the 12-21 GPU-time table above was measured with it. Replay A/Bs must run both binaries from the same folder: gs_replay loads texture packs from `mods/` next to the executable, so the build-folder copy replays with the HD pack (gscap_6000 f1b500c2eead7eae, 12% slower, and timing-dependent - another hash on one CPU - because the pack decodes on a worker thread) and copies in the scratch `bin/` (empty mods) without it (2c462531461f2c8f). That explained an apparent build-to-build difference during this work; with `PS2X_MODS_DIR` set to an empty folder both give 2c462531461f2c8f.
- First live A/B (2C4T, same binary, `PS2X_GS_PRESENT_ON_ANY_INPUT=1` as the old side): drawn 52.3 -> 50.8 only. `PS2X_GS_PRESENT_STATS=1` showed why: LCS shows one display buffer at block 0 (DISPFB fbp 0, both circuits a line apart) and copies the finished scene into it with a full-screen sprite; its scene draws at page 384 use a 513-row scissor, whose page range ran past the end of local memory and wrapped onto block 0, so every interval looked like a display write. Ranges are no longer wrapped. After that, 2C4T: drawn 52.2 -> 30.1, cores 1.61 -> 1.39, ~110 of every 300 latches turned into repeats by the new test; full CPU: drawn 32.9 -> 30.1 (fast machines double-composed some pictures too), cores 1.13 -> 1.06. Replays unchanged (all three hashes as above).
- Test-harness artefact found on the way: with the hidden window (PS2X_HIDDEN_WINDOW) display sync locks the VBlank to the hidden window's swap rate when it measures within 1.5% of 59.94 Hz. The old build's host loop swapped at 58.4-58.8 Hz (sync stayed off, speed 100%); the cheaper loop with the fix swapped at 59.2-59.8 Hz, sync switched on and the game ran at 97.9%. Not a game-speed regression; A/B runs now set `PS2X_GENLOCK=0` on both sides. (Whether display sync should ever lock onto a window that is not being shown is a separate question - noted, not changed.)
- Clean A/B (both sides `PS2X_GENLOCK=0`, speed 100% both, lcs_drive2 60-150 s): 2C4T drawn 48.3 -> 30.7, cores 1.41 -> 1.46; full CPU drawn 30.7 -> 30.7, cores 1.03 -> 1.06 (both within the ~5% noise). So the gain is GPU work only - ~18 recomposes/s fewer when drawing spans VBlanks (flushBatch + compose + present, ~0.3-1.5 ms each at 3-4x on the RX 9070 XT, more on weaker GPUs) - and a truthful drawn counter. The 1.61 -> 1.39 cores of the first 2C4T pair was the display-sync artefact (2% fewer VBlanks), not this change.
- Screenshot run (lcs_drive2 with the card save: logos, loading screen, safehouse play with the HUD clock running 23:49 -> 02:00; PS2X_SCREENSHOT_VSYNC_EVERY=150, 66 common shots): mean difference old vs new 0.00-0.59, one 3.06 (last shot, timing); no frozen or stale pictures. Not covered by this run: FMV, pause/menus - owner play check.
- [gs:gputime] reads ms per *renderer present*; with fewer presents the same work divides by fewer (gscap_6000 at 4x 4.98 -> 5.63 ms/present, same wall time per pass) - compare totals, or use the switch, when reading it across this change.
- Windows syntax check (rel-wincheck, llvm-mingw): gs_frontend.cpp clean. COMMITTED locally (step 1), not pushed. `PS2X_GS_PRESENT_STATS=1` stays as a diagnostic (reasons per 300 latches, first writes).
- Step 2 (idea 2, GPU texture cost), measured on gscap_6000, [gs:gputime] busy/draw ms per present, no HD pack, each a throwaway replay build unless marked:
  - Upper bound, texel() returns a constant: busy 1x 2.99->2.26, 4x 5.66->4.76, 8x 16.6->12.3 (texture reads 16-26% of GPU time).
  - Overlay check skipped: ~2% (not worth a special path). `coherent` dropped from the VRAM buffer: no change.
  - Forced nearest filtering: draw 8x 11.4->6.0, 4x 4.08->2.96. Bilinear's three extra texel reads are most of the texture cost at high scales.
  - KEPT: swizzle address math uses shifts instead of divisions by table values (page sizes are powers of two). Busy 4x 5.61->5.25, 8x 16.64->15.3, 1x/3x unchanged. Replay hashes unchanged (gscap_6000 at 1/3/4/8x, 9995, 15636). Live muted run, 69 screenshots vs the step-1 build: max mean difference 0.76, speed 100%.
  - REJECTED: a second draw program without `discard` for draws without alpha/destination-alpha test (lets early depth reject). 8x busy -5%, but 1x/2x +8-10% (program switches), so not kept.
  - The texture-cache counting experiment was invalid: m_blockWriteSeq is only maintained while texture replacements are active (markPagesWritten returns early), so without the pack every lookup looked like a miss. A decoded-texture cache needs its own write tracking.
  - Next for idea 2: cheaper bilinear (one decode per 2x2 quad: decoded-texture cache + textureGather, or a 2x2 fetch sharing the block address when all four texels sit in one block).
  - 12-21 later (pushed 8d1eb14 with owner OK). Machine rebooted mid-build (2070 Super fitted): scratch in /tmp lost; the renderer object and gs_replay in stories-lcs were left empty (rebuilt). Perf tools and a fresh gscap_6000 now live in /mnt/2TBSSD/tmp/claude-vcs/perf (gpt.sh, expbuild.sh, lcs_drive2.sh). With three GPUs present, DRI_PRIME=1 now selects the iGPU: name the 9070 XT as DRI_PRIME=pci-0000_03_00_0. New capture baselines (busy ms/present): 1x 2.59, 4x 5.11, 8x 15.12.
  - Texture-cache simulation (replays, 11 prompt replacements active, so the CPU VRAM copy is maintained): keyed by the texture's actual bytes plus TEX0/TEXA/palette version, ~655 live entries and 0-1 decodes per present after warm-up (out of ~1936 local-memory texture draws). The CPU copy was current (no GPU-stale page) for every texture draw in all three captures. Keyed by write sequence instead, it misses on nearly every draw: the game streams textures - ~8560 single-chunk uploads per present, 5.2 MB - so re-hashing the 16 KB texture range at draw time would be ~31 MB/present of hashing. Plan: per-block content hashes refreshed lazily for blocks written since (upload volume, ~5-8 MB/present), texture key = hash of its blocks' hashes; decode on the CPU (GSCpuBackend::DecodeTexture exists) into a GL texture; draw reads it with texelFetch through the same GS wrap and 8-bit bilinear math (bit-exact); fall back to the VRAM path for stale pages, region modes reaching past the texture, render-target sources and replacements.
  - 2070 Super fitted (second slot, x4 chipset link; monitor stays on the 9070 XT; NVIDIA 620.85.02 open module installed by the owner). Select it with `__NV_PRIME_RENDER_OFFLOAD=1 __GLX_VENDOR_LIBRARY_NAME=nvidia` (+ `__EGL_VENDOR_LIBRARY_FILENAMES=.../10_nvidia.json` for gs_replay's EGL context). With the NVIDIA EGL vendor installed, EGL programs (gs_replay) default to NVIDIA: pin Mesa with `__EGL_VENDOR_LIBRARY_FILENAMES=/usr/share/glvnd/egl_vendor.d/50_mesa.json`. The game (window GLX context) still defaults to the 9070 XT. perf/gpt.sh takes GPU=amd|nv|igpu (the 7800X3D's Radeon 610M).
  - NVIDIA vs AMD: replay VRAM hashes differ on all captures; the frames look the same (side by side), differences are small and spread (raster/interpolation rounding) - not treated as a bug. Hashes are per-vendor references from now on. 2070 Super busy ms/present on gscap_6000 (9070 XT): 1x 8.7 (2.6), 2x 12.4 (3.7), 3x 18.2 (4.3), 4x 26.0 (5.1), 6x 47.0 (8.9). The replay's readback present costs NVIDIA 5 ms at 4x (x4 link); the game presents directly. Texture reads are ~57% of draw time on NVIDIA at 4x (24% on AMD).
  - COMMITTED locally (not pushed): decoded-texture cache, Renderer::decodedTexture (PS2X_GS_GPU_TEX_CACHE=0 off; _STATS=1 counts; _VERIFY=1 re-decodes every hit and compares; _MB budget, default 256). Active while replacements are active (prompt art: always, unless button prompts are Off). Block hashes are kept across identical re-uploads. Palette: by the GPU slot's content hash; a decode also requires the CPU table to equal that slot (it was seen to drift on gs_capture_9995 - the GPU kept a slot while the CPU table moved on; those draws stay on the VRAM path).
    - Replay hashes unchanged on all three captures (AMD 1/3/4/8x, NVIDIA 1/3/4x, iGPU 1/2x); VERIFY clean.
    - GPU busy ms/present, before -> after: 2070 Super 1x 8.73->7.43, 3x 18.1->12.8, 4x 26.0->17.4; 9070 XT 1x 2.57->2.13, 3x/4x flat, 8x 15.1->12.1; Radeon 610M 1x 20.3->17.5, 2x 50.3->40.3.
    - CPU: GsGpu thread +0.04 cores in live drives (0.21->0.25, same on both GPUs). Replay split: decode ~18 ms per cold start (662 textures), lookup ~0.3 ms/present, mostly re-hashing blocks that really changed (streamed textures).
    - Live 3x on the 9070 XT and 5x on the 2070 Super: speed 100%, ~1900 cache hits per present, 1-100 decodes per 100 presents after warm-up, 36-37 MB; screenshots cache off vs on: 64 common, 12 identical, largest mean difference 1.41 (timing). 2070 Super 5x: game-rate minimum 20 (off) vs 46 (on); both average 30 drawn.
    - Final build (with the re-upload hash keep) live 3x: screenshots vs cache off 65 common, 10 identical, largest 2.83 (logo fade / walk pose timing, checked by eye); 4051 entries, 57 MB after 175 s. Windows syntax check (llvm-mingw): renderer and GPU backend clean.
    - Possible next: content IDs for fully covered blocks from the upload's existing data hash (no draw-time re-hash for streamed textures).


## 2026-12-21 (Claude): weaker-PC simulation (idea 1 of the owner's port-wide performance list) - DONE (owner OK 12-21; measurement only, no source edits; stories-lcs ps2EntryRunner and gs_replay at fb51fc0, muted; scripts weak.sh / weak_duty.sh / tools/duty.c in the session scratchpad)

Owner goal: run on as many PCs as possible at the highest resolution. Method (no root): this desktop is a Ryzen 7 7800X3D (8C/16T, 96 MB L3) on CachyOS with the sched_ext scheduler scx_lavd, which ignores cgroup cpu.max (a 50% CPUQuota scope still used 3.0 s of CPU in 3 s, nr_throttled 0), so CPU speed cannot be capped that way; core counts by taskset, slowdown by equal-priority busy-loop hogs on the same CPUs, per-thread busy share sampled each second (60-150 s of lcs_drive2.sh, scale 2). The big L3 flatters this CPU against typical ones. GPU side: no clock control without root; estimate from [gs:gputime] per present at each scale.
- Baseline (all 16 CPUs): 1.05 cores (p95 1.14); Vu1Worker 0.40 (max 0.46), GsGpu 0.24, GameThread 0.23, GsFrontend 0.15, gdrv0 0.02; speed 99.7-100%; report game avg 59.9, drawn 30.
- Core counts (taskset; mean cores / speed 60-150 s): 6C12T 1.09 / 100%; 4C8T 1.09 / 100%; 4C4T 1.07 / 100%; 2C4T 1.42 / 100%; 2C2T 1.03 / 100%; 1C2T (one core, both SMT threads) 1.70 / 100%. Core count is not a limit down to one fast core with SMT (SMT contention inflates CPU time).
- Busy-loop hogs on the same CPUs do not slow the game (scx_lavd favours it): 4C4T + 4 hogs 1.01 cores, 100%. Dropped as a method; two hog runs were also broken by a script edit mid-run (leftover hogs killed by PID).
- Slower cores, simulated by SIGSTOP/SIGCONT of the whole process in 4 ms cycles (tools/duty.c), 4C8T, share of wall time allowed -> speed mean / min (5 s samples): 60% 100/99.8; 50% 100/99.7; 40% 100/99.7; 33% 100/99.6; 25% 100/99.4; 20% 99.4/94.5; 15% 95.2/79.9; 10% 62.6/58.3. So the CPU side holds full speed until cores are ~4-5x slower than a 7800X3D core (coarse model: freezes all threads together, keeps the 96 MB L3; the host present loop suffers from the freezes - window fps 58 -> 47 at 40%, 38 at 25% - which is partly an artefact). Every thread's CPU share falls with the allowed time (Vu1Worker 0.40 unthrottled, = the duty share from 40% down) while speed holds, so part of the unthrottled CPU time is wake/hand-off overhead and small batches rather than required work. Vu1Worker is the first thread to fill its time (from 40%).
- FINDING (fix candidate): when drawing a picture spans both VBlank intervals (few or slow cores), GS::latchHostPresentationFrame treats every present as new (repeat = no GS input since the last latch), so it recomposes (Flush + Sync(Presentation) + Present) twice per 30 fps picture: report "drawn" 30 -> 48 (2C4T), 54 (1C2T), 53-54 (duty 40-60%). Extra GPU syncs exactly when the machine is short; the repeat test should follow the displayed buffer's content, not any GS input. The drawn counter overcounts for the same reason.
- GPU time per present by internal scale (gs_replay gscap_6000, 2 passes, PS2X_GS_GPU_TIMERS_FRAMES=50, RX 9070 XT, busy ms pass1/pass2): 1x 2.13/2.25 (draw 1.1, resolve 0.9); 2x 2.71/3.16; 3x 3.80/3.90; 4x 5.03/4.78 (draw 3.2, resolve 1.1, present 0.35); 6x 7.31/6.48; 8x 11.95/10.99 (draw 6.7, resolve 2.8, present 1.7). In game at 4x it was 6.2-9.1 ms (busier scenes). Resolves are a ~1 ms fixed cost per present up to 4x. GPU, not CPU, is what limits resolution on weaker PCs: next is idea 2 (texture path) plus resolve and present cost.


## 2026-12-20 (Claude): debug report - game and drawn fps, launch-menu wait - DONE (owner OK 12-20; committed locally, not pushed; claim on `ps2xRuntime/src/lib/ps2_log_capture.cpp` released)

Why: the issue-3 tester's report (v0.1.15, Ryzen 5 5600 + RX 6600, Fedora 44 distrobox on Bazzite) showed only window presents (a steady 60) and could not say whether the game itself was slow; his launch menu (show_at_launch=1, 183 s) was reported as "the game thread looks stuck" and added ~183 of the 187 s of "audio gaps". Plan: per-second history of game (VBlank) fps and drawn (new picture) fps next to the window rate, with min/avg/max; launch-menu time excluded from the watchdog and reported apart, audio gaps split into launch menu vs play.

Done: the report's Performance section now gives frames presented, new pictures and game VBlanks; last-second window/game/drawn fps; min/avg/max and a per-second line for each of game, drawn and window over the last 300 s of play; launch-menu time reported apart and kept out of the history and the watchdog (no more "the game thread looks stuck" while the menu holds the game); audio gaps split into play vs launch menu. New `PS2X_REPORT_AFTER=<s>` writes one report that many seconds into play (tests; also usable by players with no F2 access).
Evidence (stories-lcs build, muted): lcs_drive2.sh 200 s with PS2X_REPORT_AFTER=170: report shows game 60 (min 40 at boot, one 54), drawn 30 in play and 0-15 across the loading screen, window ~58 (hidden window), speed 99.8-100.2%. Launch-menu path: visible window, show_at_launch=1, a parent script cleared g_ps2LaunchMenuPending through /proc/<pid>/mem after 25 s (ptrace_scope=1 blocks gdb attach): "Session time: 84 s (24 s of it in the launch menu ...)", no watchdog lines, 59 s of play history. Not tested: the launch-menu audio split with audio on (runs are muted), Windows build of this file (portable C++, no new platform calls).

## 2026-12-19 (Claude): all four busy threads - VU1 worker, GsGpu, GsFrontend, game-thread tail - DONE (closed 12-21; commits through 5a367b9 pushed; claim released, the GS files it held are re-claimed by the 12-21 entry above; was CLAIM: `ps2xRuntime/src/lib/gs/gpu/gs_gpu_renderer.cpp` + `include/runtime/gs/gpu/gs_gpu_renderer.h` (replacement matching, CLUT/upload paths, batching), `ps2xRuntime/src/lib/gs/ps2_gs_memory.cpp` + its header (block writers), `ps2xRuntime/src/lib/gs/gs_cpu_backend.cpp` (UploadImage mirror), `ps2xRuntime/src/lib/gs/gs_frontend.cpp`, `ps2xRuntime/src/lib/gs/gs_gpu_backend.cpp` + `include/runtime/gs/gs_gpu_backend.h` (SubmitDraw/submission locking), `ps2xRuntime/src/lib/ps2_memory.cpp` + `include/runtime/ps2_memory.h` (GIF packet hand-off, DMA chain walk), `ps2xRuntime/src/lib/vu/` + `include/runtime/ps2_vu1.h`, `ps2xRuntime/tools/vu1_recomp.cpp`, `ps2xRuntime/src/lib/ps2_runtime.cpp` (sampler options, dispatch), `include/runtime/gs/gs_types.h` (vertex copy), `include/runtime/gs/gs_frontend.h` + `include/runtime/gs/gs_backend.h` (draw-run hand-over), `ps2xRuntime/src/lib/gs/ps2_gif_arbiter.cpp` + `include/runtime/gs/ps2_gif_arbiter.h` (direct path), `include/runtime/ps2_spinlock.h` (owner-overwrite fix); builds in the session scratchpad and `/mnt/2TBSSD/tmp/claude-vcs/stories-lcs`)

Owner decision 2026-12-19: after the game-thread round, work on all four remaining large consumers (drive benchmark at a78eb88: Vu1Worker ~0.42 cores, GsGpu ~0.29, GsFrontend ~0.24, GameThread ~0.23). All runs silent (PS2X_NO_AUDIO=1), display sync forced off for A/Bs.

Profile of a78eb88 (drive benchmark, frames 4200-8400, built-in sampler per thread; GsFrontend by eu-stack, 1500 wall-clock samples):
- Vu1Worker (30.2k samples): VU1 programs ~72% (`vu1p_99ffa1fa545a1fc6` 53%), memcpy 5.8% (GIF packet copies in submitGifPacket 886, VIF copy path 533, XGKICK 259), VIF unpack ~8%, GS hand-off ~4%, VU runtime glue ~6% (run, lookupCompiled, progressXgkick, commitSlow, regionChunks).
- GsGpu (21.2k): GL driver ~28% (14.5% attributed to libgallium plus ~13% that the sampler's 32-bit offsets alias onto the two largest generated EE functions, `sub_001DD430`/`sub_001E6AC8`, which never run on this thread); the CPU mirror of GS memory ~16% (GSCpuBackend::UploadImage 9.6%, half of it the scalar CT16 block writer; WriteRow + PixelByteAddress 5.1% for uploads off block boundaries); batching/state ~20% (appendPrimitiveTo 7.7, flushBatch 7.5, applyDrawState 4.3); texture replacement matching ~7% (XXH3 3.5, hashTextureMemory 1.9, ReadTexture 1.5); loadClut 6%; GL uploads ~9%.
- Texture replacement is active in every run with keyboard prompts: the runtime generates 9-11 prompt textures, so `replacementsActive()` is true, every upload is mirrored on the CPU and every drawn texture whose pages changed is hashed (LCS re-uploads its textures before each draw, so nearly all).
- GameThread (19.1k): VU0 programs 13%, writeIORegister 6.5% + its memcpy 4% (DMA chain walk), dispatchGuestBranch 5.8%, VU1Interpreter::run 3.6%, generated code flat.
- GsFrontend: idle (pthread_cond_clockwait) 74% of wall time; busy time mostly processGIFPacket/vertexKick, SubmitDraw with a mutex lock/unlock per draw, uploads.

Progress (committed locally, not pushed):
- `1fa7077` GsGpu: texture-replacement key bits checked against the index before hashing; SSE2 CT16/CT32 block writers for the CPU VRAM mirror (self-checked against the layout tables; unit test 0 mismatches; CT16 256x256 26.1 -> 3.9 us); loadClut trust sweep stops at zero untrusted; render-thread stat counters unfenced. GsGpu samples 21.2k -> 17.2k (-19%).
- `b370031` GIF arbiter: a packet drained into an empty queue is processed from the caller's buffer (no copy/sort). `f290681` sampler: `PS2X_PC_SAMPLE_FE=1` samples the GS frontend.
- `e8afe73` GS frontend: queued vertices written as 16+16+8-byte stores and copied with the same pieces (store-forwarding stalls were ~12% of the thread); primitives staged under m_stateMutex and handed over with the new `GSRasterBackend::SubmitDrawRun` (one lock/state check/copy per run). The stage is handed over before every other backend command, before a draw-state change (inside refreshDrawState) and before processGIFPacket/writeRegister release the lock.
- `af3cd78` fix: `Ps2SpinLock::lock` used exchange, so a waiter overwrote the owner's token; an owner re-entering under contention then waited for itself (latent deadlock). Now compare-exchange.
- Evidence: drive benchmark, 3 interleaved rounds, muted, sync off: g9 (b370031+1fa7077) 1.187 -> g10 (all above) 1.11 cores; GsFrontend 0.22 -> 0.16, GsGpu 0.257 -> 0.24, Vu1Worker/GameThread unchanged (0.43/0.23). Earlier rounds: a78eb88 -> g9 GsGpu 0.31 -> 0.265, GsFrontend 0.255 -> 0.23. gs_replay of both LCS GS captures (gs_capture_9995/15636): VRAM hashes fb34b94a44efbdfc / 048979c538039b1e and draw/resolve/load counts identical to the 12-18 build. Drive screenshots vs a78eb88: mean diff 0.00-0.40 (timing noise). Windows syntax check of all changed TUs clean.
- `e0b59d6` vu1_recomp: branch-backup clear only where a backup may be set (LCS 3792 -> 1402 clears, VCS 3762 -> 1362); one shadow copy for upper-writes/lower-reads pairs (95 LCS / 91 VCS). Regenerated sets differ only in those two ways. vu1_replay: 1-3% less time per call on all five captures, mismatches=0, gifHash/cycles unchanged. The LCS set in `/mnt/2TBSSD/tmp/claude-vcs/lcs-vu-avx` is regenerated (previous set kept as `lcs-vu-avx.loop2`).
- `4632c26` GSGpuBackend hand-over batches 128/768 -> 512/3072. gs_replay: identical hashes and counts.
- Drive benchmark g10 (= e8afe73) vs g11 (= 4632c26), two A/Bs, clean rounds: 1.08/1.07/1.08/1.11/1.14 vs 1.08/1.09/1.07/1.11 cores (noise ~5%, one g11 round at 1.50 with every thread up ~40% discarded as outside load). GsFrontend 0.16-0.17 -> 0.15-0.16; the rest within noise. Since the 12-18 baseline (~2.0 cores) the drive benchmark is at ~1.08 (1.85x).
- Parked: XGKICK deferral in compiled VU code (PATH1 progress only before VU memory writes, XGKICK reads, stalls, store commits and exits, not after every pair). Exact (vu1_replay mismatches=0 and identical gifHash/cycles on all five captures, LCS and VCS) but no measurable gain (replay within 1%, live within noise), so not committed. Patch: `/mnt/2TBSSD/tmp/claude-vcs/patches/xgkick-deferral.patch`.
- Profile of g11 (= 4632c26 with the regenerated set; drive benchmark, frames 4200-8400):
  - Vu1Worker (29.6k samples): `vu1p_99ffa1fa545a1fc6` 50.8% (half of it in 7 KB of a 680 KB function: two multiply-accumulate chains), other programs ~22%, memcpy 5.5% (submitGifPacket 957, processVIF1Data 363, progressXgkick 216), VIF unpack ~5%, pthread_cond_signal 1.9%, run/lookupCompiled/progressXgkick/commitSlow ~5%.
  - GsGpu (16.6k): memcpy 9.9% (mostly inside libgallium; flushBatch 423, loadClut 117), appendPrimitiveTo 9.1%, libgallium 18%, CPU VRAM mirror ~16% (GSCpuBackend::BeginTransfer 5.7, UploadImage 4.4, WriteRow 5.0, PixelByteAddress 0.9), applyDrawState 5.0, uploadImage 5.0, XXH3 3.8, flushBatch 3.5.
  - GameThread (17.0k): VU0 programs ~15% (`vu1p_eb1a7405a706fb1a` 11.3%) plus their glue ~7% (run 3.7 - in the drive runs partly the rdtsc run timing that PS2X_PERF_LOG switches on, a benchmark-only cost -, executeVU0Microprogram 1.8, resetScheduler + its memset 2.0, lookupCompiled 0.9); dispatchGuestBranch 5.9%; writeIORegister 5.5% + memcpy 3.0% (DMA chain copies); VBlank wait sub_002D9360 3.2%; generated code flat.
  - GsFrontend (eu-stack, 1500 wall samples): idle 87%; busy time processGIFPacket.
- Looked at and dropped (measured; no change committed):
  - ACC kept in a local between multiply-accumulate pairs (hand-edited copy of the hot program): GCC keeps the local in a stack slot (`[rbp-0x230]`), so the store/reload stays; replay +0-2%. Larger IRA limits (`--param ira-max-conflict-table-size`, `ira-max-loops-num`) change nothing.
  - Slow paths through an xmm-preserving call stub (`ps2xVuPCall`: saves rdi-r11 and xmm0-15, so a call clobbers only rax/memory; patch `/mnt/2TBSSD/tmp/claude-vcs/patches/vu-pcall-stubs-with-xgkick-deferral.patch`): exact (mismatches=0) but 5-6% slower alone (progressXgkick is called every pair while a transfer is active) and 1-3% slower with the XGKICK deferral. GCC still keeps constants in stack slots and moved `cyc` from a register to memory: in these huge functions register allocation is limited by size and pressure, not by the calls. Keeping VU state in registers would need smaller functions (e.g. hot loops split out), not call stubs.
  - The VU programs built with clang 23 (same flags; what llvm-mingw does for Windows): identical output, same speed (gameplay 4.61-4.66 vs 4.61-4.81 us/call).
  - `GALLIUM_THREAD=0` (Mesa without its threaded context): the two `gdrv0` threads (0.08 cores; corrected 12-20: 0.03-0.05 together, the old figure was a name-join artifact) go, GsGpu grows; total within noise (1.06 vs 1.08 in the clean round), and the driver work lands on the render thread. Not adopted (Linux/Mesa-only anyway).
  - Writing XGKICK packets straight into the GS work buffer: the costly copy is the second one, into a recycled buffer the frontend core touched last; the first copy (0.7%) is all it would save.
  - resetScheduler's ~2 KB clear per VU call: the ready tables hold absolute cycles, so skipping it changes stall timing.
  - Repeat texture uploads are already skipped (m_lastUploads, XXH3); the remaining mirror work is for new data.
- Counter tool for IPC checks without perf: `/mnt/2TBSSD/tmp/claude-vcs/patches/pcount.c` (perf_event_open; vu1_replay gameplay: IPC 2.41, branch misses 0.03%).
- Pushed 12-19 (owner OK): `88824ce..37eb7d3` to vcs-recomp `stories`.
- Option 1 (owner choice 12-19): split the VU programs so hot loops get register allocation - tested on the hottest loop, NEGATIVE, nothing committed:
  - Where the time is: `vu1_replay` with `VU1_PROFILE` and a `-g` build of the program, samples mapped through inline chains to generated lines: in `vu1p_99ffa1fa545a1fc6` the loop copy `Lv_2664`-`Lv_2760` (14 pairs: two matrix transforms sharing ACC, a DIV, LQI/SQI) has 40% of the program's samples, the loop at lines ~10000 18%. Same loop as the drive-run profile.
  - Loop moved into its own noinline function (markers copied in/out): identical output, same speed (9.5 KB function; constants still come from the stack).
  - The same plus ACC in a local: GCC keeps ACC in registers there (`vaddps reg,reg`), still no gain (4.61-4.66 vs 4.58-4.61 us/call, gameplay capture).
  - N4 dropped on the loop-invariant matrix rows (7 per iteration; what a runtime-checked fast loop could do): -1.3% (4.53 vs 4.59).
  - Per-pair bookkeeping stripped as well (endCycle as ++cyc, no ready marks/branch backups/chunk checks): changes behaviour (2944 mismatches, 23% more VU cycles - the ready marks drive later stalls, and the DIV's Q commit needs the commit checks), so no valid bound; per VU cycle ~15% less time at most.
  - Reading: the hot loop runs at IPC ~2.4 with its cost spread over many small semantic parts (normalisation, range checks, flags-free bookkeeping, DIV/Q, stores); no single one is a bottleneck, and register allocation is not what holds it back. A guarded fast-loop mode that drops most bookkeeping at once would need per-loop proofs (Q commits, XGKICK state, stall marks) for at most ~15% of the hot loop (a few % of the process). Not started.
  - Experiment tooling (scratch, not committed): `VU1_PROFILE` replay profile + `-g` object + `addr2line -i` mapping; throwaway program copies under the session scratchpad.
- Guarded fast loop (owner OK 12-19), first part COMMITTED: loop-invariant normalisation hoisted out of steady loop copies (`vu1_recomp.cpp` `hoistInvariantReads`, `J::vfQueueIdle` in `ps2_vu1_jit.h`):
  - A VF register a steady copy reads but never writes (decoded write set of the body and delay slot, plus any non-read text reference) gets its `N4(load4)` / broadcast `N(lane)` computed once, where the original copy's back edge enters the steady copy, into a function local. Skipped for a copy with an interpreter fallback (execLower/execUpper). Guard at entry: an interpreter-queued VF write pending (`m_vfMask`, which `commit` could apply mid-loop) leaves at the loop head instead (the same exit the region check uses there). Off with `VU1_RECOMP_NO_LOOP_HOIST=1`.
  - LCS: 17 programs, 7 rows in the hottest loop; 56 broadcast lanes in each game's set.
  - Gate: all 5 replay captures mismatches=0 with gifHash/cycles identical to the previous set (10-pass values: VCS f127af91d0342fe7/53368030, d463bbd14dff7777/87572840, 0e609ba691ecdfdb/73005180; LCS unchanged 38ed53807e0afe53/76062940, 322889146361b003/20421450). us/call LCS gameplay 4.65-4.70 -> 4.42-4.45, baseline 4.17-4.23 -> 3.99-4.05; VCS 4.81-4.83 -> 4.54-4.56, 7.66-7.87 -> 7.38-7.43, 5.35-5.37 -> 5.10-5.18.
  - Muted drive A/B (r8 without broadcast lanes, r9 with): Vu1Worker 0.41-0.44 -> 0.39-0.41 cores, speed 100%; process totals within noise (1.09-1.13 both). No new log lines.
  - Measured and dropped: chunk checks removed from steady copies (no change).
  - The set in `/mnt/2TBSSD/tmp/claude-vcs/lcs-vu-avx` is regenerated (previous kept as `lcs-vu-avx.bb`). VCS builds need their set regenerated with this generator to get it.
- GS frontend check (owner OK 12-20), COMMITTED:
  - The thread does not spin: gsFrontendLoop blocks on m_gsQueueCv (1 ms timeout). The earlier "idle 87%" was eu-stack wall-time samples (blocked time included), not CPU.
  - CPU-time profile (PS2X_PC_SAMPLE_FE, g14, frames 4200-8400): GS::processGIFPacket 33%, memcpy 17% (SubmitDrawRun vertex runs 9%, UploadImage 7%), vertexKick 11%, frontend loop 8%, makeLocked/cond signal/mutex/sem ~16% (handoff to GsGpu), writeRegisterUnlocked 4%. Hottest instruction: PACKED XYZ2 vertex reading the current colour as one dword right after RGBAQ stored it byte by byte (store-forwarding stall). Packet data first touch (written by the VU1 worker on another core) is the next.
  - PACKED register lists in gs_capture_15636: ST RGBAQ XYZF2 94.4%, A+D 5.1%, ST RGBAQ XYZ2 0.5%.
  - Change (`gs_frontend.cpp/.h`): `GS::setCurrentColor` writes RGBA as one 32-bit store (PACKED and A+D RGBAQ); `processPackedStRgbaqXyzf2` handles tags whose list is exactly ST RGBAQ XYZF2 (all data in the packet, aggressive logs off) without the per-register dispatch, same register state, queued vertex and m_gsInputSeq total.
  - Gate: gs_replay 9995 fb34b94a44efbdfc / GL draws 14552, 15636 048979c538039b1e / 24713, identical. Frontend (replay main thread) 1.16-1.18 s -> 1.09-1.12 s per 8 passes of 15636 (-5%).
  - Muted drive A/B r10 (g14 vs g15): GsFrontend 0.15-0.16 vs 0.15, totals 1.05-1.09 vs 1.07-1.08 (noise), speed 100%, same log lines.
  - Remaining frontend/GPU-side cost by the replay profile: texture-upload copies and the VRAM mirror (GSCpuBackend::UploadImage) ahead of the parser.
- GsGpu upload path, option 2 (owner OK 12-20; `4c33561` pushed first), COMMITTED:
  - The October GS captures do not show what the bench drive does. New capture `gscap_6000.bin` (session scratchpad, 120 frames from frame 6000 of the drive, 850 MB, vramHash at scale 3: 2c462531461f2c8f after this change): ~4400 host->local transfers a frame, nearly all small and whole - CT16 32x32 / 16x16 / 64x64, T4 16x16 and 8x8, CT32 8x2 palettes. `PS2X_TEXREPL_STATS=1` in the game: ~1.3 M mirrored uploads and ~1.2 M repeat skips per 5 s, mirrorPieces=0 (every image arrives in one piece). Texture replacements are active in normal play (the gamepad prompt art), so every upload is mirrored into the CPU copy.
  - g11 GsGpu profile (frames 4200-8400): the upload path is ~35% of the thread; the per-pixel mirror path (GSMem::WriteRow nibble writes + the UploadImage pixel loop + PixelByteAddress) ~11%: the T4 16x16 / 8x8 and CT32 8x2 images are not whole 32x16 / 8x8 blocks, so they missed the tile/block writers.
  - Change 1 (`ps2_gs_memory.cpp/.h`, `gs_cpu_backend.cpp`): `GSMem::WriteRect` writes any whole CT32/CT16/CT16S/T8/T4 image (no wrap past 2048) block by block: block base address once, each pixel at its fixed in-block offset (BlockLayout tables, ColumnTable4 for 4-bit), partial blocks keep the bytes outside the image. Checked once at first use against WriteRow on scratch copies of local memory (10 shapes incl. odd offsets and odd 4-bit row lengths); not used if it differs. GSCpuBackend::UploadImage uses it after the tile/block paths.
  - Change 2 (`gs_gpu_renderer.cpp/.h`): pending CPU->GPU VRAM uploads are tracked per 256-byte block (bitmap + summary words) instead of per 8 KB page, and flushPendingUpload sends each run of consecutive written blocks (whole images record exactly m_uploadBlocks; anything else marks whole pages as before). Before: one replay pass of gscap_6000 sent 67172 flushes / 1348 MB (11 MB a frame); after: 133983 calls / 268 MB.
  - The old page upload was also wrong: it wrote CPU bytes over GPU-written blocks that shared the page. Reference = `PS2X_GS_GPU_COMPUTE_TRANSFERS=1` (uploads by compute dispatch, never from the CPU copy): 15636 ref 0c0105780e3a351b, gscap_6000 ref 2c462531461f2c8f; the old build gave 048979c538039b1e / 7b2236879808e8d3 (8 blocks in page 425 differ in a final VRAM dump), the new build gives exactly the reference. 9995 is fb34b94a44efbdfc in all three. Draw/resolve/load counts unchanged on all captures. (So 15636's gate hash is now 0c0105780e3a351b.)
  - Also: `PS2X_TEXREPL_STATS` lines now carry mirrorWhole / mirrorPieces / partialTop (whole vs piecewise mirrored uploads).
  - Replay (gscap_6000, 3 passes, interleaved): change 1 alone GsGpu 1.31-1.43 s -> 1.21-1.29 s; change 2 on top GsGpu 1.25-1.46 -> 1.10-1.17 s but Mesa's driver thread 0.15 -> 0.19-0.22 s (twice the buffer-update calls); replay wall time 2.79-2.83 s -> 2.28-2.32 s (less GPU work). Joining runs within a page (one call per flush, 380 MB) measured: same CPU total, wall 2.56-2.58 s, and not exact by construction - dropped.
  - Muted drive A/B r11 + r12 (g15 = pushed 4c33561, g19 = this): GsGpu 0.24-0.25 -> 0.21-0.23 cores, Mesa gdrv0 threads 0.032 -> 0.050 (corrected 12-20; first written as 0.08 -> 0.13, which double-counted the two same-named threads), process totals 1.05-1.13 vs 1.07-1.16 (no net CPU change), GPU busy (card1 gpu_busy_percent, 70-140 s) 67.7/69.3% -> 66.0/66.0%, speed 100%, no new log lines. Net: GPU load -2.5 points and the overwrite bug gone, CPU neutral.
  - VCS boot (same runtime + the VCS generated code and VU set from gps-vcs-src, scratch build `vcsb`, 3600 vsyncs, empty config/card, muted): logos, title, opening cutscene, gameplay ("Take Sgt. Martinez's bike", the replaced key-prompt art drawn), 98-100% speed, no errors, interpretedVu1Calls=0. Screenshots against the 12-19 VCS build: mean pixel difference 0.00 at 600/1200, 0.45-1.05 at 3000/3600, 10-20 at 1800/2400 (same palm scene, camera further along: the cutscene timing drift seen in earlier VCS checks).
- Mesa threading re-check (owner request 12-20, after `1d09437` pushed), NOT ADOPTED, no code change:
  - The game has no glthread: no `gl0` thread in any drive run, and `mesa_glthread=true` does not start one (the GsGpu context is a shared GLX context, gl_context.cpp). `mesa_glthread=false` is therefore a no-op. gs_replay does run glthread (`gl0` 0.02-0.03 s per pass), but it carries little work because most calls sync.
  - `GALLIUM_THREAD=0`, 4 interleaved muted drive rounds on g19 (r13 + r14, PS2X_GENLOCK=0, 70-140 s): GsGpu+gdrv0 0.285/0.265/0.255/0.260 -> GsGpu alone 0.286/0.245/0.240/0.237 cores (about -0.015); GPU busy 64.3-67.0% -> 65.6-68.0% (about +2 points); speed 100% in all; same 4 known prompts_rt FILEIO warnings in every log; the only sub-99% speed samples are the loading dips at vsync ~296 and ~1191 in every configuration. Gain is within noise and costs GPU busy; matches the earlier round above. Not adopted.
  - Method note: bench2.sh's per-thread list joins /proc samples by thread name, so two threads with one name (the two `gdrv0`) are cross-joined and overstated. Sum by name before joining (done for the figures here).
- GsGpu VRAM block overlay (owner OK 12-20 "start the renderer work"), COMMITTED (not pushed). Files: gs_gpu_renderer.cpp/.h only (within this section's claim). Finding that started it (gs_replay gscap_6000, 2 passes, PS2X_GS_GPU_TIMERS with the new PS2X_GS_GPU_TIMERS_FRAMES=50): GPU draw time per present is nearly resolution-independent (7.36 ms at 1x, 7.98 at 2x, 10.0 at 4x); a temporary switch that skipped only the glNamedBufferSubData VRAM writes of uploads (wrong textures, same draws) gave draw 7.31 -> 1.19 ms, GsGpu 0.72 -> 0.47 s, gdrv0 0.15 -> 0.03 s, wall 5.08 -> 3.08 ms/present. Skipping the compute transfers, CLUT uploads, memory barriers or resolves changed nothing; PS2X_GS_GPU_COMPUTE_TRANSFERS=1 is much worse (transfer 9.3 ms). Each upload writes the VRAM buffer that the previous draw still reads, ~2000 times a present, and the driver serializes on it. In game at 4x: [gs:gputime] draw ~18 ms/present, ~2050 NamedBufferSubData and ~2000 DrawArrays per present. Plan: whole-image uploads write their blocks into a persistent ring (from the CPU copy, the same data the exact-block path sends today); draws read those blocks through a per-draw window table (DrawParams); VRAM gets them back in one update before any other VRAM user, on readback/re-upload, or when the window or ring budget runs out. PS2X_GS_GPU_NO_OVERLAY=1 keeps today's path.
  - Evidence. Replay gates (gs_replay, scale 3, overlay on vs PS2X_GS_GPU_NO_OVERLAY=1): identical vramHash on all three captures and equal to the references (gscap_6000 2c462531461f2c8f, 15636 0c0105780e3a351b, 9995 fb34b94a44efbdfc), identical draw/resolve/load/transfer counts. gscap_6000: 279,741 overlay uploads, 4,232 write-backs (from one VRAM update per upload), 64,472 table snapshots; GsGpu 0.49 -> 0.36 s, gdrv0 0.07 -> 0.01 s, wall 6.36 -> 4.29 ms/present. Presented frames (PS2X_GS_GPU_SYNC_PRESENT=1, GS_REPLAY_FRAMES; still timing-dependent): 65 of 67 full-size overlay frames are byte-identical to an old-path frame; the other two (121, 123) differ only on the character's outline and a moving figure outside the window, i.e. a different moment, not a texture.
  - Live muted drive A/B r15 (g19 = 1d09437 build, o1 = this; 2 interleaved rounds, PS2X_GENLOCK=0, 70-140 s): GPU busy 65.6/66.1% -> 35.8/34.3%, card power 62.7/62.6 -> 47.6/46.6 W, process cores 1.06/1.05 -> 1.06/1.01 (gdrv0 0.05 -> below 0.02; GsGpu unchanged 0.21-0.22), speed 100%, same 4 known prompts_rt warnings and the same two loading dips in every log. [gs:gputime] at 4x: busy 20.4-20.6 -> 6.2-9.1 ms/present (draw 18.4-18.6 -> 4.8-7.0). Screenshot drive (PS2X_SCREENSHOT_VSYNC_EVERY=1200): mean pixel difference 0.00-0.69 against g19 (the usual timing range).
  - VCS (scratch build vcsb with this runtime, vcs_boot_shot.sh 3600 vsyncs): exit 0, 98-100% speed, interpretedVu1Calls=0, reached "Take Sgt. Martinez's bike" with the prompt art drawn; screenshots 0.00 at 600/1200, 2.3-8.2 later (HUD clock 06:50 vs 06:49: timing).
  - Also: PS2X_GS_GPU_TIMERS_FRAMES=<n> sets the [gs:gputime] report interval (gs_replay passes have ~62 real presents).
  - TEST REQUEST (owner): play on the laptop build; nothing should look different, GPU load should be much lower.
- Windows test package for the owner's laptop (owner request 12-20), BUILT, not published: stories merged into release-native-windows (rel-check 8b420fc, clean merge, local only). make_release.sh lcs windows/linux, VERSION=0.1.16-test1, SOURCE_REVISION stories-v0.1.15-113-g8b420fc, in /mnt/2TBSSD/tmp/claude-vcs/rel0116t-dist (Windows .zip 11.4 MB, .7z 9.0 MB; no disc/ELF/generated files). Linux bundle --prepare from /mnt/2TBSSD/tmp/lcs.iso (taskset 4 cores): exit 0, recompiler 634/590 as before; its runner: 100 s muted drive at 98-100%, 4 known warnings, interpretedVu1Calls=0, screenshots equal to the dev build (0.00-0.14). Windows runner cross-built from that tree (llvm-mingw 20241217, PS2X_VU1_PROGRAMS=build/vu1, -j4) and run under Wine (proton-cachyos, muted, 4900 frames): exit 0, 96-100% speed, no error lines, gameplay frames correct, [gs:gputime] draw ~1.8 ms/present at 1x. Not uploaded to Google Drive: no Chrome browser connected to the extension and the Drive connector cannot carry a 9-11 MB binary; sent to the owner as a conversation attachment. TEST REQUEST (owner): RecompLauncher > Settings > Developers > Add a build (the extracted folder), let setup build it, play; nothing should look different, GPU load lower.
- Where this leaves the 3x goal: ~2.0 -> ~1.08 cores (1.85x). The remaining items in the profiles are each 1% of the total or less; another large step needs a structural project: VU program functions small enough for register allocation (Vu1Worker is ~0.29 cores of VU code), a renderer with per-draw parameters to cut GL draws and driver work (PS2X_GS_MERGE_TEST bounds it), or translator work on the generated EE code.

## 2026-12-19 (Claude): EE game thread - profile, then cut its cost - DONE (committed locally as d8d8f53, 46a5718, 25b64ed, 2d18c1b, a78eb88; pushed 12-19 to vcs-recomp `stories` (owner OK); claim released; was CLAIM: `ps2xRuntime/src/lib/ps2_runtime.cpp` (executeVU0Microprogram, dispatchGuestBranch, lookupFunction, eeCheckpointDue), `ps2xRuntime/include/ps2_runtime.h`, `ps2xRuntime/include/ps2_runtime_macros.h` (guest GPR access macros), `ps2xRuntime/src/lib/vu/ps2_vu1_core.cpp` (execute, run, reset), `ps2xRuntime/include/runtime/ps2_vu1.h`, `ps2xRuntime/src/lib/Kernel/EeScheduler.cpp` + `include/runtime/ee_scheduler.h` (checkpointDue, accountCycles, the perf log VU fields); `ps2xRuntime/src/lib/ps2_memory.cpp` + `include/runtime/ps2_memory.h` (writeIORegister's DMA chain walk, takeVif1ChainBuffer; claimed 12-19 after the VU1 round released them); `ps2xRuntime/tools/vu1_replay.cpp` (reads the VU run counters through ps2VuRunTotals); `ps2xRuntime/include/runtime/ps2_address.h` (Ps2IsSpecialAddress fast path); builds in a private copy under the session scratchpad)

Owner decision 2026-12-19: after the VU1 worker round, profile the game thread (0.37 of ~1.38 cores in the drive benchmark, unchanged since 12-18 and never profiled).

Profile (built-in sampler on the drive benchmark, frames 4200-8400; HEAD 1b27f0e: 25.5k game-thread samples): generated code ~50%; VU0 calls (VCALLMS, ~200k/s, run on this thread) ~24%; writeIORegister + memcpy 6-9% (DMA chain walk); checkpointDue + accountCycles + processPendingEvents ~5.7%; dispatchGuestBranch + lookupFunction ~4%; VBlank spin sub_002D9360 ~3%; non-inlined memory helpers (Ps2IsSpecialAddress, translateAddress, Ps2FastRead32, ps2TraceGuestWrite) ~2.5%.

Changes (committed; pushed 12-19 to vcs-recomp `stories`):
- `ps2_runtime_macros.h`: guest GPR reads and writes are scalar 4/8-byte accesses (GPR_VEC: two 8-byte loads, kept apart under GCC/clang by an empty asm). Generated code stored the low half with an 8-byte `movlpd` and often read the register back with a 16-byte `movdqa`: a load the store buffer cannot forward, ~12 cycles each, all over the hot functions. sub_002A02F0: 538 `movlpd` -> 0, 28.4k -> 24.7k asm lines.
- `ee_scheduler.h` / `EeScheduler.cpp`: checkpointDue's common case is inline (one add, one compare with `m_fastCheckLimit`, the first cycle at which anything can be due: next timer/IOP sync, next deadline, slice end; 0 while an event, a stop or a host call is pending - any thread that raises one stores 0, seq_cst, and refreshFastCheckLimit re-checks after publishing). accountCycles counts unsynced cycles from `m_lastSyncCycle` (was a function static). A missed flag could at worst wait for the next sync (4096 cycles, ~14 us).
- `ps2_runtime.cpp`: dispatchGuestBranch reads the function-table entry once (hasFunction and lookupFunction each read it: one cache miss each for a cold call site); lookupFunction's debug hooks split out (noteGuestDispatch).
- VU0 path (`executeVU0Microprogram`, `ps2_vu1_core.cpp`, `ps2_vu1.h`): resetCycleCounters instead of reset (copyVu0ContextToState and execute redo the rest); the compiled entry is looked up once; resetScheduler skips the write queues and latest-write sequences (~2.3 KB) when only compiled code ran since the last clear; run() switches the rounding mode with inline MXCSR / x87 CW reads and writes only when they differ (was fegetround + 2x fesetround per run; fallback kept for MSVC); per-unit VU run counters on their own cache lines, timed with rdtsc (the game thread and the VU1 worker shared one line, and VU0 runs were counted in vu1End/Budget/Continue). `ps2VuRunTotals(unit)` replaces the externs (perf log, vu1_replay).
- `ps2TraceGuestWrite`: the bool-write logging is out of line (ps2LogGuestBoolWrite), so the store helper inlines.
- `ps2_memory.cpp`: the DMA chain walk sizes its buffer from the channel's recent chains (largest, forgotten 1/32 per chain, capped at the pool's 8 MB): the hot loop in writeIORegister (~760 samples) was vector growth copying what a chain had gathered, after operator new - chains started from an empty buffer or one a small chain had used. GIF/VIF0 chains no longer take VIF1 pool buffers (they never came back). Now ~106 samples there.

Evidence:
- Drive benchmark, interleaved x2, display sync forced off (PS2X_GENLOCK=0; bench.sh cores over 70-140 s): l11 (HEAD) 1.40/1.39 cores, GameThread 0.37/0.37 -> g2 (VU0 trim + counters + GPR macros) 1.31/1.34, 0.32/0.32 -> g3 (+checkpoint, dispatch) 1.32/1.32, 0.31/0.31 -> g4 (+VU queues, rounding, trace write) 1.30/1.32, 0.29/0.30. Other threads unchanged (GsFrontend 0.24, GsGpu 0.29-0.30, Vu1Worker 0.42-0.44). Speed 100% in every run, no low intervals.
- g5 (+chain buffer) profile, same frames: 18.7k game-thread samples (-27% vs 25.5k at HEAD), GameThread 26-28% in the perf log (that run had display sync locked), 0 late frames, no errors or chain warnings.
- vu1_replay (new runtime vs this morning's HEAD build): LCS gameplay and baseline mismatches=0, gifHash 38ed53807e0afe53 / 322889146361b003, cycles 76062940 / 20421450, identical. VCS (vcs-loop2 set) vu1_capture 1-3: mismatches=0, 3c42eaafadab3afc/16010409, 5753baed70637022/26271852, fc814e756f431672/21901554, identical.
- Memory/VIF unit tests 52/53 (the known STCYCL skip-mode failure, as before); VIF differential test final hash f676fecb7a4a24ef unchanged.
- Windows: the changed runtime files compile with llvm-mingw clang (rel-wincheck flags, -fsyntax-only); a test TU using the GPR macros compiles to movq/punpcklqdq with no movlpd. vu1_replay does not build for Windows (ucontext.h), as at HEAD.
- VCS boot: see "VCS check" below (done after the second pass). Owner play test of LCS still open.

Second pass (g5 profile: VU0 programs ~12%, VU1Interpreter::run ~4%, dispatchGuestBranch ~4% + noteGuestDispatch 1.6%, writeIORegister 4.6% + its memcpy 3.8%, non-inlined memory helpers ~4%, eeCheckpointDue call 1.8%, VBlank spin 1.1%), committed locally:
- Guest memory helpers always inline (`PS2_ALWAYS_INLINE`: PS2Runtime::isSpecialAddress, Ps2IsSpecialAddress, Ps2FastRead/Write*): in the largest generated functions GCC hit its growth limits and called out-of-line copies for every load and store (sub_002007B0: 308 calls of Ps2IsSpecialAddress, 221 of the fast helpers; now 0). Ps2IsSpecialAddress returns at once below 0x10000000 (no special range starts lower; static_assert). The wrap-past-the-end-of-RAM path is a cold out-of-line template. The binary grows 87.8 -> 102.3 MB.
- `eeCheckpointDue` inline in generated code: PS2Runtime holds pointers to the scheduler's cycle count and fast-check limit, so a backward branch is an add and a compare, not a call (which also made loops spill registers).
- noteGuestDispatch (every guest call): one flag test and the history push inline; the debug watches out of line (inline they gave every call a big frame and a stack-protector check).
- VU runs: the x87 rounding is set only on the exact FMAC path (the only long double code); MXCSR still switches per run on the game thread, but the VU1 worker stays in VU rounding (ps2VuUseVuRoundingOnThisThread), so its runs switch nothing; run timing (rdtsc) only when read (PS2X_PERF_LOG or vu1_replay, `g_ps2VuRunTiming`); the counters are a load and a store, not locked adds (one writer per unit).

Evidence (second pass):
- Drive benchmark, interleaved x2, display sync off: g5 (first pass) 1.28/1.37 cores, GameThread 0.29/0.30 (the 1.37 run was high on every thread) -> g6 (inlined helpers, dispatch bookkeeping, VU rounding/timing) 1.24/1.22, 0.24/0.23 -> g7 (+inline checkpoint) 1.24/1.21, 0.23/0.23. Speed 100%, no low intervals. Day total: HEAD 1b27f0e 1.40 cores (GameThread 0.37) -> 1.21-1.24 (0.23).
- g6 120 s smoke: no errors, 100%, 0 late.
- vu1_replay with the new runtime: LCS gameplay/baseline and VCS captures 1-3 mismatches=0, gifHash and cycles identical to the values above. Memory/VIF tests 52/53 (same set); VIF differential hash f676fecb7a4a24ef.
- Windows (llvm-mingw, rel-wincheck flags): changed runtime files compile; the macro test TU compiles with no calls left.
- Still owed: owner play test (LCS, and VCS if a VCS build is made from these commits).

VCS check (a78eb88 runtime with the VCS generated code from `gps-vcs-src/ps2xRuntime/src/runner` and its VU set `gps-vcs-src/build/vu1`; Release, LTO; built in the session scratchpad):
- Bounded boot, empty config and memory card, display sync off, 3600 vsyncs with a few presses (cross/start): boots through the logos, title, opening cutscenes into gameplay ("Take Sgt. Martinez's bike"), 96-100% speed (100% at the end), no errors, interpretedVu1Calls=0.
- Same boot built at this morning's HEAD (1b27f0e, same generated code and VU set): the same scenes at the same vsyncs (screenshots every 600 vsyncs: mean pixel difference 0.00 at 600 and 1200, 1.5-16 later where the camera/cutscene timing drifts a little), the same compiled VU1 call counts (~100k per 5 s). So today's commits change nothing visible in VCS.
- Against the 12-05 VCS build (`gps-vcs-src/build`), both of today's builds show a brighter, cyan-yellow sky and a shifted cutscene timeline, and half the VU1 calls per 5 s (the latter from the 12-19 VU1 worker commits: loop copies across segment cuts). Not a renderer change: GS captures of the opening palm scene (12 + 10 presents, from the 12-05 and new builds) replay to the same VRAM hash and byte-identical presented frames through the 12-05 gs_replay (built from the `gps-vcs-src` sources) and the current one. The game sends different GS input at the same vsync (timing, so weather/time-of-day state). A gameplay capture (presents 3420-3426) replays black in both replay builds alike: a replay limitation for that scene, not investigated.
- LCS cross-check, same method: drive run screenshots every 1200 vsyncs, l11 (1b27f0e) vs g7 (a78eb88): mean pixel difference 0.00-0.57 up to vsync 9600, 2.18 at 10800 (driving).
- All test runs from now on are silent (`PS2X_NO_AUDIO=1`, owner request: the sound startles them). That also removes the audio output thread, so CPU numbers measured from now on are not comparable with the earlier totals in this document: A/B both sides muted.
- Build hazards found on the way: `/mnt/2TBSSD/tmp/claude-vcs/gps-vcs-src` is a copy of the `PS2Recomp-stories` worktree including its `.git` file, so git commands run there act on the `stories` branch's index and HEAD (a commit from there would put its stale files on `stories`). `/mnt/2TBSSD/tmp/claude-vcs/stories-build` builds this repo's `src/runner`, whose `register_functions.cpp` is a 438-byte placeholder: its ps2EntryRunner (12 MB) contains no game code. A build from a `git archive` of this repo also needs the untracked `ps2xRuntime/include/ps2_recompiled_functions.h` and `ps2_recompiled_stubs.h` copied in.

What is left on the game thread is a long tail: VU0 programs (~12%, flat inside, flag liveness already done), the DMA chain walk and its data copy (~8%), dispatchGuestBranch (~4%, its largest single cost the function-table miss), and generated code with no instruction above a few samples.

## 2026-12-19 (Claude): VU1 worker thread - profile, then cut its cost - DONE (committed locally as 1ef3f4c, 1b27f0e; pushed 12-19 to vcs-recomp `stories`; claim released; was CLAIM: `ps2xRuntime/tools/vu1_recomp.cpp`, `ps2xRuntime/src/lib/vu/ps2_vu1_jit.h`, `ps2xRuntime/src/lib/vu/` `ps2xRuntime/src/lib/ps2_memory.cpp` (VIF1 worker loop, VIF1 chain buffers, GS work queue) and `ps2xRuntime/include/runtime/ps2_memory.h`; `ps2xRuntime/src/lib/ps2_vif1_interpreter.cpp` (UNPACK loops); builds in `/mnt/2TBSSD/tmp/claude-vcs/stories-lcs` (vu1_recomp, vu1_replay, ps2EntryRunner) and a private copy under the session scratchpad; generated sets go to new folders)

Owner decision 2026-12-19: profile the VU1 worker in the running game and go after where its time goes. It is now the largest thread: 0.64 of 1.65 cores in the LCS drive benchmark.

Profile (built-in sampler `PS2X_PC_SAMPLE=<file>,4200 PS2X_PC_SAMPLE_VIF1=1` on the drive benchmark, frames 4200-8400, 44k samples; thread CPU timers fire at most once per ms, so ~1 kHz). Samples inside one program were mapped to VU pcs by compiling that generated file again with `-g` (same code, same function size) and `addr2line -i` (scratchpad `prof3.py`); callers of leaf functions from `<file>.callers` (`callers.py`):
- VU1 programs 66% of the worker; `vu1p_99ffa1fa545a1fc6` alone 50%. Inside it, the loop 0xa68-0xac8 (14 pairs, delay slot 0xad0) about half, the loop at 0x1160 (versioned 12-18) about 15%.
- `processVIF1Data` 9.3% + unpack 0.9%; memcpy 3.7% (submitGifPacket, VIF unpack, xgkick); malloc internals ~4% (nm shows them as `__default_morecore`: libc's internal functions have no exported names) plus lll_lock wake/wait 1.8% called from them (arena lock contention); GS hand-off (enqueueGsWork, cond signal, mutex) ~4%; VU runtime glue (advanceTo, progressXgkick, lookupCompiled, run, resetScheduler, commitSlow, regionChunks) ~6.5%; fesetround/fegetround 1.2%.
- Why the 0xa68 loop had no steady copy: its body crosses a region segment cut (one upload ends at 0xa90, another starts there), so the fallthrough into 0xa90 and the back edge check the region's chunks, and 0xa88 is a jump entry. Neither needs to stop versioning: outside entries only reach the original copy, and the copy can keep the check.

Changes (committed; pushed 12-19):
- `vu1_recomp`: loop bodies may contain jump entries and branch targets, and edges that check the region's chunks (the steady copy keeps the check, to its own label, `goSteady`); only edges that leave compiled code stop a loop. A steady copy does not treat an original-copy entry as a reason to drop or flush deferred marks. LCS 19 -> 30 loops (411 pairs), VCS 17 -> 29 (452). The 0xa68 loop's steady copy has 1 stall check (the DIV's Q, a real dependency) instead of 7. `VU1_RECOMP_NO_LOOP_COPY=1` still gives the pre-12-18 output byte for byte.
  - vu1_replay, interleaved x3: LCS gameplay 5.05-5.28 -> 4.81-4.82 us/call, baseline 4.62-4.67 -> 4.44-4.45; VCS vu1_capture 4.94 -> 4.86, capture2 8.37 -> 8.23, capture3 5.85 -> 5.73. mismatches=0 and unchanged gifHash/cycles on all five captures.
  - `lcs-vu-avx` is now this set (the 12-18 set kept as `lcs-vu-avx.loop1`).
  - Tried and dropped: storing pending marks only on the leave path of a chunk-checked edge (no measurable change).
- `ps2_memory`: the GS work queue is a vector swapped whole with the frontend's batch (the deque allocated and freed nodes across the two threads); the frontend keeps up to 8192 finished packet buffers for the worker instead of 64 (with 256-packet wake batches most buffers were freed on the frontend and allocated again on the worker); VIF1 chain buffers come back from the worker to the EE through a small pool (16 buffers of up to 8 MB; `takeVif1ChainBuffer`), so a batch is no longer a large allocation on the EE and a free on the worker.
  - First pool sizes (8192 GS buffers, 16 chain buffers) cost 60-240 MB more resident memory by the end of the run; cut to 1024 GS buffers of up to 64 KB and 4 chain buffers of up to 8 MB: +20-45 MB (715/744 vs 696/698 MB at 150 s).
- Live A/B (bench.sh, interleaved, 12-18 build `game.l2` = batching + first loop copies vs this build), cores over the 70-140 s window:
  - first pool sizes: 1.51 / 1.49 vs 1.76 / 1.62.
  - final pool sizes: **1.51 / 1.49 vs 1.62 / 1.65** (about -8%). Vu1Worker 0.55 / 0.53 vs 0.64 / 0.63 (-15%), GsFrontend 0.24 / 0.24 vs 0.27 / 0.28, GsGpu 0.30 both, GameThread 0.36 vs 0.36 / 0.37. Speed 100% in all runs, interpretedVu1Calls=0, the same log warnings as the old build.
  - Since the start of 12-18 (HEAD 5f42db8, 1.87 / 1.74 cores): about -17%.
- Not run: VCS live (same runtime; its VU1 sets pass the replay gate), the Windows build. TEST REQUEST (owner): play on the next build.

Second round (committed; pushed 12-19):
- Re-profile after 5412fa6 (38k samples): malloc internals 3.3% -> 0.2%, the lock wake/wait entries gone. In `vu1p_99ffa1fa545a1fc6` the two steady copies now hold ~56% of its samples. An instruction-level view (scratchpad `annot.py`: objdump of the `-g` object with the sample counts) showed the 0x1160 loop's vf2 check stalls one cycle every iteration and so takes `J::stall`'s slow path: a call to `VU1Interpreter::advanceTo` per stall.
- `ps2_vu1_jit.h` `J::stall`: a stall that ends before the next commit cycle, inside the budget, with no XGKICK transfer in progress, just moves `cyc` on (what advanceTo's quiet jump does; nothing it commits could change the operands' readiness). vu1_replay, interleaved x3: LCS gameplay 4.86-4.92 -> 4.23-4.28 us/call (-13%), baseline 4.50-4.51 -> 3.82-3.84 (-15%); VCS vu1_capture 4.93 -> 4.33, capture2 8.47 -> 7.40, capture3 5.79 -> 4.93. mismatches=0, unchanged gifHash and cycles on all five captures.
  - Live A/B (interleaved, vs 5412fa6's runner): 1.49 / 1.44 vs 1.47 / 1.52 cores; Vu1Worker 0.49 / 0.47 vs 0.55 / 0.55 (-13%), GameThread 0.38 / 0.37 vs 0.35 / 0.36 (within run-to-run noise), speed 100%, interpretedVu1Calls=0. Profile after it: 33.4k worker samples vs 38.2k over the same frames (-12.5%); advanceTo no longer in the list.
- `ps2_vif1_interpreter.cpp`: the general UNPACK loops (VIF0 and VIF1) keep `writeIndex % wl` and `/ wl` as counters instead of dividing per vector. No measurable change (the loop's time is its per-lane mask handling, see below); kept as the simpler loop. Memory/VIF unit tests (`register_ps2_memory_tests`, linked on their own because the full ps2x_tests link wants ps2_analyzer_lib): 52 passed, 1 failed, the same as HEAD.
- **Pre-existing bug found (not changed, not perf):** the V4-32 fast path in `processVIF1Data` (a plain copy when there is no mask and `cl >= wl`) also takes skip mode (CL > WL), where the hardware leaves CL-WL vectors untouched after every WL written; it writes them contiguously. That is the failing unit test "VIF STCYCL skip mode advances destination by CL when CL>=WL"; it dates from the runtime import (ac83d17). Fix: `cl == wl` for that path. Not yet checked whether LCS or VCS ever unpack V4-32 in skip mode.
- Looked at and left: `fesetround`/`fegetround` per VU1 run (1.2% of the worker). The interpreter and the slow FMAC paths compute in `long double` (x87), so the x87 control word has to follow the VU rounding mode as well, and keeping the worker thread in that mode between runs would change any other float code on it.

Third round (committed; pushed 12-19):
- Census (`PS2X_VIF_UNPACK_STATS=1`, new: VIF1 UNPACK commands/vectors by path, format, mask, mode and write cycle every 1200 frames): per 1200 frames of the drive, the general per-vector loop got masked V2-8 and masked V3-16, CL = WL = 1, STMOD none (1.77M commands, 75M vectors each, always in pairs), and masked V4-32 (0.3M vectors). Linear path: V4-5 (65M), V3-8 (10M). Copy path: V4-32 with CL = WL = 1 only, so the V4-32 skip-mode bug above does not arise in these LCS scenes.
- `ps2_vif1_interpreter.cpp` `unpackMasked`: masked UNPACK with CL == WL and STMOD none/offset (difference mode stays on the general loop). Each field's source (data, ROW, COL[row], keep) is a lane mask per write-cycle row; SSE4.1 decode (`decodeUnpackVector`; the runtime already requires SSE4.1, sse2neon on ARM) and one blend per vector. The source bytes are put together in a register (`loadUnpackBytes`): a 6-byte copy into a zeroed uint64_t went through the stack as narrow stores that the 8-byte load could not forward from, a stall per vector that made the first SSE version of V3-16 twice as slow as the scalar one.
  - Differential check (scratchpad `vifdiff.cpp`, linked against the runtime): 300k random STCYCL/STMASK/STROW/STCOL/STMOD + UNPACK packets (all formats, masked/unmasked, CL == WL and not, all modes, USN, FLG); the running hash of VU1 data and ROW is identical with and without `PS2X_VIF_GENERAL_UNPACK=1` (general loop only), and a deliberate 1-bit error in the COL lanes changes it. Memory/VIF unit tests: 52 passed, 1 failed, as before (the skip-mode test).
  - Worker profile: processVIF1Data + the masked paths 1.76k samples vs 4.4k for processVIF1Data alone.
- `ps2_memory.cpp`: the producer (the VU1 worker) gathers GS work in `m_gsLocal` and takes the queue lock once per 32 packets (`publishGsWork`); anything but a packet (a batch's end, the PATH3 flush) is published at once with what came before it. Nothing waits on a single packet: PATH3 waits for the batch's end (waitForAsyncVif1), and the worker never waits on the frontend except for queue space. `submitGifPacket` builds the packet in `m_gsLocal` in place: moving a just-filled item reloaded its buffer pointers right after they were stored, a load that could not be forwarded and so waited for the packet copy's stores to drain (0.9k samples on that one instruction). Producer buffer reserve 16 -> 64 to cover a publish batch.
- Worker samples over frames 4200-8400: 33.4k (1ef3f4c) -> 30.3k (-9.4%).
- Live A/B (interleaved, vs 1ef3f4c's runner): **1.40 / 1.37 vs 1.43 / 1.43 cores**; Vu1Worker 0.44 / 0.43 vs 0.47 / 0.47, GsFrontend 0.24 vs 0.25, GsGpu 0.29 both, GameThread 0.37 vs 0.36. Speed 100%, interpretedVu1Calls=0, the same four FILEIO warnings, RSS 714-762 vs 725-738 MB.
- Measured and parked: `vu1_recomp` steady copies re-normalize registers the loop never writes on every iteration (seven `J::N4` in the 0xa68 loop). Upper bound (those N4 removed by hand in one program, vu1_replay): -1.7% VU time, so all 30 loops would be ~3-4% of VU time; a steady copy cannot treat vf7 as normal at its head because the original copy is entered at 0xa88 (past the write at 0xa80) and its back edge feeds the steady head.
- Other candidates seen: `resetScheduler` clears ~2-3 KB of pipeline state per VU1 run with memset (~1% of the worker; the sampler shows libc's unexported memset as `memcpy@GLIBC`); GIF packet copies into pooled buffers (~3%, lines last touched by the frontend's core); fesetround (see below).

## 2026-12-18 (Claude): graphics batching, then VU1 hot-loop versioning - DONE (committed, pushed 12-19 to vcs-recomp `stories`; claims on the GS files, gs_backend.h, gs_replay.cpp and vu1_recomp.cpp released)

Owner decision 2026-12-18: graphics batching first (fewer per-primitive commands from the GS frontend, fewer GL draws), then the VU1 hot loop. Harness: an LCS GS capture replayed with `tools/gs_replay` on the GPU backend; output checked by VRAM hash and dumped frames, CPU by per-thread time.

Findings (capture `gscap/lcs_apt.bin`: 120 frames of the apartment scene, 1.75M records; replay with texture packs off via `PS2X_MODS_DIR=<empty dir>` because async pack loading makes the VRAM hash vary between runs):
- 7.4M primitives reach the renderer per pass (~59k a frame) but only 126.5k GL draws (~1000 a frame, ~59 primitives each). 110.7k state changes.
- Why draws end (private instrumented copy): 118.5k at a texture transfer (94%), 7.7k at a draw-key change, 188 at CLUT loads, 91 at presents. LCS uploads each texture to the same VRAM slot (dbp 13592, CLUT at 13584) just before the draw that uses it, so a draw cannot be merged past the next upload without versioned textures. Merging draws across transfers (the earlier "L2" idea) is a texture-cache project, not a batching change; not started.
- So the batching done here is the per-primitive path ("L1"): no visual change possible by construction.

Change (committed, see the commit after 5f42db8; default on, no setting):
- `GSRasterBackend::SubmitDraw(batch, stateChanged)` (default: `Submit`). The GS frontend keeps the draw state of the last primitive and rebuilds it only after a register write that can change it (`m_drawStateDirty`: every register except vertex/image data; PRIM only when the decoded value changes; reset; backend swap). The half-height field-offset test reads privileged registers and is checked per primitive.
- `GSGpuBackend`: skips the member-wise state compare when the frontend says nothing changed; primitives with one state become one `SubmitRun` command whose vertices go into a vertex stream that travels with the command batch (`m_pendingVertices` -> `m_queueVertices` -> render thread), so no allocation per run. Queue bound also counts vertices (1M). With `PS2X_INTERP_GEOM=1` (pairing) the old one-command-per-primitive path is kept.
- `gsgpu::Renderer::submitPrimitives`: one key check per run, then the same `appendPrimitiveTo` per primitive; points/lines, the CPU path and the geometry-interpolation modes loop over `submitPrimitive` as before.
- `tools/gs_replay`: `GS_REPLAY_PROFILE` also writes `<file>.maps` (mappings + profileHandler address) so samples in libc/driver can be attributed.

Evidence so far:
- Replay, 3 passes: vramHash 88d160eee9d1474f on every pass for both builds; draws/resolves/loads/barriers identical (126543/14090/879/63/8267 per pass).
- Replay CPU (GS_REPLAY_PROFILE, 5 passes, process-wide samples): 5323 -> 4762 (-10.5%). Submit 470 -> SubmitDraw 168, flushPendingLocked 228 -> 54, vertexKick 467 -> 266 samples. A first version with one heap vector per run was no better overall (memcpy/malloc growth); the shared stream fixed that.
- Replay of the second capture (`lcs_drive.bin`, menus): vramHash a77ebf5fdab67dfb and identical counts for both builds. `PS2X_INTERP_GEOM=1` replay: same hash as without it, both builds.
- Live A/B (bench.sh: LCS drive script, cores over the 70-140 s window; base = HEAD 5f42db8 built in the private tree with the same `lcs-vu-avx` programs, interleaved):
  base 1.87 / 1.74 (GsFrontend 0.39 / 0.39, GsGpu 0.36 / 0.34); batching 1.65 / 1.63 (GsFrontend 0.28 / 0.27, GsGpu 0.31 / 0.30), plus an earlier batching run of 1.56. About -10% whole-game CPU: GsFrontend -30%, GsGpu -13%. Speed 100% in round 1 and 98% for both builds in round 2 (the display measured 58.7 Hz that round), so no slowdown.
- Not run: the Vulkan renderer (it takes the default `SubmitDraw` -> `Submit`, so it only gets the frontend half), the Windows build. TEST REQUEST (owner): normal play on the laptop build when the next build is made; nothing should look different.

VU1 hot loop: loop versioning in `vu1_recomp` (default on; `VU1_RECOMP_NO_LOOP_COPY=1` gives the previous output byte for byte):
- A loop closed by a conditional backward branch over a straight-line body that nothing else enters part-way (up to 64 pairs) gets a steady-state copy of its body (labels `Lv_<pc>`). Both copies' back edges go to it, so its head state is the merge of the back edges only; the original head also merges the loop's entry, often a jump entry (all registers possibly in flight, nothing known normalized). One budget check per iteration at the steady head (the original relied on its stall checks for that). Exits keep the real pcs.
- LCS set: 19 loops in 12 programs (233 pairs); VCS set: 17 loops (220 pairs). In the hot loop (0x1160-0x1180, `vu1p_99ffa1fa545a1fc6`) the steady copy keeps 1 stall check (vf2, a real 3-pair dependency) instead of 3, and drops the normalization of the loop's own results (vf2-vf4); the invariants vf29-vf31 keep theirs.
- vu1_replay, interleaved x3, LCS set built from the new generator vs `lcs-vu-avx`: gameplay 5.29-5.34 -> 5.18-5.22 us/call, baseline 4.89-4.93 -> 4.80-4.83 (about -2%), mismatches=0, gifHash/cycles unchanged (38ed53807e0afe53/76062940, 322889146361b003/20421450). VCS sets generated from SLUS_215.90 with the switch off vs on: vu1_capture 3c42eaafadab3afc/16010409, vu1_capture2 5753baed70637022/26271852, vu1_capture3 fc814e756f431672/21901554, mismatches=0 for both, 0-1% faster.
- `lcs-vu-avx` replaced by the new set (old one kept as `lcs-vu-avx.pre-loop`).
- Live (bench.sh, batching plus the new `lcs-vu-avx`, runner built in `stories-lcs`): 1.65 cores (GameThread 0.36, GsFrontend 0.28, GsGpu 0.31, Vu1Worker 0.64), 98% speed (display at 58.7 Hz), interpretedVu1Calls=0, no errors. The ~2% VU1 gain (~0.013 cores) is below what one 70 s live window resolves; the replay numbers above are the evidence.
- Not done (next VU1 step if wanted): carrying deferred ready marks across the back edge into the steady copy (4 mark stores per iteration in the hot loop) - needs the pending-mark state to be loop-invariant; estimated another ~2% of VU1.

## 2026-12-18 (Claude): VU1 register-based generator - DONE (negative result, opt-in only; claim released)

Owner decision 2026-12-18: start the register-based VU1 generator. Generated programs keep VF/VI/ACC in function locals instead of `VU1State`, so stores to VU memory and helper calls no longer force reloads; state goes back to `VU1State` at exits and around interpreter fallbacks. Gate: `vu1_replay` mismatches=0 with unchanged gifHash and cycle counts on the LCS and VCS captures.

Result:
- Implemented as a post-pass in `vu1_recomp` (`localRegisterPass`), **opt-in** with `VU1_RECOMP_LOCAL_REGS=1`. Default output is byte-identical to the current `lcs-vu-avx` set; `lcs-vu-avx` was not replaced.
- Hidden reader found: `fmac4`'s rare exact-recomputation path (`normalizeFmacResult` -> `VU1Interpreter::calculateFmacExactResult`) re-reads its operands from `m_state.vf` / `m_state.acc`. With locals that gave 400 mismatches (program `vu1p_5ea174881afe395a`, entry 0x7f0) until `fmac4`/`fmacFinish` got a defaulted `Spill` callable that the local pass uses to store VF/ACC first (cold path only). Any future register work in generated code must keep that rule; `execUpper`/`execLower` are the other readers (wrapped).
- With the fix: mismatches=0, gifHash and cycles unchanged on both LCS captures. Speed (same private build, -O2, interleaved x3): gameplay 5.19-5.30 (default) vs 5.50-5.56 us/call (locals), baseline 4.71-4.80 vs 4.97-5.02: **4-5% slower**. VI+ACC local with VF in memory: +1% (noise level). `-O3` for the program TUs: no change.
- Why: GCC keeps the 512-byte VF array on the stack in these very large single-function programs (no scalarisation, extra copies; hot loop 0x1160-0x1180: 49 -> 69 instructions, 24 -> 50 stack references). Even in the default build `cyc`, `budgetEnd` and the data pointer live on the stack (register pressure). VF/VI reloads from `VU1State` are not where the time goes; per-pair bookkeeping (stall checks, `endCycle` commit/XGKICK checks, branch-backup clears) and register pressure are.
- Replay profile (default build, gameplay capture): ~67% in compiled program bodies (`vu1p_99ffa1fa545a1fc6` 45%), ~22% replay GIF sink, progressXgkick / lookupCompiled / regionChunks / advanceTo 1-2% each.
- Shared `ps2_vu1_jit.h` changes (all default-neutral): `Spill` parameter (defaults to a no-op), `branchViL`, `clip` always_inline. Checked with the rebuilt stories-lcs replay on all four captures: LCS gameplay 38ed53807e0afe53 / 76062940 (x10), LCS baseline 322889146361b003 / 20421450 (x10), VCS 3c42eaafadab3afc / 16010409 (x3), VCS capture2 5753baed70637022 / 26271852 (x3); mismatches=0 everywhere.
- Next options for VU1 (none started): (1) loop versioning for the hot software-pipelined loop at 0x1160 (its head merges an unknown entry state, so it keeps stall checks); (2) fewer per-pair checks where the generator can prove nothing is pending (no flags queued, no DIV in flight, no XGKICK active); (3) splitting giant programs into smaller functions to cut register pressure. VU1 is about a third of the game's host CPU, so even 2x on VU1 is roughly a 15-18% whole-game cut.

## 2026-12-18 (Claude): host CPU/GPU load reduction, target 3x (CLAIM: build dir `/mnt/2TBSSD/tmp/claude-vcs/stories-lcs`; runtime scheduling/wait paths in `ps2xRuntime/src/lib/` (ps2_runtime.cpp, VBlank/timing, VU1 worker, GS GPU threads) and `ps2xRuntime/tools/vu1_recomp.cpp` as found; exact files listed as they are edited)

Owner goal: same game speed, about 3x less host CPU/GPU per frame. Step 1: measure per-thread split in a fixed Linux run (lcs_drive2.sh), separate waiting from work.

Progress (in progress, numbers from the apartment scene of lcs_drive2.sh, 70-140 s, desktop):
- Baseline host load ~2.0 cores: Vu1Worker 0.72, GsFrontend 0.43, GsGpu 0.37, GameThread 0.38 (CPU time from /proc, 70 s window).
- `dd37afc` VU1: deferred ready marks (vu1_recomp) + advanceTo jumping to the next commit. vu1_replay LCS gameplay 5.78 -> 5.33 us/call, mismatches=0, identical gifHash and cycle counts on LCS and VCS captures. `lcs-vu-avx` regenerated (old set kept in `lcs-vu-avx.pre-1218`).
- Ablations (replay): stubbing all stall/mark/range bookkeeping is an upper bound of 1.74x on VU1, not more; removing marks alone is not exact-preserving in general (its speed came from stalls no longer firing).
- `bd8956b`: GSGpuBackend::Command `blended` moved behind a pointer (only PS2X_INTERP_GEOM=1 allocates it): 264 -> ~144 bytes per queued primitive.
- PGO capture on Linux: the runtime's weak `__gcov_dump` is null in this link and the game process does not see the shell's /tmp. Working recipe: `GCOV_PREFIX=<dir> GCOV_PREFIX_STRIP=<n>`, then `gdb -p <pid> -batch -ex 'call (void)__gcov_exit()'` near the end of the run.
- Whole-game A/B on a quiet machine (cores, 70 s window; base = build of 8575f4b, A = dd37afc + Command change, B = A + Linux PGO):
  GL: base 1.77 / 1.86, A 1.77, B 1.70 / 1.89. Vulkan (renderer=vulkan, x4): base 1.78, B 1.70.
  Run-to-run spread (~0.1 core) is larger than any difference: **no measurable whole-game gain yet**; the
  first Vulkan reading of 1.55 was build-load noise. Vulkan moves the GPU thread's work onto GsFrontend
  (0.61-0.64) and saves nothing overall here.
- Conclusion so far: the load is spread over four threads with no hot spot; micro-work moves single
  components by 5-10%. A 3x cut needs structural projects (VU1 generator keeping state in registers /
  static timing, frontend-to-renderer vertex streaming instead of per-primitive commands, draw merging).
- Claim on `stories-lcs` build dir released. `lcs-vu-avx` holds the deferred-mark programs (old set in `lcs-vu-avx.pre-1218`).
- TEST PENDING: `PS2X_INTERP_GEOM=1` (frame interpolation) after the Command change - not run.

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

2026-12-03 Codex — claim game_overrides.cpp and ps2_achievements.{h,cpp} for save notifications and VCS retry false positives while using the save menu. Reserve LCS and VCS scratch runners. Owner log records native pass then save-menu mission flag edges and false retry.

2026-12-03 Codex — claim VCS autosave load path in game_overrides.cpp and VCS scratch runner. Read-only copies prove native ScriptSpace +0x2B8 selects spawn and +0xAA4 records autosave position. Changing the former on a copied save produced exact recorded position; +0xA98 and +0x23D4 controls did not. Native loader 0x25A348 copies and validates the script globals.

2026-12-03 Codex — reported Fort Baxter save reproduced on a copied card. The old native load placed Vic around world origin and into a fall, despite recording (-1648.87, -261, 14.53688). Changing only the native script spawn field on a diagnostic copy placed Vic exactly at the recorded position in both sampled frames. Added a VCS-only load hook at 0x25A348, gated on a successful native read and the exact autosave slot filename, to copy the saved position in memory. Manual slot, failed/unfinished load, zero, and nonfinite guards passed the isolated hook fixture. Native unmodified-file reload checks queued behind VCS link.

2026-12-03 Codex — first rebuild showed that VCS script-global loader yields at guest 0x2551A8, so a post-call write never ran. Moved the repair to the validated in-memory SCR block before calling the native loader; live debugger verification on the unmodified owner autosave returned the exact Fort Baxter coordinates in two snapshots. Compared stock safehouse exit and direct-spawn copies near Viceport. Both displayed outdoor geometry and rain. The direct diagnostic route reached roughly 200 m from the safehouse; a cross-district drive is pending owner validation. Recovered full /tmp by relocating generated fixed-group4 frames with a compatibility symlink, and used SSD scratch for the final link. Native final-builder reload tests queued.

2026-12-03 Codex — final VCS build and both native reload tests passed. Unmodified Fort Baxter and Viceport autosave copies returned to their recorded XYZ exactly in both settled RAM snapshots. Disk save bytes matched source copies. VCS uses its native direct exterior spawn for this fix. Viceport comparisons covered nearby daylight and rain, with the direct diagnostic route reaching about 200 m from the safehouse. Cross-district driving remains the owner check for deferred streaming issues such as those seen in LCS. VCS profile fix_tree_transparency=0; same F2 setting is available. Released VCS source and build claim. Evidence /tmp/vcs-autosave-check/owner-final and viceport-final.

2026-12-03 Codex — owner drove VCS after autosave reload and saw no LCS-style lighting or texture failure. Investigated extended draw distance read-only. Owner VCS settings were draw_distance=3, internal_scale=4. Native Viceport tests on both CPU and GPU measured the RenderWare far plane at 2000/6000 and active camera LOD factor 1/3. At 3x the skyline gains buildings/detail on both. Replayed the same 12-present captures for 1x and 3x through CPU and GPU plus 3x draw distance at GPU 4x internal resolution. Matching distant silhouettes across each pair and at 4x; local color and filtering differences remain. This checks the distance slider and the captured skyline, with the reported close-range asset swap still unlocated. Evidence /tmp/vcs-autosave-check/draw-distance-comparison.png and /mnt/2TBSSD/tmp/claude-vcs/vcs-distance-check.

2026-12-03 Codex — owner requested farther draw distance in both games. Claim the draw-distance rows in ps2_debug_panel.cpp, ps2_host_settings.cpp and game_overrides.cpp. Reserve both scratch runners for serialized builds and native 6x tests.

2026-12-03 Codex — raised the F2 draw-distance range and both runtime and config caps to 6x. LCS built and completed isolated GPU/native runs at 1x and 6x through guest VSync 4450. Opening outdoor camera samples ratio 1.0 and 6.0 against current environmental far clip, with LOD multipliers 1.333333 and 8.0. LCS build reservation released. VCS build and run still in progress. Evidence /mnt/2TBSSD/tmp/claude-vcs/stories-distance-6x.

2026-12-03 Codex — VCS built and completed its 6x outdoor Viceport GPU run at 4x internal resolution through guest VSync 3300. Both guest RAM samples read far clip 12000 and active camera LOD factor 5.99999. The VSync 3100 screenshot shows outdoor gameplay and the Viceport skyline. Both runner checks are complete and the source/build claims are released. Performance and streaming over longer drives at 6x remain unmeasured. Evidence /mnt/2TBSSD/tmp/claude-vcs/stories-distance-6x.

2026-12-03 Codex — claim shared game_overrides.cpp, ps2_debug_panel.cpp, ps2_host_settings.cpp and include/runtime/ps2_host_settings.h for distance-aware world-model selection and experimental high-detail preference. Reserve scratch runners for serialized builds and outdoor checks. VCS existing 6x captures show the world-model multiplier at 0x6F4CAC remained 1. LCS native model selection consumes the already-scaled 0x43BD60.

2026-12-03 Codex — built both Linux scratch runners. Added F2 Display > View > Prefer high-detail models (experimental), off by default. It prefers a resident detailed atomic in the native model group after a successful native visibility selection. Separate map LOD entities and textures have separate paths. VCS three world-model leaf routines now receive the slider scale at 0x6F4CAC for the duration of the call. GDB confirmed 6 inside the native VCS selector, with normal exit at guest VSync 3100. The GPU Viceport run reached outdoor gameplay and VSync 3300 with no high-detail substitutions logged in that scene. LCS opening and drive completed to VSync 4450 and 8100, with live substitutions for model 251 on the drive. Isolated exact-template fixture passed for both layouts, including disabled setting, missing highest detail, native visibility rejection, split model groups and restoration of the native VCS scale. Specific tree and lamp-post fade thresholds and long-drive performance remain unmeasured. Released shared file and build claims. Evidence /mnt/2TBSSD/tmp/claude-vcs/stories-world-lod-check.

2026-12-03 Codex — owner reported two VCS picture freezes with drawn FPS 0, host and game VBlank rates normal, audio continuing. Preserved original logs in /mnt/2TBSSD/tmp/claude-vcs/stories-vcs-freeze-check. Previous session: guest JALR at 0x25615C to misaligned script handler 0x418397 for opcode 0x2A7, followed by VU1 reserved instructions and exhausted budgets. The verified VCS ELF table word at 0x4C002C is 0x418398. Latest session closed with guest at 0x39EC80/RA 0x39EC94, in a render-object list loop, and lacks the earlier invalid call and VU1 evidence. No common cause established. Copied Fort Baxter save and current 3x draw distance and 4x internal scale for serial high-detail-on/off runs. Both completed to guest VSync 8500, with outdoor NPC/gameplay pictures continuing; the ON run logged live substitutions, neither reproduced the freeze. Scripted tests stayed on foot near Fort Baxter, so the reported drive is still unverified. Prepared capture-vcs-freeze.sh in the evidence directory using existing dispatch/guest-write watches at 0x4C002C, missing-target dump and rendering telemetry. Clean startup observed the expected 0x418398. No shared implementation files changed. Pending precise route or a failure capture.

2026-12-04 Codex — owner completed roughly ten minutes of VCS driving without a freeze using the diagnostic launcher. Active profile shows high-detail off, draw distance 3x and internal scale 4x. Capture repro-ZZPCfSLx showed the expected initial handler 0x418398, no subsequent watched changes or guest/VU errors, no zero-drawn-FPS sample while the game clock was active, and 60 drawn FPS in the final three samples. This validates the reported drive with the option off and leaves the earlier freeze cause open.

2026-12-04 Codex — claim game_overrides.cpp, game_overrides.h and ps2_debug_panel.cpp for VCS-only model preference rollback, with serialized scratch builds. Owner reproduced with high detail on, leaving the hospital after a fatal bike collision. Capture repro-JZp9fQXN logs six consecutive zero-drawn samples with zero VIF submissions, game clock 60 and host near 180. Clean callback watch and no invalid branch or VU error. Exit at guest 0x2BBB58 in a linked-tree traversal, RA 0x2BC184. Preserve draw-distance scaling. Root cause remains open.

2026-12-04 Codex — rebuilt both Linux scratch runners. VCS uses its native atomic slot selection with the validated draw-distance scaling, and hides the high-detail checkbox. LCS still exposes the checkbox and live substitutions were verified at guest VSync 5800. On an isolated Fort Baxter save with prefer_high_detail_models=1 and draw_distance=3, the VCS rollback read 3 inside the native selector, produced Wasted from one diagnostic health change, restored player health to 100, and drew outdoor movement after hospital respawn through VSync 7800 with no continuous picture stall. The pre-rollback control also completed the scripted hospital sequence. Owner bike-crash reproduction still shows the strongest association with the experimental setting, and the underlying corruption or stall cause remains open. Evidence /mnt/2TBSSD/tmp/claude-vcs/stories-vcs-freeze-check/{repro-JZp9fQXN,hospital,lcs-after}. Source/build claims released.

2026-12-04 Codex — owner reported no freeze in the rebuilt VCS runner. Diagnostic capture repro-QXKI6AHN covers about 24,000 game ticks and shows no zero-drawn samples with the game clock running, no invalid guest callback or VU budget errors, and 60 drawn FPS in the final sample. The earlier freeze cause remains unconfirmed.

2026-12-04 Codex — recovered the interrupted Viceport lamp-post comparison after an unexpected host reboot. Scratch /mnt/2TBSSD/tmp/claude-vcs/vcs-viceport-prop-check contains the copied runner, run.sh and interrupted 1x log. The log reached the Viceport autosave load at (-810.72, -1184.67, 11.0742), with no clean exit. Only the early VSync 400 PNG is nonempty. No 3x run or measured lamp-post transition survived. Previous system journal ends at 05:42:57 CST and current boot starts around 05:43:52. No shutdown sequence, kernel panic, GPU fault or OOM was recorded near the restart, so the cause is unknown. No surviving lamp-post source change found.

2026-12-04 Codex — resumed the bounded VCS Viceport comparisons on isolated saves. Both waterfront 1x and 3x runs completed through VSync 4350 and 3x extended skyline detail. For a row of actual street lamps (model 451 LAMPPOST3, authored distance 62), ran identical 1x/3x approaches with an in-memory-only save spawn adjustment, both through VSync 4250. The same east pole at (-933.16, -1072.22, 17.72) had a live RenderWare object at a camera distance of 102.2 at 3x. At 1x the object was still absent at 92.0 and present at 66.3. The opposite-side pole similarly had its render object at 85.6 on 3x and was absent there on 1x. These are sampled bounds on render-object creation, not exact fade onset measurements or a test of the emitted light. Both runs completed cleanly. Evidence in /mnt/2TBSSD/tmp/claude-vcs/vcs-viceport-prop-check, including lamp-distance-samples.txt and lamp-distance-comparison.png. No implementation edits.

2026-12-04 Codex — claim game_overrides.cpp for VCS custom pause-map waypoint routing and reserve VCS scratch runner. Native before/after copied-save RAM diff confirmed placing a marker produces type 4, sprite 0x10, display 2 and persists after unpause. Evidence vcs-map-target-port/place-target. First port limited to routing; VCS pause-map mouse/scroll and native auto-clear separate.

2026-12-04 Codex — ported VCS custom pause-map marker routing. Verified actual native placement uses coordinate type 4, sprite 0x10, display 2. Only the separate player-target route accepts that sprite. Fixed radar table bounds. Fixture passed for mission vs waypoint, hidden or cleared markers and invalid radar address. Rebuilt VCS runner. Native copied-save test in existing on-foot GPS diagnostic mode selected the marker, published 5–7 visible route points, and cleared overlay after native marker removal and unpause. Normal exit through VSync 7240. Evidence /mnt/2TBSSD/tmp/claude-vcs/vcs-map-target-port/waypoint-long. Driving-only behavior uses the existing vehicle gate and was not exercised in this test. VCS auto-clear and pause-map scroll/mouse enhancements are pending. Native manual clear calls 0x1153B0 with radar and marker handle from *(0x48F3D0)+0x24, then zeroes that handle; placement and removal confirmed by RAM diffs. Released source and build claim.

2026-12-04 Codex — owner confirmed VCS pause-map routing works while driving. Claim game_overrides.cpp for VCS marker auto-removal and interactive map mouse control. Reserve VCS runner. Native map function 0x26BE00 uses page pan offsets +0xF4/+0xF8 and bounds +0xE4/+0xE8. The native clear routine 0x1153B0 validates the marker generation and clears the radar entry; frontend handle is at *(0x48F3D0)+0x24.

2026-12-04 Codex — built VCS with captured-mouse pan and native Target On/Off click on its pause map, plus optional marker removal within 15 horizontal world units using the native player-entity lookup 0x24A350 and native clear 0x1153B0. Native X11 motion and click in an isolated window panned and placed a marker at (-772.5,-1144.6), distinct from the no-motion control (-818.0,-1204.7). Native arrival test moved an existing waypoint in RAM to within 5 units after unpause. Enabled cleared both the waypoint blip and frontend handle, disabled kept it. The final vehicle-aware runner resolved both native functions, repeated the enabled test and exited normally through VSync 4700. Actual vehicle arrival remains for normal play validation. All tests used copied cards. Evidence /mnt/2TBSSD/tmp/claude-vcs/vcs-map-target-port. Released shared source/build claim.

2026-12-04 Codex — owner confirmed VCS auto-clear works, but mouse pan and click did not work in normal play. Claim game_overrides.cpp, ps2_pad.cpp and runtime/ps2_pad.h. Prior X11 test captured the mouse before opening the map. VCS map now requests temporary capture when active and submits motion through native map input offsets without assumptions about signed camera state. Reserve VCS build.

2026-12-04 Codex — reproduced mouse failure in isolated X11 window without a click to capture in gameplay. Temporary native map capture and passing both motion axes to native scrolling restored panning (page offsets changed from zero to +2.27/-2.27). The click test exposed that *(0x48F3D0)+0x18 describes legend handling and can be zero with the map still active. Removed that gate and wired left click directly to native Square for Target On/Off whenever the VCS map update is active. Final link and repeated X11 input verification pending. Evidence /mnt/2TBSSD/tmp/claude-vcs/vcs-map-target-port/capture-{before,after}.

2026-12-04 Codex — rebuilt the VCS runner and verified the repaired mouse controls with real X11 events in a private window. The map was opened with scripted keyboard/controller controls and no prior gameplay click to capture. With matched mouse motion and clicks, the old runner produced no marker. The repaired runner panned and placed native sprite 0x10 at (-772.5,-1144.1,0.0) after the first click, then removed it after the second. The final run exited normally through VSync 4900. Evidence /mnt/2TBSSD/tmp/claude-vcs/vcs-map-target-port/capture-click-final and capture-before. Released shared source/build claims.

2026-12-04 Codex — claim game_overrides.cpp and ps2_pad.cpp for VCS anchored wheel zoom, interactive map entry, right-click legend, edge scrolling and post-pause capture. The native map draws origin +0xE4/+0xE8 and scale +0xF0, with cursor offsets +0xF4/+0xF8. Page focus is native 0x4109A0, legend is frontend +0x14. Remaining LCS menu controls will be a follow-up.

2026-12-04 Codex — released game_overrides.cpp, ps2_pad.cpp and VCS build claims. VCS wheel zoom eases around the crosshair, left click enters from the map overview and sets or clears targets in interactive mode, right click toggles the legend, and the map scrolls toward the crosshair at the edge. The cursor returns to gameplay capture on unpause after using the map. Private X11 test with a copied save verified native entry, a wheel cycle from 399.847 through 348.687 to 347.693 and back to 399.847 with the crosshair location fixed to five decimal places, legend flag 1 to 0, a native waypoint handle, continuing edge pan with the crosshair stationary, and captured mouse deltas after pause cleared. Exited normally at VSync 5163. Test executable matched the main VCS runner byte for byte. Evidence /mnt/2TBSSD/tmp/claude-vcs/vcs-map-target-port/zoom-mouse-live. Remaining LCS mouse-driven pause menu controls are queued as follow-up.

2026-12-04 Codex — claim ps2xRuntime/src/lib/game_overrides.cpp for VCS pause-menu cursor, tabs and options. Reserve gps-vcs-src VCS build after the native layout run. Native frontend manager at 0x729480, checked against the US ELF and copied-save captures. Use native item selection and trigger dispatch. Shared cursor and capture code already supports the port.

2026-12-04 Codex — released shared game_overrides.cpp and VCS build claims. VCS pause menus use the LCS cursor overlay with clickable tabs, hover selection, native option actions, wheel adjustment and right-click Back. Interactive map retains native crosshair and its mouse controls. Rebuilt the normal gps-vcs-src runner. A private X11 run with a copied save verified the drawn cursor, opening Game/Audio/Display/Map, opening New Game confirmation and canceling via No, hover highlighting the SFX row, wheel reducing its level, click toggling Stereo to Mono and Subtitles Off to On, waypoint placement and legend toggle after tab switching, and captured mouse motion after unpause. Hit areas checked against RAM for these native items. Earlier test targeted guest screenshot coordinates and missed the tab due to host letterboxing. Final calibrated evidence /mnt/2TBSSD/tmp/claude-vcs/vcs-map-target-port/menu-mouse-calibrated. Separate safehouse save menus and other display modes were outside the live run.

2026-12-04 Codex — claim game_overrides.cpp for VCS hover-preview and native Load/Delete/save-slot mouse validation. Reserve gps-vcs-src runner. Changes remain unvalidated until linked and run with copied save.

2026-12-04 Codex — owner confirmed VCS pause-menu hover previews, Load/Delete and save-slot clicks work. Committing the pending shared Stories runtime changes and this handoff for Claude to continue. Current VCS runner built successfully in /mnt/2TBSSD/tmp/claude-vcs/gps-vcs-src/build/ps2xRuntime/ps2EntryRunner. No further live test requested after owner confirmation.

2026-12-04 Claude — claim ps2xRuntime/src/lib/game_overrides.cpp (pause-menu mouse sections) for LCS tab hover from inside pages (VCS behavior), LCS Load/Delete slot lists, and safehouse save screens with the mouse in both games. Reserve stories-lcs and gps-vcs-src scratch builds (4 jobs).

2026-12-05 Claude — LCS pause-menu mouse now matches VCS, and the save/load screens work with the mouse in both games (game_overrides.cpp only). LCS: the frontend screen word 0x634B98 says which screen is up (tab pages Map 7, Brief 2, Game 1, Stats 0, Controls 3, Audio 4, Display 5; Load list 58, Delete list 59, their questions 28/29, safehouse Save Game? 42, its slot list 44, Save/Overwrite? 45; others, e.g. the "saved" message 48, are unknown and a click there is Cross). On the save screens hovering a row writes the row word 0x634B9C and a click is Cross; row positions measured from frames (lists: slot k at y 124.6 + 24.9 k, Cancel 339.7; questions 273.5/298.5, Load? 257/299). Hovering a tab shows its page (Codex's change); a click on a row of the shown page now enters the page and uses that row (Cross after the entering Cross is released); right click is Back; the pause menu takes the mouse when it opens (lcsMenuWantsCapture), so no first click is needed or acted on. VCS: the safehouse Save Game screens failed with the mouse: the item Select action did nothing there, and the native highlight call made from the menu update while the card UI polls (vcsPrepareSaveCard) broke the "Are you sure?" page; the game thread jumped to 0x2EB on hovering Yes. Now page clicks are the native Cross on the highlighted item, and while the card UI polls (or the menu update has not run for 100 ms) the mouse drives non-master pages with native Up/Down/Cross only (vcsMenuPadFallback, window thread, reads only). PS2X_VCS_MENU_TRACE=1 logs mouse actions. Evidence (copied cards, private Xvfb + XTest events) /mnt/2TBSSD/tmp/claude-vcs/lcs-save-mouse: LCS mouse3 — Game tab hover, Delete list from the preview, right-click back, Load from the preview, slot 2, No, slot 2, Yes (loaded the safehouse save), teleport onto the save marker, Save Game, slot 3, Yes wrote "3: Home Sweet Home" (102400 bytes), click dismissed the message and play resumed. VCS vmouse8 — Viceport safehouse save marker, Save Game, slot 2, Yes wrote "2 Conduct Unbecoming" (98304 bytes), no guest fault; vpause3 — pause Game tab hover, Load from the preview, slot 1 opened "Proceed with loading?", right-click back, no fault; vpadsave — controller-only save control on the same build. vaudio3 — VCS Audio Speaker Setup clicked from the tab preview (Stereo to Mono) and again inside the page (Mono to Stereo). Not live-tested: LCS Controls/Audio/Display row clicks from the tab preview (same row tables as before), VCS wheel adjustments on pages that now use the pad path, Windows. Note: hovering a tab switches to it, so a cursor path from a bottom-row tab up to its page can cross a top-row tab (VCS Audio to Game) and change the page on the way. Released game_overrides.cpp and both scratch builds (stories-lcs, gps-vcs-src rebuilt from this source).

2026-12-05 Claude — owner: VCS save/load list highlight lagged the cursor (the pad path stepped one row per 100 ms). The pad path is now used under the card UI only on question pages (two or fewer Select items, vcsMenuSmallPage) and when the menu update is not running; slot lists highlight directly again. Shorter presses (2 frames / 40 ms) were not registered by the game at all (trace: selection never moved), so press timing stays 3 frames / 100 ms. Evidence lcs-save-mouse/vfast2: hover from Cancel reached slot 2 within about 20 vsyncs, Save Game > slot 2 > Yes wrote "2 Conduct Unbecoming", no guest fault. Owner also saw the LCS retry screen after closing the pause menu (Subtitles/Widescreen toggled) while not on a mission; that session's log was rotated away. Not reproduced: lcs-save-mouse/disp1 (retry enabled, mouse toggled both, right-click closed, 1600 vsyncs of play) logged no on-mission flag change and no screen; the menu code writes only 0x634610/0x634B9C. Retry screen needs the script on-mission flag to fall after a recorded start; next occurrence: keep session-latest.log ([retry] lines).

2026-12-05 Claude — owner repro of the false LCS retry: load the safehouse save, re-enter the save icon, save, close, walk. Owner log: the save icon's script set the on-mission flag at vsync 3653 and cleared it at 4138 after the save; retry offered at 4318. Not related to the mouse changes: LCS lacked the save-menu guard VCS has. missionRetryFrame now treats LCS save screens up under the user pause (0x634B98 = 42/44/45) or a manual card write (lcsCardWriteGuard) as save-menu activity and discards the marker. Evidence lcs-save-mouse/retryfix (mission_retry=1, same sequence by mouse, walk after): "discarded marker after save menu activity", flag 1 -> 0, no screen; slot 3 written. Cancel out of the save screen not run live (covered by the screen check).

2026-12-05 Claude — VCS: save icon also raises the on-mission flag, but the existing card-poll guard discards the retry marker (lcs-save-mouse/vretry3: "discarded marker after save menu activity", flag 1 -> 0 at 3938, no screen). Port check: every gameplay setting now has VCS code except Prefer high-detail models (rolled back for VCS by Codex, freeze cause open). Ported map scroll speed to VCS (vcsMapUpdate): the native key/stick movement since the previous frame (crosshair cursor +0xF4/+0xF8, origin +0xE4/+0xE8; zoom unchanged) is multiplied while a direction is held. Native keys move the origin by 7.94 per frame at 1x; at 3x 23.81 per frame (traces lcs-save-mouse/vtrace1b, vtrace4; real X11 Right-arrow events). PS2X_MAP_SCROLL_TRACE=1 logs it. Note: the gps-vcs-src runner is portable (portable.txt): it reads build/ps2xRuntime/config/settings.ini (the owner's), not XDG_CONFIG_HOME, and writes its logs there; the 1x run edited and then restored that file (backup lcs-save-mouse/vcs-settings.backup).

2026-12-05 Claude — v0.1.15 "Gameplay Enhancements Update" PREPARED, NOT PUBLISHED (owner OK needed to push). Local annotated tag stories-v0.1.15 on 0df5b8d (stories). Bundles + notes: /mnt/2TBSSD/tmp/claude-vcs/rel0115-dist ({LCS,VCS}-Recomp-v0.1.15-{Linux-x64.tar.gz,Windows-x64.zip}, notes-{lcs,vcs}.md); SOURCE_REVISION reads stories-v0.1.15; no disc/ELF files in any archive. Linux check: both bundles' --prepare built from the disc image, exit 0, recompiler counts identical to v0.1.13 (LCS 634/590, VCS 1206/604); each built runner presented frames for 75 s under xvfb with no crash/freeze entry (tested folders kept in rel0115-tested). Windows bundles NOT run on Windows. To publish: push stories + tag to the remote used for stories-v0.1.14, then gh release create v0.1.15 in lcs-recomp and vcs-recomp with the matching notes and assets.

2026-12-05 Claude — v0.1.15 PUBLISHED (owner OK): branch release-v0.1.15 + tag stories-v0.1.15 pushed to the vcs remote; full releases https://github.com/theurbanninja1993-sketch/lcs-recomp/releases/tag/v0.1.15 and https://github.com/theurbanninja1993-sketch/vcs-recomp/releases/tag/v0.1.15 (both assets each). Held README credit commits pushed (lcs-recomp 91f2311, vcs-recomp b77df95). Windows bundles still untested on Windows: owner laptop test requested.

2026-12-05 Claude — OPEN: v0.1.15 LCS on the owner's Windows laptop (i5-11400H, RTX 3050 Laptop, NVIDIA 617.42, RecompLauncher fresh build, Release) runs 2-40 fps in cycles (1-2 s fast, ~5 s at 2-6 fps), at native scale. Not fixed by: display sync off, 60 FPS off, GPS route off, autosave off. Earlier builds ran 2x-3x on this laptop with minor stutter, so this is a regression in the 96 commits since v0.1.14 (or the RecompLauncher build path). Separately the run ended with "Game thread returned. PC=0x2d9640 RA=0x21265c": inside leaf func_212810 (called from 0x212654 in sub_00212610, which sets bits 0x41 at s0+4 just before) the thread's PC became 0x2d9640 (a function start), so the main loop exited (no crash file). Logs: owner's ~/Desktop/"LCS logs" (report-20261205-102507.txt, session-previous.log). Also: Play after an interrupted update rebuild on Windows started the placeholder ("not been built yet"); could not reproduce on Linux (same sequence rebuilt and played). Next: frame-timing recording from the laptop; Wine run of the 0.1.15 Windows build here at the mission start (1030,-650) to see whether the slowdown reproduces off the laptop.

2026-12-05 Claude — RESOLVED (not a game bug): the v0.1.15 laptop slowdown was the laptop's CPU clamped to 0.2-0.6 GHz on AC power (3-4 GHz on battery; old Stories Collection build equally slow) - HP adapter/charging fault, owner to replace the charger. CORRECTION to my earlier entry: the Wine "reproduction" was invalid - my cross-built Windows runner had no compiled VU1 programs (build-win needs -DPS2X_VU1_PROGRAMS=<dir with vu1_programs.cpp>); with them the v0.1.15 Windows build runs 59-60 game fps under Wine for both the autosave walk and the new-game opening. "Game thread returned. PC=... RA=..." is printed on every normal exit, so it does not indicate a crash. Still open: (1) the owner's "crash" ended the game with no crash file - cause unknown, probably throttling-related, watch for repeats; (2) Windows Play after an interrupted update rebuild started the placeholder (not reproduced on Linux).

2026-12-05 Claude — v0.1.15 Windows test (owner): LCS installed/updated through RecompLauncher on the Windows 11 laptop, setup built it, game runs smooth at 60 fps once the laptop's AC throttling (cracked case at the DC jack, pressed back together) was fixed. VCS v0.1.15 on Windows: not yet tested by the owner.

2026-12-05 Claude — CLAIM (renderer selection, step 1 of the Vulkan plan; owner-approved): ps2xRuntime/src/lib/gs/gs_frontend.cpp (makeDefaultRasterBackend only), ps2xRuntime/include/runtime/ps2_host_settings.h, ps2xRuntime/src/lib/ps2_host_settings.cpp, ps2xRuntime/src/lib/ps2_debug_panel.cpp (Display renderer row), new docs/vulkan-renderer-plan.md. Builds: stories-lcs scratch only, -j4.

2026-12-05 Claude — Renderer selection (Vulkan plan step 1) done: F2 > Display > Renderer (OpenGL / CPU), settings key renderer=opengl|cpu, applied at start; PS2X_GS_GPU still overrides. Verified on the LCS scratch build: renderer=cpu -> "[gs] CPU rasterizer (renderer=cpu)", default -> GPU renderer and the file saves renderer=opengl (lcs-save-mouse/rend-cpu, rend-default). Design note for Vulkan + DirectX: docs/vulkan-renderer-plan.md. TEST REQUEST (OpenCode): VCS boot with each renderer value; F2 combo shows "Restart the game to switch renderer" after a change. Released the renderer-selection claim.

2026-12-05 Claude — CLAIM (Vulkan plan step 2.1, scaffolding): new ps2xRuntime/include/runtime/gs/vk/*, new ps2xRuntime/src/lib/gs/vk/*, ps2xRuntime/CMakeLists.txt (Vulkan-Headers + volk fetch, PS2X_VULKAN option, new sources), one probe call in ps2xRuntime/src/lib/ps2_runtime.cpp startup (PS2X_VK_PROBE). No change to the OpenGL renderer. Builds: stories-lcs scratch only, -j4.

2026-12-05 Claude — Vulkan step 2.1 (scaffolding) done, see docs/vulkan-renderer-plan.md. Evidence: LCS scratch run with PS2X_VK_PROBE=1 PS2X_VK_VALIDATION=1 -> "[vk] AMD Radeon RX 9070 XT (RADV GFX1201) (Vulkan 1.4.363): off-screen clear and readback passed", no validation messages, game continued on OpenGL (lcs-save-mouse/vkprobe). vk_context.cpp + volk.c compile with the release llvm-mingw toolchain (compile only; not yet linked or run on Windows). Not player-visible; the OpenGL renderer is unchanged. TEST REQUEST (OpenCode): Windows build + PS2X_VK_PROBE=1 on the laptop (NVIDIA) and under Wine. Released the scaffolding claim.

2026-12-05 Claude — Vulkan step 2.2 (shaders) done: tools/gen_vk_shaders.py -> ps2xRuntime/src/lib/gs/vk/vk_shaders.inc (13 programs, 22 stages, spirv-val clean, from the unchanged GL shader strings). Self-test (PS2X_VK_PROBE=1 PS2X_VK_VALIDATION=1) on RADV: "shader modules: 22/22 loaded", clear+readback passed, no validation messages (lcs-save-mouse/vkprobe3). shaderFloat64 enabled when supported (loadDepth/resolve use doubles). Anyone changing a GL shader string must rerun tools/gen_vk_shaders.py (--check detects staleness). Claim on ps2xRuntime/src/lib/gs/vk/* and tools/gen_vk_shaders.py continues for step 2.3.

2026-12-05 Claude — CLAIM extension (Vulkan 2.3): ps2xRuntime/src/lib/gs/gpu/gs_gpu_renderer.cpp, only to move buildSwizzleTables() (unchanged) into new shared ps2xRuntime/src/lib/gs/gs_swizzle_tables.cpp + include/runtime/gs/gs_swizzle_tables.h, used by both renderers. Also new ps2xRuntime/src/lib/gs/vk/vk_memory.*, tools/vk_transfer_test (or a runtime self-test).  Also ps2xRuntime/src/lib/gs/ps2_gs_memory.{h,cpp} + gs_cpu_backend.cpp: GSMem::EnsureLookupTables() replaces the CPU backend's private call_once (same behaviour; the swizzle builder calls it too).

2026-12-05 Claude — Vulkan 2.3 done (commit 34c7942): GS memory, transfers and CLUT loads on Vulkan match GSCpuBackend byte for byte (23 operations, validation clean, RX 9070 XT). The swizzle-table move into gs_swizzle_tables.{h,cpp} is released; gs_gpu_renderer.cpp is no longer claimed by me.
2026-12-05 Claude — CLAIM (Vulkan 2.4, draw core): new ps2xRuntime/{include/runtime,src/lib}/gs/vk/vk_draw.{h,cpp}; my own vk_context.*, vk_memory.*, CMakeLists.txt source list; docs/vulkan-renderer-plan.md. Device now also needs dynamicRendering + dualSrcBlend. No change to the GL renderer. Build: LCS scratch only, -j4.
2026-12-05 Claude — Vulkan 2.4 (draw core) done: gsvk::GsDraw (vk_draw.{h,cpp}). The PS2X_VK_PROBE=1 self-test draws 15 GS states with Vulkan, the headless GL renderer and the CPU renderer -> "[vk] draw: 15 cases: 15 identical to the OpenGL renderer, 4 identical to the CPU renderer" (the CPU differences are the GL renderer's own, the same in both). Validation clean, LCS scratch, RX 9070 XT. A normal run without the probe is unchanged (Vulkan unused). gen_vk_shaders.py now renumbers sampler bindings itself. Claims released. TEST REQUEST (OpenCode, when convenient): PS2X_VK_PROBE=1 PS2X_VK_VALIDATION=1 short boot on the Windows laptop (Intel/NVIDIA driver) and the release-native-windows build; expect the four [vk] lines above and no [vk:validation] lines.
2026-12-05 Claude — Vulkan 2.5 done, experimental and opt-in: `renderer=vulkan` (F2 > Display > Renderer > "Vulkan (experimental)"; env `PS2X_GS_RENDERER`). Falls back to OpenGL if Vulkan cannot start. Default renderer unchanged (OpenGL).
  - Files: new vk_gs.*, vk_backend.*, vk_tests.cpp; removed vk_memory.*, vk_draw.*; small edits to ps2_host_settings.{h,cpp}, gs_frontend.cpp (backend selection) and ps2_debug_panel.cpp (combo entry, "Running:" line).
  - Evidence and open issues are in docs/vulkan-renderer-plan.md "Progress: 2.5": LCS gameplay matches OpenGL; one unreproduced garbage frame; 15–20 ms per frame of GPU work, so too slow for general use yet.
  - Claims released.
  - TEST REQUEST (OpenCode): set renderer=vulkan and check (a) VCS and LCS boot plus save load on the desktop, and (b) the Windows laptop. Expect "[gs:vk] Vulkan renderer on ..." or the "[gs] Vulkan renderer unavailable (...): using OpenGL" fallback. Report any garbled frames, with PS2X_VK_STATS=1 output.
2026-12-05 Claude — CLAIM (Vulkan 2.5 follow-up: speed + scrambled frame): ps2xRuntime/{include/runtime,src/lib}/gs/vk/vk_gs.*, vk_backend.*, docs/vulkan-renderer-plan.md. Build: LCS scratch only, -j4.
2026-12-05 Claude — Vulkan 2.5 follow-up done (docs/vulkan-renderer-plan.md "2.5 follow-up").
  - Speed: LCS gameplay wait at presentation is about 4 ms per frame, down from about 16. Changes: narrower barriers, per-pass dependency tracking with shared render passes, and asynchronous submits every 256 passes. VCS capture replay hashes are identical to the full-barrier build, and validation is clean.
  - Scrambled frame: not reproduced in 15 more runs or in a 600-frame capture replay. Row tracking verified by the new PS2X_VK_CHECK debug check (0 differences in 4,856 target checks). Cause still unknown.
  - Claims released.
  - TEST REQUEST (OpenCode): with renderer=vulkan, play LCS and VCS for a few minutes (drive around, cutscenes, menus). Report any garbled frame, ideally rerun with PS2X_VK_CHECK=30 and keep the log. Also compare frame pacing with OpenGL on the laptop.
2026-12-05 Claude (lead) — CLAIM (Vulkan internal resolution): ps2xRuntime/{include/runtime,src/lib}/gs/vk/*, ps2xRuntime/src/lib/ps2_debug_panel.cpp (renderer/resolution UI only), docs/vulkan-renderer-plan.md. Build: LCS scratch, -j4.
2026-12-05 Claude (lead) — Vulkan internal resolution done (docs/vulkan-renderer-plan.md "internal resolution on Vulkan").
  - The F2 setting now applies to Vulkan, including changes while the game runs.
  - The display is composed on the GPU and only the picture is read back.
  - The user reports Vulkan gameplay renders correctly at about 60 fps.
  - Claim released.
  - Open for Vulkan: texture packs, frame interpolation, modern blur, tree fix, and testing on Windows/the laptop.
2026-12-06 Claude (lead) — Fixed the Vulkan internal resolution showing no effect (user report).
  - Cause: LCS's colour filter samples the scene buffer as a texture; Vulkan read it from 1× memory.
  - Fix: ported textureSourceTarget (details in docs/vulkan-renderer-plan.md).
  - 1× output is bit-identical. Compare replay hashes with PS2X_GS_GPU_COMPOSE=0.
  - Awaiting the user's play check at 2×–4×.
2026-12-06 Claude (lead) — Fix tree transparency ported to Vulkan (docs/vulkan-renderer-plan.md).
  - Validation is clean; about 15% of LCS draws take the two-pass path.
  - Waiting on the user's visual check at trees.
  - Still OpenGL-only on Vulkan: texture packs, frame interpolation, modern blur.
2026-12-06 Claude (lead) — CLAIM (Vulkan texture packs): ps2xRuntime/{include/runtime,src/lib}/gs/vk/*, new gs_texture_matcher.{h,cpp}, gs_texture_capture.h, CMakeLists.txt (source list), additive capture accessors in gs_gpu_renderer.cpp (GL replacement logic itself untouched), docs/vulkan-renderer-plan.md. Build: LCS scratch, -j4.
2026-12-06 Claude (lead) — Texture packs on Vulkan done (docs/vulkan-renderer-plan.md "texture packs on Vulkan").
  - The VCS HD pack matches GL hit for hit; LCS prompt art and the font-sheet capture work.
  - Claim released.
  - WORK (open, GL renderer): replacementTexture settles a palettized texture's answer per address, ignoring the palette (`hashed.resolved`). A texture drawn with a second palette keeps the first one's replacement or miss. The Vulkan matcher looks these up per draw. Fix GL the same way and verify with a pack that replaces a multi-palette texture.
  - WORK (open): dedupe the GL renderer's matching onto gsrepl::Matcher once Vulkan has shipped.
  - Waiting on the user's play check with a pack.
2026-12-06 Claude (lead) — CLAIM (weapon wheel crash with texture packs, user report): ps2xRuntime/src/lib/{ps2_weapon_wheel.cpp,ps2_radio_wheel.cpp}, gs_texture_replacements.{h,cpp}, CMakeLists.txt (bcdec fetch). Cause: the wheels load pack DDS icons with raylib LoadImage, which cannot decode BC7; the code then reads width*height*4 bytes from the compressed buffer (renderer-independent).
2026-12-06 Claude (lead) — Fixed the weapon wheel crash and blank icons with texture packs (user report).
  - Cause: the weapon and radio wheels loaded pack DDS icons with raylib LoadImage, which cannot decode BC7 (it reports format UNKNOWN). The code then copied width*height*4 bytes from the smaller compressed buffer, which read out of bounds and crashed when the wheel opened with weapons. This was independent of the renderer.
  - Fix: gsrepl::decodeRgba, which decodes BC1/2/3/7 on the CPU through bcdec (MIT/Unlicense, FetchContent pinned at 80859ed with SHA-256). It checks sizes and never reads past the file. Both wheels now use it.
  - Evidence:
    - The user's LCS HD pack on Vulkan, with the weapons cheat and the wheel held open: no crash or hang, and every pack icon loads.
    - The four icons decoded with bcdec show correct HD art.
  - Claim released. Waiting on the user's check of the wheel in game.
2026-12-06 Claude (lead) — Weapon wheel icon order (user report: with Modern icons selected, some weapons showed the pack's art).
  - Order is now: the player's own icon, then Modern (when selected and the port has one), then the pack's replacement of the game's icon, then the game's icon. A pack replaces the game's art, so it stands in for the Original style only.
  - Smoke run with the user's pack and the wheel open: no crash, 23 pack icons loaded. The wheel overlay is not in automated screenshots, so the visual check is the user's.
2026-12-21 Claude (lead) — CLAIM (owner report: after lowering the internal resolution in game, the new picture shows small in the top-left corner over the old frame): ps2xRuntime/include/runtime/gs/gs_frontend.h, ps2xRuntime/src/lib/gs/gs_frontend.cpp (latchedHostPresentationGlTexture only), ps2xRuntime/src/lib/ps2_runtime.cpp (UploadFrame shared branch), ps2xRuntime/src/lib/ps2_host_interp.cpp (history reset on size change). Builds: stories-lcs scratch only, -j4.
  - Cause: the shared present pair is grow-only since 871cd14 and the composed picture is the used sub-rect, but UploadFrame handed the host the whole texture size as the picture size, so after a scale decrease the host drew the full texture: the new picture in its corner plus stale pixels from the larger scale.
  - Fix: GS::latchedHostPresentationGlTexture also returns the used rect (the latched picture size, already kept for HostPicture); UploadFrame keeps the Texture2D at the texture size and returns the used size as the picture size, so the host's source rect is the picture. Host interpolation clears its history when the picture size changes (it samples one source rect for both pictures).
  - Test (perf/scaletest.sh: muted hidden drive at 4x under gdb, which sets g_gsGpuScaleRequest=2 after 25 screenshots; ptrace_scope=1 rules out attaching): old build reproduces the owner's screenshot (2x picture in the top-left quarter, a frozen 4x frame around it); fixed build full-screen through the switch and after, with fps60=1, and with frame_rate=120 (host interpolation). No crash. Windows syntax check clean for ps2_runtime.cpp, ps2_host_interp.cpp, gs_frontend.cpp.
  - Committed locally (not pushed). Claim released.
2026-12-21 Claude (lead) — CLAIM (owner report on the 2070 Super: ghosts of objects that flicker away and the view juddering back and forth while turning the camera, from a fresh start): ps2xRuntime/src/lib/ps2_runtime.cpp (UploadFrame shared branch), ps2xRuntime/src/lib/ps2_host_interp.cpp (fence-wait helper). Builds: stories-lcs scratch only, -j4.
  - Renderer ruled out: gscap_6000 replayed at 3x on both cards, frames dumped: differences are one-pixel edges (vendor rasterisation), no ghost objects.
  - Suspect: the plain shared present path (host interpolation off, i.e. frame_rate=60) draws the renderer's slot without glWaitSync on its fence; only the host-interpolation path waits. Same-queue Mesa hides that; on NVIDIA the host can sample a slot still being composed, which holds the picture from 8 presents earlier (ring of 8) - matches "ghosts" and "back and forth".
  - Fix: UploadFrame waits (glWaitSync, GPU-side) on the latched picture's fence once per new picture, via ps2HostWaitPictureFence in ps2_host_interp.cpp. PS2X_PRESENT_FENCE_STATS=1 counts pictures whose fence was still unsignaled at the first draw.
  - Evidence (muted hidden drives, owner's settings: 3x, fps60, present_pacing, frame_rate=60): 2070 Super 15 of 6000 pictures unfinished at first draw, all during the boot logos (count stays 15 from picture 1200 on); 9070 XT 0 of 6000. So the missing wait is real on NVIDIA, but the hidden runs show no in-game cases: the owner's in-game ghosting may also come from the display path (PRIME offload through Xwayland, the copy to the 9070 XT) or frame pacing. The owner's A/B (play.sh amd; play.sh nv with this build; F2 frame pacing off) decides.
  - Hypothesis for later: the Windows note in gs_gpu_renderer.cpp ("the host drawing a texture owned by the renderer's context comes out corrupt there", why Windows takes the readback path) may be this same missing wait.
  - Windows syntax check clean (ps2_runtime.cpp, ps2_host_interp.cpp). Committed locally (not pushed). Claim released.
2026-12-21 Claude (lead) — Owner play test of b160588 on the 2070 Super (4x, fps60, frame pacing on, HD texture pack, 2560x1440 @ 180 Hz fullscreen, monitor on the 9070 XT): the ghosting/judder is gone ("The first one fixed it"). Report report-20261221-145919.txt + play-nv-cache-145412.log:
  - unfinished-at-first-draw 0 through the boot, then climbing in game to 6310 of 17400 pictures, and every picture in the last minute: at 4x the 2070 Super finishes each picture just as the host wants it, so without the wait most in-game frames would have sampled a slot still being composed. Confirms the cause.
  - 306 s: game min 46 / avg 59.9; drawn avg 56.5 (the zero stretch is a load), dips to ~50 in heavy scenes; window avg 58.5. Texture cache 4422 entries, 48 MB, 0 uncached. No warnings in the log.
2026-12-21 Claude (lead) — CLAIM (owner asks whether the 2070 Super can hold 60 at 4x): ps2xRuntime/src/lib/gs/gpu/gs_gpu_renderer.cpp (prepareTargetForDraw alias test, markStaleRows). Builds: stories-lcs scratch only, -j4.
  - Finding: ~110 resolves of the main colour (0x1180) and depth (0x2300) targets per picture, reason alias. The colour target grows to 512 rows during the frame, so its extent overlaps depth's first 64 rows; every depth draw then counted the whole colour target as an overlapping view and resolved all its dirty rows, and markStaleRows resolved any dirty target whose untouched rows were marked stale. Only dirty rows that overlap the drawn/stale rows need to reach VRAM first.
  - Fix: the alias test counts another target only when its dirty rows overlap the drawn memory; markStaleRows resolves only when the rows going stale overlap the dirty rows (stale and dirty stay disjoint; prepareTargetForDraw already loads stale rows before a draw joins the two ranges).
  - Replay (gscap_6000, 9995, 15636): VRAM hashes identical at 1x and 4x on AMD; every dumped picture identical on AMD at 4x (72/72, 95/95, 94/94). Resolved rows per pass 2.98M -> 0.26M (alias resolves 13683 -> 314). GPU busy ms/present: 2070 Super 4x 17.47 -> 13.92, 3x 12.84 -> 9.86; 9070 XT 4x 5.01 -> 4.80.
  - Live, 2070 Super, fps60, muted hidden drive: 4x both builds 100% speed, screenshots match (largest mean difference 0.81). 6x (GPU-bound): drawn avg 39.7 -> 55.3, window avg 35.0 -> 58.5 (min 19 -> 46), GsGpu thread 0.99 -> 0.51 cores (the resolves were also driver CPU work on the render thread). Live GPU timers are not comparable under contention with the host's own drawing (draw absorbed the saved resolve time), so the frame rates are the measure.
  - 9070 XT 3x screenshots vs the cache build: 67 common, largest 2.8 (the known logo-fade/walk-pose timing frames), 100% speed. Windows syntax check clean.
  - Committed locally (not pushed). Claim released. Owner to play-test (play.sh nv uses this build).

2026-12-21 Claude — d2f93ef pushed (owner OK). Owner play test of d2f93ef on the RTX 2070 Super (report-20261221-163408.txt, play-nv-cache-162806.log; 362 s, 4x, fps60, later draw_distance=6 + prefer high detail): game min 58.98 / avg 60.06, drawn avg 58.46 (min 40, dips of 40-50 in ~40 s mid-session), window avg 59.99 (min 57). Pictures unfinished at first draw 88 of 20400 (was 6310 of 17400). Owner reports no drop from 6x draw distance + high detail; pop-in close to the player remains.
  - Disc speed is not the pop-in cause: muted 6x drive with PS2X_CD_READ_TRACE=1 (perf/cdtrace1) shows model/world reads go through the EE sceCdRead path (Kernel/Stubs/CD.cpp, completes at once; sceCdSync returns 0); only IOP audio reads (CITY.VB, SFX) use the 2700 sectors/s + 50 ms seek model in ps2xIOP iop_cdvd.cpp. CORRECTION: that run loaded the memory-card save and stood in the safehouse (lcs_drive2.sh without LCS_NOCARD=1), so its few GTA3PS2.IMG reads after the load say nothing about streaming while driving; the 'not the cause' conclusion rests only on the EE read path completing at once and still needs a moving run.
  - NVIDIA "draw" GPU time is mostly a timer artifact: replay at 1x reads draw=6-7.6 ms/present on the 2070 Super (AMD 0.72) but a whole 127-present pass takes 0.49 s (3.9 ms/present wall). The draw span stays open across draws and NVIDIA submits eagerly, so GPU idle between CPU submissions is counted. None of SKIP_MEMBARRIER, TEXBARRIER, TEX_CACHE on/off, NO_RT_TEXTURE, UBO via glNamedBufferSubData (exp) changed it beyond noise; STREAM_RING=0 is far worse (25.7). GL calls per present (AMD 1x): ~1012 draws, 582 UBO range binds, 564 texture binds, 11 buffer updates.
  - Live (nvidia-smi): 2070 Super at 4x, draw distance 6 + high detail, muted hidden drive: SM utilisation ~58% at 1920 MHz, PCIe 3.0 x4; drawn avg 55.6 (includes the load), 100% speed. GPU has headroom in that scene; cause of the owner's mid-session dips is not established.
  - playtest/play.sh now also writes <log>-perf.log (PS2X_PERF_LOG slow frames) and <log>-threads.csv (sampler.py: per-second CPU of GameThread/Vu1Worker/GsGpu/GsFrontend/MainThread/TexRepl and, on nv, GPU utilisation, PCIe gen, SM clock) to match dips in the report's per-second rates. Pending: owner session with it; pop-in details from the owner (which objects).

2026-12-21 Claude — CLAIM: texture-pack preload (owner: low-quality textures swapping to the HD pack's after a moment; lamp posts and trees popping in). Files: ps2xRuntime/src/lib/gs/gpu/gs_gpu_renderer.cpp, include/runtime/gs/gpu/gs_gpu_renderer.h, src/lib/gs/gs_texture_matcher.cpp, include/runtime/gs/gs_texture_matcher.h. Build: stories-lcs scratch tree, -j4. Plan: queue every pack file for the worker in the background when the index loads (misses first), upload within the existing per-frame budget, so textures are resident before they are drawn.

2026-12-21 Claude — CLAIM extended: ps2xRuntime/src/lib/game_overrides.cpp, LCS draw-range section only (next to lcsSetFarClip). Reading the generated code: CRenderer::ScanWorld (0x2CAA48) and RequestObjectsInFrustum (0x2CC858) search a fixed 300 units (0x43960000), and SetupEntityVisibility (0x2CB3A0) sets dist = the model's largest LOD distance when 330 < dist < that distance, which fades it to nothing. So ordinary objects never draw past 330 units whatever the slider says.

2026-12-21 Claude — Texture-pack preload, wider LCS draw range, high-detail option removed. Claims above released.
  - Preload (GL renderer only; the Vulkan path's gsrepl::Matcher still loads on first draw): the worker loads every pack file in the background after the draws' own requests, uploads stay within 6 MB/frame, 64 MB read-ahead, limit min(1 GiB, a quarter of GPU memory), PS2X_TEXREPL_PRELOAD_MB=<n> (0 off). 2070 Super, new game, HD pack (4648 files, 456 MiB): draws that showed the original while loading 5811 -> 0 ([texrepl] waiting=).
  - Draw range: hooks on 0x144CF0 (ScanWorld's corner points, RA 0x2CAE38) and 0x2E92E0 (the 330 test, RA 0x2CB958) move the fixed 300/330 limits out with the slider, up to 3x (900 units); 0x2CB3A0 refuses objects when a 2000-entry draw list is nearly full (never hit; most seen 1404). PS2X_LCS_DRAW_RANGE=<n> forces it, PS2X_LCS_VIS_TRACE=1 prints counts. Same route at 6x range: objects appearing at 300-450 units 701 -> 253. Nothing within 330 units was waiting for its model beyond the odd frame, at stock or extended range, so neither disc nor model memory causes the pop-in.
  - "Prefer high-detail models" is the cause of a hang: with it, drawn atomics got a garbage geometry pointer (+0x14) in 4 of 6 runs, including 2 of 3 at the game's own range, and one run froze at 0x2E87F0 (material-count loop, drawn 0, game clock 60). Without it 0 of 3, then 0 of 6 on the cleaned-up build. The checkbox is hidden and the saved setting ignored. How the pointer goes bad was not traced. This is also the option rolled back for VCS over picture freezes.
  - 2070 Super, 4x, fps60, moving route (perf/slide.sh + route.py: teleports along the game's road nodes): drawn avg 59.8 / 60.0, min 57 / 59 on two routes. At 6x range route 1 fell to 47, with Vu1Worker at 1.00 cores and the GPU near 54% in those seconds: the limit is the VU1 thread, not the GPU. Next performance target: VU1 worker time.
  - Windows syntax check clean for both files. Not run: a Windows build, and a VCS build (its LOD hook template was only simplified, same behaviour intended).

2026-12-22 Claude — CLAIM (owner: fix "Prefer high-detail models", LCS and VCS): ps2xRuntime/src/lib/game_overrides.cpp (LCS/VCS world-model selection), ps2_debug_panel.cpp checkbox, game_overrides.h. Builds: stories-lcs scratch tree, later the VCS one, -j4. First step is a throwaway trace of drawn atomics' geometry pointers.

2026-12-22 Claude — "Prefer high-detail models" fixed and back in both games. Claims above released.
  - Cause: the hook ran the game's model selector (LCS 0x2E9258, VCS 0x3A52F8), then replaced $v0. A recompiled function can return at a loop's checkpoint (eeCheckpointDue) before it is finished, with pc inside the function and $v0 a loop index. The hook overwrote that index with an atomic pointer; on resuming, the game read atomics[our pointer], took +0x14 of the garbage as a geometry, and SetGeometry counted references in it (a 16-bit write to an arbitrary address). A garbage or null geometry then reached the material-count loop: LCS 0x2E87F0, VCS 0x39EC80, which is where the VCS capture of 2026-12-04 stopped. All bad pointers were first written at LCS RA 0x2D68F8, the distance-fade renderer.
  - RULE for hooks: after calling an original, its results are valid only if ctx->pc == the $ra at entry. Audit of game_overrides.cpp: vcsMovieFinished had the same mistake (guard added, as in the LCS version); lcsNextStationPressed's original has no checkpoint; vcsRadioStationGet is not installed.
  - Fix: storiesDetailedAtomic decides the whole selection in the hook in one step, so it cannot be interrupted (guarding only would show the simple model for a frame). The setting is honoured again; a saved prefer_high_detail_models=1 takes effect.
  - Evidence, geometry pointer checked at every atomic draw and SetGeometry (throwaway builds perf/exp_hd*.py): LCS old code 10 and 7 bad in 2 runs; fixed 0 in 6 runs (at 1x about 6000 upgraded picks per run; at 6x about 5% of picks). VCS old code 1 and 4 bad in 2 runs (24 interrupted calls each); fixed 0 in 4 runs, two of which had real upgrades (10030, 6364 picks). VCS runs were on foot at Fort Baxter from the stories tree (scratch build stories-vcs), which also covers the build and boot of c5820f4..dfc022a on VCS.
  - 2070 Super, 4x, fps60, 6x draw distance, moving route 1: drawn avg on 59.2 / 59.7 / 59.8, off 60.0 / 59.8; lows at the same spot either way.
  - Not run: a Windows build (syntax check clean for game_overrides.cpp; the checker lacks raylib/ImGui for ps2_debug_panel.cpp, same errors before the change), VCS driving, long sessions.

2026-12-22 Claude — CLAIM (owner: F2's 16:9 should switch LCS's own Widescreen option, as on VCS): ps2xRuntime/src/lib/game_overrides.cpp, LCS section. Build: stories-lcs, -j4.

2026-12-22 Claude — LCS: F2's 16:9 now switches the game's own Widescreen option on, 4:3 / Stretch switch it off, as on VCS. Claim above released.
  - The option is the byte 0x3D8B8A (gp+0x1C9A; 0 = 4:3, 1 = 16:9). The display menu's toggle (0x342DD8) flips it and calls 0x342B18, which is empty; the save load (0x2F64C8) and the settings reset (0x1F36FC) also write it. The camera aspect (0x2083A8, gp-0x1AE4), the 2D scale (0x320B58, gp+0x18B8) and the HUD read it live, so nothing else is written.
  - lcsFrameAspect hooks 0x2083A8, which reads the byte at the start of each frame, and sets it first. The port's setting is the master: toggling in the game menu flips back, as on VCS. PS2X_WIDESCREEN_LOG=1 prints each change.
  - Evidence (perf/wstest.sh, RAM at vsync 5400): 16:9: option 1, aspect 1.7778, 2D scale 1.0, in a new game and after loading a save that had it off (set twice: at boot, after the load). 4:3: option 0, 1.3333, 0.75. Before: 16:9 left it at 0 (picture stretched). Windows syntax check clean. Not run: switching it in F2 during play, a Windows build.

2026-12-22 Claude — CLAIM (owner: widescreen should show more at the sides instead of cropping, both games): ps2xRuntime/src/lib/game_overrides.cpp. Builds: stories-lcs and stories-vcs, -j4.

2026-12-22 Claude — Both games: 16:9 shows more at the sides instead of cutting the top and bottom off. Claim above released.
  - wideSetFov hooks CDraw::SetFOV (LCS 0x2083A0, VCS 0x2653E0) at CCamera::Process's call (RA 0x29199C / 0x37ADDC) and passes 2*atan(tan(FOV/2)*4/3) in 16:9, outside in-engine cutscenes. View window, culling frustum and sprites read that value; the CCam's own FOV is untouched. The LOD multiplier (70/FOV) is put back to the game's widescreen value (wideKeepLod), and CSprite::CalcScreenCoors' sizes (LCS 0x275318, VCS 0x3FB610) to their 4:3 on-screen size. PS2X_WIDE_VIEW=0: the games' cropped view.
  - lcsReadCamera (frame interpolation) now reads the RenderWare camera's view window * 1.27 instead of fixed 0.889 / 0.667 (same value at 4:3, FOV 70).
  - RAM: 4:3 0.7002 x 0.5252; game's 16:9 0.7002 x 0.3939; now 0.9336 x 0.5252 in both games, LOD multiplier as before (1.0). LCS opening cutscene (FOV 51.8) unchanged. Matched pictures at 3 spots per game: 4:3 height kept, scenery filled at both edges.
  - 2070 Super, LCS, 4x, fps60, 6x draw distance, high detail: route 1 drawn avg 59.7 / 59.6, lows 54 / 56 where Vu1Worker reaches 1.00 (cropped: 59.8, its one low is the load at the route's end); route 2 60.0 / 59.
  - Not checked: LCS lock-on aim camera (0x280E28) places the target from the CCam's FOV, so it may sit a degree or two off; driving; interpolation by eye; VCS speed on the 2070 Super; a Windows build (syntax check clean).

2026-12-22 Claude — CLAIM (owner requests: VCS speed on the 2070 Super; a draw-everything setting incl. vehicles, peds and tree fades; the games' colour grading separate from motion blur): ps2xRuntime/src/lib/game_overrides.cpp, ps2_host_settings.{cpp,h}, ps2_debug_panel.cpp, gs/gpu/gs_gpu_renderer.{cpp,h}, gs/vk/vk_backend.cpp, gs/gs_gpu_backend.h; program set vcs-vu-avx (regenerated; old kept). Builds: stories-lcs, stories-vcs, -j4. Finding: stories-vcs links VU1 programs generated 2026-10-28, before the November/December generator work; owner's VCS session costs 7.7 us per VU1 call against LCS's 3.2.

2026-12-22 Claude — VU1 on several threads, both games; VCS VU programs complete and current. (Claim above stays open for the draw-everything setting and the colour grading.)
  - ps2_vif1_parallel.{h,cpp}: the VIF1 worker walks the frame's stream once as VIF would, running every VU program except the transform program (0x30, ~90% of the time) with packets dropped, and cuts it at object starts (program 0x1E0) into tasks of ~48 transform runs, each with a snapshot of VIF registers, VU1 memory, microcode and VU registers. Helper threads (3 from 12 hardware threads, 2 from 8, 1 from 6, else none; PS2X_VU1_LANES=<n>) and the worker itself run the tasks complete and their packets are queued in stream order. Programs recorded for Optimize still need one-piece batches: 30 at a time, at most 6 times a session.
  - Why it is safe: tools/vif1_replay on recorded streams (PS2X_VIF1_CAPTURE=<file>,<frame>,<batches>): with VU registers scrambled and only the walk's memory, every object start in both games sent the same packets (LCS 18547, VCS 29404), apart from bits 96-127 of a PACKED ST word, stale memory the GS ignores. `vif1_replay <capture> threads <n>` runs the runtime's own path: 0 of 3297960 (LCS) and 1088616 + 768270 (VCS) packets differ. The race it caught: generated programs kept their per-upload check in a plain static; it is thread_local now, code generations are unique over all memories, and the program plugin version is 2 (older plugins are refused). VU1 program sets must be regenerated with this vu1_recomp.
  - games/vcs/config/vu_layout.txt lacked two overlays (ELF 0x1d1c70 at 0x2700, 0x271c70 at 0x2a30): programs 0x2C0 and 0x250 ran interpreted from 0x2700, about 1000 times in 40 frames. Added; both scratch sets regenerated (old ones kept as *.1028 / *.pre1222*). stories-vcs had been linked with programs from 2026-10-28.
  - MPG uploads of bytes already there no longer invalidate the compiled-program lookups.
  - Replay, ms per frame of geometry, one piece -> 3 helpers: VCS beach 15.6 -> 12.75 (overlays) -> 4.1; VCS downtown 12.2 -> 8.7 -> 2.9; LCS 12.2 -> 4.0.
  - Live, 2070 Super, 4x, fps60, 6x draw distance, high detail, 16:9 (perf/vr.sh, VCS: slides along road nodes, PS2X_TELEPORT_TEST now works in VCS): beach route drawn avg 41.6 with the October programs (38 of 38 s below 58), 53.2 with current ones, steady 58-60 now, except one 3 s district load present in every build. Vu1Worker 0.77 -> 0.23 cores. LCS route 1: 60.0, lowest second 60 (was 59.7 / 54); Vu1Worker 0.20, max 0.34.
  - Not run: Windows build, machines with few cores, long sessions, the launcher's Optimize with the new plugin version.

2026-12-22 Claude — Colour grading and glow separate from motion blur, cars and pedestrians farther out, "No pop-in (ultra)", both games. Claim of 2026-12-22 (owner requests) released.
  - gs_post_passes.h tells the end-of-frame passes apart (glow, grade, soften, trail) and both renderers skip by a bit mask. Motion blur Off now leaves out trail and soften only. Settings colour_grading (1), glow (1, VCS). Checked with pictures at the same moment, 16:9, OpenGL: blur off has the original's average colour within ~1 (VCS 112/121/110 against 111/121/109; LCS outdoors 102/133/122 against 100/132/122); grade off and glow off each remove their own part. The Vulkan path is compiled but was not looked at.
  - traffic_distance (1.0; 1-3): scales TheCamera's generation multiplier for spawning, removal and drawing. VCS: the camera writes it before traffic runs and the far clip hook comes after, so it is also scaled at the start of 0x433008, 0x2AFE80, 0x2B0070 and the spawners. storiesFindNodes replaces the car node list (250 nodes within 340 / 310 units). LCS also had TestCoorsCloseness (0x1492C0: under 180 units by road for a car, 100 for a pedestrian) and no ground collision far away (0x175CA8; the road's height is used for creation and in PlaceOnRoadProperly). VCS needs neither.
  - Only far places would empty the streets nearby, so of three spawn attempts one is for the full distance, one for any distance up to it and one near; the last two only take places out of view or behind a building (three ProcessLineOfSight rays from the camera). Limits: cars 50 / 30, peds 55, a third kept for near ones.
  - Standing at a busy spot, cars within 150 / 150-450 units (perf/stand.sh): LCS 1x 15.2 / 5.5, 2x 8.0 / 25.7, ultra 2.8 / 31.2; VCS 1x 11.1 / 0.3, 2x 9.9 / 15.1, ultra 5.6 / 14.6. Ultra is thinner close by: the pools (70 / 40 cars) cover more road.
  - no_pop_in: draw distance 6, models past the 300/330-unit limit, traffic at least 2x (the "ultra" counts above are 3x), new models at full alpha at once. LCS: ~1160-1390 objects visible out to 2040-2120 units, no unloaded model within 330 units.
  - 2070 Super, 4x, fps60, 6x distance, high detail, drawn fps on the moving routes. LCS normal: route 1 60.0 (lowest second 57-60), route 2 59.9 (58); 2x: route 2 59.0 (45); ultra at 3x: 57-59 (40-52). VCS beach normal: 54-61 after the 3 s district load, mostly 60; 2x: 50-60; ultra: about 15 s in the low 40s, else 50-60 (~2000 draws a frame, GsGpu ~0.9 core). Another project's bursts on this machine cost earlier LCS runs up to 24 fps for single seconds; perf/abx.sh logs the other load.
  - Soaks in ultra on the 9070 XT, 8 minutes each, on foot: no crash (build before the spawn changes; those ran up to 4.5 minutes per run).
  - Not run: Windows build under Wine, Vulkan, few-core machines, driving by hand, missions with traffic settings above 1x.

2026-12-22 Claude — CLAIM (owner: VCS beach dips 54-58 to a steady 60; why VCS freezes ~3 s entering a new district): investigation first; ps2xRuntime/src/lib/game_overrides.cpp and whatever runtime file the cause is in (named here before editing): ps2xIOP/src/emulator/imports/iop_cdvd.cpp, iop_host.h, ps2_iop_host.{cpp,h} (emulated DVD speed), ps2_runtime.h, runtime/ee_scheduler.h gs/ps2_gs_memory.{cpp,h}, gs/gs_cpu_backend.cpp (T4 upload with SSE) (cycles charged per loop and call: full rebuild of both games). Builds: stories-vcs, stories-lcs, -j4.

2026-12-22 Claude — VCS beach dips and the freeze on entering a district: causes found and fixed. Claim above released.
  - Freeze (~3 s with no picture): the IOP's CDVD model took a PS2 drive's time (2700 sectors/s, 50 ms seeks) for BEACH.LVZ / MAINLA.LVZ, which the game loads in 32 KB pieces with everything stopped. PS2IopHost::discSpeed (100 for both games; PS2X_DISC_SPEED=<n>, 1 = a PS2's) divides both. EXCEPTION, do not remove: a read asked for again within 100 ms keeps the PS2's time. LCS 0x18F794 repeats a load until it is refused because the drive is busy; with every read fast LCS never got past its first loading screen (also with a 10 ms seek floor: the IOP runs in bursts of up to two VBlanks).
  - Dips: the guest was put to sleep. Each backward branch was charged 32 EE cycles and each guest call 8; when the count reaches the next VBlank, processDueDeadlines waits for its real time. Loops of a few instructions cost far more than on a PS2, so busy frames missed their VBlank with the host half idle. Now 8 and 2 (kGeneratedCheckpointCycles, kGuestDispatchCycles, eeCheckpointDue's default: keep them equal; needs a full rebuild). CTimer runs at the same rate (12816 / 12804 ms over the same 781 VBlanks).
  - GsGpu spent 25% on UploadImage, 95% of that on T4 textures (~1000 a frame) mirrored through tables: WriteT4Tiles does a block with SSSE3, 173 -> 15 ns, checked against the tables at startup (tables stay the fallback). 0 of 4000 images differ. GsGpu 0.82 -> 0.48 cores in ultra.
  - Not a cause (tested): glTextureBarrier for VCS's sea (57 DATE draws in a row, ~100 barriers a frame): with none the dip was the same.
  - 2070 Super, 4x, fps60, 6x distance, high detail, drawn fps. VCS beach, "No pop-in": was 41-60 with ~15 s in the low 40s, now 57-60 on the last three runs; normal settings 58-60 before the T4 change. VCS downtown ultra 60.0. LCS ultra: route 1 59.8 (56), route 2 59.6 (51), were 57-59 (40-52); LCS normal 60.0 (58).
  - 24 district jumps in a row (perf/hop.sh, ultra, 9070 XT): the second of each jump shows 26-50 fps, none 0; no crash. LCS new game 10 of 10 starts. Audio dumps through intro and cutscene at disc speed 1 and 100: no dropouts, same playback speed.
  - ps2xIOP tests pass; ps2x_tests 440 of 442, the same two fail without these changes (VU0 enum list needs the source directory; VIF STCYCL skip mode).
  - Not run: Windows build under Wine, Vulkan, few-core machines, driving across the bridges by hand, listening.

2026-12-22 Claude — CLAIM (owner: 4x ultra at 60 on the 2070 Super in fullscreen 2560x1440, seen at ~40 while driving; far buildings half drawn in ultra; the original distance haze): investigation first. Expected files: ps2xRuntime/src/lib/gs/gpu/gs_gpu_renderer.{cpp,h}, gs/vk/vk_backend.cpp, ps2_runtime.cpp (present), game_overrides.cpp. Builds: stories-vcs, stories-lcs, -j4.

2026-12-22 Claude — Fullscreen speed on a card the display is not on, distance haze, LCS pedestrians that vanished or crowded. Claim above released.
  - Owner's session (VCS, 2070 Super, fullscreen 2560x1440 on the 9070 XT's 180 Hz display, ultra): 43-60 fps. Hidden test windows never paid for this: every swap copies the window over PCIe (3.0 x4), and the display sync swapped on every refresh. Reproduced without the owner's screen: perf/nest.sh runs the game fullscreen in a private `kwin_wayland --virtual` session (60 Hz only; vsync=0 + PS2X_GENLOCK=1 gives 120 swaps/s). Beach route, ultra: one swap a picture 59.1 fps (min 50), 120 swaps 47.4 (40).
  - ShowOnce (ps2_runtime.cpp): above 100 Hz, without interpolation, the loop waits for the next VBlank instead of showing the same picture again. The display sync gets every refresh until 600 are on the beat (or 15 s), then its period is kept without phase steering (g_ps2GenlockSwapNs = 0). PS2X_SHOW_ONCE=0/1. Nested, ultra: 48.3 (min 35) -> 58.9 (min 49). Not yet seen on the real 180 Hz display: watch for judder.
  - Haze (gs_fog.h, setting haze, default 0.5): the longer far clip had thinned the games' linear fog to nothing. Vertex fog factors are remapped in both renderers, so the haze ends at far * scale^(1 - haze). 100% matches the original in pictures, both games. The Vulkan side is compiled, not looked at.
  - VCS tower with a missing slice: level data. From some places the original leaves out far pieces of the city too; its haze hides them. Not changed.
  - LCS: people in view faded away at 102 units = 51 x multiplier though created up to 60 x. KeepPedestriansLonger gives the function that removes them (LCS 0x2EC5B0, VCS 0x2B0200) 1.5 times the limit - also while it is stopped at a checkpoint, else it has no effect. Ahead of the camera and nearer than 150 units: 35 -> 0 on route 1. All others go at or beyond the edge of the picture. Same ordering fix as VCS for LCS cars (0x215898, 0x212938 run after the camera rewrites the multiplier).
  - Crowds: no new pedestrian where 4 are within 12 units. Largest group within 10 units: 15 -> 7 (original game: 6).
  - Not run: Windows build under Wine, Vulkan pictures, VCS pedestrian counts after this change, the owner's display.

2026-12-23 Claude — CLAIM (owner, LCS ultra on the 2070 Super: 26 fps at a bend in Portland; 2D trees and textures still pop in the distance; cars vanish when close): investigation first. Expected files: ps2xRuntime/src/lib/game_overrides.cpp, ps2_runtime.cpp (VU0 sphere-triangle early out). Builds: stories-lcs, stories-vcs, -j4.

2026-12-23 Claude — LCS ultra at the Hepburn Heights bend, vanishing cars, Staunton measured. Claim above released.
  - Speed (e15fd77): the game thread spent about a quarter of its time starting the VU0 programs that test spheres (vcallms 0x3A0) and lines (0x20) against collision triangles. Clear misses are now decided on the host from plane distance and boxes, margin 0.02, only when VU0 holds exactly that program (hash). Every caller in both games reads only $vi1 when it is 0. PS2X_VU0_EARLY_OUT=0 off, =check runs both and counts disagreements: 0 wrong in 143 million calls (LCS 103.5 M sphere + 33 M line, VCS 2.5 M + 4 M).
  - 2070 Super, nested fullscreen 1440p, 4x, fps60, ultra, drawn fps (off -> on): Hepburn standing 55.9 / 50.2 (min 45 / 35) -> 59.4 / 59.3, final build 59.6 (min 50, in the jump between spots). Staunton downtown (90 s along roads + 4 standing spots) 59.1 (12 of 129 s below 58) -> 59.9 (1 of 129). The player is slid along the road, not driving a car.
  - Vanishing cars (58d21c5): LCS 0x2156B0 / 0x2ECF18 and VCS 0x433188 / 0x2B0C00 delete the car / pedestrian NEAREST to the camera when its pool has fewer than 8 free entries. Extra traffic filled the pool. The spawners now leave 10 free, and KeepNearest refuses candidates in view or close by. LCS downtown 9 -> 0 such removals, Hepburn 1 -> 0; car pool never below 9 free. VCS: same change, ran without errors, removals not counted.
  - Trees and textures that pop: NOT fixed, cause known. Each hexagon (100 x 86.6 units) in INDUST/COMMER/SUBURB.IMG holds its own list of the whole visible world; rough and detailed versions are separate instances. A crossing makes ~27 objects appear at 100-300 units in Portland, ~40 in Staunton (sampled from the files; scripts in /mnt/2TBSSD/tmp/claude-vcs/lvz). Draw distance cannot reach it. A fix means building merged hexagons: models alone, all within 400 units, raise the 90th percentile from 0.8 to 2.3 MB (Portland) and 1.3 to 3.1 MB (Staunton) per hexagon, two resident, inside 32 MB.
  - Host: kernel panic at 08:06 (owner saw "attempted to kill init"); it left a 0-byte stories-lcs runner, rebuilt since. Cause unknown. No game was running; a text search of mine was, and an LCS build that is not in my command log.
  - Not run: Windows build under Wine (syntax check of both files only), Vulkan pictures, a real drive by the owner on this build.

2026-12-23 Claude — CLAIM: LCS map tiles with more detail in ultra (trees and textures popping). Files: ps2xRuntime/src/lib/game_overrides.cpp, a new ps2xRuntime/src/lib/stories_tiles.{h,cpp}, include/runtime/ps2_memory.h (host RAM 64 MB, the game still sees 32), src/lib/ps2_runtime.cpp and Kernel/Syscalls/System.cpp (heap limit, GetMemorySize), ps2xRuntime/CMakeLists.txt if the new file needs it.

2026-12-23 Claude — LCS map detail and graphics queues done, committed locally, NOT pushed. Claim above released (also touched: ps2_memory.cpp, ps2_runtime.h, ps2_stories_xtx.{h,cpp}, ps2_vif1_parallel.cpp, EeScheduler.cpp, ps2_memory_search.h, gs_gpu_backend.cpp).
  - Tiles (stories_tiles.cpp, LCS, on with "No pop-in"): each hexagon also gets the objects of the hexagons one ring around it; stand-ins they replace are left out. Changes happen ~100 units farther out; they are not gone. PS2X_TILE_RINGS=0..4 (0 off), PS2X_TILE_LOG=1. Host RAM is 128 MB, the game is still told 32 (PS2_GUEST_RAM_SIZE); models, textures and display lists of the tiles are above that. Without the separate display lists the game's heap ran out and it froze (rings 3, Hepburn).
  - Queues: Vif1PacketBundles had no limit since 209381b (RSS 7-10 GB when the GPU side fell behind). Now 24 bundles, 8192 commands, 64k vertices. Downtown, rings 1, long queues 55.2 / 54.5 -> 59.1 / 59.4 fps. An even shorter setting (8 / 4096 / 24k): 59.5 downtown, 54.7 at Hepburn, one run each.
  - Final build (t7), 2070 Super, nested fullscreen 1440p, 4x, ultra, avg fps: Hepburn standing rings 0 59.8 / 59.8, rings 1 59.6 / 58.4 (seconds below 58: 1, 1, 1, 10 of 39); Staunton rings 1 59.6 (5 of 139). Earlier builds with the same queue lengths gave 54.9-59.2 at Hepburn with rings 1: there the GameThread is at 100% at the end of the route, and the load varies between runs. Rings 2 was 45-48 fps with the long queues, not measured since.
  - Tried and removed: leaving out small far objects (3 of 1449 at rings 2), nearest-first drawing (55.5 with, 56.2 without, 3 runs each).
  - Checks: hep.txt 130 s and three jumps Portland <-> Staunton, no missing targets, pictures looked at; VCS 60.0 before and after on vroute1. Windows: syntax check of all changed .cpp files, 0 errors.
  - Not run: Windows build under Wine, Vulkan, interiors, Shoreside Vale, PCs with few cores, a real drive by the owner.

2026-12-23 Claude — CLAIM (owner: a "High fidelity" level above Ultra, 60 fps at 1440p 4x on the RX 9070 XT; menu notes on the hardware each level is tuned for): Files: ps2xRuntime/src/lib/stories_tiles.cpp, ps2_host_settings.{h,cpp}, ps2_debug_panel.cpp, game_overrides.cpp (comments; PS2X_TELEPORT_TEST=@file; save names), Kernel/Stubs/MemoryCard.{h,cpp} (save names Windows allows), ps2_platform.cpp (PS2X_CONFIG_DIR), ps2_mods.cpp and ps2xTest/src/ps2_runtime_kernel_tests.cpp (32 MB limits), ps2_memory.{h,cpp}, ps2_vif1_interpreter.cpp, ps2_vif1_parallel.{h,cpp}, tools/vif1_replay.cpp, gs/gpu/gs_gpu_renderer.{h,cpp}, gs/gs_gpu_backend.{h,cpp}, ps2_runtime.cpp (glthread for High fidelity only). Builds: stories-lcs, stories-vcs, -j4.

2026-12-23 Claude — High fidelity level, faster worker/graphics threads, save names Windows allows (claim above still open: Windows test on the owner's second PC)
  - New View distance level "High fidelity" (`high_fidelity=1`, implies no_pop_in): map tiles of 3 rings around the player instead of 1, hexagon fade 45 frames. The menu names the hardware each level is tuned for. Research switches: PS2X_TILE_RINGS, PS2X_TILE_AHEAD (never run), PS2X_TILE_FADE.
  - Copy-once: a VIF1 chain that sends a block of 512 bytes or more again points at the first copy (PendingTransfer::pieces). LCS at rings 3 sends 26.1 MB a frame, 4.6 MB of it different.
  - A VIF1 command split across pieces is joined alone, not with the rest of its piece; Vif1Parallel could not cut tasks in the joined part. vif1_replay (cap3.vif, 12 batches x 6, 3 helpers): 5052 tasks whole and in pieces (seeds 0, 1, 5, 9), 3,028,554 packets, 0 differ; 7.9 ms per batch in pieces, 13.5 before the fix, 6.5 whole.
  - processPendingTransfers takes the GIF arbiter's lock only when it uses the arbiter (the EE spun there for ~3%).
  - Renderer: triangles appended with SSE2 in runs, cached fog table, texture-row range only where it is used, texture uploads hashed on the frontend thread.
  - Stream rings in ordinary memory (GL_CLIENT_STORAGE + READ) for AMD on Mesa only: 2070 Super ultra Hepburn 59.5 / 59.5 without, 53.1 / 53.7 with (GPU at 100%). PS2X_GS_RING_CACHED=0/1 overrides. Windows AMD: off, not measured.
  - Mesa glthread on for High fidelity only (ps2_runtime.cpp, after the settings load; main.cpp still turns it off).
  - RX 9070 XT, nested fullscreen 1440p, 4x, rings 3, avg fps (seconds below 58): Hepburn 53.6 / 54.1 at the start of the day, 58.9 / 58.9 (2 of 39, the jump of the test) now. Staunton 52.8 (62 of 139) then, 57.5 / 57.6 (40) now with glthread, 56.2 (48) without; min 23-30. Rings 4: Hepburn 58.2, Staunton 55.0. NOT a steady 60 downtown: GameThread is at 95-100% there.
  - 2070 Super: LCS ultra 59.5 / 59.5 (2 of 39). VCS vroute1 60.0 old and new, two runs each; GsGpu 0.19-0.20 -> 0.16-0.17.
  - Save names: LCS calls its saves "1: <mission>". NTFS takes what follows the colon for a second data stream of a file "1", so a folder listing shows "1", 0 bytes. Card names are now stored with %3A etc. on Windows (memoryCardHostName / memoryCardName); PS2X_MC_SAFE_NAMES=1 does it on Linux: a save with such a name loaded and an autosave was written to "1%3A Autosave". OPEN before a release: carry over saves that Windows players already have in such streams (FindFirstStreamW); not written.
  - PS2X_TELEPORT_TEST=@<file> reads the route from a file.
  - OPEN: a strong red glare over the whole picture around 06:00-06:30 in some LCS runs and not in others, same place and hour, also with the pushed build (t7). Not caused by the tiles or glthread (each tested alone). Cause unknown.
  - Not run: Shoreside Vale, interiors, Vulkan, PCs with few cores, a real drive by the owner.
  - Unit tests: 441 of 442 (the known VIF STCYCL skip mode). fc758c0 had broken two more, found today: the SetupThread test expected host RAM size (test corrected), and a .pnach patch could write above the game's 32 MB (ps2_mods.cpp, limit restored).
  - Windows build: /mnt/2TBSSD/tmp/claude-vcs/stories-lcs-win (llvm-mingw 20241217, -j4, LTO off, lcs-vu-avx programs). Under Wine (proton-cachyos, muted, hidden window, 105 s, RX 9070 XT, 2x): OpenGL high fidelity and ultra 57-58 fps average drawn including the start and the jumps, saves with %3A names load and autosave, pictures looked at. Vulkan runs (46.7 fps, experimental); its report wrongly says "Renderer: CPU (software)". Wine drops XDG_CONFIG_HOME, so test runs use the new PS2X_CONFIG_DIR.
  - TEST REQUEST (owner's second PC: i7-7700, RX 580 8 GB, HD 630, Windows 11): package in /mnt/2TBSSD/tmp/claude-vcs/wintest-pc/LCS-Windows-Test with TESTING.md for a Claude session there. It holds the owner's disc files: private, never publish. The PowerShell script has not run on Windows yet.

2026-12-23 Claude — CLAIM: High fidelity downtown to a steady 60, part 2. Files (ps2xRuntime): include/runtime/gs/{gs_backend.h,gs_gpu_backend.h,gs_frontend.h}, include/runtime/gs/gpu/{gs_gpu_renderer.h,gl_context.h}, src/lib/gs/{gs_frontend.cpp,gs_gpu_backend.cpp}, src/lib/gs/gpu/gs_gpu_renderer.cpp, tools/gs_replay.cpp; then src/lib/ps2_runtime.cpp and ps2_memory.cpp (game thread). Builds: stories-lcs, stories-vcs, -j4.
  - Baseline 58fd564 (Staunton, RX 9070 XT, nested fullscreen 1440p, 4x, rings 3): 57.4 avg, 43 of 139 s below 58. Slowest part ~50 fps with GameThread 0.95 AND GsGpu 0.91, GsFrontend 0.76: both first two need ~15% less per frame.
  - First step: triangles as shared vertices + indices from the frontend to the GPU (now every strip triangle is three full vertices, copied and converted three times).
  - DONE, three steps, all in this commit:
    1. Indexed triangles (`SubmitIndexedTriangles`): each strip corner is staged, converted and copied once. Flat shading and the pairing mode keep the expanded path.
    2. Texture uploads: the raw blocks go to the GPU only when a draw's shader reads local memory (`lazyUpload`; nearly every draw has its texture decoded already, and most uploads are overwritten first); block hashes come from the upload's own hash (`uploadFillsBlocks`) instead of reading the memory back; `decodedTexture` hashes only the texture's own blocks, not its whole pages (decodes 1906 -> 1241 over 268 presents).
    3. The VU0 visibility programs (code 0xC00-0xFA7: sphere/box against the view planes, planes through a matrix) run as native code (`vu0RunVisibility`), keyed by the code's hash. `PS2X_VU0_NATIVE=0` off, `=check` runs both and compares registers, ACC and VU0 memory. MAC/status flags are not reproduced (nothing in the generated code reads them).
  - gs_replay, RX 9070 XT, 4x, render thread ms/present: gscap_st_a 13.28 -> 9.97, gscap_st_b 12.86 -> 9.84, gscap_6000 4.23 -> 2.86; NVIDIA gscap_st_b 27.6 -> 13.6. vramHash identical, and every presented picture identical (framecmp.sh; the NVIDIA run presented 4 more, none missing).
  - Staunton drive, High fidelity, RX 9070 XT, nested fullscreen 1440p 4x: 57.4 fps with 36-43 of 139 s below 58 -> 59.4 with 4 (two runs). Those 4 are the route's own jumps (frame 3700 and 11026-11506, 300-555 units in one frame). GameThread still reaches 0.99 in the last stretch: 60, but without spare time there.
  - Same drive, Ultra, RTX 2070 Super: GPU load downtown 98-100% -> 73-77%, GameThread ~0.88 -> ~0.75, GsGpu ~0.70 -> ~0.60; fps the same (59.6, 4 of 139, the jumps).
  - VCS (vroute1, 2070 Super): 60.0 before and after, GPU 56 -> 48%, GsGpu 0.19 -> 0.15; pictures compared side by side.
  - VU0 check mode: LCS 43.4 M tests + 20.8 M matrices, WRONG 0, 0.3% left to the program; VCS 3.6 M + 3.4 M, WRONG 0.
  - ps2x_tests 441 of 442 (the known VIF STCYCL one). Not tested: Windows build of this commit, Vulkan, a hand-played session.
  - DONE, game thread, part 3 (ps2_memory.{h,cpp}, new ps2_chain_bytes.h, ps2_platform.{h,cpp}, main.cpp, tools/vif1_replay.cpp):
    1. DMA chains are written through a pointer into a buffer that is never cleared (`Ps2ChainBytes`), small pieces 64 bytes at a time, addresses in main memory without `translateAddress`. Checked with a temporary second, simple walk of the same chains: 65,536 chains, 588 M tags, 185 GB, 0 different (also TADR, ASR0/1 and the stack level).
    2. `ps2UseLargePages()` (Linux x86-64 only, first thing in main): the program's code moves to 2 MB pages (86 of 86 MB on the owner's PC; hot code was spread over 1084 4 KB pages). OS assumption: transparent huge pages "always" or "madvise", else nothing happens. `PS2X_LARGE_PAGES=0` turns it off; external profilers (perf) then see the file's symbols again. The built-in sampler and the crash report work with it (SIGSEGV sent to a run: program offsets in the stack as before).
    - Game thread CPU samples on the Staunton drive without the VBlank wait, old/new, two runs each, alternating: 88,903 / 91,136 -> 82,587 / 86,875 (-5.9%). Load in the heavy part 0.824 -> 0.815; fps unchanged (59.4-59.6, the dips are the route's jumps).
    - VCS vroute1 2070 Super: 60.0 before and after, same loads. ps2x_tests 441 of 442 (the known one).
  - Look-ahead (`PS2X_TILE_AHEAD=2` / `3`, off by default) on the same drive: 58.0 / 56.8 fps, 31 / 39 of 139 s below 58, lowest stretch 46-48 / 38-40. The limit is GsFrontend and GsGpu (0.85-0.92 each), not the game thread (0.6-0.8) or the GPU (30%).
  - The red glare at sunrise (OPEN above): it is the game's own sun glow. `sub_00259B70` registers it (corona 2) with 25x the sun's size and the colour of the time-of-day table: size 12.5, colour 255,35,0 to 255,55,0 around 06:00-06:30. `sub_00257C48` fades it in only while the line to the sun is clear of buildings and the flag gp-0x6FC (0x3D67F4, set by the cloud code at 0x16BC80) is 0. In four logged runs (perf/sunwatch.py) a cloud covered the sun from second 58-66 on and there was no glare. A run WITH glare has not been logged yet, and there is no picture of a real PS2 to compare with.
2026-12-24 Claude — CLAIM (extends the one of 2026-12-23): texture data by reference from the DMA chain to the render thread. ~17,000 uploads a picture downtown, 86% of the bytes repeats; each is now copied into an own packet twice (front and lane), into the bundle, into the command, and hashed. Files (ps2xRuntime): src/lib/ps2_vif1_interpreter.cpp, ps2_vif1_parallel.{h,cpp}, ps2_memory.cpp, include/runtime/ps2_memory.h, src/lib/gs/{gs_frontend,gs_gpu_backend,gs_cpu_backend}.cpp, include/runtime/gs/{gs_frontend,gs_backend,gs_gpu_backend}.h, tools/vif1_replay.cpp. Builds: stories-lcs, stories-vcs, -j4.
2026-12-24 Claude — DONE (claims of 2026-12-23 and 2026-12-24 above, local commit, not pushed): High fidelity holds 60 with look-ahead 2, now its default. The claim also covered gs_cpu_backend.h, gpu/gs_gpu_renderer.{h,cpp}, stories_tiles.cpp, ps2_runtime.cpp, tools/gs_replay.cpp and ps2xTest/src/ps2_gs_tests.cpp.
  - Images by reference: the image data of a DIRECT that follows its setup packet goes to the frontend as pointer + size in the DMA chain (`GS::processStableImage`), whose buffers are returned only after the batch (`endStableImages`). The backend copies and hashes an image once per batch (images of 512 bytes up). No callbacks set, or packets waiting in the arbiter: a real packet as before.
  - Whole images directly in the renderer (`Renderer::transferWholeImage`): an image that is there already does nothing, so draws before and after stay one batch (-14% draws downtown) and the palette is not read again. Falls back to beginTransfer + uploadImage where a render target would change, for `PS2X_GS_GPU_COMPUTE_TRANSFERS`, `PS2X_GS_NO_REPEAT_SKIP`, `PS2X_GS_MERGE_TEST=2` and geometry recording.
  - Triangle strips (`GS::stageStripVertices`): from the second triangle of a packet on, the vertices go straight to the staging buffers. BITBLTBUF, TRX* and TEXFLUSH no longer mark the draw state dirty.
  - The render thread is woken for four batches or for something somebody waits for; it looks by itself after 1 ms, then sleeps until there is work.
  - gs_replay (AMD, `GS_REPLAY_WARM=1`: one GS for all passes, first not counted), ms per present, e701dc3 not measurable warm, so against the first two steps: frontend 8.15 -> 5.67, render 6.39 -> 5.96 (gscap_ah2). Cold, e701dc3: 10.30 / 11.09. Picture hashes of gscap_ah2, ah0, 6000, st_a unchanged throughout.
  - Live, Staunton drive, RX 9070 XT, High fidelity, 1440p, 4x (before -> after): look-ahead 2 58.0 -> 59.7 fps, 31 -> 3 of 139 s below 58; look-ahead 3 56.8 -> 59.6, 39 -> 5. The three left are the route's own jumps. GsFrontend 0.84 -> 0.42, GsGpu 0.84 -> 0.55 of a core in the heavy part. Shoreside Vale and Portland drives (perf/shore.txt, portl.txt): 59.7 and 60.0, only the jump below.
  - RTX 2070 Super, Ultra, 1440p: 59.7 -> 59.8 fps, GsFrontend 0.44 -> 0.20, GsGpu 0.53 -> 0.37. VCS vroute1: 60.0 both, GsFrontend 0.12 -> 0.06.
  - Checks: ps2x_tests 444 of 445 (the known VIF skip-mode one), with three new tests (strips against the vertex-by-vertex path, whole images against pieces, images apart from their setup); the strip test fails when the ADC bit is broken on purpose. vif1_replay threads 0 / 3: 0 packets differ in three captures. Live pictures old/new alike (LCS High fidelity, VCS); PS2X_INTERP_GEOM=1, Vulkan and the software renderer run and draw correctly.
  - Windows build (stories-lcs-win, LTO off) under Wine, RX 9070 XT, 4x, High fidelity with look-ahead 2, Staunton, 125 s: the dense stretch at the end 37-46 fps with 58fd564, 59-61 with this; average drawn with the start 55.3 -> 58.3; pictures looked at. The report's "Source revision" is set at configure time: re-run cmake before a release build.
  - NOT done: interiors with High fidelity; the game thread is now the busiest one (0.8-1.0 in the densest stretch with look-ahead 3).
2026-12-24 Claude — red glare at sunrise: explained, no code change. perf/stand2.txt (the bend in Hepburn Heights, reached at vsync 2400 instead of 3700) with sunrun2.sh/sunwatch.py: from 05:45 to 06:03 the flag gp-0x6FC is 0, the sun's corona (type 2) is at fade 255, colour 255,27,0 to 255,36,0, size 7.5-12.5, and the picture has the reported red wash; at 06:03 a cloud sets the flag and it is gone (in all runs, which is why the earlier ones, there from 06:00, showed nothing). The software renderer draws the same picture as the OpenGL one. So the game asks for it; there is still no picture of a real PS2 to compare the strength with. An option to soften it is the owner's call.
  - Settings menu looked at in a real window (perf/menushot.sh): "View distance: High fidelity" with the hardware note. The debug report now says "Vulkan (experimental)" instead of "CPU (software)" for that renderer.
2026-12-24 Claude — CLAIM: LCS autosave load without its note. The owner's Windows PC loads the packaged autosave with no radar, as if indoors: `autosave_outside.txt` is in the settings folder, not with the save, so a copied save loses the door exit. Reproduced on Linux (perf/savrun2.sh, with and without the file). File: ps2xRuntime/src/lib/game_overrides.cpp. ALL LCS runs made with perf/savrun.sh and the Windows test package started from that autosave without the note, so in the same indoor state; to be measured again.
2026-12-24 Claude — Windows report received (owner's second PC: i7-7700 4c/8t, RX 580, driver of March 2023, Windows 11, 2560x1440; build 58fd564, 16 runs). All runs started from the autosave without its note (see the claim above), so indoors as far as the game knew; they need repeating.
  - No level holds 60: adjustable 1x 42 drawn fps on both routes, 2x 33-35, Ultra 2x 28-30, Ultra 4x 27-34, High fidelity 2x 24. Game speed stays 58-60. GameThread 93-98% of a core in every OpenGL run and the whole CPU 79-102%; the graphics card 49-62% at 1x-2x, 81-83% at 4x. So on 4 cores the total CPU work counts, not only the busiest thread: 2b1ffb8 (GsFrontend and GsGpu a third to a half cheaper) has to be measured there.
  - Same settings vary by up to 8 fps between runs there. PS2X_GS_RING_CACHED 0 / 1: no difference shown (29.3 / 29.4).
  - Vulkan: 19 drawn fps, game speed 37 of 60, GPU 94%: much slower than OpenGL on that card. Picture the same to the owner; unsteady sound.
  - Saves: slot 2 loaded, slot 3 saved, restarted, loaded: 3%3A <name>, 102,400 bytes. The packaged autosave: no radar, no save marker (cause above). run-test.ps1 and run-all.cmd worked as written. No crashes. 12 minutes of play at 1x, 30 fps mode: no complaints.
2026-12-24 Claude — DONE, both claims in game_overrides.cpp:
  - LCS autosaves: whether an autosave was made outdoors is now noted next to the save (`<mc root>/.lcs-autosave`: 0|1 and the position), not in the settings folder. A save without a note (made by an older build, or copied by hand) is judged by its place: outdoors unless it is at a known safehouse. Tested on Linux: copied save without note; made outdoors and reloaded with fresh settings; made in the safehouse and reloaded (stays inside). Windows build under Wine with the packaged save: door exit runs, note written. Still left behind when only the save is copied: doors learned besides Saint Mark's (`autosave_doors.txt`, settings folder).
  - Interiors were washed out, nearly solid grey-green, with Ultra and High fidelity (since the haze of e72027a, so in fc758c0 and in the Windows package). Indoors LCS first sets the camera's far clip to 1000, sets the fog from it, and only then calls the hook we lengthen (2000 -> 12000); the haze was corrected for 12000 on a fog that ends at 1000. The haze is now worked out where the fog is set (LCS 0x29DFD8, VCS 0x2F6008), from its own start and end. PS2X_HAZE_LOG=1 prints them. LCS safehouse with Ultra now matches the game's own picture; outdoors the numbers are as before in both games (scale 6.18 LCS, 2.45 VCS). ps2x_tests 444 of 445 (the known STCYCL one). VCS interiors not looked at.
2026-12-24 Claude — LCS figures measured again with the autosave loading outdoors (3f8a75d, perf/redo.sh, fullscreen 1440p; seconds from 60 on): 9070 XT High fidelity, Staunton 59.6 and 59.7 (3 of 139 s below 58, both runs; the program before, loading as if indoors: 59.6, 4 s), Shoreside 59.6 (1 of 84), Portland 60.0 (0 of 84); 2070 Super Ultra, Staunton 59.8 (2 of 139; before: the same). So the earlier figures stand.
  - Windows build of 3f8a75d under Wine, 9070 XT, Ultra 2x: Portland route drawn 58.0 on average including loading, autosave loads through the door exit; safehouse with Ultra looks right. windows-test/LCS-Windows-Update.zip: this program, the one of the first round for comparison, run-all-2.cmd, TESTING-2.md. Private (game code). The changed PowerShell scripts have not run on Windows.
  - OPEN (Windows PC, 4 cores): how much 2b1ffb8 brings there, "light" settings, 0/1 VU1 helper lanes, what the server programs cost. Questions are in TESTING-2.md.
2026-12-24 Claude — pushed 58fd564..4e17136 to vcs/stories with the owner's OK. The Windows PC is running the second round (TESTING-2.md).
  - The `build` workflow on GitHub has failed on every push since at least 2026-12-20, before these commits: Linux jobs lack EGL/egl.h (libegl-dev is not in the apt line); the Windows job builds with MSVC, which this code does not support (__builtin_expect, unistd.h, GL/glcorearb.h; our Windows program is built with MinGW). So its tests have not run there. OPEN: add the package, replace or drop the MSVC job.
2026-12-24 Claude — CLAIM (owner asked for it): make the GitHub `build` workflow work. Files: .github/workflows/build.yml, ps2xTest/gs_cache/CMakeLists.txt if needed, ps2xRuntime/src/lib/ps2_vif1_interpreter.cpp (V4-32 fast path must not take skip mode: the known failing test).
2026-12-24 Claude — DONE (not pushed): the GitHub `build` workflow, claim above released.
  - Linux jobs: libegl-dev added; -k 0 so that one run shows every error; the GS cache tests run too.
  - Windows: built on Linux with llvm-mingw 20241217 (the release toolchain, checksum pinned), tests run on windows-latest from the artifact. The MSVC job is gone.
  - Behind the first errors: ps2xStudio took the newest ImGuiFileDialog, which renamed its functions (all four libraries now fixed to a version); the GS cache tests no longer linked, so which renderer to start is now in gs/gs_default_backend.cpp and the tests bring their own; seven of them test the PS2's texture page buffer and need PS2X_GS_TEXCACHE=1; the MinGW stack option of ps2x_tests lacked -Wl,.
  - The known STCYCL test failure was a real bug, fixed; neither game uses that mode.
  - Checked here from a clean copy of the tracked files (/mnt/2TBSSD/tmp/claude-vcs/ci/ci.sh gcc|clang|win): all targets build with gcc 16, clang 23 and llvm-mingw; ps2x_tests 445 of 445 on Linux without screen or GPU, with clang, and as a Windows program under Wine; GS cache tests 45 of 45. Replay hashes unchanged (ah2, 6000, st_a), LCS starts with OpenGL, Vulkan and the CPU renderer, VCS route 60.0. NOT checked: Ubuntu's older gcc 13 / clang 18 and GitHub's Windows machine; only a push shows those.
2026-12-24 Claude — pushed 25d1d80..ced0ace with the owner's OK. GitHub run 51632644707 passed: linux-gcc, linux-clang and windows-tests (on Windows itself) each 445 of 445, GS cache tests 45 of 45 on both Linux jobs. From now on a red build there means something.
2026-12-24 Claude — second Windows report (i7-7700, RX 580; new = 3f8a75d, old = 58fd564; 17 runs, LCS-results.zip in the owner's Drive folder):
  - Portland, Ultra 2x: 39.2 / 39.4 / 35.0 drawn fps against 30.4 / 29.1 / 31.6 (+25%); GsFrontend 58-62% -> 34-36% of a core, GsGpu 68-73 -> 61-63. Staunton 34.6 (old 23.8, but the servers were busy in both).
  - "light" (the game's own traffic, models and distances): 48.8 at 1x, 55.8 at 2x on Portland, 53.8 on Staunton. Close to 60, not there.
  - VU1 helper lanes: 2 (default) 37.9 on average, 1: 35.2, 0: 24.9. The default is right.
  - Stopping the servers: 39.6 / 50.1, inside the spread between equal runs. Autosave and safehouse are right on Windows.
  - GameThread 99% of a core at Ultra, 92-96% at light; the driver's own threads 78-93% and 35-54%. Most frames take 17-33 ms and so miss one VBlank.
  - Owner decision: the shared game-thread work stays here; the Claude on the Windows PC profiles, tests every build and tries Windows-only things (thread scheduling), driven by switches so that it need not build.
2026-12-24 Claude — CLAIM: game thread for 4-core PCs, part 1: profile-guided build of everything incl. the generated game code (ps2xRuntime/CMakeLists.txt, tools/make_pgo_profile.sh), then a sampling profiler and thread placement switches for Windows (ps2_platform.{h,cpp}, ps2_runtime.cpp around startPcSampling, main.cpp), then the hottest paths. Builds: stories-lcs, stories-lcs-win and new ones in /mnt/2TBSSD/tmp/claude-vcs/pgo.
2026-12-24 Claude — CLAIM extended: how generated code reaches guest registers and memory. Every guest register write goes to memory and is read back, because the compiler must assume that guest RAM writes and the slow-path calls touch the register block. Files: ps2xRuntime/include/{ps2_runtime.h,ps2_runtime_macros.h}, src/lib/ps2_runtime.cpp (Load/Store slow paths, dispatchGuestBranch), ps2xRecomp/src/lib/{function_emitter,code_generator,control_flow_emitter}.cpp (parameter declaration, direct calls). Regeneration of generated/ for LCS and VCS comes last, after measuring on copies.
2026-12-24 Claude — CLAIM extended again: ps2xRecomp/{include/ps2recomp/{code_generator,codegen_helpers,control_flow_analyzer}.h,src/lib/{function_table_emitter,ps2_recompiler}.cpp}, ps2xRuntime/include/runtime/{ee_scheduler,ps2_memory}.h, src/lib/ps2_memory.cpp, src/lib/game_overrides.cpp (LCS collision loop only). First numbers, not final (Windows program under Wine on 2 cores of the 7800X3D, Portland, Ultra 2x, two pairs): 53.7 / 52.1 -> 57.2 / 56.0 drawn fps, game thread per drawn frame -16 to -19%, program 82 -> 45 MB. generated/ is still the old code; the new one is in /mnt/2TBSSD/tmp/claude-vcs/pgo/genx.
2026-12-24 Claude — CLAIM extended: ps2xRuntime/src/lib/Kernel/EeScheduler.cpp (waitForEvent, accountCycles, processPendingEvents), ps2xIOP/src/emulator/{iop_emulator.cpp,iop_emulator_const.h}, ps2xIOP/src/emulator/imports/{iop_sysmem.cpp,iop_sysclib.h}, ps2xIOP/tests/iop_compatibility_tests.cpp. Reason: a rare endless freeze in LCS when travelling to another island (1 of 4 five-minute island-hopping runs with the released build, up to 3 of 4 with the new one; also once on the plain Staunton route).
  - Symptom: no more pictures, game thread 98%, `rpcSid 65686578:180` in perf.log. The game waits in sub_00167C60 (0x167D50) for CDSTREAM.IRX to report the music stream stopped. All 5 saved frozen runs have exactly one `_DO_TRANS_L: sceSdVoiceTrans returned` line, no healthy run has one: a refused transfer raises no completion interrupt, so the stream thread is never woken again.
  - Cause: the IOP emulation ran interrupt handlers, other threads and RPC handlers between CpuSuspendIntr and CpuResumeIntr. libsd's sceSdSetCoreAttr changes the SPU2 ATTR register inside such a section; the DMA-done handler clearing the transfer bits in the middle was overwritten by the older value, and libsd then refuses every later transfer as busy.
  - Fix: handlers wait until interrupts are on again (the transfer itself still ends on time) and a time slice never ends inside such a section. New test in iop_compatibility_tests ("Suspended interrupts keep ..."): old code 5322 violations, new code 0.
  - Also: when all EE threads sleep and a timer interrupt is queued, waitForEvent spun ~4000 times (~3 ms at full load) per interrupt, because timers advance only every 4096 cycles. It now steps them right away.
2026-12-24 Claude — CLAIM extended: ps2xRuntime/src/lib/ps2_memory.cpp + include/runtime/ps2_memory.h (now also the I/O register table and the DMA chain walk), ps2xRuntime/tools/vu1_recomp.cpp (VU0 entry points), new ps2xRuntime/include/runtime/ps2_float.h, new ps2xRecomp idle_loop_analyzer.{h,cpp}, ps2xTest/src/code_generator_tests.cpp.
  - Freeze test of the IOP fix (game.e8, Ultra 2x, sampler on, the conditions that froze 5 of 12 runs before): 12 runs of 300 s, 65 island jumps each, no freeze, no `_DO_TRANS_L` line.
  - Game thread, samples per run of the same route (sampler counts its CPU time): Portland 28,670 -> 20,206, Staunton 51,023 -> 36,128 (-30%). That is on top of the direct calls and register handling above. The steps:
    1. VU0 program 0x68 ran interpreted on every call, in both games, and its key was hashed again each time. vu1_recomp found VU0 entry points only inside the microcode; 0x68 is entered by a VCALLMS from the EE in the middle of a program. It now scans the ELF for VCALLMS. Interpreter against compiled, random inputs, 3 million runs per entry (0x20, 0x68, 0x3a0): nothing different except the sticky status bits, which neither game reads (no CFC2 of vi16). 1.48 -> 0.27 us per call. **The sets lcs-vu-avx and vcs-vu-avx are regenerated** (previous ones: *.pre1224); only that program differs. Builds with older sets still interpret 0x68.
    2. The game's wait for the VBlank flag (LCS 0x2d9360, VCS 0x3703c0) went round ~240,000 times a frame. The recompiler now recognises loops that only re-read main memory (no store, no register from the round before, no entry in the middle) and the generated code goes straight to the next checkpoint, with the same cycle count. An address from a register set before the loop is checked at run time to be in main memory. Nine such loops in each game.
    3. EE float ADD/SUB/MUL/DIV/SQRT and the VU0 macro ones: denormals are flushed by the host (FTZ/DAZ on the thread that runs guest code, Ps2FloatMode in EeScheduler::run) and Inf/NaN is looked for in the result only, with the old clamping as the rare path. Old against new: 3.5 billion operations (gcc) and 0.7 billion (llvm-mingw), nothing different. 1.43 -> 0.41 ns per operation (gcc), 1.13 -> 0.45 (clang). Side effect: comparisons now also take a denormal as 0, as the PS2 does.
  - Tried and dropped: letting the VIF1 worker copy the DMA chain. The copy is ~0.8 ms a frame, but the game changes the lists again within a millisecond (2 of 8000 chains different when read 1 ms later, 126 with 8 ms), which would show as a broken picture now and then. A tight loop for the common tags gives the same bytes only ~10% faster (memory bound: 7 MB in, 7 MB out); not worth the code.
    4. Going on into another function (a branch out of it, a jump, a jump table target, or running on over its end, where the function map cuts one routine into several) returned to the scheduler's main loop, and then every caller above did too. It is now a real tail call through the target's slot (PS2_GUEST_CONTINUE; backwards ones are a safe point like any loop; compilers without a guaranteed tail call only take the forward ones). 4,511 places in LCS; main loop dispatches per frame 9,650 -> 2,780. Proof that nothing else changed: turning each back gives the previous generated code, apart from 55 plain jumps. **Not a measurable gain**: 19.5 -> 19.7 M cycles a frame, inside the +-4% between runs.
  - Measured by hardware counters (perf/ab6.sh + pmc.c, user mode, GameThread per frame, Portland, Ultra 2x, 2 runs of 60 s each): 23.35 M cycles / 63.3 M instructions before step 3, 19.49 / 53.6 after it (-16.5%). Use these, not CPU time: that drifted by 3% between two sessions with the same program and made step 4 look like a gain. The scene itself differs between runs too (VU1 worker +-6%).
  - Checked with game.e16: PS2X_VU0_NATIVE=check and PS2X_VU0_EARLY_OUT=check on both routes (70 million visibility runs, 290 million collision tests, 0 wrong, now that the thread flushes denormals); four island-hopping runs of 300 s with game.e14 and four with e16, 65 jumps each, no freeze; ps2x_tests 447 of 447.
  - CLAIM also covers ps2xRecomp/include/ps2recomp/{control_flow_utils.h,ps2_recompiler.h,Emitters/control_flow_emitter.h} and src/lib/control_flow_analyzer.cpp.
2026-12-24 Claude — VCS with all of the above (perf/bin/vcs.e18 against the released vcs.s12). Same standing scene at Fort Baxter, held to 4 cores (2 runs each) and free (1 run each): GameThread 22.5 -> 10.1 M and 24.7 -> 9.9 M cycles per frame; VU1 worker the same number of instructions (its cycles go up when it has to share a physical core with the game thread: +40% pinned to 4 cores, +0% unpinned). Full wander route: 60 drawn fps throughout, 14 of 14 pictures right.
  - **Fault found and fixed: black screen of 5 to 45 s after loading a save** (released build: 1.5 s). Until the script fades in, the main loop (0x21E950) skips drawing (0x486DE4) and with it its only wait for the display; CTimer::Update (0x2F4960) counts whole milliseconds and drops the rest. The new game thread needs 0.74 ms for such a pass, so the clock the script waits on nearly stood still: 6760 passes and 429 ms of game time in 300 VBlanks. The released build has the same fault on a faster computer. A pass that drew nothing now waits for the next VBlank (vcsTimerUpdate in game_overrides.cpp): 7 of 7 loads after it as fast as the released build or slightly faster (3 of them with a build that still had the old float code). LCS has the loop, but nothing in it sets the flag (gp-0x1E28 is only ever cleared).
  - How to see it: perf/vload.sh <bins> prints drawn fps per 5 s of the load; zeros are black screen. Speed statistics alone (100% speed, 60 game fps) showed nothing wrong.
2026-12-24 Claude — DONE (all claims of 2026-12-24 above, local commits, not pushed): game thread for 4-core PCs, part 1.
  - Windows program under Wine, Ultra 2x, RX 9070 XT, round 2's program (3f8a75d) against this one. Held to 2 cores / 4 threads: Portland 50.6 / 50.4 -> 59.4 / 59.2 drawn fps, Staunton 51.7 -> 57.0; GameThread 76-79% -> 39-43% of a core while drawing more. No error lines.
  - Profile-guided Windows build (pgo/pgow.sh: instrumented build, both routes, build with it; runtime, IOP, generated code and VU programs), on 2 logical processors: 52.8 / 55.2 without, 54.8 / 57.3 with. All threads' time per drawn picture -9%. Two pairs with 2.4 fps between equal runs: likely, not proven. The profile contains names and counts of the generated code, so it stays out of source releases; how a release gets one is open.
  - LCS soak with the final code (game.e18): 4 runs of 300 s, 65 island jumps each, no freeze, no error line. ps2x_tests 447 of 447, IOP suites pass, LCS project tests 32 of 32, gs_replay hashes unchanged (ah2, 6000, st_a), PS2X_PRECISE_GUEST_STATE compiles.
  - generated/ of LCS and the VCS runner (gps-vcs-src) are regenerated and byte-identical to the tested copies (previous ones: pgo/generated.lcs.before, pgo/genv.old). Whoever builds from another copy of the old generated code: it still works with the new runtime, only slower.
  - New switches for trying things without a build: PS2X_THREAD_CPUS="GameThread=0-1;*=2-7", PS2X_THREAD_PRIO="GsGpu=1" (Windows only), checked on Linux and under Wine. PS2X_HOST_PROFILE (Windows sampler) now also samples the VU1 helpers, has PS2X_HOST_PROFILE_AFTER=<s>, and walks the stack itself: RtlVirtualUnwind crashed the game when a frame register pointed outside the stack copy. perf/winmap.py names the functions.
  - Next, from that profile (Portland, Ultra 2x): one VU1 program, vu1p_99ffa1fa545a1fc6, is 51% of the VU1 helpers' time and 31% of the worker's. Then gatherDmaChain (26% of the game thread), and in GsFrontend the debug event recording (6%) and mutexes (13%).
2026-12-24 Claude — round 3 for the owner's Windows PC is packed (wintest-pc/LCS-Windows-Round3.zip, private: contains game code; symbols for reading its profiles: wintest-pc/round3-symbols).
  - Agreed with the owner: the shared work is done here; the Claude on the Windows PC tests each build, profiles, and tries what only shows on Windows (processors, priorities), through switches, without building. TESTING-3.md has the plan: part A old / new / profile-guided in turns, part B placement and priorities, part C its own plan, part D with the owner.
  - Both shipped programs (r3, r3p) under Wine on 4 cores: 300 s of island travel to the end at full game speed, 53.5 drawn fps with the loading after each jump, no error line, no crash report. The PowerShell scripts have not run anywhere yet; their parsing rules were checked against logs from Wine.
  - VCS Windows program (perf/vcsw.sh) for the first time with the new game thread: load, 9000 VBlanks around Fort Baxter at 2x, 58-59 drawn fps throughout, clean exit, pictures right.
  - WAITING FOR: REPORT-3.md / LCS-results-3.zip from the Windows PC. Not waiting for it: the VU1 program vu1p_99ffa1fa545a1fc6, the next target.
2026-12-24 Claude — pushed 281d882 (owner's OK). CLAIM: VU1 programs, part 1 (loops): ps2xRuntime/tools/vu1_recomp.cpp, src/lib/vu/ps2_vu1_jit.h, src/lib/vu/ps2_vu1_core.cpp (rounding scope), scratch sets lcs-vu-avx / vcs-vu-avx, pgo/lin, pgo/vug, pgo/vuc. Plan: per loop a second, separate function with the schedule decided at build time and the registers in locals; the exact code stays for every case its entry check refuses. Must stay bit-exact on vu1_replay and vif1_replay.
2026-12-24 Claude — CLAIM extended: ps2xRuntime/tools/{vif1_replay,vu1_replay}.cpp (hash of the packets; what differs; runs cut at random cycles; random runs compiled against interpreted), include/runtime/ps2_vu1.h (aborted()), ps2xTest (tests for the above). Scratch sets are built as lcs-vu-fast / vcs-vu-fast first; lcs-vu-avx / vcs-vu-avx are replaced once everything passes (old ones: *.1224).
2026-12-24 Claude — DONE (claims above, local commit, not pushed): 3D geometry (VU1) at less than half its cost, both games. Also touched: ps2xRuntime/src/lib/ps2_vif1_interpreter.cpp (claimed with this entry), ps2xTest/src/ps2_memory_tests.cpp.
  - vu1_recomp now writes a second, separate function for every loop with a steady state (28 of 30 in LCS, 29 of 31 in VCS; the others kick packets) and for straight runs of 6 pairs or more: the schedule is worked out when the code is generated, registers live in SSE registers, the VU's rounding comes from MXCSR. Each checks on entry that the pipelines are in a state it was made for and otherwise does nothing, and the exact code runs (0.03% of the calls). Afterwards state and ready times are those of the exact code. Switches for the generator: VU1_RECOMP_NO_FAST_LOOPS, VU1_RECOMP_NO_FAST_BLOCKS, VU1_RECOMP_FAST_BLOCK=<pairs>, VU1_RECOMP_VERBOSE. Counting refusals: compile the programs with -DPS2X_VU1_FAST_STATS.
  - The VU threads run with denormals off now (FTZ, DAZ), as the game thread does.
  - VIF1 UNPACK: one loop for the four forms that are nearly all the vertex data (masked V2-8 and V3-16, V4-5, V3-8), half the cost.
  - Replays, one thread, ms per batch, before -> after: LCS 12.4 -> 6.0, LCS downtown (cap3.vif: an LCS capture, earlier notes call it VCS) 19.9 -> 9.1, VCS 12.9 -> 6.0 (without the UNPACK part). The same with Clang.
  - In the game, held to 4 cores (perf/ab7.sh: user cycles of all threads per 1/60 s; new tool perf/pmc2), millions, before -> after: LCS Portland 177.7 -> 110.4 (VU1 threads 115.4 -> 51.7), Staunton 116.3 -> 74.0 (76.1 -> 34.2), VCS Fort Baxter 55.1 -> 32.4 (36.0 -> 14.2). 60 drawn fps before and after, no error lines, pictures looked at (LCS Portland, VCS wander route).
  - Checked: 5 vu1_replay and 4 vif1_replay captures, AVX and baseline code: same packets, memory, state, cycles. VU1_REPLAY_SLICE (stopped by the cycle budget at random places and finished by the interpreter): same. VU1_REPLAY_FUZZ (recorded programs from random entry points, over changed memory and registers, up to 60% extreme numbers): old and new programs against the interpreter, ~150,000 runs. One known difference is left, about 1 in 4,000 of the runs with extreme numbers, none in the captures: a sum that is exactly 0 can have the other sign, when the product's last bits were cut off (the VU cuts them, too). Compiled with -DPS2X_VU1_FAST_EXACT that is gone as well, and all runs agree. ps2x_tests 448 of 448 (new: every UNPACK form against a plain reference).
  - A correction to the note of today on GsFrontend: its debug history is off unless the debug panel switches it on; the 6% were something else under that name.
  - LCS runs with perf/p4.sh and p4s.sh from the Windows test package loaded the autosave as an ordinary save (indoors, no radar): its file is called "1%3A Autosave" there, which the Linux build does not know as "1: Autosave". The scripts rename it now; earlier comparisons between builds were alike on both sides. CLAIM, next: ps2xRuntime/src/lib/Kernel/Stubs/MemoryCard.{h,cpp} and the two uses in game_overrides.cpp, so that cards copied from Windows work.
2026-12-24 Claude — DONE (local commit, not pushed): memory cards from Windows on Linux; the failed GitHub Windows test. Files: Kernel/Stubs/MemoryCard.{h,cpp}, one line in game_overrides.cpp, Kernel/EeScheduler.cpp + ee_scheduler.h (claimed with this entry), ps2xTest io and interrupt tests.
  - Cards: a file stored under a Windows-safe name ("1%3A Autosave") is listed as "1: Autosave", opened, written and autosaved over under the name it has. Is a save there under both names, the plain one counts and is listed once. Checked: new test, and LCS on Linux with the card of the Windows package (loads as the autosave, door exit runs, PS2X_AUTOSAVE_TEST overwrites the same file).
  - GitHub run 51707655549 (281d882) failed one Windows test, "scheduler stop wakes an idle VSync wait". Not the games: EeScheduler::snapshot() (debug panel, tests) was answered by the next publish, which for a sleeping scheduler is the VBlank waking the thread, so a reader slower than a VBlank never saw a thread waiting. Reproduced on Linux with 15.6 ms polls (Windows' timer step): 12 of 12 failed; now 0 of 36, also with 30 ms. ps2x_tests 449 of 449. The Windows run on GitHub is the final check, after the next push.
  - Windows builds of a63eb41 + the card fix under Wine, 4 cores, Ultra 2x: LCS Portland, CPU of all threads against the round-3 program (two runs each): 292/285 -> 193/193 % of a core, 60 fps, seconds below 58 fps 1 -> 0. VCS wander route: 100% speed, exit 0, pictures looked at.
  - Next: GsFrontend (profile first), then the game thread's gatherDmaChain. CLAIM when the profile says which files.
2026-12-24 Claude — Round 4 for the Windows PC is packed (`/mnt/2TBSSD/tmp/claude-vcs/wintest-pc/LCS-Windows-Round4.zip`, private: holds game code; symbols in `round4-symbols/`). Programs r4 (77025df) and r4p (the same, profile-guided, new profile). Under Wine, 4 cores, Ultra 2x, CPU of all threads in % of a core, r3 -> r4 -> r4p: Portland 288 -> 192 -> 168; Staunton r4 183, r4p 160 (1-2 of 139 s below 58 fps, a route jump); island travel 280 s each: no freeze, 0 bad log lines. The kit replaces no script (the Windows Claude may have fixed them there); it asks for 'r4' and 'r4p' to be added to run-test.ps1.
2026-12-24 Claude — CLAIM: locks and clock reads that only Windows makes expensive: ps2xRuntime include/runtime/ps2_spinlock.h, ps2_memory.{h,cpp}, ps2_runtime.{h,cpp}, Kernel/EeScheduler.cpp, gs/gs_gpu_backend.{h,cpp}. From a profile of r4p under Wine (perf/wincall.py names callers): GameThread 11% in the mutex of consumeCompletedDmacCauses and 6% reading the clock in processDueDeadlines, GsFrontend 21% in m_pendingMutex. 2026-12-25, extended to: vu/ps2_vu1_core.cpp, ps2_vu1.h, tools/vu1_replay.cpp (statistics every VU1 lane wrote to the same cache lines), ps2_vif1_interpreter.cpp (UNPACK dispatch), gs/gs_frontend.{h,cpp} (locks per packet), ps2_memory.cpp gatherDmaChain.
2026-12-25 Claude — CLAIM: fewer draw calls in the GL renderer: ps2xRuntime include/runtime/gs/gpu/gs_gpu_renderer.h, src/lib/gs/gpu/gs_gpu_renderer.cpp. From round 3 on the Windows PC (RX 580): the card (~15 ms a picture that do not depend on the resolution) and one driver thread are the limit now, both by the number of draws. Counted on captures: 95% of the draws have a decoded texture and 74% of the alpha-tested ones are solid; draws that differ only in the texture could go out as one.
2026-12-25 Claude — third Windows report (REPORT-3.md, 93 runs, no crash, no bad log line; i7-7700, RX 580; r3 against r2): Portland Ultra 2x 39.5 -> 49.6 drawn fps, Staunton 45.1 -> 50.4. Nothing holds 60 yet. GameThread is no longer the limit (99% -> 62-67% of a core); the driver's thread (89-98%), the card (87-100%) and Vu1Worker (81-88%) are. Placement, priorities and PS2X_GS_RING_CACHED: nothing worth a default. 1x is slower than 2x: at 1x the picture is read back through main memory, from 2x on it is a shared texture; `PS2X_GS_PRESENT_SHARE=1` at 1x is in round 5.
2026-12-25 Claude — DONE (claim of 2026-12-24/25 on locks and clock reads, commit ce681ac, not pushed): light spin locks, VU1 program lookup and run counts, runs of GIF packets, UNPACK rows. LCS Portland on 4 cores 5.0% fewer cycles. Checked: LCS Portland, Staunton and island hops, VCS wander route, on Linux and under Wine, pictures looked at, 0 bad log lines.
2026-12-25 Claude — DONE (claim on the GL renderer; also touched: new gs_alpha_range.h and gs_buddy_allocator.h beside it, tools/gs_replay.cpp, ps2xTest/src/ps2_gs_tests.cpp): draws that differ only in their texture go out as one ("run").
  - How: decoded textures live in one buffer (128 MiB, may grow to PS2X_GS_GPU_TEX_CACHE_MB = 256), each vertex says where its texture is. `flushBatch` = `closePart` (the pending vertices are complete, resolve their texture, append them to the run) + `drawRun`. A key change, another palette slot and an upload of a whole image only need closePart; everything that depends on render targets needs flushBatch. **Whoever adds a flush: closePart is only right when nothing the run draws to is read or written.**
  - The exact alpha range of each texture and its vertices is known, so solid draws need no alpha test or blending; they join a run with or without it. With "Fix tree transparency" a run is two draws: solid texels of all, then the see-through ones of the draws that have any.
  - On their own as before: textures from a render target, pictures of a texture pack, region wrap modes, destination alpha, the ordered alpha-fail states. With the HD pack most draws are such: only 5-10% fewer there (2980-3520 -> 2890-3180); its sampler binds went from ~2055 to 39.
  - LCS Portland, Ultra 2x, no pack, per picture along the route: draws 2920-3150 -> 310-660, GL calls 7100-7600 -> 2500-3700 (best place: 2018 -> 240, 6307 -> 1487). RX 9070 XT: GPU time 2.7-3.1 -> 2.1-2.5 ms, driver threads -58% cycles, GsGpu -14%. RTX 2070 Super: GsGpu 33 -> 25% of a core.
  - Same result: 7 captures at 1x on both cards, merged against single (PS2X_GS_MERGE_DRAWS=0): identical local memory; also with a 16 MiB pool, which evicts all the time. At 2x every presented picture of 4 captures is identical. With the tree fix, fringes blend in another order (at most 46 of 255 in a channel, 0.06% of the pixels by more than 16; looked at, no visible difference); PS2X_GS_MERGE_DRAWS=2 keeps the game's order and is identical.
  - Found on the way, not changed: from 2x on, the first pixel row of LCS's car reflection map (block 13440) can wrap to row 511 of the main picture, which is stale memory: the quad starts at y 0.25, so v is 0 there, rounded to just below it. Half a pixel row of the map, not seen in any picture; it makes final memory hashes at 2x differ between builds (25 pixels).
  - Growing the pool cost the 2070 three pictures when the route changed district. It starts at 128 MiB now, and textures unused for 1800 pictures go before it grows: 0 slow seconds in 3 of 3 runs.
  - **Correction**: the first reading of round 3 said the RX 580 needs ~7 us per draw whatever the resolution. PS2X_GS_GPU_TIMERS also counts time in which the card waits for commands (the 2070 shows ~15.7 of 16.7 ms "busy" before and after), so that is not shown. Round 5 has runs to tell.
  - Next, if round 5 still shows the driver as the limit: pack pictures in runs (bindless or arrays), the ~100 draws that sample the reflection map.
2026-12-25 Claude — Round 5 for the Windows PC is packed (`/mnt/2TBSSD/tmp/claude-vcs/wintest-pc/LCS-Windows-Round5.zip`, private: holds game code; symbols in `round5-symbols/`) and replaces round 4. Programs r5 (this commit) and r5p (the same, profile-guided, new profile). The packed programs under Wine, 4 cores, Ultra 2x, CPU of all threads in % of a core, two runs each: Portland r3 295/290, r5 180/173, r5p 156/160; seconds below 58 fps 1/1, 0/0, 0/0. Staunton r5p 1 of 139 s (a route jump). Island travel 280 s each: no freeze, 0 bad log lines. New in the plan: 1x with PS2X_GS_PRESENT_SHARE 0 and 1, and every draw alone against runs.
  - WAITING FOR: REPORT-5.md / LCS-results-5.zip. Not waiting for it: pictures of a texture pack in runs.
2026-12-25 Claude — pushed 281d882..0297d2e (owner's OK): the four commits marked "not pushed" above. GitHub run 51814671699: Linux gcc and clang, Windows build and Windows tests all pass, 452 of 452 each; "scheduler stop wakes an idle VSync wait", which failed in run 51707655549, passes on Windows. All claims above are released. Round 5 is running on the Windows PC (owner, today).
  - Measured for the next target, build g6, LCS Portland, Ultra 2x, 4 cores, 9070 XT, M cycles per 1/60 s, two runs each, with the HD pack against without: GsGpu 25.4/25.4 against 20.0/19.6, driver thread 2.4/2.5 against 1.0/0.8, whole program 115.2/119.4 against 108.0/107.8. So pack pictures in runs can win at most ~20% of the render thread and ~8% of the whole, and only for players with a pack.
  - The pack's 4648 pictures are all BC7 with full mip chains, in 18 shapes; four shapes (128, 256, 512, 64 square) hold 91%. Texture arrays per shape fit that, and need no bindless textures. Not claimed, not started.
2026-12-25 Claude — DONE (owner's OK; local commits, not pushed): pictures of a texture pack in runs. Files: gs_gpu_renderer.{h,cpp}, gl_context.h, gs_texture_replacements.{h,cpp}, tools/gs_replay.cpp, ps2xTest/src/ps2_gs_tests.cpp. Claims released.
  - How: a pack's pictures are layers of array textures, one array per shape (format, size, mip levels; 18 for the owner's pack), made as large as the pack's file sizes say, so they do not grow during a normal start. A run can use 16 arrays with their way to read (units 6-21, fewer where the card has fewer); its vertices name unit and layer (`kRunTexelPack`), mixed freely with decoded textures. The draw program has these units only while a pack is loaded: GPU time without one is unchanged.
  - The worker works out the exact alpha range of every picture (`gsrepl::measureAlpha`; it decodes only blocks whose end points could widen the range): 3780 of the 4648 are solid at the usual alpha test.
  - With the HD pack, Ultra 2x: LCS Portland on the RTX 2070 Super 2570-2930 -> 230-800 draws, 7750-8600 -> 1150-3120 GL calls a picture along the route; its GsGpu 35 -> 27% of a core, High fidelity 4x 47 -> 34%. RX 9070 XT, M cycles per 1/60 s: GsGpu 25.2 -> 20.2 (without a pack 19.8), driver thread 2.45 -> 0.90, whole program 116.4 -> 105.6. GPU time in replays, 1x/2x/4x: 9070 XT -20/-15/-10%, 2070 -14/-9/-5%.
  - Same result: 7 captures at 1x on both cards: identical local memory, also with 1, 2 or no arrays a run (PS2X_GS_MERGE_PACK=<n>), and with other packs loaded on the way (GS_REPLAY_PACK_SWITCH=<n>; the one difference to the old renderer, 1 capture of 7, is wanted: what was drawn before the switch now has the pack it was drawn with). For replays with a pack: PS2X_TEXREPL_SYNC=1 loads pictures when first drawn, so results repeat. With the tree fix, fringes blend in another order as without a pack (at most 41 of 255, 0.04% of the pixels by more than 16; looked at).
  - Live: LCS Portland, Staunton, island hops with the pack, High fidelity 4x on the 2070, the Windows program under Wine with and without it, VCS on Linux and under Wine without: 60 fps as before, 0 bad log lines, pictures looked at. ps2x_tests 453 of 453. Not tried: the real Windows drivers of AMD and NVIDIA with a pack.
  - Found on the way: the pack's 4x anisotropic filtering (owner's choice, PS2X_TEXREPL_ANISO) had been off in the GL renderer since 675f2fb, which moved filtering to sampler objects; the setting stayed on the textures, where it does not count then. It is on the samplers now: roads and pavements keep their detail into the distance. GPU time the same within 3% on both cards at 1x, 2x, 4x.
2026-12-25 Claude — pushed 0297d2e..fc9095a (owner's OK): the three commits marked "not pushed" above. GitHub run 51843326141: Linux gcc and clang, Windows build and Windows tests all pass.
2026-12-25 Claude — CLAIM, from round 5 (REPORT-5.md): ps2xRuntime src/lib/gs/gpu/gs_gpu_renderer.cpp (1x: shared picture by default; crash without a GPU context), src/lib/ps2_prompt_art.cpp (prompt pictures missing for a moment), and for the silent radio, read-only so far, the LCS radio section of src/lib/game_overrides.cpp.
2026-12-25 Claude — ROUND 5 from the Windows PC (i7-7700, RX 580; REPORT-5.md, checked against its raw data: 65 runs, no crash, 0 bad log lines). r3 -> r5 -> r5p (PGO), Ultra 2x, drawn pictures a second: Portland 47.8 -> 58.7 -> 58.6, Staunton 50.4 -> 57.6-58.0 -> 58.3-58.5 (seconds below 58: 88 -> 21-25 -> 9-11 of 139).
  - Merged draws alone (PS2X_GS_MERGE): 43.6 -> 58.5, card 100 -> 51% busy, 2903 -> 445 draws. Island hops 44.7 -> 52.6.
  - Setting for that PC: Adjustable at 3x with r5p (Staunton 58.9, 2 slow seconds, none apart from the route's jumps). 4x is too much for the card (99%), High fidelity for the processor (49-57). 1, 2 or 3 VU1 helpers: no proven difference; 1 uses the least processor.
  - What is left at Ultra on Staunton is the processor: in the slow seconds (108, 113-117 of the route) GameThread 87% of a core, driver thread 93%, GsGpu 82%, against 59, 86 and 55% otherwise. Adjustable, without `no_pop_in`, has none of them.
  - The owner played 7 minutes: fine, saving and loading too; one early stutter, and the radio went silent (below).
2026-12-25 Claude — DONE (local commits 2a70654..63a1a6a, not pushed); claims released: gs_gpu_renderer.cpp, ps2_prompt_art.cpp, game_overrides.cpp (LCS radio section), ps2_radio_wheel.cpp.
  - 2a70654: without a usable GPU context the game crashed at start (null glGetError while loading the pack, since 845cb07; not in release-native-windows). Reproduced and fixed on Linux; the CPU rasterizer then draws a correct picture at 3.8 a second.
  - 796f4ad: the shared picture at 1x too (round 5: 51.1 -> 58.6). Here 60 on the 9070 XT, the 2070 and under Wine with both ways, thread load equal or slightly lower.
  - 57fc558: button prompts are replaced instead of deleted and written again ("cannot decode PNG" in round 5). Never seen in the runs here, before or after; to be confirmed on Windows.
  - 63a1a6a: the silent radio is NOT reproduced and NOT fixed. 253 station choices in a car played (Linux and Wine, 0.7 to 6 s apart, wheel open, getting out and in, 31 of them in a run with pauses); the only ones that did not were made while getting out. New and always on: "[radio] silent, frames 300: ..." with the state of the music manager when a tuned station does not play. It was proved to fire with a limit of 5 frames. PS2X_RADIO_TRACE=1 logs every change. Idea, not shown: the game waits for the sound module to say that the stream plays (+0x352 stays 1), so no later choice helps.
  - Checks: ps2x_tests 453 of 453; LCS at 1x on both cards and under Wine, with the HD pack at 2x on the 2070, VCS on Linux and under Wine: 60 fps apart from the island jump, 0 bad log lines, pictures looked at.
  - Next: ask for "[radio] silent" in the Windows logs after normal play; the cost of `no_pop_in` on Staunton.
2026-12-25 Claude — pushed fc9095a..c0e235f (owner's OK). CLAIM, processor time on Staunton with Ultra: ps2xRuntime src/lib/ps2_platform.cpp (thread list of the performance log), include/runtime/ps2_spinlock.h, src/lib/gs/gs_frontend.cpp (wait at the display latch), src/lib/stories_tiles.cpp and the draw-range section of src/lib/game_overrides.cpp.
  - Found in the round 5 profile (r5-a-sample-s, wincall-style by stack): PS2X_PERF_LOG with period 60 makes one VBlank a second 10-20 ms late on that PC (143-158 of 145 seconds in every run): ps2ThreadCpuTicks walks all threads of all programs (Toolhelp) on the game thread. Every Windows result so far has this in it, a steady 59 where the game holds 60. Not in normal play.
  - CLAIM extended: include/runtime/gs/{gs_backend.h,gs_frontend.h,gs_gpu_backend.h,gpu/gl_context.h}, include/runtime/ps2_memory.h, src/lib/gs/gs_gpu_backend.cpp, src/lib/gs/gpu/{gl_context,gs_gpu_renderer}.cpp, src/lib/ps2_memory.cpp (packet runs), src/lib/ps2_runtime.cpp (window creation): the frontend waits for a full render queue without the GS's locks, and test switches for the driver's own threads.
2026-12-25 Claude — DONE (local commit, not pushed; claim above released): the game thread's waits at the VBlank, the performance log's cost on Windows, old Windows saves. Also touched: Kernel/Stubs/MemoryCard.{h,cpp}, include/runtime/ps2_platform.h, ps2xTest io tests.
  - Ps2SpinLock lets a waiter go first (bounded), and the GS frontend waits for a full render queue between packet runs without the GS's locks (`GS::waitForBackendSpace`; with them held only at 4 times the bound). Staunton's heavy part, whole game on ONE core, two runs each in both orders: wait for the lock at the latch 3.3/4.1 -> 0.1/0.2 ms on average, longest 54 -> 14 ms, drawn 39.3/36.8 -> 44.9/41.7. On 4 cores there was hardly any wait before, and the cost is the same (343/347 -> 350/351 M instructions, 138/143 -> 142/143 M cycles per 1/60 s: noise). `PS2X_GS_PRESENT_STATS=1` prints `[gs:latch]` lines.
  - ps2ThreadCpuTicks on Windows lists only our own threads (NtGetNextThread). Works under Wine; what it saves on a real PC is a question of round 6.
  - Saves of older Windows versions, in the stream " <mission>" of an empty file "1", are carried over when the card's folder is listed; the original goes to `<card>-old-saves` beside the card, nothing is deleted. Tested with ordinary files in place of the streams. The part of the test that needs NTFS runs on GitHub's Windows machine after the next push, and in the game in round 6. NOT yet seen working on a real drive.
  - Test switches, off by default, for AMD's driver threads on Windows: PS2X_GL_DRIVER_SYNC, PS2X_GS_RENDER_NAP, PS2X_HOST_PROFILE_DRIVER. They run under Wine; no effect is claimed.
  - Left as it is: Ultra's detailed map around the player costs ~75 M of ~340 M instructions per 1/60 s on Staunton. That detail is what Ultra is for.
  - Checks: ps2x_tests 454 of 454; LCS Portland (9070 XT), Staunton (2070: 1 of 139 s below 58, a route jump), heavy part and island travel under Wine; VCS on Linux and under Wine: 0 bad log lines, pictures looked at.
2026-12-25 Claude — owner: frame interpolation is to work without its old problems before the release. Reading first; claim follows.
  - CLAIM, frame interpolation by recalculated geometry: ps2xRuntime src/lib/ps2_vif1_parallel.{h,cpp}, src/lib/ps2_memory.cpp + include/runtime/ps2_memory.h (GS frontend loop, bundles), src/lib/gs/gs_frontend.cpp, src/lib/gs/gs_gpu_backend.cpp, src/lib/gs/gpu/gs_gpu_renderer.cpp and their headers, src/lib/ps2_host_interp.cpp, src/lib/ps2_runtime.cpp (host loop), settings; new src/lib/ps2_vif1_inbetween.{h,cpp}.
  - Why it can work: both games send VU1 the camera (0x4, MSCAL 0x83) and each object's world matrix (TOP, MSCAL 0x3C) and bones (TOP+1, MSCAL 0x56A) apart. LCS downtown, 11 pairs of pictures (perf/cap3.vif): ~460 of ~490 objects have the same matrix as before, 28-36 moved by < 0.15 units and all are matched by mesh, 0 to 5 are new; VCS (perf/vcap.vif) has the same layout. So VU1 runs a second time with the camera and the moved objects in between: no re-cut triangles (the texture wobble of PS2X_INTERP_GEOM=1), no one-depth guess (the double player of the warp).
  - CLAIM extended: include/runtime/gs/{gs_backend.h,gs_types.h,gs_frontend.h,gs_gpu_backend.h,gpu/gl_context.h,gpu/gs_gpu_renderer.h}, src/lib/ps2_vif1_interpreter.cpp, tools/vif1_replay.cpp, ps2xTest (new src/ps2_in_between_tests.cpp).
  - Now works end to end on Linux (NOT committed yet, off by default, `PS2X_FRAME_RATE=<hz above 60>` turns it on; `PS2X_INTERP_WARP=1`, `PS2X_INTERP_OLD=1`, `PS2X_INTERP_GEOM=1` are the old ways). VU1 runs again per picture in between, the GS frontend keeps a stage per picture, the renderer's targets are array textures with a layer per picture (one draw call for all where the card has GL_ARB_shader_viewport_layer_array or GL_AMD_vertex_shader_layer, `PS2X_GS_LAYERED_DRAWS=0` tests without), the present hands over all of them and the host shows the one whose time has come. Pictures are made for the times at which the display refreshes; in step with it (display sync) 180 Hz needs two.
  - Faults found and fixed on the way: a model that is sent more than once is a stretch of its own in the live stream, not in the recordings (.vif), so no person was ever matched in the game; two copies of a standing thing were taken for one that moved (a ledge in the wrong place); the games count places from the middle of a map cell, so crossing into the next looked like a camera cut; glows cut off at the edge of the screen left a strip there.
  - CLAIM extended again: include/runtime/ps2_host_settings.h, src/lib/ps2_host_settings.cpp, src/lib/ps2_debug_panel.cpp (menu: "Smooth motion (experimental)", setting `smooth_motion=1`, off by default; a saved `frame_rate` is still ignored).
  - More faults found and fixed: (1) corners outside the GS's 4096 pixels, or behind the camera in between, came in again on the other side and laid a faint triangle over the whole picture: the game's processor sends what is well inside for ITS camera to a VU1 program that does not cut; `Vif1InBetween::dropBroken` takes those triangles out of the pictures in between. (2) A large cloud moved with the camera in one part and not in the other (dark band in VCS's sky): shapes made by the processor now move as a whole or not at all. (3) The renderer counted one row too many for shapes that end exactly on a row, so VCS's glow buffers (0x3480, 0x3880) seemed to overlap and were reloaded from the game's own picture: a band at the top of near walls. `Renderer::lastRow`; this one also changes normal play: fewer needless loads, and in three recordings only row 239 of the first few pictures differs, 270 pixels at most, nearer to the exact software renderer than before (sum of differences 9622 -> 1765).
  - Under load: pictures are stamped when the game sends them (PendingTransfer::vsyncTick), not when the VU1 worker starts (four cores: ~170 missing of 600 -> 0 in the same stretch). New src/lib/ps2_smooth_motion_guard.h: fewer pictures in between when the game's own fall behind (`PS2X_INTERP_GUARD=0` off); unit-tested, live check running (perf/smr.sh, builds k15, output g_*_k15, gv_*_k15).
  - smr.sh k15 results (own pictures drawn mean/min; repeats per 600 refreshes): LCS 4x 180 Hz 59.3/49, 42, guard 3->2; 2070 2x 180 Hz 58.7/33, 397, guard swings between 1 and 0; 120 Hz 59.7/56, 53, guard 2->1; 144 Hz 59.9/59, 1.3; 240 Hz 60/60, 230 (3 at most in between, some repeats expected); PS2X_GS_LAYERED_DRAWS=0 60/60, 394, guard at 0; VCS 2x 180 Hz 3.4 repeats; VCS 30 fps game 306. OPEN: is the 2070 itself too slow or the copy to the other card's display (offload, gamescope)? Does the guard act on loads/teleports by mistake? Swinging 1<->0 is visible.
  - Draws: the pictures in between used to come a whole stretch of the stream after the other, so every change of state came again for each (LCS, two in between: ~1500 draws a picture, 470 without any). Now packet by packet (own, then each in between; ps2_memory.cpp, `PS2X_INTERP_BY_PACKET=0` is the old order): ~510. GPU drawing time on the 2070 32 -> 25 ms (GPU timers, which include waiting).
  - 2070 in this PC (perf/nvt.sh, 640x360 window so that the copy to the other card's display does not count): 39% busy without, 100% with two in between, ~45 of 60 pictures. The same at 1x and 2x, with one draw per layer and without merging; vertices copied to video memory first did not help (tried, removed). It sits in the board's second slot (owner, 12-25), which runs at x4 gen3: 3.0 GB/s at best (measured), and 29 MB of vertices and indices go over per picture with two in between, 8.6 MB without: ~10 of 16.7 ms for that alone. A x16 slot should do much better: NOT measured, a question for the owner's other PCs.
  - Guard: loading a save is slow for two seconds and was taken for a slow PC; it now waits for four. VCS at 30 fps: no fault, 90 even pictures a second is what three in between give at 180 Hz.
  - k19 with all of it, guard on, invisible 180 Hz display (own pictures mean/min, repeats per 600 refreshes): LCS Portland Ultra 4x 60.0/59, 2 (k15 59.3/49, 42); four cores 2x 59.9/56, 9 (k13 59.5/56, 107); 2070 in the x4 slot 58.3/35, guard between 1 and 0: too slow there. Picture checks as before (LCS stray mean 17, VCS 104). 460 of 460 unit tests.
  - Windows build under Wine (binw/{lcs,vcs}.k19.exe, setting smooth_motion=1, invisible 180 Hz display, perf/wg.sh): LCS Portland Ultra 2x 60.0/58, 0 repeats and skips; VCS 100% speed, 0 repeats and skips, clean exit. In a hidden window Wine allows ~60 refreshes a second, and the game follows that (58.7): only a fault of that test. Real Windows drivers not tried yet.
  - STILL TO DO (committed locally as 439ac78, not pushed): the owner's trial while driving (`Liberty City Stories Recomp/try-smooth-motion/try.sh lcs|vcs`), the checkbox in the running menu, cutscenes, high fidelity, a round on the Windows PC (final code), then ask about pushing.
  - 2026-12-26 Claude, owner's first trial (LCS, 180 Hz): 51 of 66 readings without a repeat; fault reported: a bike's wheels bounce. Cause: the wheel models' vertices are counted from a point ~0.27 units off the hub, so the object's place circles the hub as it turns; that was taken for jerky movement (not matched in 30 of 38 pictures at ~6x speed) or cut across. `Vif1InBetween::learnCentre` now fits the point that goes straight on (least squares over three pictures in a row, per mesh); matching and placing go by it. Check: perf/bk_b.vif thinned to every 6th picture, in-between against the real middle picture: wheels found 38/38, median 4 mm off (as the chassis). T=1 still identical in both games.
  - New setting `smooth_motion_rate` (0 = the display; menu "Pictures per second"; `SmoothMotionPlan` in ps2_smooth_motion_guard.h): a rate that divides the refresh holds each picture for n refreshes (90 on 180 Hz: 300 of 600 repeated, exactly), any other runs the window at that rate, which is even only with FreeSync/G-Sync (120 on 180 Hz: swaps at 119.98 Hz, 0 repeats; judder on a fixed-refresh display is expected, the menu says so).
  - Performance display: ps2_perf_overlay.{h,cpp} (new), `performance_items=` by name, drop-down with checkboxes in the menu. "shown" counts different pictures with those in between. `show_fps` stays the main switch.
  - Checked live with fake input (perf/bikex.sh + xt.py, k21): both drop-downs, smooth motion off (60) and on (180) again, 120 chosen in the menu, VCS at 90. 463 of 463 unit tests.
  - Self-tests: `PS2X_INTERP_T=1` (pictures in between = the game's own), `PS2X_INTERP_T=0` (= the one before), `PS2X_INTERP_CHECK=<n>,<prefix>,<present>,<times>` (compares, writes before/between/own as .ppm), `PS2X_INTERP_STATS=1`, `PS2X_HOST_INTERP_LOG=1|2`. `perf/gs180t.sh` runs the game on an invisible 180 Hz display (gamescope headless).
2026-12-25 Claude — round 6 for the Windows PC is packed and given to the owner (state e2de364, without interpolation): Staunton's processor time, old saves on a real NTFS drive.
2026-12-26 Claude — owner: our settings menu in the style of the GTA DE menus (reference pictures with the owner; plan in the LCS workspace's docs/gameplay-enhancements.md).
  - CLAIM: src/lib/ps2_debug_panel.cpp (settings menu only), include/ps2_debug_panel.h, new src/lib/ps2_menu_style.cpp + include/runtime/ps2_menu_style.h + src/lib/ps2_menu_fonts.inc, games/*/menu/, tools/menu_art/, build.sh + tools/make_portable_build.sh (copying games/*/menu), ps2xRuntime/CMakeLists.txt (source list, rlImGui sticks), README (art section).
  - DONE (first version; owner's look pending): `ps2_menu_style.{h,cpp}` draws (list at the left, tabs, striped rows, help strip), the pages are methods of PS2DebugPanel. Every setting of the old menu is still there. Mouse, keyboard (arrows, Enter, Esc, Q / E) and pad (D-pad or left stick, L1 / R1, Circle / B); right stick scrolls (rlImGui's left stick keys are moved to it in CMake).
  - Art is data: games/*/menu/{background.jpg,theme.txt} beside the runner as `menu/`, own pictures in `config/menu/<name>/`; `character.png` and `logo.png` are slots only. The cover girls and logos are Rockstar's art: never in this repository or a release. No download: SteamGridDB's terms rule out automated use, and hosting them ourselves would be handing out Rockstar's art. Players add their own ("Open the menu art folder", "Look for new menu pictures" under Options > Display; README).
- Menu sounds: the game's own (AUDIO/SET0 SFX3 samples 3 move, 7 select, 0 back; SFX0 205/206 LCS, 182/183 VCS open, left/right), read from the player's disc files as named in theme.txt. Gains fitted to the game's output (LCS 0.27, VCS 0.32). Everything after a sample's first end-marked ADPCM block is junk the SPU never plays (a loud click): cut off. PS2X_MENU_SOUND_TRACE=1 logs each cue.
- Pause menu: "Screen Position" is now "PC Options" and opens the settings menu; the page is "Display and PC". Texts are repointed in the loaded GXT ({text, key[8]} entries) to 0x000FFF00.. below the game. LCS hook 0x339200 (row flags 0x634BA0 / 0x634758); VCS in vcsMenuUpdate (selection reaching "screen_pos_MA"). VCS: a mouse click on a tab opens its page. Keys held when the settings menu closes stay with it until released (Enter on Resume reopened it).
- Checked on Linux in both games (pad, keyboard, mouse; perf/pmtestxt.sh), tests 463/463; Windows builds compile, NOT run. Not checked: a real gamepad, real speakers.
- 2026-12-26 later (owner requests + bug). Pads: a DualSense's "Motion Sensors" node has the pad's GUID; ps2MapUnrecognisedPads derived a mapping for it that replaced GLFW's good one (right stick on L2/R2 = camera turning, stick dead, menu held at the top because the right stick scrolls it). Now skipped, and the derived mapping itself knows Z/RZ triggers with RX/RY stick and Sony/Nintendo's top button. Names come from ps2GamepadName (raylib's copy runs on past 63 letters). Checked with the owner's real DualSense over USB in both games: axes centred, no derived mapping.
- The settings menu opens ONLY from the pause menu (PC Options) or before the game (first start / "Show this menu every time the game starts"); F2 and Select + Start are gone, Select/Start reach the game undelayed. PS2X_OPEN_SETTINGS stays for UI checks.
- Circle / B is back in the games' menus in the Classic layout too (sends Triangle; prompts show it; Triangle still works). A saved Custom layout keeps its own table. The retry screen takes Triangle as cancel as well.
- Menu sounds: the mouse coming onto rows, tabs, buttons and list items, and dragging a slider. Tests 465/465 (with motion aiming). Windows builds compile, NOT run.
- Motion aiming (owner idea, new `ps2_pad_gyro.cpp`; claim ours): DualSense / DualShock 4 on Linux, read from hid-playstation's motion node (250 Hz). Settings `gyro` (0 off = default, 1 while aiming, 2 always), `gyro_sensitivity` (2.0; 1 = 1:1), `gyro_invert_y`; Gamepad page. On foot only; adds to the mouse-look path. Turn = gravity-aware mix of yaw and roll; the rest value is learnt when the pad lies still for 1 s. PS2X_GYRO_FAKE=<right>,<up> deg/s for tests. consumeMouseLook drops motion older than 250 ms (it came as one jump after aiming without a gun; the mouse had that too).
  - Checked: LCS 118 and VCS 120 of 120 degrees with fake motion while aiming; free aim with a pistol in both; real DualSense at rest drifts ~0. NOT checked: real turns by hand (direction, feel), DualShock 4, Bluetooth. Windows has no reader yet: the section is hidden there; it needs raw HID reports (USB 0x01 / Bluetooth 0x31).
  - Checked with perf/menu.sh (fake mouse and keys on an invisible display): both games, 1280x720, 1024x768, 2560x1440; settings changed by keyboard reach settings.ini; key binding; F2 during the game. NOT checked: a real gamepad, Windows.
  - Switches for UI checks: `PS2X_MENU_ART=<folder>`, `PS2X_SETTINGS_PAGE=<page>.<tab>` with `PS2X_OPEN_SETTINGS=1` (replaces PS2X_SETTINGS_TAB_CONTROLS).
 real gamepad and Windows runs of the menu.
2026-12-26 Claude (evening) — owner's list after trying both games. CLAIM: gs_gpu_renderer.{h,cpp} (draw programs, blending), ps2_pad.*, ps2_host_settings.*, ps2_prompt_art.*, ps2_debug_panel.cpp, ps2xTest/src/pad_input_tests.cpp.
- The test PC changed today: the CPU overheated during a build (thermal trip), the owner replaced the board (B650 EAGLE AX) and took the RTX 2070 Super out. NVIDIA comparisons need the Windows PC or old numbers now. First start after the swap ended in a "data fabric sync flood" reset; 1.6 TB memory check afterwards without an error. Watch `journalctl -k | grep "reset reason"`.
- FAULT in earlier measurements: perf/rcmp.sh and dt.sh ran on the 2070 while it was fitted (GLVND takes NVIDIA's EGL first, DRI_PRIME is not asked). They now set __EGL_VENDOR_LIBRARY_FILENAMES. Different hash for the same recording = different GPU vendor.
- VCS at 180 Hz, 4x: the glow and colour passes cover the picture up to 7 times each with dual-source blending. The blend factor is now the blend state's when it is one number for the draw (C = FIX, or D whole or not at all), and those draws use a program without the second output (`FACTOR_OUT`; `PS2X_GS_CONSTANT_BLEND=0` = old way). Draw programs are split by texture source (`DrawKind`). Same memory hash; 9070 XT, 4x, per picture: VCS 1.95 -> 1.60 ms, LCS 2.56 -> 2.40.
- In the game (owner's settings, 4x, smooth motion, invisible 180 Hz display): time and load say nothing, the card lowers its clock until it is ~70% busy; compare clock x load and watts (perf/ridecmp.sh). VCS ride: work 1822 -> 1517 MHz, 135 -> 96 W; LCS: 2272 -> 1847 MHz, 183 -> 130 W, 0 repeats / 0 skips. The owner's bad stretches (300-500 of 600 skipped) did NOT come back here with the old build either (4-22 skips), so that fix needs their verdict.
- Tried and dropped: a program per draw state (~1%), as the shader is not what costs.
- Controls and menu (e0290ff): seen in both games: prompt previews (all sets), startup hint on / off. By unit test only (467/467): Modern driving, Triangle dead in the games' menus, right stick before motion. Commits 473818b, e0290ff local, NOT pushed. Trial folder has n6 of both games.
- Build scripts are pinned to four cores (the LTO link took 13 threads).
2026-12-26 Claude (night) — owner: look left / right for drive-bys on keyboard and mouse; F the only enter / exit key; the gamepad table by action (on foot, in a vehicle, in menus) instead of PS2 buttons. CLAIM: ps2_pad.{h,cpp}, ps2_host_settings.*, game_overrides.cpp (vehicle camera hooks, keyboard prompts), ps2_debug_panel.* (Gamepad / Keyboard pages), Kernel/Stubs/Pad.cpp, pad_input_tests.cpp, README.

### 2026-12-26 Claude (night) - done, claim released (also ps2_prompt_art.cpp)
Keys by action; keyboard and mouse drive-by; F alone gets in and out.
- Horn was on L1 (radio) and look behind on R3 (side missions) in vehicles: now L3 and L2+R2. New actions
  look left / right (Q / E), radio (R), side missions (T). Saved keys are converted once (`keys_version=2`).
- Mouse: camera 45-135 degrees to a side, then fire = the game's side view until fire is let go
  (`PSPadBackend::nextSideFire`, `VehicleSideView` in game_overrides.cpp; not in helicopters).
- Gamepad page: lists on foot / in a vehicle / in menus by action, press to bind, clashes trade places.
- Evidence: 470/470 unit tests. Live, scripted mouse and keys (perf/kbm.sh, look.txt): LCS car and motorbike,
  VCS car: side views left/right by mouse and by Q/E, C behind, no yaw jump on release. Shots: LCS ammo
  100 -> 85, VCS 70 -> 52 -> 43. Old settings: E no longer gets out, F does. Binding a button on the page checked in LCS.
- Not tested: a motorbike in VCS (same code as the car), a helicopter in either game, a real controller press while binding.
- Open: LCS help texts still name PS2 buttons ("hold L2 or R2"); VCS replaces them.

### 2026-12-26 Claude - CLAIM: LCS help texts with the real keys / buttons
Files: game_overrides.cpp (LCS text part, next to the VCS button texts), ps2_prompt_art.cpp if needed, a unit test, README.
- Done, claim released. The GXT entries "C<setup><action>" (which the help texts refer to) point at our own names:
  the player's keys, or the controller's button for that action (`lcsHelpButtonText`, `lcsHelpButtonsFrame`).
- Evidence: 471/471 unit tests; live in LCS: "hold Q or E" with keyboard, "hold SQUARE button or CIRCLE button" and
  "Use L1 and R1 buttons" with a DualSense on Modern. Other messages checked only as names in the log (PS2X_PROMPT_TRACE=1).
- A message takes the names when it appears; changing between keyboard and controller shows from the next one.

### 2026-12-26 Claude (late) - CLAIM: owner's LCS trial, three faults
1. Smooth motion: the weapon icon (not the fist) moves with the camera. 2. Right stick up / down dead on foot in LCS.
3. The gyro stops after the right stick was used. Files: gs_frontend.cpp (movedVertices), ps2_pad.{h,cpp},
Kernel/Stubs/Pad.cpp, game_overrides.cpp (lcsFollowPed), pad_input_tests.cpp.
- Done, claim released.
  1. The game draws a weapon's icon at a camera distance of exactly 1 (depth 126039, VCS too); `Vif1ScreenMotion::hudZ` marks that depth as HUD.
     In-between pictures (PS2X_INTERP_CHECK, perf/icon.py) while turning: icon up to 26 px off before, now in place (LCS); VCS in place.
  2. With the mouse captured (always in fullscreen) lcsFollowPed holds the automatic tilt at 0, and the stick tilts through the same limit: up / down
     did nothing. Released while the stick is pushed up / down. Scripted stick, fullscreen: -0.05 -> -1.45 -> 0.78 rad, stays when let go. VCS never had it.
  3. Steam's virtual pad (28de:11ff) repeats the DualSense; "last used" flipped between them (owner's lcs.log) and the copy has no motion sensors.
     `ps2ChooseGamepad`: the copy counts only once no real pad was touched for 1 s.
- Evidence: 471/471 unit tests; both games run with the final build; Windows builds of both compile, NOT run.
- Not tested: the real stick and motion by hand (owner's trial). Trial folder has t3 of both games.

### 2026-12-27 Claude - CLAIM: gyro and right stick together (option), menu cursor
Files: ps2_pad.{h,cpp}, Kernel/Stubs/Pad.cpp, ps2_host_settings.{h,cpp}, ps2_debug_panel.cpp (Motion aiming), ps2_runtime.cpp (cursor),
game_overrides.cpp (lcsFollowPed, vcsRunCameraWithMouse), pad_input_tests.cpp, README. Owner confirmed the three faults of 4104c96 fixed.
- Done, claim released (also ps2_menu_style.cpp, the lists).
  1. `gyro_with_stick` (Gamepad > Motion aiming > While the right stick is moved: Stick only / Both together; default Stick only).
     Turn per update, stick alone / with motion of 0.0023: VCS -0.0412 / -0.0435 and 0.0418 / 0.0395; LCS 0.0412 / 0.0435 and 0.0418 / 0.0395;
     LCS at 30 fps 0.0823 / 0.0871 (motion 0.0047). LCS eases its turning speed towards what the view lacks and took the added turn back: `share`.
     VCS gave only ~60% of very slow mouse / motion turns (got 0.0014 of 0.0023): the rest is now added.
  2. Menu cursor: hidden from the first controller press until the mouse is moved (6 px) or clicked (`Ps2PointerUse`); PC Options and
     the retry screen have the pause menu's drawn cursor instead of the desktop's.
  3. PC Options lists open upwards where there is more room and end at the screen's edge; "What it shows" is now "Choose stats".
- Evidence: 471/471 unit tests; pictures of the pause menu and PC Options in both games with mouse, then a faked controller press
  (PS2X_FAKE_PAD_USED=<s>); Windows builds of both compile, NOT run. PS2X_HOST_CAPTURE gives a black picture now and then, old builds too.
- Not tested: a real controller, the retry screen's cursor, windowed mode. Trial folder has u3 (LCS) / u2 (VCS).

### 2026-12-27 Claude - CLAIM: "Both together" as the default
Files: ps2_host_settings.h, README. The owner tried a71db17 with the real controller: both together feels right and should be the default,
the cursor stays hidden in the menus with the controller, and the drawn arrow in PC Options keeps up with the mouse.

### 2026-12-27 Claude - CLAIM: motion aiming on Windows (USB cable)
Files: ps2_pad_gyro.cpp, new ps2_pad_motion_report.h, ps2xRuntime/CMakeLists.txt (setupapi, hid), ps2_debug_panel.cpp (Motion aiming help),
pad_input_tests.cpp, README. Bluetooth is left out on purpose: its motion reports need a mode in which DirectInput, and so our buttons, may stop.
- Done, both claims released (also ps2_pad.cpp).
  1. `gyro_with_stick` is on by default. Never released with the old default, so no conversion of settings.
  2. Windows: the pad's USB reports are read beside DirectInput (`Ps2MotionReport`, pure; hidsdi in ps2_pad_gyro.cpp). Against the Linux
     driver on the owner's DualSense, lying still: gyro 0.046 -0.129 0.018 / 0.043 -0.121 0.013 deg/s, gravity 1.0291 / 1.0288 g.
     A read takes 0.5 ms at most (Wine).
  3. Windows: Steam's (or DS4Windows') copy of a PlayStation pad is an XInput pad; it was chosen first and has no motion sensors.
     Beside a PlayStation pad an XInput pad now counts as a copy, as 28de:11ff does on Linux. A pad that vanishes while the list is
     read is no longer looked at (its empty GUID would have thrown).
- Evidence: 472/472 unit tests (new: the USB reports of both pads). Final builds of both games, Linux and Windows (Wine, real DualSense by cable,
  Steam running): right pad chosen, sensors found, gyro active. Trial folder has u6 of both.
- Not tested: a real Windows PC; a DualShock 4 (layout from the Linux driver only); the pad being turned by hand under Wine; the game with a
  pad over Bluetooth on Windows (no motion there by design). That DirectInput loses the buttons in the Bluetooth motion mode is from memory, not measured.

### 2026-12-27 Claude - final Windows round (replaces round 6, which was never started; owner's OK)
- In work: `wintest-pc/LCS-Windows-Final`, program r7p = 84160a8, profile-guided with a NEW profile (`pgo/pgow7.sh`): both routes and
  a run with smooth motion at 180 Hz, so that its code does not count as never used. No source files claimed.
- Found while preparing it: smooth motion did nothing at 30 fps play on a 60 Hz display (rate not above 60). Files: ps2_smooth_motion_guard.h,
  ps2_runtime.cpp, ps2_host_interp.cpp, ps2_vif1_inbetween.cpp (`times`), ps2_debug_panel.cpp (help), ps2_in_between_tests.cpp. Fixed: one picture
  half way (`SmoothMotionPlan::between`), aligned with the display's refresh. Wine, four cores, invisible 60 Hz display, heavy part of Staunton,
  Ultra 2x, all threads in % of a core, one run each: 30 fps 94, 30 fps with smooth motion 140, 60 fps 178 (GameThread 20 / 20 / 35). Portland: 0 repeats in
  3600 refreshes once settled; after a load ~1 s with some repeats while it aligns. 472/472 unit tests.
- r5p against the new program, profile-guided, same place, two runs each: 145/144 -> 147/148; without the profile 168/167. All at 60 fps.
- PACKED: `wintest-pc/LCS-Windows-Final.zip` (16.4 MiB, private: holds game code; symbols in `round7-symbols/`), r7p = d0a9dd1 with the new profile. Counted work
  (perf/abw.sh, heavy part of Staunton, four cores, two runs each, M instructions / M cycles per 1/60 s): r5p 311.8 / 93.5, r7p 318.7 / 97.3,
  without the profile 341.0 / 108.6 (cycles of its undisturbed run). So the profile saves ~7% / 10%, and all that is new since round 5 costs 2-4%.
  The PowerShell scripts are round 6's with new names; they have never run (no PowerShell here).
- perf/w4*.sh now refuse a bad name: an unquoted path with a space had made one of them delete three test programs (all restored).
- Next: REPORT-7 from the Windows PC. LCS only; VCS has not run on a real Windows PC with this code.

### 2026-12-27 Claude - opening videos keep their 4:3 shape (owner's request), on by default
- CLAIMED: MPEG.cpp/.h (when a movie is on screen), ps2_host_settings.h/.cpp, ps2_runtime.cpp (picture shape), ps2_debug_panel.cpp (Display page), one test, README.
- The Windows PC's final round started on r7p = d0a9dd1, which does not have this.
- Done, claim released (also CD.cpp). `videos_keep_shape=1` by default; Options > Display > "Keep opening videos in 4:3", shown for 16:9 and Stretch only.
  All videos of both games are 512x448 made for 4:3. A video counts as over five pictures after the game stops the disc stream (sceCdStStop: at its own end and
  when skipped, both games; sceMpegReset only when skipped, sceMpegDelete never), so that the copyright and loading screens are wide.
- Evidence (perf/fmv.sh, fmvscan.py: pictures of what the host drew, 1280x720): logos and credits 4:3 with it on, stretched with it off; skipped and played to
  the end in both games, the next screens wide; no bad log lines. 473/473 unit tests (run from the repository's folder; set XDG_CONFIG_HOME, they write a vu_learn file).
  When a video is skipped, one or two pictures around the change can have the other shape. Not tested: Windows, this change under Wine.

### 2026-12-27 Claude - squashed picture in the top half right after skipping an opening video (owner's report)
- CLAIMED: ps2_runtime.cpp, Kernel/Stubs/MPEG.cpp/.h, gs/gs_frontend.cpp (present), GS stubs, until the cause is known.
- Cause: the games' own behaviour. Videos are drawn 240 rows high and shown full height by the display (d1=240). On a skip DISPLAY goes to 448 rows about 10 VBlanks
  before the next screen is drawn, with the last video picture still in the buffer: it shows in the top half. The copyright screen itself was never squashed.
- Fixed, claim released: when a video closes (sceCdStStop with a video on screen) the displayed buffer is blacked out (`GS::clearDisplayedBuffers`,
  `setMpegClearScreenAfterMovie(448)`, set by both games' overrides only). The 4:3 shape now ends three pictures after the close, so the next screen is never narrow.
- Evidence: pictures of every skip in both games, OpenGL and Vulkan, early and in the middle of the credits: video, black, copyright screen. 473/473 unit tests.
  Not repeated with this build: videos left to end by themselves (they end in black, same signal). Not tested: the CPU renderer, Wine, Windows.
2026-12-27 Claude — CLAIM, the silent radio (round 7, REPORT-7.md): ps2xRuntime src/lib/{ps2_pad.cpp,ps2_radio_wheel.cpp,ps2_iop_host.cpp}, include/runtime/{ps2_pad.h,ps2_radio_wheel.h},
  the LCS radio section of src/lib/game_overrides.cpp, ps2xTest/src/pad_input_tests.cpp.
2026-12-27 Claude — ROUND 7 from the Windows PC (i7-7700, RX 580, 60 Hz; REPORT-7.md, checked against summary3.csv: 75 runs, 0 closed early, 0 bad log lines). Program r7p = d0a9dd1 with PGO.
  - Heavy Staunton (`stauntonhot`), Ultra 2x: r5p 57.0 with the performance log, 59.0 without; r7p 59.3 / 59.2. The old log's cost is confirmed; without a log r5p and r7p are not proven different there.
    Whole Staunton route, log on: r5p 58.4/58.1 (11, 12 slow seconds of 139), r7p 59.7/59.7 (5, 4; nearly all at the route's jumps).
  - Highest setting that holds 60 there: Ultra 3x (59.5-59.7 Staunton, 59.8-59.9 Portland). High fidelity 2x: 50.2. Adjustable 3x: 59.9-60.0, with the most room.
  - Driver switches (PS2X_GL_DRIVER_SYNC, PS2X_GS_RENDER_NAP): no gain, stay off. The driver keeps its threads. PS2X_VU1_LANES=1: as fast as the default.
  - Smooth motion at 30: 0 repeats and 0 skips in most steady lines; whole processor 45% against 56% at 60 (Staunton).
  - Old saves on NTFS: passed; the owner also saved and loaded by hand. The owner's session of 12 minutes: "All fine" except the radio.
  - The radio stopped by itself, on keyboard and mouse, without a channel change (owner), and came back; no `[radio] silent` line.
2026-12-27 Claude — CLAIM extended for the silent radio (the fault itself is not found yet; diagnosis only): ps2xIOP include/ps2x/iop/iop_host.h, src/emulator/core/iop_spu2.{h,cpp}, src/emulator/iop_emulator.cpp, ps2xRuntime src/lib/ps2_iop_host.h.
2026-12-27 Claude — the silent radio: NOT reproduced, NOT fixed; claims released. A second radio fault found on the way is fixed.
  - Fixed: holding D-pad Down (or M) switched the radio off in every menu too, so a long scroll silenced it; and switching it on again left the car on the silent slot. Now only while driving, outside
    all menus, and on tunes the station from before (`Ps2HoldButton`, `ps2RadioWheelChoose`). Seen in LCS: off, on (asks for station 7 again), ignored while paused. Not seen: the D-pad itself (unit test
    only), the return to the station in VCS. The owner's silence was on keyboard and mouse, so this is not it.
  - What the owner heard: on the bike, in a corner, no radio input, no message on screen; back after pausing. Another time after being thrown off and getting on again.
  - Ruled out: the end of a station file (Flashback FM read past its end, sound for a minute more); end flags in the .VB files (none); 28 minutes of streaming in four runs and about 36 rides in four runs
    (Trashmaster, disc speed 100 and 1, down to one core) without a stall.
  - CDSTREAM.IRX: no disc callback, a queue thread and sceCdSync; each half buffer is started by the SPU interrupt of the one before, so one lost interrupt would stop the chain until the stream is
    started again. Not shown to happen.
  - The old check only looked while the game's own "in a car" flag (+0x356) was set and no announcement ran (+0x9). New, always on: "[radio] silent, frames 300" when a vehicle is tuned and another track
    plays or voices 22/23 of core 1 cannot be heard; "stream reads nothing"; station changes with the time; the first 300 state changes. Next: such a line from the owner's play, then the cause.
  - Checks: 474/474 unit tests; VCS boots, 60 fps. Not run on Windows or under Wine. Trial folder: u11. Scripts perf/radiokey.sh, radiodrive.sh, radioinout.sh.
2026-12-27 Claude — the silent radio (LCS): CAUSE FOUND AND FIXED; claims released. Replaces "NOT reproduced" above.
  - The owner's log (u11): silent with the stream playing, volumes `96 80 127 0`: the music volume (0x003DF587) was 31, then 0, while on foot, before the bike.
  - Cause: 0x00127458 (vehicle in water) takes 4 off the music volume a frame while the driver drowns with health under 30. It does so for any driver, not only the player. Pause menu (0x0033F3A8) and
    screen fades (0x00292208) set it again. VCS has no such fade, and 0x001896A0 there brings a lowered volume back; not affected.
  - Why drivers drown (the owner's guess, right): with traffic distance above 1 cars live beyond the PS2's 190 units. One was seen, unprompted, to fall from z 24.5 through the road 366 units away at
    (536,-478), above water between the islands, in 1 of 4 drives at distance 3; none in 4 drives at 1. Which of the two hit the owner's session is not known. Far cars elsewhere did not fall.
  - Fixes (game_overrides.cpp): `lcsSetMusicVolume` (only the player's drowning fades the music), `lcsRemoveFallenCar` (a car with physics, beyond 190 units and falling, gets the game's own fade-out mark).
  - Staged tests (temporary code, removed): a stranger drowning took the music 127 -> 0 in 0.7 s and gave the owner's log line; with the fix 127. Cars put at that spot: all in the water, music down to
    67 and 31; with both fixes none of 12 reached it, music 127.
  - Checks: 474/474 unit tests; final builds LCS (2 drives) and VCS 60 fps, no late frames. Not run on Windows or under Wine. Trial folder: u12. Scripts perf/drownwatch.sh, radiosave.sh, fn.sh.
2026-12-27 Claude — the mouse makes the pause menus' own sound; claim released.
  - A highlight moved by the mouse was silent (the selection is written directly). Now one sound per tab and row reached, the one the keys make: LCS 0xC4 (played by `lcsMenuProcess` for the window
    thread), VCS 0xC5 (`vcsMenuMouseHighlight`). Ids read from the sound calls while keys were pressed; the mouse then compared in both games (tabs, Display, Audio, Game pages).
  - Not tried with the mouse: the safehouse save lists and the questions. 474/474 unit tests; final builds of both games 60 fps. Trial folder: u13.
  - Owner: 10 minutes of driving in LCS (u12) without the radio stopping. Next feature after the release: achievements.
2026-12-27 Claude — ROUND 8 for the Windows PC, the last before the release: `wintest-pc/LCS-Windows-Round8.zip` (16.4 MiB, private: holds game code), program r8p = 66ad29b with round 7's profile
  (prof19; nine small functions changed since and lost theirs). GitHub: all jobs pass on 66ad29b, 474/474 on Linux (gcc, clang) and Windows.
  - Under Wine: opening video 4:3 on a wide window; Portland Ultra 2x 60 fps, no slow second. Heavy part of Staunton, four cores, two runs each, M instructions / M cycles per 1/60 s:
    r7p 363.9 / 106.8 and 365.6 / 107.0, r8p 362.0 / 108.1 and 361.7 / 109.2: no difference beyond the noise. LCS only. Next: REPORT-8.
2026-12-27 Claude — ROUND 8 from the Windows PC (REPORT-8.md; raw log in wintest-pc/results8): no reason against the release. r7p 59.3, r8p 59.4 fps on the heavy part of Staunton (three runs each,
  spread 0.8); no crash, no freeze, 0 bad log lines; videos, radio, menu sounds, save and load fine for the owner. Not tried there: a controller (D-pad Down held), VCS.
  - The two "[radio] silent" reports (139-158 s, 160-167 s) are most likely a false alarm of our check: it also fires when the playing track differs from the vehicle's station. Each of the four
    lines shows the stream's two voices audible (c00000), volumes 127 and no fade; station 5 kept playing while the vehicle's field (+0x2A0) went 5 -> 7 without a request. The voices between those
    lines are not logged. Open, small: who writes that field at the start of the mission at (1162.44, 0.53); and the check should report the two cases apart.
  - Next: release preparation (needs the owner's OK): profile in the release build or not, Source revision, notes, version.
  - Owner on the round 8 "silent" lines: getting into that vehicle starts the mission by itself, and the mission has its own music, which began to play then. So nothing was silent; what the stream voices carried was
    probably that music, not station 5 as guessed above. The check should leave such missions out (small, after the release).
2026-12-27 Claude — CLAIM: release preparation (owner's OK to prepare, with the speed profile; publishing and pushing need a new OK): ps2xRuntime/CMakeLists.txt (profile in the download),
  packaging/recomplauncher/make_release.sh, tools for the recording. Finding: 2982 of 12746 profile names carry this PC's folder, so they would not match on another PC.
2026-12-27 Claude — Release profiles recorded (pgo/relgen.sh, pgo/relrec.sh -> pgo/relprof/{lcs,vcs}.profdata, 10.8 and 14.1 MB, no folder names): LCS both routes and smooth motion, VCS a drive from Fort Baxter and smooth motion.
  A Windows build with clang 19 picks profile/windows-x64.profdata up by itself; Linux has none (GCC profiles fit one GCC version). In work: v0.1.16 downloads, rel0116-dist.
2026-12-27 Claude — FIXED, found by the clean-install check of v0.1.16 under Wine: on a first Windows install vu1_recomp.exe could not start (0xC0000135: the FFmpeg DLLs came only with the runner), so
  ps2x_build printed "compiling from the ELF failed" and ran the two learn passes instead: 53 + 25 programs and a much longer setup. The same line is in the 2026-11-04 test (/mnt/2TBSSD/tmp/rel-win-test/build.log);
  later checks reused build folders that had the DLLs. An update of an existing install was not affected.
2026-12-27 Claude — FIXED for v0.1.16, present in the public v0.1.15: ps2x_build copies only prompts/ beside the runner, so an installed game had no menu background, retry art, Modern weapon icons,
  custom logo or Modern font (rel0115-tested has none of them). make_release.sh now puts them in src/build/ps2xRuntime. The desktop launcher (ps2x-launcher) still misses them.
2026-12-27 Claude — v0.1.16 "Performance Update" PREPARED, NOT PUBLISHED, NOT PUSHED (needs the owner's OK). Local tag stories-v0.1.16; downloads, notes-{lcs,vcs}.md and SHA256SUMS.txt in /mnt/2TBSSD/tmp/claude-vcs/rel0116-dist
  (13-16 MB each; no game files). Checked: all four built from the disc image as a player would (rel0116-prep.sh; Windows under Wine, clang 19 with the profile, no learn passes) and played a new game for 75 s at full speed (rel0116-run.sh);
  settings menu with its art from the installed folder (Linux); an installed v0.1.15 LCS (Linux) updated in its own folder, settings kept. NOT checked: these builds on a real Windows PC (r8p had the same game code, another profile).
  Processor time, one run each, same scene, four cores, 60 fps, 2x, plain settings, Linux: LCS 288% -> 122% of one core, VCS 110% -> 41%.
  To publish: push stories + tag to the vcs remote, wait for the checks, then gh release create v0.1.16 in lcs-recomp and vcs-recomp with notes and assets. CLAIM released.
2026-12-27 Claude — v0.1.16: with the owner's OK, stories (2ffe85e) and tag stories-v0.1.16 (fc9b20a) PUSHED to vcs-recomp; GitHub checks passed on both (4 jobs each). Release still NOT PUBLISHED: waits for an install check on the Windows PC and the owner's OK.
2026-12-27 Claude — v0.1.16 "Performance Update" PUBLISHED in lcs-recomp and vcs-recomp with the owner's OK (Windows + Linux downloads, checksums equal to the tested files). Owner checked an install on the Windows PC: game good, menu background and weapon art there (which game was not said). Next: achievements (RecompLauncher's format first, then VCS's remaining 24, then LCS); radio check should skip missions with their own music; ps2x-launcher still misses the art copy.
2026-12-27 Claude — CLAIM: achievements (VCS). games/vcs/achievements.toml, ps2_achievements.{h,cpp}, a small hook in game_overrides.cpp (criminal rating). Found: the shipped story rules watch 0x4CD18C, which is overall progress (of 240), not a story counter, so they unlock early. Research and script decoder: /mnt/2TBSSD/tmp/claude-vcs/ach (scm.py, all.py, vcs-scm.txt, statmap.py).
2026-12-27 Claude — RELEASED: achievements claim. Both sets complete (VCS 31, LCS 29), tested offline and live; see the top entry of docs/vcs-handoff.md. Not pushed. Open: ids 7-10 (owner picks), RecompLauncher events, real-play check of wheelie/long ones.
2026-12-27 Claude — CLAIM: eight hidden mission challenges (owner approved): games/{vcs,lcs}/achievements.toml, ps2_achievements.{h,cpp}, ps2_debug_panel.cpp (achievement list), game_overrides.cpp (retry watcher + challenge values).
2026-12-27 Claude — RELEASED: hidden mission challenges claim. Built, tested offline and live by memory writes, not yet in real play; see the top entry of docs/vcs-handoff.md. Not pushed. Open: owner settles the time limits, RecompLauncher events.
2026-12-27 Claude — CLAIM: RecompLauncher achievement events: new ps2_recomp_launcher.{h,cpp}, ps2_achievements.cpp, ps2xRuntime/CMakeLists.txt, games/*/achievements.toml (event names), tools/recomplauncher_list.py, docs/recomplauncher.md. (Achievement + challenge commits pushed with the owner's OK.)
2026-12-27 Claude — RELEASED: RecompLauncher events claim. Client, event names and list tool built and tested with a stand-in launcher; docs/recomplauncher.md "Achievements". Not pushed; not tried with the real launcher.
2026-12-28 Claude — FOUND: no release ever put achievements.toml beside the game, so installed copies had no achievements (v0.1.16 included). make_release.sh copies it now. ps2x-launcher installs still miss it (and the art). CLAIM: v0.1.17 release preparation (make_release.sh, this file).
2026-12-28 Claude — v0.1.17 "Achievements Update" PREPARED, NOT PUBLISHED, NOT PUSHED (needs the owner's OK). Local tag stories-v0.1.17; downloads, notes-{lcs,vcs}.md and SHA256SUMS.txt in /mnt/2TBSSD/tmp/claude-vcs/rel0117-dist (no game files).
  Checked: all four unpacked from the archives and built from the disc image (rel0117-prep.sh; Windows under Wine), new game for 75 s at full speed with the sets loaded (rel0117-run.sh); both Linux installs through ps2x_build --play with the stand-in launcher (rel0117-rl.sh); LCS Linux v0.1.16 updated in place, save kept.
  NOT checked: the real RecompLauncher (local builds get no list there), a real Windows PC, the eight hidden challenges in real play. CLAIM released.
  Careful: ps2x_build --play MOVES recordings out of ~/.config/ps2recomp/vu_learn; give test runs their own HOME and XDG_CONFIG_HOME.
2026-12-28 Claude — v0.1.17 "Achievements Update" PUSHED (stories c701c05, tag stories-v0.1.17; checks passed) and PUBLISHED in lcs-recomp and vcs-recomp with the owner's OK; public downloads match SHA256SUMS. Next: owner tests with the real RecompLauncher; ps2x-launcher must bring achievements.toml and the art.
2026-12-28 Claude — CLAIM (owner said yes): Stories Collection launcher fix, in /mnt/2TBSSD/projects/ps2x-launcher: src/builder.cpp. Its copy of achievements.toml fails silently on a new install (build/ps2xRuntime does not exist yet) and the art is not copied. Also found: the launcher downloads the `release` branch, still at cde9bfb of 2026-10-25.
2026-12-28 Claude — CLAIM (owner request): achievement pop-up and achievements page restyled to match the settings menu, and a setting to always show our own pop-up (RecompLauncher sends `quiet` but showed nothing on the owner's KDE Wayland desktop; the unlock itself reached it and their website). Files: ps2_achievements.{h,cpp}, ps2_debug_panel.cpp (achievements page), ps2_menu_style.{h,cpp}, ps2_host_settings.{h,cpp}, docs/recomplauncher.md.
2026-12-28 Claude — In work (same claim, owner asked for pictures like the DE sets): tools/achievement_art/make_icons.py draws 34 + 36 original pictures into games/<game>/achievements/<event>.png; also README.md, packaging/recomplauncher/make_release.sh. SVGs for the RecompLauncher lists: popup/svg. Previewed with popup/prev (real ps2_menu_style.cpp); not yet built into a game.
2026-12-28 Claude — Pictures replaced by the owner's Codex set (sources: LCS workspace achievement-art/, 1024 px); tools/achievement_art/finish_pictures.py adds numbers and frames -> games/*/achievements (256 px, 1.8 MB together). reputation.png had a black corner, repaired in a copy (popup/fixed, the folder to run the script on). Still to do: build into both games, check in play, commit.
2026-12-28 Claude — Launcher 0.1.47 PUBLISHED with the owner's OK (tag v0.1.47, commit 6a8faf1): its engine now puts everything of games/<id>/ beside the game. `release` (a291602) and `main` (ace9a2a) of vcs-recomp PUSHED, both v0.1.17. **The launcher downloads branch `release`: move `release` and `main` with EVERY game release, or launcher players stay behind** (they were on October's source until today). Evidence: LCS new install on Linux, VCS October -> v0.1.17 update on Linux, LCS new install with the Windows package under Wine; each built, played a new game 60 s at about 100 % speed, all achievements loaded, art identical to the source. Launcher window opened on Linux and under Wine. NOT checked: 0.1.47 on a real Windows PC, the update button itself.
2026-12-28 Claude — Pop-ups seen in the real LCS (tools: ach/livepop.sh): over the game and over the menu, none with "Never". Found: the plain banner was still drawn behind (PS2X_ENABLE_DEBUG_UI is not defined for library files); fixed with ps2AchievementsPanelDrawsPopups(), rebuild of both games running.
2026-12-28 Claude — Owner: pop-ups default to the top right, all four corners to choose (achievement_popup_corner); same claim.
2026-12-28 Claude — Pop-ups, corners, page and pictures DONE and committed locally (not pushed, not released). Checked in play, Linux, muted: LCS top right / top left, VCS bottom right / bottom left, over the menu, Never = none; with the stand-in launcher Automatic = none, Always = shown, events still sent. The plain banner is gone. NOT checked: the sound by ear, stepping through the page with a real controller, a Windows build, the real RecompLauncher. GitHub checks of `main` and `release` passed. CLAIM released.
2026-12-28 Claude — Owner: pop-ups default to the TOP LEFT after all (keeps the HUD clear). CLAIM: ps2_host_settings.h, docs/recomplauncher.md, then v0.1.18 release preparation (rel0118-*).
2026-12-28 Claude — Owner: a setup window in the downloads themselves (choose the disc, Build, Play), in the menu's style, so nobody needs a launcher or a command line. CLAIM (goes into v0.1.18): new packaging/setup/*, packaging/recomplauncher/{make_release.sh,README.release.txt}, ps2_menu_style.{h,cpp} (heading of the pop-up), README.md; ps2x-launcher tools/ps2x_build.cpp (--status, --stop-file).
2026-12-28 Claude — Setup window DONE (packaging/setup; the owner's request): each download has a program named after its game: disc image, Build / Stop, Play, in the look of the game's menu (it compiles ps2_menu_style.cpp itself). It only drives ps2x_build (`--status`, `--stop-file` are new there). `make_release.sh` needs SETUP_DIR with lin/ and win/ (built in /mnt/2TBSSD/tmp/claude-vcs/setupwin). Test variables: PS2X_SETUP_IMAGE, PS2X_SETUP_DO=build,play, PS2X_SETUP_STOP_AFTER, PS2X_SETUP_SHOTS, PS2X_HIDDEN_WINDOW.
2026-12-28 Claude — v0.1.18 PREPARED, NOT PUBLISHED, NOT PUSHED (needs the owner's OK). Local tag stories-v0.1.18; downloads, notes-{lcs,vcs}.md and SHA256SUMS.txt in /mnt/2TBSSD/tmp/claude-vcs/rel0118-dist (no game files). When publishing: also ps2x-launcher main (ada7ddf), `release` and `main` of vcs-recomp, and the lcs-recomp / vcs-recomp READMEs ("Using a release" still names the command line).
  Checked (rel0118-win.sh): archives built and played through the window, Linux and Windows under Wine; stop and go on; a .chd; the wrong game refused; KDE's and GNOME's file window; missing tools with a stand-in installer; saves from an older folder. After that run only the setup window and its texts changed (older-version saves).
  NOT checked: a real Windows PC, a real disc drive, really installing missing tools, a controller in the setup window.
2026-12-28 Claude — ps2x_build: going on after a stop cleaned the whole build and removed vu1_recomp, so the compile after play failed. Fixed in ps2x-launcher src/builder.cpp (local commit). Checked with stops.sh: LCS Linux stopped 3 times, LCS Windows under Wine stopped twice, each finished, played twice at ~100 %, compile after play done. The v0.1.18 downloads in rel0118-dist do NOT have this yet: repack once the achievement sound is chosen.
2026-12-28 Claude — Achievement sounds: the owner is choosing between mine and Codex's. Folder and spec: "Liberty City Stories Recomp/achievement-sounds/README.md". Codex: put yours there as lcs/codex-*.wav and vcs/codex-*.wav; I wire the chosen ones into the runtime.
2026-12-28 Claude — Owner chose claude-block (less crackle) and claude-drums. CLAIM: ps2_menu_style.{h,cpp}, ps2_debug_panel.cpp (achievements page), games/*/achievements/unlock.wav, tools/achievement_art, README.md, packaging/setup/setup_ui.cpp if needed; then v0.1.18 repacked.
2026-12-28 Claude — Owner: a classic console-style unlock sound as an option, and "your own" as an explicit choice. CLAIM: same files plus ps2_host_settings.{h,cpp}. rel0118b-dist is superseded; repack after this.
2026-12-28 Claude — Owner chose Codex's Ion Full as the Classic sound (tools/achievement_art/SOUNDS.md). v0.1.18 repacked in rel0118c-dist (supersedes rel0118-dist and rel0118b-dist).
2026-12-28 Claude — CLAIM (owner said yes): ps2_achievements.cpp: test settings that write to the game report Casual; then v0.1.18 repacked again (rel0118d-dist).
2026-12-28 Claude — Test settings that change or play the game now tell RecompLauncher "casual: test settings" at the start. Checked with the stand-in launcher, both games: with PS2X_ACH_POKE or PS2X_PAD_SCRIPT it is said at 0.2 s, in plain play never; unlock test 33/33 and 35/35. v0.1.18 repacked in rel0118d-dist (supersedes the others).
2026-12-28 Claude — FINAL v0.1.18 (rel0118d-dist, tag at 85c20a2): all four archives installed fresh, built through the setup window and played 40 s at ~100 % (Windows under Wine). Waiting for the owner to test and say publish. Claims released.
2026-12-28 Claude — CLAIM (owner request, goes into v0.1.18): vehicle camera with the mouse: centres itself / stays at its angle / free. game_overrides.cpp (car look of both games), ps2_host_settings.{h,cpp}, ps2_debug_panel.cpp (keyboard page), README.md.
2026-12-28 Claude — Owner: a player finds our vehicle mouse 'slippery' next to San Andreas; studying the owner's own copy with REA for how its vehicle camera behaves (behaviour only, no code taken). Same claimed files as the vehicle camera option.
2026-12-28 Claude — DONE, waiting for the owner's try: vehicle camera with the mouse (`mouse_vehicle_camera`: 0 Natural, new default; 1 Quick centering = the earlier behaviour; 2 Stays at its angle; 3 Free). Natural: the offset gives back what the game's camera turned, so the view keeps its world direction while the mouse is used; 1 s (real time) after the last movement it drifts back by distance travelled (sideways part over the camera distance, plus a small pull), never while parked. Studied in the owner's San Andreas (behaviour only, no code taken). Beside a wall the camera now rises over the vehicle from 3 m on (was 1.6 m, which could leave it inside the body). Evidence, scripted, hidden, muted (/mnt/2TBSSD/tmp/claude-vcs/camopt): LCS all four kinds and VCS Natural + Free while driving; both parked with Natural; look-left key returns to the chosen angle; no repack yet.
2026-12-28 Claude — Owner on the new vehicle camera (Natural): "it feels identical to San Andreas". Repacking v0.1.18 as rel0118e-dist (supersedes rel0118d-dist), with the build program that keeps Steam libraries out.
2026-12-28 Claude — **v0.1.18 of both games and launcher 0.1.48 PUBLISHED** with the owner's OK. vcs-recomp: `stories` 5ecf6ef + tag stories-v0.1.18, `release` 24883df, `main` 3b536e7; ps2x-launcher main 6eb7e98; lcs-recomp README rewritten (setup window, .chd read directly). Evidence: four fresh installs (Linux under Steam's LD_LIBRARY_PATH, Windows under Wine) built and played at ~100 %, exit 0; LCS with a save loaded shows the game on both; v0.1.17 launcher installs of both games updated on Linux through the launcher engine and played; both launcher packages open; all downloads fetched back and compared. NOT checked: a real Windows PC, the update button's own swap from 0.1.47, disc drives.
2026-12-29 Claude — CLAIM ps2xRuntime/src/lib/game_overrides.cpp: owner reports the scripted shot of the safehouse door at the end of LCS mission 1 pointed at a wall/the ground in v0.1.18 (new vehicle camera suspected).
2026-12-29 Claude — FIXED (local commit, not pushed or released): scripted shots after driving. The hook that turns the vehicle view allowed one more frame after the last driving update; at a cut that is the first frame of the fixed shot (same CCam), and the mission script starts its 7 s pan from that turned view (LCS mission 1 arrival, script 0x4A803; car stopped at 1156.85, -256.23). Older than v0.1.18, but there the view had usually centred itself by then. Now each update turns its own view only (`pending`), both games; free aim on foot likewise, where the offset would have stayed on for a whole shot. Evidence: reproduced on v0.1.18 with a mouse turn, correct without; with the fix the pan is the same as without the mouse. Aiming looks the same as the released build in both games, driving turns every update (LCS 696, VCS). NOT checked: a VCS scripted shot, a cut while aiming on foot, Windows. PS2X_TELEPORT_TEST now moves the vehicle. game_overrides.cpp released.
2026-12-29 Claude — **v0.1.19 of both games PUBLISHED** with the owner's OK (camera fix above). vcs-recomp `stories` f81564c + tag stories-v0.1.19, `release` f18f480, `main` 140e0df; launcher stays 0.1.48. Evidence: four fresh installs (Linux under Steam's LD_LIBRARY_PATH, Windows under Wine) built and played at ~100 %, exit 0; LCS mission 1 arrival shot right on both after a mouse turn; downloads fetched back and compared. NOT checked: real Windows PC, a VCS scripted shot after driving.
2026-12-29 Claude — CLAIM ps2xRuntime/src/lib/gs/vk/* and docs/vulkan-renderer-plan.md: Vulkan speed (owner OK). Start point, v0.1.19, 2x, RX 9070 XT, standing/walking at the save: LCS per frame 1370 draws, 5130 transfers, 1396 CLUT loads, 9400 passes, 3730 barriers, 1170 render passes, 7.05 ms wait; VCS 1.82 ms. Process CPU 10 % above OpenGL.
2026-12-29 Claude — claim widened: ps2xRuntime/{include/runtime/gs/gs_gpu_backend.h,src/lib/gs/gs_gpu_backend.cpp,src/lib/gs/gs_default_backend.cpp}, tools/gen_vk_shaders.py (Vulkan on the GsGpu render thread). First step measured, LCS 2x RX 9070 XT per frame: wait 7.05 -> 1.36 ms, barriers 3730 -> 166, render passes 1170 -> 84; PS2X_VK_PROBE 15/15 draws identical to GL (13/15 before).
2026-12-29 Claude — claim widened (late entry; these were edited today): new gs/vk/vk_share.{h,cpp}, gs_backend.h, gs_texture_matcher.{h,cpp}, gs/gpu/gl_context.{h,cpp}, ps2xRuntime/CMakeLists.txt.
2026-12-29 Claude — Vulkan speed, state (local commit 18ce7bf plus the texture-pack change after it; nothing pushed). Linux, RX 9070 XT. Card work per picture at 4x: LCS +8 %, VCS +3 % against OpenGL. LCS render thread 239-241 ms/s, from 415; OpenGL about 219-229 with its driver threads. Pictures reach the window without a readback. Checks: validation layer 0 messages (streets and opening movies, both games), PS2X_VK_CHECK without differences, probe 23 transfers and 15/15 draws. HD pack (LCS, 97.9 % hits): textures hashed per report 320000 -> about 10 by naming uploads by content; process CPU 77.5 -> 71.7 s of 65 s (the machine was not quiet: another program used two processors). Windows build under Wine: compiles, shares pictures, probe passes, right pictures. NOT tested: a real Windows PC, long sessions, an HD pack in VCS on this build.
2026-12-29 Claude — Vulkan, found on the heavy Staunton route (stauntonhot, no_pop_in, 2x): 35-45 drawn fps there under Wine where OpenGL holds 60. Cause: the drawn rows were one too many (OpenGL's lastRow was never ported), so LCS's 224-row depth buffer seemed to cover the palettes after it; each then went through the GPU, and that path marked its neighbours stale as well, for good. Fixed: lastRow, only the written blocks go stale, and makeCurrent reads local memory back once (rate limited). Per 300 pictures there: palettes on the GPU 654000 -> 0, barriers 1.66 M -> about 20000. Same route after: Linux process CPU 131 s, OpenGL 129; Windows build under Wine 57.4 drawn fps on average, OpenGL 57.6. Checks: 0 validation messages, 311 (LCS, this route) and 350 (VCS, street) targets compared without a difference, probe 15/15. New switch PS2X_VK_STALE=1 names who made memory stale. NOT tested: a heavy route in VCS, a real Windows PC, long sessions.
2026-12-29 Claude — Round 9 for the Windows PC packed: wintest-pc/LCS-Windows-Round9.zip (private), program r9v, Vulkan against OpenGL. Waiting for REPORT-9; it decides whether Vulkan is developed further.
2026-12-29 Claude — REPORT-9 is in: at 2x Vulkan equals OpenGL on the RX 580 with a quarter less processor load; but picture sharing crashes AMD's OpenGL driver on Windows at every start (not in any release), and a place in Torrington falls to 18 fps at 3x (copies of the whole scissor area before every draw that reads its target). CLAIM gs/vk/* again for both.
2026-12-29 Claude — Both Vulkan problems of REPORT-9 worked on (local commit, not pushed). (1) Torrington: 155 road-reflection draws a picture (DATE, alpha masked) each copied the whole scissor area; now one copy serves draws until alpha is drawn over it (GsGpu::copyTarget, Target::drawnSince), else only the covered pixels. RX 9070 XT, 2x, there: feedback 0.45 -> 0.04 ms, busy 3.55 -> 1.71 ms, render passes per 300 pictures 49600 -> 6900 (the first from the RX 580 at 3x). Replays of 5 recordings at 1x and 3x: vramHash equal with PS2X_VK_COPY_ALWAYS=1. (2) Sharing pictures is off by default on Windows; PS2X_GS_PRESENT_SHARE=1..3 try it, the memory handle now stays open while OpenGL has it (suspected cause, NOT proven). Checks: validation 0, targets 286 (LCS) / 350 (VCS) without a difference, probe 15/15, Windows build under Wine 57.2 drawn fps on stauntonhot. NOT tested: real Windows. ROUND 10 packed (wintest-pc/LCS-Windows-Round10.zip, private, r10v); waiting for REPORT-10. Claim on gs/vk/* released.
2026-12-31 Claude — Player's list (lcs-recomp issue 3) DONE, local commit, not pushed or released; claims above released (also covered README.md, ps2_achievements.cpp test pokes and tools/gs_replay.cpp). (1) Custom Soundtracks stay silent, and the wheel shut, in vehicles without a radio (the games' own model lists). Live, null sound device: LCS model 151 at station 10 plays, 147 silent; VCS Patriot at station 9 plays, 193 silent. (2) "Complete trees" on by default (key tree_transparency): about 2 % of a picture's time on a Raphael iGPU at 1x-3x (sign.bin; GS_REPLAY_FIX_TREES=0/1 now sets it either way, before the replay silently took the new default). (3) Sign flicker: depth settled in sixteenths, as XYZF2 stores it; the police sign in Trenton is steady over 14 pictures in both renderers. (4) "Cars and pedestrians" starts at 2x where no_pop_in forces that; paramedic patients are placed by the script, not by the spawner. (5) LCS GPS skips people when the ambulance is full (+0x21C >= +0x220), checked with a stand-in vehicle: line gone, blip still there; not played through with real patients. VCS script differs, not changed. (6)(7) foot_camera 0 Stories / 1 GTA III and Vice City / 2 San Andreas (replaces mouse_turns_player, 0 -> 2), mouse_vehicle_camera 4 = GTA III and Vice City; after a glance left/right the view looks ahead unless "Stays at its angle"/"Free". Checked in both games by pictures and PS2X_CARLOOK_DEBUG. III/VC behaviour from known play and what the Stories code still holds: their Steam programs are encrypted and were not opened. (8) No change; Ultra is the advice.
  Evidence: 479/479 unit tests; both games built and run on Linux; Windows LCS build under Wine at 100 % in OpenGL and Vulkan. NOT checked: a real Windows PC, Windows VCS, the owner's feel of the cameras (try-next/*/cameras.sh, program ps2EntryRunner.cams). stories-lcs-win needs the dependency paths of rel-wincheck/stories-lcs/s-tests since rel0116t-dist is gone.
2026-12-31 Claude — foot_camera 1 (GTA III and Vice City) after the owner's test ("the diagonals are doing the same bendy leg thing"): the games turn each thigh about its own length (RtQuatRotate, pre-concatenated; LCS 0x1D5CF8/0x1D5D18, VCS 0x1F2494/0x1F24B4). FootTurn (game_overrides.cpp) now turns the hips (70 %) and the whole legs (30 %) about the upright axis, the chest back to within 20 % of the way, eased, fading with the standing animation; the side-step group stays 20 frames after the stick is let go. Aiming keeps its own legs. Checked: eight directions and the stop, old against new, both games (fb/dirs.sh, sheet.py), 479/479 unit tests. Waiting for the owner. NOT checked: rocket launcher groups, Windows with this change.
2026-12-31 Claude — Owner on foot_camera 1 after 418f351: "your new version nailed it. that is exactly the same" (compared with Vice City on PC). Windows LCS rebuilt with it and run under Wine (fb/wine-legs). Open before v0.1.23: Windows VCS build, real Windows PC.
### 2026-12-31 Claude — v0.1.23 TEST builds (owner OK to prepare; nothing pushed, tagged or published)
- Commit 95d1c4b, version name `0.1.23-test1`, work folder `rel0123` (results in `all.log`). DONE 2026-12-31, build slots free: all four fresh installs built through their setup windows (VCS Linux 392 s, Windows 566 s; LCS 323 s and 470 s) and played at ~100% speed, no fault lines. 5 more Windows starts each under Wine: LCS 5 of 5, VCS 4 of 5; VCS start 1 was cut off by the 200 s limit after 142 s of preparing before the game began (v0.1.22: 118 s the same first time), so it proves nothing about the game. NOT run: real Windows PC, owner play.
- OPEN question from the issue-3 player, not a finding: does LCS play police radio chatter? With a tank poked to model 157 (HUD says POLICE) the game asks for station 0x0A, the state it is also in at startup, and `AUDIO/MUSIC/POLICE.VB` was never seen open (sampled every half second), only `CITY.VB`. The stand-in keeps the tank's own station byte, so a real police car has to be tried before calling it a fault.
### 2027-01-01 Claude — CLAIM: "Quit" question closes itself (found by the owner in round 10), goes into v0.1.23
- Files: ps2xRuntime/src/lib/ps2_debug_panel.cpp. Cause: rlImGui only passes on key events while something is drawn with it, so the release of the Esc that closed the menu is lost; the next time the menu opens ImGui takes Esc as held and the question's Cancel (IsKeyPressed with repeat) fires.
- FIXED, claim released: key and button state is cleared when drawing starts again after a pause, and the two questions no longer take a repeated Esc. Checked in LCS on Linux with real X mouse and key events (Xvfb, quit/p.sh): open from the pause menu, Esc, open again, Quit: v0.1.23-test1 closes the question at once, the fixed program keeps it open and its Quit ends the game (exit 0). NOT run: VCS, a Windows build (shared code). v0.1.23-test1 does not have it; the final packages must be made from this commit or later.
### 2027-01-01 Claude — REPORT-10 is in (RX 580, r10v, 22 runs, no crash)
- Torrington at 3x with Vulkan: 18 -> 60 drawn fps (feedback 15.4 -> 0.44 ms). 2x: Vulkan with readback 59.9-60.0 against OpenGL 59.0-59.2, whole processor 58% against 70-72%. 3x with readback: 60 drawn but 53-54 shown (OpenGL 55).
- Sharing with OpenGL (PS2X_GS_PRESENT_SHARE=1) works now, 7 of 7 runs: 60 shown a second at 2x, 3x and 4x; 4x 60.1 drawn against OpenGL 57.0 (23.8 shown) and readback 39.8. Open: at 2x ultra it draws 57.2-58.2 instead of 59.7 in the heavy part, driver threads 74-82% of a core instead of 49%.
- Still needed before "experimental" can go: sharing on by default on Windows with a fallback after a failed start, the 2x loss, long sessions in both games (played by hand so far: 2.5 minutes, LCS only).
### 2027-01-01 Claude — DONE: second list of the issue-3 player (lcs-recomp issue 3, 2027-01-01), goes into v0.1.23; claims released
Local commit, not pushed, not released. Work folders: /mnt/2TBSSD/tmp/claude-vcs/issue3-jan1 (aim, steps), quit, fb.
- **Ours, fixed, checked in the running game (Linux):**
  - Key pictures: needed a system font Fedora / Bazzite does not have where we look; now built in (ps2_prompt_font.inc). Hidden font folder: real keys shown (LCS).
  - LCS pause map: our faster scrolling and the mouse moved the crosshair without a limit. Map first, then crosshair, both stop at the edge.
  - Mouse wheel without the radio / weapon wheel: changes the station (LCS and VCS) and the weapon (both). In the scope, binoculars and camera it zooms (sniper scope in both games, the camera item in LCS).
  - Crosshair choice: dot (default) or a ring in four parts.
  - LCS looking up with the mouse stopped at 20 degrees when the camera met the ground: now 45, the game's own limit. That camera line only stops at buildings when it is not the stick's.
  - Shots beside a wall went off to the side (both games): crosshair line starts at the player's depth, shoulder offset shrinks at walls. Not tried at Mama Cipriani's stairs itself.
  - Custom Soundtracks pause for the "mission passed" tune and go on after it (LCS run; VCS the same test, not run).
  - 60 fps: scripts that count passes ran twice as fast. Every mission script of both games was searched and the findings refuted or confirmed by a second reader; 25 missions + 4 always-running scripts in LCS, 30 missions in VCS: script_steps_{lcs,vcs}.inc. Taxi tip before/after at 60 fps: 7 $ against 15 $ a second. Objects turned or slid by a script (LCS 0x352/0x353, VCS 0x20B/0x20C/0x4F1) are halved in the command: 300 vsyncs moved 15.0 before, 7.5 after, 7.5 at 30 fps, in both games. Rows seen in memory in the running missions SAL4, CARSALE, TV, MAC1, DONS4, SALS6, DIA_C4, REN_C6, GON_C4 (and the original values at 30 fps in MAC1); the others only offline against MAIN.SCM. No mission was played through. UMB_B4's blast is left alone on purpose (two real explosions a pass).
- **The original's own fault, fixed because our traffic distance makes it worse:** the taxi script marked people it drops again at 70 units, so marker and GPS line went back and forth (708 changes in 25 s, now 0; fares still found at traffic distance 1 to 3).
- **The original's behaviour, left alone:** a passenger can ask for a ride again (the script only skips the last one); the tip meter is strict at 30 fps too.
- Independent review of the change: six defects found and fixed (VCS station choice with the wheel off; people behind the player moving the LCS camera; shoulder offset kept from the last aim; a second counter in MAC1; the plane's acceleration in GON_C4; PS2X_60FPS ignored by the LCS script steps). The LCS decoder lcs-scm.txt has stretches it cannot read ("???"): all 120 additions in them were checked with issue3-jan1/steps/hidden.py, which found DONS4 and SALS6. Only additions and subtractions were searched there, not other kinds of per-pass step. Unit tests 479 of 479.
- Before the release: Windows build of both games and a run under Wine; the owner's look at aiming, the ring crosshair and the scope wheel.
### 2027-01-01 Claude — DONE: more crosshairs for free aim (owner's request), goes into v0.1.23; claim released
- Nine: dot (default), Vice City, cross, cross with dot, ring, ring with dot, T shape, X, chevron. Shapes in ps2xRuntime/include/runtime/ps2_crosshair.h, shared by the picture (ps2_runtime.cpp) and a clickable preview on the gameplay page (ps2_debug_panel.cpp). Saved by index: new ones go at the end.
- Checked on Linux, OpenGL: each style once in the game at 1080p (LCS or VCS), picked by click and by arrow in both menus and saved. Not tried: Vulkan, Windows, a controller in the list. Unit tests 479 of 479.
- Size slider added the same day (crosshair_size, 0.5 to 3, default 1; the preview follows it). Checked at 0.5x, 2x (LCS) and 3x (VCS) in the game, dragged and saved in both menus.
### 2027-01-01 Claude — DONE: map and menu keys on the left hand (owner's request), goes into v0.1.23; no open claims
- New action "Map: legend on / off" (MapLegend, at the end of the enum, Tab; Cross, only while `ps2MapOpen()`); Enter still does it. Back: Esc first, Backspace second. Menu directions: WASD first, arrows second. The prompts show the first key. The right click is Cross in both games now (LCS sent Triangle = Back before; VCS flipped the flag itself).
- Saved keys: keys_version 3, `migrateMenuKeys` changes only rows that still are the old defaults; Tab / Esc given to another menu action stay with it, and the legend prompt then names Enter.
- Outside the menus Triangle's text in VCS names the enter-vehicle key, not Back.
- Checked on a hidden screen, muted: LCS and VCS with the old saved keys / defaults / no legend key / Tab as the target / right mouse as the legend key; 480 unit tests, 0 failed. Not checked: Windows, controllers, play by the owner.
- "Catch Me if You Can" popped in the owner's VCS test because the private try-next folders still had the v0.1.21 achievements.toml; replaced there. The repo's rule is the fixed one.
### 2027-01-01 Claude — v0.1.23-test2 builds (owner OK to prepare; nothing pushed, tagged or published)
- DONE, build slots free. Commit ce6fa7d, version name `0.1.23-test2`, work folder `rel0123b` (results in `all.log`, checksums in `sha.txt`). All four fresh installs built through their setup windows (VCS Linux 351 s, Windows 521 s; LCS 293 s and 419 s) and played at ~100 % speed, no fault lines.
- 5 more Windows starts each under Wine: LCS 5 of 5, VCS 4 of 5; VCS start 1 was again cut off by the 200 s limit, 139 s of preparing before the game began (as with test1).
- Windows builds under Wine, hidden and muted (`keys2-win.sh`): crosshair while aiming, map legend by Tab, back by Esc, old saved keys moved over, no achievement popped. NOT run: a real Windows PC, controllers in the hand, Vulkan, a mission played through, owner play.
### 2027-01-01 Claude — DONE: full pools of pedestrians and vehicles ("Bone Voyeur!", lcs-recomp issue 4), goes into v0.1.23; claim released
- The draw buffer fix was only half of it: getting into the van still broke in about half the starts at Ultra / High fidelity. That mission makes a dozen people at once; our longer distances left 10 of 70 entries free.
- Cause, the original's own: a pool search that finds nothing leaves its index at the size, the next one starts behind the end and takes other memory. Pedestrians were built on top of vehicles. All 8 (LCS) and 9 (VCS) pool searches have it; `PoolSearchInside` repairs the index.
- `ScriptRoomHook`: a script command that makes a pedestrian or a vehicle with fewer than 6 entries free (1 at the original's distances) first runs the games' own function that removes a passer-by / traffic car. `storiesRunWhole` finishes it: a function that calls itself is compiled as a jump and returns in its own middle (LCS 0x207DE8, VCS 0x1B4C60). Any hook that calls game functions which delete models needs this.
- `storiesTooManySeated`: our traffic stops when fewer than 20 entries are free or held by passers-by (people in cars cannot be removed).
- Evidence (Linux, muted, hidden): old build broken in about half of the van starts, with the final code 0 of 10; 10 more with the version before the review's additions. Forced removals with a throwaway build: pedestrians and vehicles, both games, all finished. VCS missions 47, 25, 65, LCS 100: no fault. Traffic counts as before in both games. 480 unit tests. Independent review: no memory danger found in removing inside the command; its missing commands were added.
- Known and older: VCS mission 33 logs one missing call (0x3D0D40, target 0) in v0.1.22 too; the game goes on.
- Left: with no removable passer-by at all a script still gets no pedestrian and LCS writes to address 0, as on the PS2.
- Test switch: PS2X_SCRIPT_ROOM=<entries>.
### 2027-01-01 Claude — v0.1.23 final packages being made again (rel0123g); rel0123f is void. Not pushed, not published.
