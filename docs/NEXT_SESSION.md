# Context for the next session (written by Claude for itself, 2026-11-27)

Read this, then `docs/HANDOFF.md` (section "STREAMING PIECES + COMPUTE
COVERAGE (2026-11-27)" first). Reply to the owner in Czech; code, comments
and commits in English.

## Owner's rules (unchanged)

- Never decrypt anything (also no decoding of obfuscated strings in the game).
- Never commit game files, shaders, logs; logs/dumps go to `~/xbem-runs/`.
- Every new console method gets a guest test in `tests/guest/console.c`.
- Run `ctest --test-dir build -j8 > ~/xbem-runs/ctest.log 2>&1; echo CTEST=$?`
  before every commit; commit as
  `git -c user.name=Claude -c user.email=noreply@anthropic.com commit`, message
  ending `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`.
- Branch `claude/practical-keller-vrwp1m`, no pull request unless asked,
  license GPL-3.0-or-later. Pushing works (`git push`).
- The owner wants autonomous work until they say stop, commits pushed
  regularly, short progress notes. Goal: get past the menu/loading into the
  game, ideally ~30 fps; they also saw a fully green screen at the start
  (not reproduced in screenshots yet - ask when it appears).

## Where things stand (2026-11-27, late afternoon)

- `tools/gta6_press_run.sh LOG SECONDS` gets into the story intro: loading
  screen (dark red, spinner) -> Bink cutscene -> opening credits (pink neon
  text renders). The cutscene is GREEN (letterboxed): Bink2Scarlett decodes
  on the CPU (movies.rpf is read via ReadFile) but the YUV planes the
  title samples are zero - not found yet why.
- The 3D world behind the credits is black; ~4 fps; RAM close to the 12 GB
  WSL limit in the scene (xbem RSS ~7 GB).
- Fixed today (HANDOFF "SCENE STABILITY"): chunk-table pieces, wave64 dzn
  pipelines, VOP3 compare destination, loop guard 2^17, V# buffer views
  (the XBDS encoding was read as an address by culling shaders), depth +
  blend from console registers, copy commands, graphics shaders in wave
  mode (pixel shader coverage 18% -> ~93%), image eviction (byte and count
  budgets; the device allows 4096 allocations), present blit for non-RGBA8
  display formats (the overflow crashed libgallium at ~450-550 s).

Evening (HANDOFF "GPU TIMEOUTS + SHADER BUILD TIME"): no more device
removals (slow wave draws split across submissions), faster wave codegen,
async graphics pipelines, GLSL size limit. The display is black from ~450 s
(the final composite now runs); scene progress is limited by dzn pipeline
builds (seconds each).

Late evening: the thread-340 crash (HANDOFF "THREAD 340 CRASH = FAILED
FILE READS") was pread on /mnt/d returning ENOMEM: failed DirectStorage
requests made the title place resources twice and crash. Reads are retried
now. Next blocker seen: a host abort "stack smashing detected" in dzn while
building a large pipeline (run 246 at ~450 s; run 247 logs the large
builds - look for "building (" lines just before the abort).

## Next steps (suggested order)

0. Black display: capture the draws into the display resource at ~560 s.

1. Why Bink's frames are zero: find the textures the cutscene draw samples
   (--capture-commands during the green screen) and who writes them.
2. Why the 3D world is black (capture a scene frame: G-buffer targets,
   lighting compute, final composite; depth clear value now recorded).
3. Performance: honour fences asynchronously so submissions need not wait.
4. Async DirectStorage race (then drop XBEM_DSTORAGE_SYNC).

## 2026-11-27 night: moving to native Linux (GTX 1080)

- Thread 340 crash solved: drvfs reads failed with ENOMEM (a stray 9.5 GB
  test process); reads are retried, short blocks never cached.
- Streaming: local copy of /mnt reads (~/.cache/xbem/files, XBEM_DISK_CACHE),
  DirectStorage requests of one Submit run in parallel (locks narrowed).
  Streaming is no longer the limit: in runs 262-265 all 59 guest threads are
  mostly blocked; the scene makes ~1.3 frame events/s. The limit is the GPU
  path through dzn (pipelines take 50-130 s to build, wave-mode draws ~10 ms).
- Next machine: native Linux with an NVIDIA GTX 1080 (driver 580, the last
  branch for Pascal; subgroup size 32 matches the translator). Measure first,
  then try without the dzn workarounds (wave-mode fallback, GLSL size limit
  XBEM_MAX_GLSL_KB, XBEM_WAVE_SUBMIT_MS splits). Game path differs from
  /mnt/d/GTAVI/GTAVI (the disk cache only applies to /mnt/ paths).
- Saves: XGameSave is not implemented, so the title repeats its settings
  screens every run. QueryApiImpl returns E_NOINTERFACE for
  {704c3f58-e629-4cc2-b197-30511b996fe2} (20 flat wrappers at
  +0x55df210..+0x55dfc84, likely XGameSave) and
  {1b339674-328d-4283-a200-3171f18d3639} (3 wrappers at +0x55dec88,
  +0x55decf8, +0x55df190, possibly XGameSaveFiles). Wrappers call vtable
  slots through the CFG thunk +0x56a2070.
- Open: black display (tonemap ps 2c9c4 never drawn), crash at +0x4e9b578
  (null vtable, called from +0x2484ac4; runs 252 and 260).

## 2026-11-28: native Linux machine is set up (start here)

- Ubuntu 26.04 on an old 2.5" HDD (sda, slow: keep heavy I/O off it),
  NVIDIA 580.178, GTX 1080 via the native Vulkan driver (no dzn/WSL).
  RAM 15 GB, swap 3.9 GB on the HDD, 12 cores.
- Game: Windows C: (Samsung 970 EVO NVMe, NTFS) mounted read-only via
  ntfs3 at /mnt/c (fstab, UUID A402939747610717, nofail). Game dir:
  `XBEM_GAME_DIR=/mnt/c/GTAVI/GTAVI tools/gta6_press_run.sh LOG SECONDS ...`
- Intel Optane nvme0n1 (13.4 GB, no partitions) is unused - do not touch
  it without asking; candidate for ~/.cache/xbem + swap if the HDD hurts.
- Packages installed: cmake ninja mingw-w64 libvulkan-dev glslang-tools
  libegl-dev libgl-dev libx11-dev. Build: `cmake -S . -B build -G Ninja
  -DCMAKE_BUILD_TYPE=Release && cmake --build build -j12`; ctest 40/40 OK.
- Disk cache (XBEM_DISK_CACHE) is now on by default only under WSL
  (/dev/dxg) - commit "Files: local disk cache on by default only under WSL".
- `git push` fails: no GitHub credentials yet (owner to run
  `gh auth login` + `gh auth setup-git`). Commits are local until then.

Measurements (runs native1 480 s, native2 600 s, logs in ~/xbem-runs):
- No crash. 300 s: dark red loading screen; 450/580 s: black display
  (same as WSL). Streaming fine from the NVMe.
- Normal pipelines now build in well under a second (dzn: seconds to
  minutes); run 2 took most from the SPIR-V + VkPipelineCache.
- Remaining stall: two huge wave-mode graphics pipelines (vs 55ca1117a05a2024
  ps ca881693eb625a8e, 473 KiB GLSL; vs 33aa6d04abc24647 ps be3743ab3c2428fa,
  266 KiB) take ~100 s each in the NVIDIA compiler, render thread blocked.

Next: on native NVIDIA try without the dzn workarounds (wave-mode fallback,
XBEM_MAX_GLSL_KB, XBEM_WAVE_SUBMIT_MS splits) or make the wave shaders
smaller/async so the scene is not blocked; then black display, green Bink.

## 2026-11-29: profiling on the native machine

- **The game is on a spinning disk**: /mnt/c is /dev/sdb2, a WD20EZRZ
  5400 rpm HDD (60 MB/s sequential, ~17 MB/s as the title reads), not
  the Samsung 970 EVO (nvme1n1p2, not mounted). The root fs is an old
  2.5" HDD too. Loading and in-scene streaming are disk-bound: the
  DirectStorage workers spend ~98 % of their time in pread. Owner asked
  to mount the NVMe / move the game there.
- XBEM_PROFILE=<s> (CPU samples by place and thread) and
  XBEM_PROFILE_WALL=guest-344,guest-260 (wall-clock host stacks: where a
  thread waits). Resolve xbem+0x... with nm/addr2line on build/bin/xbem.
  perf needs `kernel.perf_event_paranoid` <= 2 (root).
- Fixed: CLZERO loops (40 % of the render thread), async DirectStorage by
  default (fence values monotonic), cached host-visible memory, NVIDIA
  pipeline cache 12 GiB.
- Threads: 260 = main loop (polls 0x23cb280 with Sleep(1)), 344 = render
  (in the scene waits ~95 % on job semaphores signalled from +0x6380),
  340 = a job worker doing Bink/scene work, 268-336 = job workers
  (idle on events from +0x1ad0e0f). +0x120734: the title's frame pacer
  (Sleep(2) until the next frame time).
- In the scene (~250 s): display black (all zero), ~4 frame events/s,
  ~2000 dispatches/s, libnvidia-glvkspirv ~30 % of the CPU (pipelines
  being built on first sight).

## 2026-11-29 (night): speed work in the story scene

- Game now on the NVMe: `/mnt/nvme/GTAVI/GTAVI` (read-only, mounted by
  hand: `sudo mount -o ro /dev/nvme1n1p2 /mnt/nvme`), the default of
  `tools/gta6_press_run.sh` (runs in a no-swap systemd scope).
- Scene throughput (dispatches per 30 s) ~70-90k -> ~250-300k: one
  submission per ExecuteCommandLists, fast texture hashes, guarded memcpy
  for safe_read, scans of only GPU-written pages, async execute.
- XBEM_GPU_PROFILE=1: GPU time per shader pair every 10 s (timestamps),
  plus "before ps ..." entries for uploads/copies/barriers recorded before
  a draw. XBEM_PS_STATS=<ps hash>: vertex/fragment invocations a draw.
  XBEM_TRIVIAL_PS=<hash> (+ XBEM_PS_EXPERIMENT=notex|nomem),
  XBEM_TRACE_PS=<hash> logs draw state (depth/stencil/cull registers).
- Hot draw: vs fef683bb3ab130c5 + ps 5bc43bec3577a62b, light volumes
  (144 indices x 150-460 instances, stencil EQUAL mask 0x18, depth GEQUAL,
  cull back), was 25-30 ms a draw and 50-70 % of GPU time. Now per-lane
  (exec emulation + waterfall loops), ~17-21 ms after moving draw words
  to BAR memory. Shading is NOT the main cost (the trivial-PS and notex
  experiments): guest memory and the draw data live in system memory
  read over PCIe; the GPU sits at 30-50 % load and ~56 W.
- BAR memory (DEVICE_LOCAL|HOST_VISIBLE, 246 MiB heap): draw/dispatch
  words (XBEM_BAR_DATA=0 off) and the read-only part of the guest memory
  table (XBEM_BAR_TABLE=0 off; shaders write misses/written bits to the
  system-memory table at words 510-511 via mem_fb()). Next idea: hot
  guest pages (constant buffers) in device memory too.
- Renderer now has stencil (D32S8, DB_STENCIL_CONTROL/REFMASK from the
  state blob, OMSetStencilRef), face culling (PA_SU_SC_MODE_CNTL, 12
  dwords before the blend block), early fragment tests where safe, direct
  addresses for read-only contiguous buffers.
- Per-lane coverage (gfxcov): ~2500 of 9991 PS and ~575 of 1340 VS per
  lane; top remaining reasons: DPP quad_perm operands (operand 250),
  s_cselect_b64 exec, scc loops, s_cbranch_vccz.
- 716 of 2680 compute shaders (27 %) are still refused by
  XBEM_MAX_GLSL_KB=960 (a dzn-era limit) - worth retrying on NVIDIA.
- Morning: the hot draw's cost varies a lot with the scene (5-43 ms per
  run within one session); compare runs by the average over the whole run
  (b2 19.4 ms, b3 with the BAR table 19.4 ms, b5 with BAR pages 16.0 ms)
  or better per fragment (XBEM_PS_STATS), never one 10 s window.
- BAR page pool (XBEM_BAR_POOL=<MiB>, default 128, 0 off): chunk 1 of the
  guest memory pool is device memory; pages used in >= 4 submissions (and
  never written by the GPU) move there at begin_submission. The story
  scene's whole working set is ~184 MiB (2947 pages), BAR left over after
  table mirror (21 MiB) + data ring (32 MiB) + pool is ~60 MiB.
- Per-lane PS coverage on a 1500 sample: 36 % -> 46 %: DPP16 quad_perm
  (subgroupQuadBroadcast), carry add/sub, v_cndmask/carry-in on scalar
  masks, s_cselect on lane masks (scc via an Sgpr slot with sgpr = kScc),
  image_store, s_cbranch_vccz/vccnz: the code jumped over runs under
  `skipN = !subgroupAny(vcc)` (if/else: the then part's last s_branch
  becomes s_nop, the scalar run goes through both parts, restoring the
  SGPRs the then part wrote - TranslatedShader::restores; SGPRs the code
  writes live on the GPU (sdN) from the branch on). Top remaining: scc
  loops (backward branches) and exec changes inside vcc branches.
- Rare guest crash (runs s4, m1; ~1 in 6): exe+0x4da8890 `mov r11,
  [rdi+r10*8]` with r10 = r8 + 8, r8 = 0x7dcf25a1. The caller's loop
  (0x43c6bea..0x43c6cb2) passes its counter r13d as r8 and counts to at
  most 255 (count = top byte of a table dword, fn 0x5387c70) - r13 was
  clobbered by a callee in the loop body (0x55db994 = on-demand TLS init
  calling TLS constructors through CFG dispatch, 0x4da8830, 0x4e96b00 -
  the last has a virtual call). The emulator's signal handlers only write
  RAX/RIP/EFLAGS. Next: tracepoints at 0x43c6bf3/0x43c6c01/0x43c6c14 (the
  crash report shows their last hits' r13).
- Bink cutscene: movies.rpf IS read now (ReadFile, OVERLAPPED, ~1.2 MiB
  pieces, run m1 with --log-reads movies) - the missing/green cutscene is
  on the texture side.
- After the per-lane work the GPU is busy only 5-13 % of the time in the
  story scene; ~8-10 frame events/s - the limit is CPU-side now
  (XBEM_PROFILE=30 for a sampled CPU profile).
- Crash at exe+0x4da8890 (render job threads 360-376, affinity 0x1f00,
  loading screen ~60-180 s; most runs now): always object 0x146c3f8d80;
  r13 (loop counter, zeroed just before) or r8 (set from r13 by the
  instruction right before the call) hold garbage at the call - with
  conditional tracepoints r13 was 0 at 0x43c6bea/bf3/bf9 in all hits, yet
  r8 at 0x4da8830 was a stale host pointer. Ruled out: async DirectStorage
  (crashes with XBEM_DSTORAGE_SYNC=1), heap neighbours of TLS blocks (own
  pages now), the 64 KiB malloc'd signal stack (1 MiB mmap + guard now),
  GPU write-back (0 pages written back in crashing runs). Next: run with
  XBEM_CRASH_DUMP=1443c6b90:80,144da8830:70 to see whether the live code
  differs from the file.

## 2026-11-29 (afternoon): the exe+0x4da8890 crash is solved

- Root cause: the probe-object heuristic "zeroed stack output gets a new
  object". The title calls a command allocator method (device.m9::method9,
  from +0x188501) with a leftover r9 pointing at a register save slot of
  fn 0x14325b4f0 further up the stack; that saved r13 (the loop counter of
  0x43c6bea, = 0) became a probe object pointer. Found by bisecting with
  conditional tracepoints `ADDR?r13>700000000000` (host heap range).
  Zeroed outputs must now lie in the calling function's own frame (unwind
  data from the return address) and not be a register save slot.
- Same class: XboxBvhBuilder's SetName (slot 6) saw CreateComputePipeline-
  State's leftover (riid, ppv) and replaced the new PSO with a probe child.
  An output that already holds a probe object is left alone now.
- CLZERO loops are rewritten at load (src/runtime/amd_patch.cpp), MONITORX/
  MWAITX patched to NOPs: SIGILLs 805k -> 24k per 150 s.
- Runs now go 400 s without a crash. At ~330 s the main loop stalls and the
  title's watchdog fires (skip-faults), then systemd-oomd killed the run at
  13 GB (cgroup peak incl. page cache; RSS ~8.7 GB). Display black.
- Still open: 35 BVH-builder compute PSOs are created from DXIL bytecode
  (CreateComputePipelineState(X), plain probe objects) - their dispatches
  are skipped (raytracing only).
- guest_console failed twice (0.3 s) in the first ctest right after a game
  run, never when repeated - probably a resource still held by the dying
  game process.
