// Guest address space (botw360). Fixed by the RPX: text at 0x02000020 (never read as data: the code is
// recompiled) and its data at 0x10000000, where MEM2 starts. Everything else the game finds through
// coreinit (OSGetMemBound, OSGetForegroundBucket, LCAlloc), so botw360 places it in one window with MEM2:
//   0x08000000 runtime area: data-import slots (tools/recomp/image.py), HLE thunks, runtime-owned memory
//   0x0A000000 locked cache (3 x 256 KB)
//   0x0B000000 MEM1 (32 MB)
//   0x0D000000 foreground bucket (40 MB)
//   0x10000000 MEM2: the RPX's data, then (layout A) the game's heaps, mem2_size() bytes
// and two more ranges, placed by the layout (docs/ARCHITECTURE.md, "Guest memory map"):
//   A, the test host's default: MEM2 is the Wii U's 1 GB from 0x10000000 and the overlay arena is at 0xA0000000
//     (448 MB), where the game makes its heap with its own constants (lis 0xA000 / 0x1C00 in f_030aa580);
//   B, the console (BOTW360_LAYOUT=B tries it on the test host): the title's 4 KB-page address space ends at
//     0x2FFF0000, so MEM2 there is the RPX's data alone (kMem2LoSize), the overlay arena follows it, and MEM2's
//     default heap, where the game makes its root heap, is in the 64 KB-page space from 0x40000000 (heap_base()).
//     The recompiler puts runtime values in the overlay's two instructions (imm.h), and the resource heaps start
//     smaller to fit (imm.cpp).
// Host placement:
//   - Linux test host: one 4 GB mmap at g_mem; only these ranges are accessible; pages appear on first touch;
//   - Xbox 360: host = guest; the ranges are reserved at boot and committed on first touch (plat_xsdk.cpp).
// Derived from BotW-Native's mem.h (MIT, see THIRD_PARTY.md).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "ppc.h"

namespace mem {
constexpr uint32_t kText = 0x02000000;
constexpr uint32_t kWindow = 0x08000000;                                          // lowest mapped guest address
constexpr uint32_t kRuntime = 0x08000000, kRuntimeEnd = 0x0A000000;             // runtime area (32 MB)
constexpr uint32_t kDataImports = 0x08000000;                                    // fixed 4 KB slots (tools/recomp/image.py)
constexpr uint32_t kThunkBase = 0x08100000, kThunkSize = 0x00100000;           // 4 bytes per HLE thunk
constexpr uint32_t kSysBase = 0x08200000, kSysEnd = kRuntimeEnd;                // runtime-owned guest memory
constexpr uint32_t kLockedCache = 0x0A000000, kLockedCacheSize = 0x000C0000;
constexpr uint32_t kMem1 = 0x0B000000, kMem1Size = 0x02000000;
constexpr uint32_t kFgBucket = 0x0D000000, kFgBucketSize = 0x02800000;
constexpr uint32_t kMem2 = 0x10000000;
constexpr uint32_t kMem2LoSize = 0x00700000;  // layout B: MEM2 at 0x10000000 (v208's RPX data ends at 0x105E0000)
constexpr uint32_t kOverlaySize = 0x1C000000;   // the overlay arena's 448 MB, on every layout
// MEM2 from kMem2: the Wii U's 1 GB in layout A (BOTW360_MEM2_MB to try less), kMem2LoSize in layout B.
uint32_t mem2_size();
bool layout_b();
uint32_t overlay_base();
inline uint32_t overlay_size() { return kOverlaySize; }
// Layout B: MEM2's default heap, in its own range (what OSGetMemBound(MEM2) reports there). Layout A has it in MEM2,
// after the RPX's data (os::mem2_bound_start).
uint32_t heap_base();
uint32_t heap_size();

void init();
// Make [addr, addr+bytes) usable by a host OS or C library call (file reads into guest memory).
// The console's kernel can't fault a page in for itself, so this touches each page first there.
bool commit(uint32_t addr, size_t bytes, bool write);
// Resident bytes per guest region (runtime area, MEM1, bucket, MEM2, overlay arena), one log line; test host only.
void log_regions(const char* when);
// Guest bytes ever touched (committed), for [mem] lines.
uint64_t committed_bytes();
// Runtime-owned guest allocations (OS structures, thread stacks, strings handed to the game).
uint32_t sys_alloc(uint32_t size, uint32_t align = 16);
void sys_free(uint32_t addr);
uint32_t sys_strdup(const char* s);

inline uint8_t* host(uint32_t a) { return PPC_HP(PPC_MEMBASE, a); }
inline uint32_t guest(const void* p) { return (uint32_t)((uintptr_t)p - (uintptr_t)PPC_MEMBASE); }

inline uint8_t r8(uint32_t a) { return ld8_(PPC_MEMBASE, a); }
inline uint16_t r16(uint32_t a) { return ld16_(PPC_MEMBASE, a); }
inline uint32_t r32(uint32_t a) { return ld32_(PPC_MEMBASE, a); }
inline uint64_t r64(uint32_t a) { return ld64_(PPC_MEMBASE, a); }
inline void w8(uint32_t a, uint8_t v) { st8_(PPC_MEMBASE, a, v); }
inline void w16(uint32_t a, uint16_t v) { st16_(PPC_MEMBASE, a, v); }
inline void w32(uint32_t a, uint32_t v) { st32_(PPC_MEMBASE, a, v); }
inline void w64(uint32_t a, uint64_t v) { st64_(PPC_MEMBASE, a, v); }
inline float rf32(uint32_t a) { uint32_t v = r32(a); float f; memcpy(&f, &v, 4); return f; }
inline void wf32(uint32_t a, float f) { uint32_t v; memcpy(&v, &f, 4); w32(a, v); }
inline const char* str(uint32_t a) { return a ? (const char*)host(a) : nullptr; }
// True when [addr, addr+bytes) lies in a guest range botw360 maps.
bool readable(uint32_t addr, uint32_t bytes);
}  // namespace mem
