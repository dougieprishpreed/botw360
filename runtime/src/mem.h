// Guest address space (botw360). Fixed by the RPX: text at 0x02000020 (never read as data: the code is
// recompiled) and its data at 0x10000000, where MEM2 starts. Everything else the game finds through
// coreinit (OSGetMemBound, OSGetForegroundBucket, LCAlloc), so botw360 places it in one window with MEM2:
//   0x08000000 runtime area: data-import slots (tools/recomp/image.py), HLE thunks, runtime-owned memory
//   0x0A000000 locked cache (3 x 256 KB)
//   0x0B000000 MEM1 (32 MB)
//   0x0D000000 foreground bucket (40 MB)
//   0x10000000 MEM2: the RPX's data, then the game's heaps, mem2_size() bytes
//   the overlay arena: 0xA0000000 (448 MB) on the test host, 0x2BF00000 (64 MB) on the console: see kOverlay
// Host placement (docs/ARCHITECTURE.md, "Guest memory map"):
//   - Linux test host: one 4 GB mmap at g_mem; only the window is accessible; pages appear on first touch;
//   - Xbox 360: host = guest, so the window must end below 0x2FFF0000, where the title's 4 KB-page address space
//     ends (MEM2 at most 0x1FFF0000 bytes); below 0x08000000 stays free for xsdk's heap. Reserved at boot,
//     committed on first touch.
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
// The overlay arena: the game builds a heap there with its own constants (lis 0xA000 / 0x1C00 in f_030aa580), not
// with what OSEnableOverlayArena reports. The test host maps it where the game expects it (448 MB at 0xA0000000);
// the console can't (its 0xA0000000 is the kernel's), so the recompiler puts the macros in those two instructions and
// the console has 64 MB right after its MEM2 (ppc.h PPC_OVERLAY_*). The game touched 4.8 MB of it at boot.
constexpr uint32_t kOverlay = PPC_OVERLAY_BASE, kOverlaySize = PPC_OVERLAY_SIZE;
// MEM2's size: the Wii U's 1 GB on the test host (BOTW360_MEM2_MB to try others), less on the console,
// where it has to share the title's address space and 512 MB of memory (plat::mem2_size).
uint32_t mem2_size();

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
