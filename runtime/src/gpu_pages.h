// Guest memory that only the GPU reads: texture images and vertex/index data the game hands to the GPU with
// GX2Invalidate once it has written them. On the test host, BOTW360_GPU_PAGES=1 measures how much of the game's
// memory that is (the pages still holding what they held when invalidated) for the [mem] report.
#pragma once
#include <cstdint>

namespace gpu_pages {
void note(uint32_t flags, uint32_t addr, uint32_t size);  // GX2Invalidate's flags (GX2InvalidationFlag)
// a range bound for drawing: 1 vertex data, 2 texture, 4 index data
void mark(int kind, uint32_t addr, uint32_t size);
// a range a file was just read into, as it is on the drive (5): it could be read again instead of kept
void mark_file(uint32_t addr, uint32_t size);
void report();
// BOTW360_DUMP_MEM=<path> (test host): the guest's MEM2 and overlay arena to <path>.mem2 / <path>.ovl and what each
// 4 KB page was given to the GPU as to <path>.kind (one byte a page from address 0), for tools/mem/memcensus.py.
void dump(const char* path);
}  // namespace gpu_pages
