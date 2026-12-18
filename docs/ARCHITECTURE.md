# botw360 architecture

## The pipeline

1. `tools/convert360/gamefiles.py` / `360convert.cmd`: the game's files as the runtime sees them, the base game
   overlaid by update v208 (1.5.0), the DLC under `aoc/`. For the console, `content/` and `aoc/` are packed
   (`tools/convert360/datapack.py`, below).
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
| 0x10000000 | MEM2: the RPX's data, then (layout A) the game's heaps |
| 0x10700000 | layout B: the overlay arena (448 MB, the game's own size) |
| 0x40000000 | layout B: MEM2's default heap, where the game makes its root heap (768 MB) |
| 0xA0000000 | layout A: the overlay arena |

The game wants 1 GB of MEM2 (a 950 MB root heap) and a 448 MB overlay arena at 0xA0000000. On the console guest
address = host address (`ppc.h`: `PPC_GUEST_OFFSET 0`), and a title has two address ranges: 4 KB pages from 0x00070000
to 0x2FFF0000, and 64 KB pages from 0x40000000 to the kernel's thread stacks at 0x70000000. Neither holds a 950 MB
heap, so the console uses layout B (`mem.h`):

- MEM2 at 0x10000000 is only the RPX's data (7 MB). The overlay arena follows it; the recompiler takes the arena's base
  and size from the runtime (`codegen.py IMM_PATCH`, `imm.cpp`).
- MEM2's default heap, where the game's root heap comes from, is 768 MB at 0x40000000 (`os::mem2_bound_start/end`).
- The root heap is then 768 MB instead of 950, so the game's fixed-size cache heaps start smaller (`imm.cpp`, which
  lists what was measured): ForResourceL 230 MB (StarterPackMgr's arena in it 132), ForResourceS 88, CompactedHeap(Main)
  62, SoundResource 34, PlacementMgr 60. uking::frm::System, which takes what KingSystem leaves, gets ~135 MB.
  `BOTW360_HEAP_WATCH=1` logs every sead heap's size and peak use at the end of a test-host run.

Below 0x08000000 is left to xSDK's own heap (capped at 0x07700000 bytes from 0x00810000). The window is reserved before
xSDK's heap exists (`xsdk_title_preheap`), and pages are committed where they are first touched: the vectored fault
handler commits 64 KB and the access runs again (`runtime/platform/xsdk/plat_xsdk.cpp`, after forever360's). The
pager (below) decides what stays in memory.

On the test host the whole 4 GB guest space is one PROT_NONE mapping with only the window readable and writable, so a
stray guest pointer faults there as it would on the console. Layout A (MEM2 1 GB, the arena at 0xA0000000) is the
default; `BOTW360_LAYOUT=B` runs the console's layout (`BOTW360_HEAP_MB`, default 768).

### Memory paging

The game touches over 1 GB of guest memory by the time it is in the open world (layout A route, 200 s); the console has
512 MB. `runtime/src/pager.cpp` keeps a budget of guest memory resident in 64 KB chunks:

- A clock sweep picks cold chunks. A candidate first goes on probation (no access for 400 ms): touching it brings it
  straight back.
- Eviction stops the guest's threads, checks the chunk is unchanged, and decommits it. Its bytes go to an LZ4 ring
  (48 MB, `BOTW360_PAGER_RING_MB`), and from there to a swap file in 64 KB slots when the ring wraps.
- A fault on an evicted chunk brings it back with all its bytes at once (`plat::chunk_fill`). Committing first and
  copying after would let another thread read the chunk half restored: the game's actor threads share vtables, and
  one of them read a slot of 0 and called address 0.
  - Test host: the bytes go into a mapping of their own, which `mremap` moves into place in one step.
  - Console: the chunk is committed and filled with the other threads stopped.
- Kernel I/O into guest memory (file reads, xSDK's file buffers) takes a lease on the chunks it writes, so they are
  resident and stay so while the kernel uses them. A lease lasts 2 s plus the transfer at 8 MB/s. Guest file reads go
  in 4 MB pieces (`fs.cpp read_guest_pieces`), each brought in just before it is read, so a big file (TitleBG.pack is
  77 MB) never commits and pins all of its memory at once.
- A thread about to commit a chunk while memory is below the floor (console: free memory under half the reserve,
  `BOTW360_PAGER_FLOOR_MB`; test host: a quarter over the budget) takes chunks out itself first (`reclaim`), with
  the same stop of the world. A commit that fails is retried after a forced reclaim before the fault is reported. A
  burst of commits, such as a big file read, would otherwise outrun the pager thread's 20 ms rounds. One evictor runs
  at a time, since the staging slots are shared.
- Stopping the threads:
  - Test host: SIGUSR1 parks each registered thread in its handler.
  - Console: NtSuspendThread on each registered thread. A suspension is an APC: it takes hold as the thread next
    enters the kernel, is interrupted or is switched in. A thread in the middle of a kernel call finishes the call
    first, so no stopped thread holds a lock the pager's own kernel calls need. To know the suspensions took hold, a
    spinner thread at the top priority on each other hardware thread runs once. Whatever ran there is switched out,
    and it meets its suspension before it runs title code again.
  - A stop takes a few milliseconds. A watch thread that is never stopped (`stop_watch`) resumes the threads of a stop
    that has gone on for a second, so a stopper waiting on something a stopped thread holds gets it back. Each one is
    logged (`a stop of the world went on for N ms`) and counted on the status screen as "broken".
    The copies of such a stop may be off: evict's compare keeps the chunk, but a fill another thread saw half done
    isn't caught.
- Test switches: `BOTW360_PAGER_VERIFY=1` checksums every chunk that goes out and checks it when it comes back;
  `BOTW360_PAGER_WATCH=<hex address>` logs each state change of the chunk holding that word.
- The console's budget is its free memory less `BOTW360_PAGER_RESERVE_MB` (64). The test host's pager is off unless
  `BOTW360_PAGER_MB` sets a budget.
- The console's status screen shows the pager's state, the stops, the locks, file reads in flight and a pulse per
  hardware thread on three lines above the log (`plat_xsdk.cpp state_lines`), so a photo of a stalled boot says what
  stalled. The log goes to the drive from a thread of its own and is flushed every 2 s while lines come.
- Measured on the test host, layout B, a 280 MB budget: the 330 s route reaches the open world and saves, as without
  the pager. Late in the route 279 MB stay resident, with 47 MB in the ring and about 600 MB in the swap file. About
  500 chunks a second come back, most from probation; ring and swap restores take 100-180 us each.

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
the game's own constant (448 MB at 0xA0000000): the console's 0xA0000000 belongs to the kernel, so the recompiler reads
those two constants from the runtime (`codegen.py IMM_PATCH`, `imm.cpp`), and layout B puts the arena right after MEM2.

The loader reads the RPX one section at a time (`loader.cpp load_main`): the header, the section table, then each
section it places, the symbols and the relocations of data. Reading the whole file and unpacking every section first
took about 75 MB of C heap at the console's start, and the heap kept it. The relocations of code sections are skipped:
the recompiled code holds those addresses already.

## Game data packs (`tools/convert360/datapack.py`, `runtime/src/coreinit/packfs.cpp`)

The game's `content/` and the DLC's `aoc/` hold about 53,000 files. Loose on a FAT32 USB drive they took hours to
copy, and on the console each open was a directory search of the drive. 360convert packs them into `data/game.000`,
`game.001`, ... (each under 2 GB: FAT32 takes files under 4 GB, and the console's file offsets are 32-bit), every file
on a 2 KB boundary in path order, with `data/game.idx` listing each file's path, pack, place and size. `code/` and
`meta/` stay loose.

At start the runtime loads the index (about 3 MB for the 53,000 paths) and opens the packs once. A path under
`content/` or `aoc/` is a binary search in the index's lowercased order (the game asks for names in other cases than
it stores them), a directory is the run of paths it prefixes, and `FSReadFile` is one `pread` of the pack at the file's
place, into guest memory. Without `game.idx` (the test host's `work/game`) the loose files are read as before.

The DLC's voice folders in the languages the USA release cannot choose (EUde, EUes, EUit, EUru, JPja: 708 MB) are left
out; English, Spanish and French (whose voices are EUfr's) stay.

## Graphics

The renderer (`runtime/src/latte/render`) draws through Vulkan: vulkan4xenon on the console, lavapipe on the test
host.

### Shaders: R700 to SPIR-V (`runtime/src/latte/shader`)

Xenos runs xost's shader compiler (xsc, in xSDK), which takes SPIR-V; vulkan4xenon calls it at shader creation and
keeps what it compiled in a cache folder. So Latte's R700 programs are translated to SPIR-V directly, without GLSL:

- `r700_decode.cpp` decodes the control flow, ALU groups (units, literals, kcache locks) and texture and vertex
  fetches, following the R700 ISA. All 7,892 programs captured from a test-host run decode.
- `translate.cpp` writes SPIR-V 1.0 (`spirv.cpp`, a small module writer):
  - Control flow is flattened. The active mask and the stack are booleans, and every masked write is a select.
    A register read under the active mask takes a masked write's new value: lanes outside the mask are never seen.
  - Xenos has no integers, so integer values are carried as floats holding their values. Bit operations become
    arithmetic: AND with a constant as sums of runs modulo powers of two, shifts as multiplies and floors, a test of
    one bit at a run-time place as `floor(x / 2^n) mod 2`. Values past 2^24 lose their low bits.
  - FETCH4 (gather) is four samples at the 2x2 texel centres; GET_LOD comes from the coordinates' gradients.
  - Uniform blocks read at fixed places declare only the vec4s they read (Xenos has 256 float constants a stage),
    and the translation reports which source vec4 each declared one holds.
  - Colour exports to targets 4-7 are left out: Xenos draws to four. Stream-out writes are left out.
  - Refused: loops, and a few integer forms (counted by `tools/shaders/latte2spv`).
- `tools/shaders/latte2spv` translates a folder of captured shaders and compiles each with xsc
  (`BOTW360_DUMP_SHADERS=1` captures them on the test host). On a 1-in-40 sample of the 7,892 (2026-12-17):
  94% translate and 88% compile.
  - xsc's optimiser must be on: it packs values into register components. Without it, 12% of pixel shaders needed
    more than Xenos's 64 registers. A few need fewer with it off, so a register failure is retried without it.
  - Compiling is slow for big shaders: on the PC the median is 27 ms and the 90th percentile 2 s; the slowest take
    over a minute. xsdk patch 0010 lets the optimiser's common-subexpression pass go on scanning after a change
    instead of starting over (3.5x faster on a 1-in-40 sample, every result the same); what is left is the
    optimiser's rounds (a median of 270 a shader, 2,787 at most). A cap of 200 rounds cut the time by 3.7x but left
    29 of 175 shaders over Xenos's registers, so there is none.
  - AND of two computed integers (a mask test of a texture's bits by a draw's mask) is done bit by bit: bit k of x
    is `step(0.5, fract(x / 2^(k+1)))`, four bits to a vec4, over the narrower operand's known width or 24 bits.
    The lighting pass's material classification needs it: a full-screen pass writes each pixel's class into a depth
    buffer and each lighting draw tests EQUAL against it, so without it nothing is lit.
  - A pixel shader that writes depth alone gets a colour output written 0 (xost takes none without one).
  - Latte's MUL, MULADD and DOT4 take 0 * INF as 0 (the old D3D rule); SPIR-V's multiply and Xenos's make it NaN,
    and one NaN in a lit pixel spreads through the bloom to the whole picture. The ops that make infinities
    (RECIP_IEEE, RECIPSQRT_IEEE, LOG_IEEE) clamp them to +-FLT_MAX instead, as their CLAMPED forms do; the FF forms
    flush them to 0.
  - Latte's alpha test (`SX_ALPHA_TEST_CONTROL`, `SX_ALPHA_REF`) is fixed function; here it is part of the pixel
    shader: target 0's alpha is compared with the reference and the pixel discarded where the test fails. The
    function and the reference are in the shader's key. The lighting's per-class passes use it (GEQUAL 0.5).
- The renderer attaches only the colour targets the pixel shader writes. BotW leaves earlier targets bound in slots
  1-3 with the target mask on (64x3 and 8x8 luminance targets under a full-screen post pass): Vulkan's framebuffer
  takes the smallest attachment, so the pass drew a 64x3 corner and the TV stayed black. A slot below the last
  written one gets a stand-in of the right size.

### The shader cache

The console never compiles a shader it can avoid:
- `tools/shaders/v4x_precompile` (built by `build_v4x_precompile.sh` against the PC build of the same xsc sources,
  `libxsc.so`) compiles a folder of SPIR-V into vulkan4xenon's cache layout, `xsc-<xsc version>/<hash>-<size>[-i].v4xs`
  (the `-i` variant is the instanced vertex shader vulkan4xenon makes at pipeline creation), in console byte order,
  8 threads by default. It also lists in `refused.txt` the shaders xost refuses, which the console then never tries (some take
  minutes to fail). The test host saves every shader's SPIR-V with `BOTW360_SPIRV_DUMP=1` (`<user>/spirv`);
  557 modules from the route compile in 3 minutes: 541 compiled, 16 refused (vertex shaders over the 64 registers
  and sampling forms xost does not take). A translator change gives most shaders new hashes: make the cache afresh
  from a run of the new build.
- `tools/xsdk/stage.py --shaders <cache>` puts the cache in `user/shaders`, where the renderer points vulkan4xenon
  (`v4x_set_shader_cache`).
- A shader missing from the cache is compiled on a worker thread (vulkan4xenon patch `v4x-patches/0001`:
  `v4x_prepare_shader`, which compiles and keeps the result under its own lock, off the render thread). Draws
  that need it are left out until it is ready (`N waiting on shaders` in the frame line), so a miss costs a few
  frames of a missing object, not a stall. `BOTW360_SYNC_SHADERS=1` compiles on the render thread instead.
- A shader over the registers optimised is compiled as written (fewer registers for some).

### Vertices

Vertex buffers are read by the GPU in place where the format allows; the rest are converted on the CPU into the
upload ring. xsdk patch 0011 and vulkan4xenon patch 0002 add the 2_10_10_10 formats (the game's packed normals),
which were 97% of the conversions; on the route's gameplay frame 3,756 attributes are read straight and 76 converted
(8-bit and 8_8 formats, unswapped 32-bit floats, and draws whose indices are too far apart for one vertex range).

### GPU memory

Every xsdk GPU allocation is physically contiguous memory from the kernel (`MmAllocatePhysicalMemoryEx`, 64 KB pages,
write-combined): the per-frame upload rings, the swapchain, xsdk's command stream, vulkan4xenon's tile space and index
copies, and every image. Late in boot the pager hands the free memory to the game and keeps 64 MB free, in
pieces, so a large allocation then could fail (the fifth candidate: its two 24 MB rings took the reserve, and the
swapchain's 3.6 MB failed).

- xsdk patch 0012 adds a GPU pool: `xsdk_gpu_pool` takes one large-page allocation, and write-combined allocations
  come from it first (best fit, freed ranges merged), from the kernel only when it can't hold them (counted as
  misses). The runtime takes 96 MB at start, before the loader and the pager (`plat::gpu_reserve`,
  `BOTW360_GPU_POOL_MB`, 0 for none).
- The console's upload rings are 8 MB a frame (`BOTW360_RING_MB`); a texture larger than what is left of the ring
  sends the frame's commands so far and starts the ring again.
- Images are kept to a budget (`textures.cpp images_trim`): the pool less 40 MB on the console (the rings, swapchain,
  stream, tile space and index copies are about 31 MB), none on the test host; `BOTW360_IMAGE_MB` sets it. Past it the
  images unused longest go, down to 7/8 of it: textures not used by the frame in flight first, then surfaces unused
  for 60 frames, with their views and framebuffers. Without the budget the images reached 115 MB at the title and
  194 MB in the shrine (Xenia, route of run 36). Textures unused for 600 frames and surfaces unused for 1800 go
  anyway. A texture the device has no memory for is drawn with a stand-in that frame and tried again the next.
- If the renderer can't start (no device, no swapchain), it gives back everything it made (`vk_abandon`), so the
  status screen can take the GPU back.

The `[beat]` lines give the pool's use and the GPU memory from the kernel past it now (`GPU pool U of P MB (+M MB past
it)`), the status screen's first line the same as `gpu U/P MB +M`, and the `[render] textures` lines what the budget
let go.


### The draw census (`runtime/src/latte/render/census.cpp`)

`BOTW360_DRAW_CENSUS=1` makes the test host look at every draw packet: it derives the shaders' interfaces from the
context registers (`vs_interface_from_regs`, `ps_interface_from_regs`), translates each distinct shader where it is
bound, and every 30 s logs `[draws]` lines: shaders translated and refused (by reason), and the primitive types,
index types and render-target, texture and vertex formats the draws use. Vertex shader exports take the locations
of the pixel shader inputs with the same semantics; inputs no export fills get their `DEFAULT_VAL`.

## The test host

`build-host/botw360 --game work/game --user <dir> --seconds N --mute` runs headless. Every 5 s it writes a `[beat]` line:
frames flipped, guest memory touched and the host's free memory. `BOTW360_RENDER=1` turns the renderer on (Vulkan:
lavapipe in WSL), drawing one frame in `BOTW360_RENDER_EVERY` (300) and saving it as a PNG in `<user>/frames`.
`BOTW360_RENDER_RUN=k` draws the k frames up to each of those, and `BOTW360_RENDER_EVERY=1` with
`BOTW360_RENDER_DUMP=n` draws them all and saves one in n, as the console does: the game draws some of what its
lighting reads (light tables, exposure) in earlier frames, some of it only while a stage loads, so a frame drawn alone
is not lit as it should be. `BOTW360_RENDER_TRACE=1` logs the saved frames' TV draws, `2` all their draws, `3` also
their constants, uniform blocks, texture channel selects and the shaders' capture names (`p_<hash>`, `v_<hash>`, as
`BOTW360_DUMP_SHADERS` names them), `4` also saves the TV target after each of its draws (`step_<frame>_<draw>`).
The saved frames also log `[render] stats` lines for depth and R32F surfaces: min, max, mean and zeros, which a PNG
clips. With
coverage on, `cover.bin` is written every 30 s and at the end.
