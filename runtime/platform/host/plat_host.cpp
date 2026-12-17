// Platform layer for the Linux test host (x86-64): the guest space is one MAP_NORESERVE mapping
// (mem.cpp), pages appear on first touch, logs go to stderr and runtime.log.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <mutex>
#include <string>

#include "../../src/log.h"
#include "../../src/platform.h"
#include "ppc.h"

namespace plat {
namespace {
std::mutex g_log_mu;
FILE* g_log_file = nullptr;
}  // namespace

uint32_t mem2_size() {
    const char* e = getenv("BOTW360_MEM2_MB");
    uint32_t mb = e ? (uint32_t)atoi(e) : 1024;
    if (mb < 64 || mb > 1024) mb = 1024;
    return mb << 20;
}

void mem_init() {}

bool mem_touch(uint32_t, size_t, bool) { return true; }

// Resident pages of the guest mapping, from /proc/self/smaps.
uint64_t mem_committed() {
    FILE* f = fopen("/proc/self/smaps", "r");
    if (!f) return 0;
    char line[512];
    uintptr_t base = (uintptr_t)g_mem;
    bool in = false;
    uint64_t rss = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long lo = 0, hi = 0;
        if (sscanf(line, "%lx-%lx ", &lo, &hi) == 2 && strchr(line, '-') && line[0] != ' ') {
            in = lo >= base && hi <= base + (1ull << 32) + 0x10000;
            continue;
        }
        unsigned long kb = 0;
        if (in && sscanf(line, "Rss: %lu kB", &kb) == 1) rss += (uint64_t)kb << 10;
    }
    fclose(f);
    return rss;
}

uint64_t host_free_bytes() { return 0; }

void install_fault_handler() {}

void log_line(const char* line) {
    std::lock_guard<std::mutex> l(g_log_mu);
    if (!g_log_file) {
        const char* p = getenv("BOTW360_LOG");
        g_log_file = fopen(p && *p ? p : "runtime.log", "w");
    }
    fputs(line, stderr);
    fputc('\n', stderr);
    if (g_log_file) {
        fputs(line, g_log_file);
        fputc('\n', g_log_file);
        fflush(g_log_file);
    }
}

void log_flush() {
    std::lock_guard<std::mutex> l(g_log_mu);
    if (g_log_file) fflush(g_log_file);
}

const char* default_game_root() {
    const char* g = getenv("BOTW360_GAME");
    return g && *g ? g : "game";
}
const char* default_user_root() {
    const char* u = getenv("BOTW360_USER");
    return u && *u ? u : "user";
}

void set_hardware_thread(int) {}

void sleep_us(uint64_t us) {
    struct timespec ts{(time_t)(us / 1000000), (long)(us % 1000000) * 1000};
    nanosleep(&ts, nullptr);
}

// The test host plays nothing: the AX mix runs paced by the clock.
bool audio_open() { return false; }
void audio_push(const int16_t*, int) {}
int audio_queued_frames() { return 0; }
}  // namespace plat
