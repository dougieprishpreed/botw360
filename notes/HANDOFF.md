# botw360 handoff

Read this first. docs/ARCHITECTURE.md explains the design; docs/BUILDING.md has the build steps.

## Hibernation (2026-12-18)

The user put the project on hold after the sixth candidate's console test: "it got into booting but was stuck for
minutes at a black screen". Its log (`work/console-logs/candidate6.default.log`) shows:
- the 96 MB pool taken, 145 MB free after the loader;
- the renderer presenting at 111 s;
- frames counting at about 9 a second: 815 at 190 s, guest touched 409 MB, GPU pool 37 of 96 MB, nothing past it;
- the pager at 70 MB resident with 174 MB in the swap file.

So it was still in the boot loading phase when it was switched off. Those frames are black on the test host too
(the game's own loading pane), and the run was slow rather than stopped. Paging cost (swap restores of 31-36 ms each
on USB in the fifth candidate) is the first thing to measure on a restart.

What was kept (everything else, all made from the game data or rebuildable, was deleted):
- This repository, with three commits not pushed (fourth to sixth candidates).
- `game/`: `JWUDTool-0.4.jar`, `common.key`, `game.key` (what `360convert` needs to decrypt the disc image again).
- `work/console-logs` (the console's logs of candidates 4-6), `work/scripts` (the session's helper scripts:
  `xbuild.sh`, `run_host.sh`, the Xenia wrappers), and `work/cover-gameplay.bin` (the coverage that chose the
  console's resident code: `BOTW360_RESIDENT`).
- The user's own game data: `D:\roms\Nintendo - Wii U` (base `.wux`, `UPDATE DATA (v208)`, `DLC (USA)`; the update and
  DLC there matched the deleted copies file for file).
- The Xenia fork's changes: `tools/xenia/fork` (docs/XENIA.md, "Rebuilding the fork").

What was deleted:
- `game/decrypted` and the update and DLC copies, and `work/game`.
- The generated C++, the test runs, and the Xenia game folder, builds and logs.
- `out/stage` and `deps/` (the reference clones).
- `F:\downloads\temp\python\hermes\xenia-xsdk` and `xenia-tools`.
- `/opt/botw360-xsdk` in WSL (builds, xSDK and vulkan4xenon checkouts, shader cache, swap file).
- The staged candidate on the console drive (`E:\Apps\botw360`).

To restart:
1. Follow docs/BUILDING.md:
   - `gamefiles.py link` from D:\roms (decrypt the `.wux` with 360convert or JWUDTool first);
   - `recompile.py` for the host;
   - `tools/build.sh host`;
   - `fetch_deps.sh`;
   - the console recompile with `BOTW360_RESIDENT=work\cover-gameplay.bin BOTW360_PAGED=1`;
   - `work/scripts/xbuild.sh`.
2. Rebuild the shader cache (BUILDING.md section 5) from a test-host run with `BOTW360_SPIRV_DUMP=1`.
3. Stage with `tools/xsdk/stage.py` (BUILDING.md section 6).

## Where it stands (2026-12-18)

- The recompiler covers all of v208's U-King.rpx: 201,784 functions, 9,346,146 instructions, 1,125 units.
- The test host (Linux, WSL distro CTR360-XSDK) runs the scripted route into the open world: title, new game, the
  Great Plateau, and the save (`game_data.sav`).
- The renderer (GX2 command stream -> vulkan4xenon on the console, lavapipe on the test host) draws the frames:
  about 1,900 of 2,150 draws a frame on the route's title scene; the rest are shaders with loops (the translator
  refuses them). The TV image is no longer black. Found and fixed on the way: the lighting classification's AND,
  depth-only pixel shaders, stale colour targets shrinking the framebuffer to 64x3, 0 * INF, the alpha test.
  - Still wrong: the title scene comes out as a soft, fog-coloured blur. Every pixel of the material-class depth
    buffer (0CA5E000) holds 4/255, so one class shader (ps 3C465900) lights the whole screen. The main depth and the
    linear depth hold sane values (`[render] stats` lines).
  - Frames before the title (boot, frame 300-1200) are black under the game's own loading pane, as they should be.
- Memory: the game needs about 1.39 GB of address space (950 MB root heap + the 448 MB overlay arena); the console has
  1.27 GB of it for the guest and 512 MB of RAM.
  - Layout B (the console's; `BOTW360_LAYOUT=B` on the host) places the overlay arena below 0x2C700000 and a 768 MB
    MEM2 heap in the 64 KB-page space at 0x40000000 (docs/ARCHITECTURE.md, "Guest memory map").
  - Heap trims fit the root heap in 768 MB: 13 immediates the game hard-codes, set by `runtime/src/imm.cpp`.
    Measured peaks are in its comments (`BOTW360_HEAP_WATCH=1`). StagePreActorCache must stay 22 MB.
  - The pager keeps a budget of guest memory resident (docs/ARCHITECTURE.md, "Memory paging"). The host route with
    `BOTW360_PAGER_MB=280` reaches the save with about 600 MB in the swap file (runP9).
- Console: the runtime builds for xSDK. The pager is on by default and keeps 64 MB of the console's memory free.
- Seen on hardware (fifth candidate, 95 s): the pager, its ring and its swap file. Not seen yet: module loads from
  `code.pak`, the audio thread (it failed to start there: fixed in the sixth) and the FATX name mapping.

## The sixth candidate (2026-12-18, evening)

Copied to the user's `E:\Apps\botw360` by `tools/xsdk/stage.py`. default.xex (image 0x82000000-0x8B940000, MD5
B892AD882CAA3D4750AE5B9A51A14E20) and code.pak (`data\code.pak`, MD5 A3362FC360ADEFFF76214B0DBD57D455) come from
the same build. The packs and the shader cache are unchanged.

- The fifth candidate crashed to the dashboard after the boot screen. Its log (copy:
  `work/console-logs/candidate5.default.log`) shows paging working on hardware for 95 s: evictions, the ring, the swap
  file, no stuck stop. Then the renderer started:
  - its two 24 MB upload rings took the free memory the pager keeps, so the swapchain's 3.6 MB
    (`MmAllocatePhysicalMemoryEx(3801088 bytes) failed`) had none: `vkCreateSwapchainKHR returned -3`, `no renderer`;
  - the failed start left xsdk's GPU open, and the status screen's own `xsdk_gpu_open` asserted `!ring` (gpu.c:354):
    abort, exit status 134, dashboard.
  - Also in it: the AX thread failed (`ExCreateThread failed: 0xC000009A`: it asked for a 64 MB stack), and six
    `malloc` fallbacks at start (the loader's whole-file read and unpacked sections, about 75 MB kept by the C heap).
- What changed (docs/ARCHITECTURE.md, "GPU memory"):
  - xsdk patch 0012: a GPU pool. 96 MB taken at start, before the loader and the pager (`BOTW360_GPU_POOL_MB`).
  - Upload rings 8 MB a frame on the console (`BOTW360_RING_MB`); a large texture sends the frame so far and goes on.
  - An image budget: the pool less 40 MB (`BOTW360_IMAGE_MB`). Past it the images unused longest go.
  - A renderer that can't start gives everything back (`vk_abandon`), so the status screen takes the GPU back.
  - The loader reads the RPX one section at a time.
  - The AX and pad threads take the console's 256 KB host stack.
- Checked:
  - Test host, budget 48 MB, every frame drawn, 180 s into the new game: 859 textures and 272 surfaces let go, no
    fault, no image without memory. The images that scene uses every frame come to about 96 MB, so it stays over
    a 48 MB budget: the rest comes from outside the pool.
  - Xenia (`BOTW360_PAGER_NOSTOP=1`): the pool is taken (`[gpu] pool of 96 MB: taken`), the swapchain opens, and the
    boot screen uses 37 MB of the pool (rings, swapchain, command stream, tile space, 9 MB of images). The new-game
    route with every 10th frame drawn (run45) ran 373 s without a fault: images held near 96 MB, 847 textures and
    303 surfaces let go, no image without memory.
  - Tooling: `xenia_run.ps1` exits 255 at the end because `route_progress.py` looks for the host route log at
    `work/runs/run14-full/runtime.log`, which is gone; the run itself is fine. Don't pipe the script into
    `Select-Object -First`: that stops it before it ends Xenia (run45 was stopped by its id).
- Not checked: the console's free memory with the pool taken. The pager now has about 20 MB less to work with than
  in the fifth candidate (96 MB pool, about 75 MB back from the loader).

What to read in default.log:

- `[gpu] pool of 96 MB: taken`, and the free memory after it. `NOT TAKEN` means no contiguous 96 MB at start: try
  `BOTW360_GPU_POOL_MB=64` in botw360.ini.
- `memory: N MB free after the loader`: about 75 MB more than the fifth candidate's 165, less the pool.
- `[render] images kept to 56 MB`, then `[render] presenting to 2 swapchain images`.
- `[beat]` lines end `GPU pool U of P MB (+M MB past it)`: M is GPU memory from the kernel's free memory now, past the
  pool (the pager makes room again). `[render] no memory for a WxH image` means the kernel had none either: that texture
  is drawn with a stand-in that frame.
- `[render] textures` lines end with what the budget let go.
- The pool can sit part empty while earlier overflow stays past it: an image stays where it was made until the budget
  lets it go (Xenia run46 at 90 s: 43 of 96 MB used, +89 MB past it, images 110 MB). If the console shows the same
  with free memory short, the budget's 60-frame grace for surfaces or the pool's size is the thing to change.
- The status screen's first line ends `gpu U/P MB +M`.
- Pager cost: the fifth candidate's swap restores took 31-36 ms each (219 in 10 s at 70 s: about 8 s of stopped
  world). They likely wait behind the game's 4 MB reads on the same USB drive. That is the next thing to look at if it
  reaches the title but crawls.

## The fifth candidate (2026-12-18)

Copied to the user's `E:\Apps\botw360` by `tools/xsdk/stage.py`. default.xex (image 0x82000000-0x8B930000, MD5
4414C5C389C0CC3C32663544FB172C4B) and code.pak come from the same build. The packs and the shader cache are unchanged.

- The fourth candidate froze on the boot loading screen after `AOC_ListTitle: DLC not installed` (3.8 s). Its console
  log (copy: `work/console-logs/candidate4.default.log`) ends at that line, and so did the screen. Nothing flushed the
  log during a run, so a power-off lost its tail.
- Why the pager is the suspect: in Xenia the game touches about 174 MB by 5 s and 270 MB by 10 s from that point. The
  console's first paging (the first evictions and stops of the world, never run on hardware) likely starts right
  there.
- What changed:
  - Guest file reads go in 4 MB pieces, each committed and leased for 2 s plus 8 MB/s. Before, a whole file (up to
    77 MB, TitleBG.pack) was committed and leased for up to 43 s, which left the pager nothing to evict.
  - Committing threads make room themselves below a floor: half the reserve, or `BOTW360_PAGER_FLOOR_MB`. A commit that
    fails is retried after a forced reclaim. One evictor at a time. The pager's spinlock yields after 4,000 spins.
  - Stop watch: the threads of a stop that lasts a second are resumed, and it is logged (docs/ARCHITECTURE.md).
  - The log has a writer thread of its own: it pumps every 50 ms and flushes every 2 s while lines come (10 s
    otherwise), so a power-off loses about 2 s. The fault handler flushes before it ends the title.
  - Status screen: three cyan state lines above the log tail. When nothing has been logged for 8 s they also go into
    the log every 5 s as `[status] stalled: ...`.
  - `memory: N MB free after the loader`.
- Checked:
  - Test host, 60 MB budget with `BOTW360_PAGER_VERIFY=1`: 0 bad chunks, about 2,000 reclaims in the first 10 s, and
    frames continue. The verify check now sums the bytes a chunk came back from, not the chunk after it went back in
    (a thread may already write it).
  - Xenia, paging forced (`BOTW360_PAGER_NOSTOP=1`, docs/XENIA.md): 110 s and 60 s runs with about 3,500 restores a
    second, no fault.
- Not checked: the stop of the world on hardware. Xenia can't model it: with suspensions on, it hangs at the first
  stops, inside its own global lock.

If it stalls, ask for a photo of the screen and default.log. The three cyan lines:

1. `<s> s | last line <s> s ago | free <MB> | pager <MB> (probation) ring swap`: console free memory and what the
   pager holds.
2. `stop <s> (<count>, longest <ms>, late <n>, broken <n>) | out back, reclaims (empty), lock, evict`. A stop under way
   for seconds is a stuck stop; "broken" counts the ones the watch ended.
3. `log lock <s>, write <s> | reads <n> in flight (latest <s> ago), <n> done | hw thread ages ...`.
   - A log lock held for seconds means a thread is stuck while logging.
   - A read in flight for seconds means a file read is stuck.
   - A hardware thread whose age stays above 1 s is held by a thread spinning above normal priority.

## The fourth candidate (2026-12-17, late)

Copied to the user's `E:\Apps\botw360` by `tools/xsdk/stage.py`. default.xex (image 0x82000000-0x8B930000) and
code.pak come from the same build and match it by MD5. The packs and the shader cache are the third candidate's and
check out.

- The third candidate's console log, still on the stick, stops at 10.9 s. MEM2's heap had no 4 MB left for GX2Init's
  command pool (`GX2Init: command pool 00000000`): GX2Init's argument list was read byte-swapped, so the game's own
  pool was missed. Fixed in gx2_core.cpp. In Xenia the pool is now the game's (40003c80).
- That log also has `malloc: NtAllocateVirtualMemory(4-36 MB) failed: 0xC0000017` lines between 1 and 8 s, and a
  752 MB MEM2 heap (Xenia gives 768 MB). Xenia doesn't model the console's address space, so read these lines first
  in the next log.
- Also new since the third:
  - big-endian fixes in betype.h, prelude.h, cemu.h and spirv.cpp's pack_string;
  - refused textures drawn with stand-ins, sampler fallbacks, R11G11B10F sampled through a wider format;
  - render-pass stand-ins;
  - the pad script holding each step for two swaps.
- New switches, off by default: `BOTW360_FRAME_TIMES=<n>` (where each swap's time goes), `BOTW360_PRESENT_TEST=1|2`,
  `BOTW360_RENDER_EVERY=<n>`.

## Xenia (docs/XENIA.md)

- A new game reaches control in the Shrine of Resurrection, the first `game_data.sav`, at 343 s with
  `BOTW360_RENDER_EVERY=10` (run36). The host takes 138.8 s; both get there near frame 3,700.
- In Xenia, none of the game's own draws show: the TV and every surface read back as zero. The renderer's own present
  and copy draws do show (`BOTW360_PRESENT_TEST`). Whether the console draws the game is the open question for the
  fourth candidate's test.

## The third candidate (2026-12-17)

`out/stage/botw360` (13.79 GB, 584 files) is the folder to copy to the USB drive as `botw360`. It is copied to the
user's `E:\Apps\botw360` (default.xex and code.pak checked by SHA-256, the shader folder file by file):

- `default.xex`: 120 MB (image 0x82000000-0x8B930000, 153.2 MB; the limit is 0x8BBD0000). It has the renderer
  fixes above (target trim, alpha test, the 0 * INF clamps, depth-only pixel shaders).
- `data/code.pak`: 176 MB, 1,103 modules, 139,822 functions. It was made with this default.xex; a pack from another
  build is refused (`[code] ... belongs to another build`).
- `data/game.000`-`game.006` and `game.idx`: content and aoc, 47,976 files in 7 packs (13.46 GB), made by 360convert.
  The DLC's EUde/EUes/EUit/EUru/JPja voices (708 MB) are left out. `data/code` and `data/meta` stay loose.
- `user/shaders/xsc-1214820776aa1b6d`: 541 precompiled shaders and `refused.txt` (16 xost refuses), made fresh
  from the current translator's SPIR-V (runs render18, render22 and render23: 557 modules). The translator changes
  gave most shaders new hashes, so the earlier cache's files would never have been found.
- `user/`: saves and logs.

Checks run on it:

- stage.py: the packs check out (`datapack.py check`), every name fits FATX, no file reaches 4 GB.
- The test host boots from its `data/` (packboot1): 1,948 frames in 100 s and 1,065 MB of guest memory touched, as
  from the loose `work/game`, with no file misses.
- The first candidate's checks still hold for the code pack (relocation trial) and the FATX names of `code/` and
  `meta/`.

## What a console boot test should show

The status screen's log lines, then the same lines as the test host's runtime.log:

1. The loader skipping the code and import sections.
2. `heaps:` and `thread main running`.
3. A rising thread count.
4. `packs: 47976 files of content and aoc in 7 packs (13.46 GB)`. Without it the game finds none of its files.
5. `[beat]` lines with frames counting up, and `[render] frame N drawn` lines: draws drawn of draws met, and
   `N waiting on shaders` (a shader missing from the cache, compiling on a worker thread).

Things to look for in default.log:

- `[code]` lines. Each module load is logged with its time. `FATAL: [code] the code cache is full` means
  `BOTW360_JIT_POOL_MB` is too small.
- `[imm]`: the heap sizes for layout B. A warning there means the MEM2 heap came out under 768 MB.
- `[pager]` lines:
  - At start: `NtSuspendThread found, NtResumeThread found, spinners up`, then `on: ... MB managed`, the budget and
    the swap file (`user\botw360.swap`). "could not be opened" means no swapping: the ring alone holds what goes
    out.
  - Every 10 s: resident, ring and swap sizes, and how many chunks went out and came back. Ring and swap restores
    are each a stop of every guest thread: their counts and microseconds say what paging costs on the console.
  - `stops went on before every thread switched`: a spinner was held off (by the audio feeder, say). A few are
    harmless; many mean the stop's confirmation isn't working.
- `[fault]` lines. A demand-commit failure means the console is out of memory. The game touches about 1 GB of guest
  memory on the way into the open world; the pager has to hold that to its budget.
- `FS ... miss` for a name over 42 characters means the FATX mapping (fs.cpp `fatx_disk`) missed a path.
- `[render] skipped xN: <reason>` totals: draws left out and why. `shader refused by xost` and the translator's
  reasons are shaders the console cannot draw yet.

## Locals mode: what the boot found

- abicheck (`tools/recomp/abicheck.py`) finds where the game departs from the ABI. Both departures are handled in
  codegen:
  - GHS save/restore helpers are expanded in place: 34 entries.
    - The r11 families are the integer helpers at 0x042123xx and the float helpers at 0x042121xx-0x0421234c. The
      float ones save both paired-single halves (`ps_merge10` + `stfs`).
    - The r1 frame helpers at 0x04211fxx-0x0421208c push the frame and do `stmw`/`lmw` of r26-r31.
    - A helper that sets LR is expanded only at tail branches. Its blr returns for the caller.
  - Function fragments get live-in registers handed off: 92 functions (`need.json`, NEED_VERSION 3).
- The host's return check found the three helper families missed by the first shape scan (run8 to run10). It now
  finds none.
- abicheck's remaining reports are reviewed rather than fixed: the f13-preserving int-to-double helper
  f_04212090, and an r0 kept across a call.

## Next

1. Hardware: the user's boot test of the sixth candidate. Read default.log against "What to read" in its section:
   the pool, the swapchain, `[render] frame N drawn`, and whether the TV shows the game.
2. The renderer's blurred title scene: why the classification pass (draw before the class passes, ps 37906000,
   `p_8164048942c0707e`) writes 4/255 for every pixel. It reads the 8_8 G-buffer target 0BCCF000 with channel
   selects (R, R, R, 1); look at what the G-buffer draws write into it and at the class shader's inputs.
3. Loops in shaders: about 470 captured shaders use DX10 loops with data-dependent breaks; the translator is
   predication-based and refuses them (about 235 draws a frame). They need SPIR-V loops.
4. Pager cost on the console. Each ring or swap restore stops every registered thread: about 70 NtSuspendThread
   calls, then the same number of resumes. Threads parked in a runtime wait could skip the stop: they would check a
   gate when they wake.
5. Code-cache eviction. Version 1 stops when the pool is full.

## Rules for this project

- The repo is private and holds no game data or other proprietary material. Players build default.xex from their own
  game.
- Credit the work used (README Acknowledgements, THIRD_PARTY.md).
- Run heavy jobs one at a time.
- Test runs are hidden and muted.
- The console output is `default.xex`.
