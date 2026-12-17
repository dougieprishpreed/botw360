// The platform layer: what differs between the Linux test host and the Xbox 360 (xSDK).
// runtime/platform/host/plat_host.cpp and runtime/platform/xsdk/plat_xsdk.cpp implement it.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace plat {
// MEM2's size in bytes (mem.h): the host's BOTW360_MEM2_MB or 1 GB; the console's budget.
uint32_t mem2_size();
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
// Pin the calling host thread to a hardware thread (console: 0-5; host: ignored).
void set_hardware_thread(int hw);
// Pacing: sleep for us microseconds.
void sleep_us(uint64_t us);
// Sound out: 48 kHz interleaved stereo s16. audio_open false = no device (the mix still runs, paced by the clock).
bool audio_open();
void audio_push(const int16_t* stereo, int frames);
int audio_queued_frames();  // frames the device has not played yet
}  // namespace plat
