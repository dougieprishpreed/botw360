// The platform layer: what differs between the Linux test host and the Xbox 360 (xSDK).
// runtime/platform/host/plat_host.cpp and runtime/platform/xsdk/plat_xsdk.cpp implement it.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace plat {
// MEM2's size in bytes from 0x10000000 (mem.h): layout A, the host's BOTW360_MEM2_MB or 1 GB; layout B, kMem2LoSize.
uint32_t mem2_size();
// Layout B (mem.h): where MEM2's default heap is, size 0 in layout A. The console always uses B (its 64 KB-page space
// from 0x40000000, as much as it could reserve); the test host when BOTW360_LAYOUT=B (BOTW360_HEAP_MB, default 768).
void heap_region(uint32_t* base, uint32_t* size);
// Guest memory: reserve/map the guest ranges (mem.h). Called from mem::init.
void mem_init();
// Make guest [addr, addr+bytes) safe for a kernel or C library call (the console's kernel can't take a
// first-touch fault itself, so its pages are touched first there).
bool mem_touch(uint32_t addr, size_t bytes, bool write);
// Guest bytes committed so far (resident on the host), for [mem] lines; 0 when unknown.
uint64_t mem_committed();
// Host memory free to the title, for [mem] lines; 0 when unknown.
uint64_t host_free_bytes();
// CPU faults: demand commit and a report before the title ends.
void install_fault_handler();
// Log sink for one finished line (no newline); must be safe from any thread.
void log_line(const char* line);
void log_flush();
// The folder holding the converted game (code/, content/, meta/ or the console packs), and the
// writable folder for saves and logs.
const char* default_game_root();
const char* default_user_root();
// ---- guest memory paging (pager.cpp): 64 KB chunks of guest memory ----------------------------------------------
// The address must be 64 KB aligned and in a range mem.h maps. Each is one system call: never from a signal handler on
// the host other than the pager's own fault path, never with a lock the stopped threads could hold.
bool chunk_commit(uint32_t a);              // readable and writable, zero-filled (it was decommitted or never committed)
bool chunk_decommit(uint32_t a);            // its memory goes back to the system; the next access faults
bool chunk_protect(uint32_t a, int access); // 0 none (every access faults), 1 read, 2 read and write
// Readable and writable holding src's 64 KB, which no other thread sees before they are all there. (Committing and then
// copying would let a thread that reads the chunk meanwhile see zeros: a vtable slot of 0, a call to address 0.)
bool chunk_fill(uint32_t a, const void* src);
// Every thread that touches guest memory registers at its start; world_stop suspends all of them but the caller (no
// allocation, logging or other locks until world_start).
void thread_attach();
void world_stop();
void world_start();
// Stops that went on before every other hardware thread was seen to switch (the console; 0 elsewhere).
uint32_t world_stop_late();
// The pager's swap file: written and read at 64 KB slots, from the pager thread and from fault handling.
bool swap_open(const char* path);
bool swap_write(uint64_t offset, const void* src, uint32_t bytes);
bool swap_read(uint64_t offset, void* dst, uint32_t bytes);
// Pin the calling host thread to a hardware thread (console: 0-5; host: ignored).
void set_hardware_thread(int hw);
// Pacing: sleep for us microseconds.
void sleep_us(uint64_t us);
// Sound out: 48 kHz interleaved stereo s16. audio_open false = no device (the mix still runs, paced by the clock).
bool audio_open();
void audio_push(const int16_t* stereo, int frames);
int audio_queued_frames();  // frames the device has not played yet
// The first connected controller, mapped to the Wii U GamePad (input.h VPAD bits; sticks -1..1, +y up). False
// when there is none (or no controllers on this platform).
bool pad_read(uint32_t* buttons, float* lx, float* ly, float* rx, float* ry);
void pad_rumble(bool on);
// The console's status screen gives the GPU and the display up to the renderer (vulkan4xenon opens both itself), and
// takes them back if the renderer couldn't start. The test host has no status screen.
void display_release();
void display_reclaim();
// The console takes the renderer's GPU memory in one piece at the start, before the pager and the game spread over
// the rest (BOTW360_GPU_POOL_MB). gpu_memory: that pool's use, false where there is none.
void gpu_reserve();
bool gpu_memory(uint32_t* used_mb, uint32_t* pool_mb, uint32_t* out_mb);  // out: from the kernel, past the pool
}  // namespace plat
