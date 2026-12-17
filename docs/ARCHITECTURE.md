# botw360 architecture

## The pipeline

1. `tools/convert360/gamefiles.py` / `360convert.cmd`: the game's files as the runtime sees them, the base game
   overlaid by update v208 (1.5.0), the DLC under `aoc/`.
2. `tools/recompile.py <code/U-King.rpx> <out>`: the RPX's PowerPC (Espresso) code to C++. v208's RPX
   (sha256 `ba58da5b...4d30`) has 201,784 functions, 9.35 million instructions and 458 switch tables; analysis takes
   about 50 s and code generation about 50 s, giving 1,125 translation units (754 MB of C++). Functions are bucketed
   by guest address, 32 KB of guest code to a unit.
3. CMake builds the generated units with the runtime (`runtime/`) for one of two targets:
   - the Linux test host (x86-64, clang), used to run the game headless, measure it and find faults quickly;
   - the Xbox 360 (xSDK GCC 15.3, `-mcpu=cell`, 32-bit mode), packed into `default.xex`.

`tools/build.sh host|xsdk` drives both in WSL (the CTR360-XSDK distro).

## Guest memory map

| Guest range | What |
|---|---|
| 0x02000020-0x04347c2c | the RPX's text: never mapped (the code is recompiled) |
| 0x08000000 | runtime area: data-import slots, HLE thunks (0x08100000), runtime-owned memory (0x08200000-0x0A000000) |
| 0x0A000000 | the locked cache (3 x 256 KB) |
| 0x0B000000 | MEM1 (32 MB) |
| 0x0D000000 | the foreground bucket (40 MB) |
| 0x10000000 | MEM2: the RPX's data, then the game's heaps (`mem::mem2_size()`) |

On the console guest address = host address (`ppc.h`: `PPC_GUEST_OFFSET 0`). The window has to end below 0x2FFF0000,
where the title's 4 KB-page address space ends, so MEM2 gets at most 0x1FF00000 bytes there, against the Wii U's 1 GB.
Below 0x08000000 is left to xSDK's own heap (capped at 0x07700000 bytes from 0x00810000). The window is reserved before
xSDK's heap exists (`xsdk_title_preheap`) in 64 KB pages when the console allows it, and pages are committed where they
are first touched: the vectored fault handler commits 64 KB and the access runs again
(`runtime/platform/xsdk/plat_xsdk.cpp`, after forever360's).

On the test host the whole 4 GB guest space is one PROT_NONE mapping with only the window readable and writable, so a
stray guest pointer faults there as it would on the console. MEM2 is 1 GB unless `BOTW360_MEM2_MB` says otherwise.

## Generated code

Every guest function becomes `extern "C" void f_XXXXXXXX(PPCContext* __restrict c)`. Direct calls are C calls; tail
calls are `musttail`; indirect calls go through `rt_call` (a sorted table of entries); switches whose tables were found
become C `switch`es. Imports from the Wii U's system libraries (coreinit, gx2, ...) are HLE functions in `runtime/`.

### Locals mode

`codegen.py Generator.localize` (on unless `BOTW360_LOCALS=0`) keeps in C locals every register the PowerPC ABI never
carries between functions: r0, r11, r12, r14-r31, f0, f9-f31 and their paired-single halves, CTR, XER[CA], the
condition register except bit 6 (callers set it for variadic callees), and LR. The context keeps r1-r10, r13, f1-f8, CR
bit 6, SO/OV, FPSCR, the GQRs and the reservation. The compiler then keeps those registers in host registers and drops
dead condition and carry writes. This is the approach of XenonRecomp's "as local" options.

It is only sound where the game keeps to the ABI. `tools/recomp/abicheck.py` checks the whole program for a volatile
local-class register read before it is written at a function's entry, a callee-saved register's incoming value used
for anything but saving it, and a volatile one read after a call before it is written. On v208 that found two
departures, both handled in codegen:

- **GHS save/restore helpers.** Prologues and epilogues call shared routines (`_savegpr_N`, `_restgpr_N` and the
  `_x` restores that also reload LR and r1 and return for the caller; 0x042123xx) with the caller's frame pointer in
  r11. In locals mode every direct call or branch to one is expanded in place from the helper's own instructions
  (`scan_helpers`, found by shape: r11-based loads and stores, mflr/mtlr, `mr r1,r11`, then `blr`; 20 entries).
- **Functions that start with live registers.** The analyzer splits code at every branch target another function
  reaches, so some functions are pieces of a larger routine entered with values in r29-r31, CTR and so on; the guest
  setjmp also stores its caller's registers. `abicheck.compute_need` finds what each function takes from its callers
  (live-in, to a fixpoint over the call graph: 95 functions); a locals-mode caller writes those registers to the
  context right before the call or branch, and the callee starts those locals from the context. Cached in
  `generated/need.json` against the RPX's hash.

What abicheck still reports after that is reviewed rather than handled: GHS's flag idiom (`rlwimi` into a register
whose other bits are garbage, read back masked), saves of incoming values, paths after a trap, and values kept in a
volatile register across a call to a helper known to preserve it (GHS's int-to-double conversion keeps f13): locals
keep those by construction. A callee that hands a result back in a non-ABI register would need the reverse
hand-off; none is known in v208.

The test host also checks every return: LR is mirrored into the context there and each return compares it with the
LR the function was entered with (`PPC_CHECK_RETURNS`). The console keeps no LR at all.

### setjmp and longjmp

U-King links its own `setjmp` (0x0420ea7c in v208), called only from libjpeg's error recovery. A host function can't
return twice, so a setjmp call site also arms a host `__builtin_setjmp` keyed by the guest stack pointer and return
address. The guest longjmp's final `blr` becomes `rt_longjmp`, and on that second return the call site reloads the
callee-saved registers from the guest jump buffer (`codegen.py scan_setjmp`).

## Code size

The console starts a title whose image ends below about 0x8C000000, so everything from 0x82000000 has to fit in about
160 MB: the runtime, xSDK, vulkan4xenon, the game's code, data and any `.jit` pool. Measured on samples of the
generated code with xSDK GCC:

| Variant (14 units, 8.9 MB of C++) | Projected for the whole game |
|---|---|
| -O1, context registers, guest offset | 290 MB |
| -Os, context registers | 255 MB |
| -Os, locals mode, identity mapping (4 units) | about 172 MB (40% under -O1) |

So the whole game does not fit as one image, even at its smallest. It doesn't have to: a run uses a fraction of it.
The first test-host boot (2026-12-17, three minutes from power-on to the game idling at 30 fps) entered 19,526 of
the 201,784 functions, 16.5% of the instructions; with their direct callees, 21,706 functions, about 31 MB at the
locals-mode rate (18.4 bytes of console code per PowerPC instruction). So the console's code is paged:

1. **Resident code** (`BOTW360_RESIDENT=cover.bin`): the XEX holds the functions a test-host run entered plus their
   direct callees. The test host records them (`PPC_FN_ENTER`, a bit per function, `user/cover.bin`).
2. **Paged code** (`BOTW360_PAGED=1`): every other function is a two-line stub in the XEX that calls `rt_page_in`,
   and its body goes to `generated/cold/cold_NNNN.cpp`, one unit per bucket of the main tree. The console build
   compiles those units without linking them (no small-data sections: `-G 0`), and `tools/xsdk/codepack.py` packs
   them into `data/code.pak` against the linked ELF:
   - a module's own branches and its absolute references to the main image are applied at pack time;
   - its calls out (to the runtime, helpers, other functions' stubs) go through islands at the end of its text
     (`lis/addi/mtctr/bctr`), so a module runs wherever it is loaded;
   - only its absolute references to itself are left for the loader, with the load address added;
   - the pack records the code words at 64 of the main-image addresses it calls, so a pack made for another build
     of `default.xex` is refused.
3. **The code cache** (`runtime/platform/xsdk/codecache.cpp`): the first call of a paged function reads its module
   (one unit: a few hundred KB) from `code.pak` into the image's `.jit` pool (`BOTW360_JIT_POOL_MB`, 32 MB to start),
   relocates it, flushes the data cache, publishes the module's functions in a hash and calls on. Calls from paged
   code to other paged functions go through their stubs in the XEX, so nothing in a module is ever patched after it
   loads, and a module can be dropped by clearing its hash entries (eviction: not in version 1, which stops with a
   report when the pool is full).

The first console build of this kind (2026-12-17, resident set from that three-minute run):
- `default.xex`: a 47 MB file. Its image is 82.7 MB once the 32 MB pool is counted, so it ends at 0x872B0000,
  73 MB under the limit.
- `code.pak`: 180,078 functions in 1,115 modules, 242.5 MB in all. The largest module is 1.8 MB and the median
  116 KB, so the pool holds about 150 average modules before it fills.

The pool is part of the image, and the console commits all of it at start, so a larger pool takes memory from the
guest.

A module costs one drive read the first time any of its functions runs. The first of those reads in a new area
of the game is a stall: the coverage runs that choose the resident set should cover the paths players take.

### Memory

The same run touched 312 MB of guest memory: 307 MB in MEM2 (the RPX's data and the game's heaps), 4.8 MB in the
overlay arena and under 1 MB of runtime area, nothing in MEM1 or the foreground bucket yet. Host stacks peaked at
28 KB a thread (37 threads), so the console gives each 256 KB instead of the test host's 64 MB. The overlay arena is
the game's own constant (448 MB at 0xA0000000, `mem.h kOverlay`): the console's 0xA0000000 belongs to the kernel, so
the recompiler swaps those two constants for macros (`codegen.py IMM_PATCH`, `ppc.h PPC_OVERLAY_*`) and the console
puts 64 MB of it right after its MEM2.

## The test host

`build-host/botw360 --game work/game --user <dir> --seconds N --mute` runs headless. Every 5 s it writes a `[beat]` line:
frames flipped, draws skipped (there is no renderer yet), guest memory touched and the host's free memory. With
coverage on, `cover.bin` is written every 30 s and at the end.
