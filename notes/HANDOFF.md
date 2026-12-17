# botw360 handoff

Read this first. docs/ARCHITECTURE.md explains the design; docs/BUILDING.md has the build steps.

## Where it stands (2026-12-17)

- The recompiler covers all of v208's U-King.rpx: 201,784 functions, 9,346,146 instructions, 1,125 units.
- The test host (Linux, WSL distro CTR360-XSDK) boots the game to an idle loop with no drawing.
  - Measured over 180 s: 43 guest threads, ~28-30 fps flips, 312 MB of guest memory touched (MEM2 307, overlay 4.8).
  - Host stacks peak at 28 KB.
  - That holds for both the context-register build (run7) and the locals-mode console variant (run11).
- Console: the runtime builds for xSDK. The first console build of the paged resident set
  (`work/generated-console`) is the boot probe staged for hardware. Until the game draws, the console shows its log
  on screen; `default.log` beside default.xex keeps it.
- Not on hardware yet: the code cache (`code.pak`), the audio thread, the demand-commit fault handler under this
  game's load, and the FATX name mapping.

## The staged candidate (2026-12-17)

`out/stage/botw360` (14.43 GB, 53,809 files) is the folder to copy to the USB drive's root as `botw360`:

- `default.xex`: 45 MB.
- `data/`: the merged game, update v208 and DLC, made by 360convert, plus `code.pak` (267 MB) and
  `longnames.txt`.
- `user/`: saves and logs.

Checks run on it:

- stage.py: every name fits FATX and no file reaches 4 GB.
- The test host boots from its `data/` exactly as from `work/game` (run12-staged).
- fs.cpp's own mapping code, compiled with a driver, finds all 2,075 long-named files and maps each name back.
- One packed module was relocated at a trial address and disassembled. Its islands land on their main-image
  symbols.

code.pak was made against this default.xex: a pack from another build is refused (`[code] ... belongs to another
build`).

## What a console boot test should show

The status screen's log lines, then the same lines as the test host's runtime.log:

1. The loader skipping the code and import sections.
2. `heaps:` and `thread main running`.
3. A rising thread count.
4. `[beat]` lines with frames counting up and "draws skipped".

Things to look for in default.log:

- `[code]` lines. Each module load is logged with its time. `FATAL: [code] the code cache is full` means
  `BOTW360_JIT_POOL_MB` is too small.
- `[fault]` lines. A demand-commit failure means the console is out of memory, which is the main risk: 312 MB of
  guest memory is touched before anything draws.
- `FS ... miss` for a name over 42 characters means the FATX mapping (fs.cpp `fatx_disk`) missed a path.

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

1. Hardware: the user's boot test of the staged probe. Read default.log against the list above.
2. A renderer: the GX2 command stream to vulkan4xenon. Draws are skipped today.
3. Resident set: a longer coverage run (title screen, then into the game once it draws) to cut code-cache stalls.
4. Code-cache eviction (version 1 stops when the pool is full).
5. Memory: find what the 307 MB of MEM2 at boot is, and how much is the game zero-filling heaps it hasn't used yet.

## Rules for this project

- The repo is private and holds no game data or other proprietary material. Players build default.xex from their own
  game.
- Credit the work used (README Acknowledgements, THIRD_PARTY.md).
- Run heavy jobs one at a time.
- Test runs are hidden and muted.
- The console output is `default.xex`.
