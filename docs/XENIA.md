# Testing in Xenia

A console build of botw360 runs in a fork of oktanon/xenia-canary-xsdk (branch `botw360`, kept outside this
repository). The fork is a correctness check between the test host and the console. Its timing, GPU and memory
limits don't match the console's: a Xenia pass clears neither performance nor memory, and a Xenia failure may be
Xenia's own. Changes made for Xenia stay in the fork; botw360 changes are console fixes or switches that are off by
default.

## The fork's additions

- `--function_map=<funcs.bin>`: function bounds from the build's ELF (`tools/xsdk/funcmap.py`). Xenia's scanner reads
  GCC's tail calls (a plain `b`) as branches inside the function and ran one "function" on through many others.
- `--scan_tail_call_distance=<bytes>`: a forward `b` further than this ends a function the map doesn't list.
- `--writable_code_pages`: code pages writable, as on the console (xsdk's `.jit` pool).
- The JIT's block merge (`control_flow_simplification_pass.cc`) picks the blocks first and then merges them; the old
  loop was quadratic and made boot about four times slower.
- `--capture_every=<s> --capture_dir=<dir>`: the guest's output saved as PNGs. A solid colour of any kind saves as
  the same 36,970-byte file, so the file size alone does not mean black.
- `--guest_profile=<file>`: guest call stacks sampled every 2 ms; `tools/xenia/gprof_diff.py` names them from the
  console ELF.
- Crash stacks in the log (host and guest frames) and a headless exit on a crash.

## Rebuilding the fork

`tools/xenia/fork` holds the fork's changes as one patch on oktanon/xenia-canary-xsdk 8855e35fc, and the two scripts
that built it with MSVC 2022 Build Tools (no Vulkan SDK installer). Put the scripts in a folder beside the checkout
(they look for `..\xenia-xsdk`), then:

    git clone https://github.com/oktanon/xenia-canary-xsdk xenia-xsdk
    git -C xenia-xsdk checkout -b botw360 8855e35fc
    git -C xenia-xsdk submodule update --init --recursive
    git -C xenia-xsdk am <botw360>\tools\xenia\fork\0001-botw360-fork.patch
    build_tools.cmd
    build_xenia.cmd

`build_tools.cmd` builds glslang, spirv-opt and spirv-dis from the checkout's third_party sources into `sdk\bin`;
`build_xenia.cmd` builds `xenia_canary.exe` (copy it to `work\xenia-fork`, where `xenia_run.ps1` looks for it).

## Running

`tools/xenia/xenia_game.ps1 -Ini "NAME=value|..."` stages `work\xenia-game` (default.xex, code.pak, the packs, the
shader cache, `user\botw360.ini`). It clears `user\save` unless `-KeepSave` is given: a save left by an earlier run
makes the title's A pick Continue and load the open world.

`tools/xenia/xenia_run.ps1 -Tag <name> -Seconds <n> [-Capture <s>] [-Extra "<Xenia options>"]` runs it on a desktop of
its own (`desk_launch.ps1`): no window shows and nothing takes the keyboard. `xenia_watch.ps1` ends the run early:

- on a FATAL or `[fault]` line;
- when the renderer hasn't started by 180 s;
- when no file opened and fewer than 10 frames came in 120 s;
- when `game_data.sav` opens. That is the first shrine handing control to the player.

At the end it prints how far the run got on the host's route (`route_progress.py`).

Paging in Xenia needs `BOTW360_PAGER_NOSTOP=1`. Xenia suspends a guest thread at once, even inside one of its kernel
calls. Its memory calls and its object table (NtResumeThread too) share one process-wide lock
(`xe::global_critical_region`), so a thread stopped while holding that lock freezes the stopper and the stop watch.
The console's suspension waits for the kernel call to end. Without the stop, Xenia's read-only pages still fault on
writes, so the copies stay right there. `BOTW360_PAGER_RESERVE_MB=430` makes the pager start paging out at the title
screen. The fork's free-memory figure doesn't rise as chunks are decommitted, so the pager then keeps going down to a
few MB resident. That is a heavy test of the restores, not the console's behaviour (run41, run43: 110 s and 60 s, about
3,500 restores a second).

The new-game pad script is `$p=""; for($t=8;$t -le 900;$t+=3){$p+="${t}:A;${t}.2:;"}`, passed as
`BOTW360_PAD_SCRIPT=$p`. The runtime holds each step for at least two swaps, so slow frames don't miss a press.

## What it showed (2026-12-17)

- A new game reaches control in the Shrine of Resurrection at 343 s with `BOTW360_RENDER_EVERY=10`. The host takes
  138.8 s; both reach it near frame 3,700. The game advances per frame, so Xenia's GPU emulation sets the pace: about
  1.3 frames a second in the shrine when every frame is drawn.
- `--readback_resolve=none` removes Xenia's copy of every resolve back to memory and makes runs much faster. CPU reads
  of rendered results (vulkan4xenon's CPU-side copies, the frame dumps) then see stale memory: use it for progress
  runs only.
- `--enable_host_guest_stack_synchronization=false`: Xenia's longjmp support took an indirect call into a function's
  second entry for a longjmp and jumped to the raw guest address.
- None of the game's own draws show in Xenia: the TV and every surface read back as zero. The renderer's own draws
  do: `BOTW360_PRESENT_TEST=1` clears the swapchain image to magenta, and `=2` fills the TV image with green and draws
  it. The cause isn't known. vulkan4xenon's own test title (`tools/xenia/v4xtest_build.sh`) crashes in the fork and
  in the stock release alike, so it can't separate Xenia from the port. The console shows which it is.
- What Xenia hides: the console's address space and free memory (its 4 KB heap runs past 0x2FFF0000), every CPU, GPU
  and USB cost, and thread timing. The third candidate's console log has failed 4-36 MB allocations and a 752 MB MEM2
  heap; Xenia gives 768 MB.
