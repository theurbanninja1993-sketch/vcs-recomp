# LCS on the owner's Windows laptop: performance handoff

Goal: LCS at a locked 60 fps with no stutter or audio crackle on the owner's laptop
(RTX 3050 Laptop, NVIDIA 617.42, internal scale 3x, frame interpolation off), like the
VCS Windows port. Updated as work lands; newest state first.

## Current state (2026-11-04, test 20 on the stick)

- **Waiting on the owner: test 20 (`lcs-test20.cmd` + `lcs-test20/` on the stick,
  exe sha256 `17043237f11460d21d63f8f68907d72641e097e009a39f9bb14a427e6d4c522b`).**
  Same route as test 19 at 3x with `PS2X_GS_GPU_TIMERS=1`,
  `PS2X_GSGPU_SAMPLE` and now `PS2X_GS_TRACE_VRAMUP=1`. Two runs would be better
  than one but one is enough to see whether the `pendingUpload` stall is gone
  (compare `gsgpu-sample.txt.timeline` against test 19's) and whether late
  frames move.
- **Change (commit `e0327c0`, merged to `release-native-windows`):** dirty VRAM
  pages are staged in a fenced stream ring and copied with
  `glCopyNamedBufferSubData` instead of `glNamedBufferSubData` into the VRAM
  mirror. `PS2X_GS_STREAM_RING=0` restores the old blocking path for an A/B.
  Why: the game defers and flushes texture pages ~400 times a frame
  (`PS2X_GS_TRACE_VRAMUP` count on the desktop: ~2.3 M flushes in ~97 s), and
  test 19's samples put the GS thread's largest single stall at `useProgram`
  right after that flush. Desktop checks: GPU timers unchanged (draw 5.1-5.4 ms,
  `ringStalls=0`), apartment scene differs from the previous binary no more than
  two runs of the previous binary differ from each other, and the Windows exe
  runs under Wine to gameplay (frame 4681, no errors, all flushes staged).
- **In progress (2026-11-04, OpenCode, taking over from Claude at the owner's
  request).** Branch `stories`; owned files for this task:
  `ps2xRuntime/src/lib/gs/gpu/gs_gpu_renderer.cpp`,
  `ps2xRuntime/include/runtime/gs/gpu/gs_gpu_renderer.h`, this document, and
  `build/` use in `/mnt/2TBSSD/tmp/claude-vcs/stories-lcs`. No other files.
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
    `feedback`/`transfer`/`present`; the live items are the draw count and the
    GS-thread host stalls (VRAM page uploads blocking in `useProgram`, CLUT loads,
    compute uploads).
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
1d. Fallback if 3x stays GPU-bound: make the "Auto" internal scale pick 2x on this class
    of GPU (`ps2HostSettingsEffectiveScale` in ps2_host_settings.cpp).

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
2c. Off the programs: `processVIF1Data` self ~8.5%, GIF submission
    (`submitGifPacket`/`enqueueGsWork`, copy + lock) ~10% of the worker.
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
mispredicts); `__restrict` VU data pointer; stripping timing bookkeeping (4% upper bound).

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
  `GsGpu`, `GsFrontend`, `GameThread`), `underrun` (audio crackle), `rss`.
- `gsgpu-sample.txt` (Windows only, `PS2X_GSGPU_SAMPLE`): GPU-thread samples by phase
  tag, DLL leaf offsets, and `dllcaller` lines (exe return address found by a stack
  scan - this is how the memmove and ringAlloc stalls were pinned).
- `.timeline`: the same per ~1000 samples, so short bursts are visible.
- `port.log` with `PS2X_GS_TRACE_VRAMUP=1`: `[gs:vramup] call=N pages=.. bytes=..
  runsStaged=.. runsFallback=..`, one line per 128 flushes. `runsFallback` > 0
  means the ring path did not take; no lines at all means the deferred page
  upload path never ran in that scene.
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
| 20 | dirty VRAM pages copied through a stream ring instead of `glNamedBufferSubData` (`e0327c0`, `lcs-test20.cmd`) | waiting for the owner |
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
