#include "os.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>

#include "hle.h"
#include "latte/render/census.h"
#include "latte/render/renderer.h"
#include "platform.h"
#include "switches.h"
#include "latte/latte.h"
#include "gpu_pages.h"
#include "heapwatch.h"
#include "mem.h"
#include "thread.h"

std::atomic<uint64_t> g_game_frames{0};

namespace os {
namespace {
std::atomic<int> g_exit_code{-1};
}

void init() {
    init_heaps();
    init_time();
}

uint32_t build_argv(const char* rpx) {
    uint32_t argv = mem::sys_alloc(16, 4);
    mem::w32(argv, mem::sys_strdup(rpx));
    mem::w32(argv + 4, 0);
    return argv;
}

void request_exit(int code) {
    g_exit_code = code;
    LOG("exit: the game asked to exit (%d)", code);
    plat::log_flush();
    _Exit(code);
}

// The host main thread: a [beat] line every 5 s (frames, guest memory touched, host memory free),
// and the --seconds limit for test runs.
#if defined(BOTW360_COVERAGE)
// Function coverage (ppc.h PPC_FN_ENTER): <user>/cover.bin, one bit per word of guest text from 0x02000000.
static void dump_coverage() {
    std::string path = g_user_root + "/cover.bin";
    if (FILE* f = fopen(path.c_str(), "wb")) {
        fwrite(g_cover, 1, PPC_COVER_BYTES, f);
        fclose(f);
    }
    uint64_t n = 0;
    for (uint32_t i = 0; i < PPC_COVER_BYTES; i++) n += __builtin_popcount(g_cover[i]);
    LOG("[cover] %llu guest functions have run", (unsigned long long)n);
}
#endif

#if !defined(__XSDK__)
// BOTW360_WS=<seconds> (test host): the guest memory the game used in each window of that many seconds (pages with
// their referenced bit set, from /proc/self/smaps, cleared through /proc/self/clear_refs at each window's start):
// what a console that keeps only recently used pages resident would need.
static void working_set(int s) {
    static const int every = switches::get("BOTW360_WS") ? atoi(switches::get("BOTW360_WS")) : 0;
    if (every <= 0 || s % every) return;
    FILE* f = fopen("/proc/self/smaps", "r");
    if (!f) return;
    const uintptr_t lo = (uintptr_t)g_mem, hi = lo + (1ull << 32);
    char line[256];
    bool in = false;
    uint64_t window = 0, overlay = 0;
    uintptr_t a = 0;
    while (fgets(line, sizeof line, f)) {
        uintptr_t b, e;
        if (sscanf(line, "%lx-%lx ", &b, &e) == 2 && strchr(line, '-') < strchr(line, ' ')) {
            in = b >= lo && e <= hi + 0x10000;
            a = b;
            continue;
        }
        unsigned long kb;
        if (in && sscanf(line, "Referenced: %lu kB", &kb) == 1) {
            if (a - lo >= mem::overlay_base() && a - lo < (uint64_t)mem::overlay_base() + mem::kOverlaySize)
                overlay += kb;
            else
                window += kb;
        }
    }
    fclose(f);
    if (FILE* c = fopen("/proc/self/clear_refs", "w")) {
        fputs("1", c);
        fclose(c);
    }
    LOG("[ws] used in the last %d s: MEM2 and the rest %.1f MB, overlay %.1f MB, total %.1f MB", every, window / 1024.0,
        overlay / 1024.0, (window + overlay) / 1024.0);
}
#endif

void host_main_loop() {
    uint64_t last_frames = 0;
    for (int s = 1;; s++) {
        plat::sleep_us(1000000);
#if !defined(__XSDK__)
        working_set(s);
#endif
        if (s % 5 == 0) {
            uint64_t f = latte::frames();
            uint32_t gpu_used = 0, gpu_pool = 0, gpu_out = 0;
            char gpu[80] = "";
            if (plat::gpu_memory(&gpu_used, &gpu_pool, &gpu_out))
                snprintf(gpu, sizeof gpu, ", GPU pool %u of %u MB (+%u MB past it)", gpu_used, gpu_pool, gpu_out);
            LOG("[beat] %ds frames %llu (+%llu) draws skipped %llu, guest touched %llu MB, host free %llu MB%s", s,
                (unsigned long long)f, (unsigned long long)(f - last_frames),
                (unsigned long long)latte::skipped_draws(), (unsigned long long)(mem::committed_bytes() >> 20),
                (unsigned long long)(plat::host_free_bytes() >> 20), gpu);
            last_frames = f;
        }
        if (s % 30 == 0) mem::log_regions("periodic");
        // BOTW360_THREAD_DUMP=<seconds>: every guest thread's state that often (what a stalled boot waits on)
        static const int dump_every =
            switches::get("BOTW360_THREAD_DUMP") ? atoi(switches::get("BOTW360_THREAD_DUMP")) : 0;
        if (dump_every > 0 && s % dump_every == 0) threads::dump(false);
        if (s % 30 == 0) {
            latte::render::census_report();
            latte::render::renderer_report();
        }
#if defined(BOTW360_COVERAGE)
        if (s % 30 == 0) dump_coverage();
#endif
        if (g_run_seconds && s >= g_run_seconds) {
            LOG("time limit reached");
#if defined(BOTW360_COVERAGE)
            dump_coverage();
#endif
            latte::render::census_report();
            latte::render::renderer_report();
            threads::dump();
            threads::log_stack_use();
            mem::log_regions("at the end");
            heapwatch::report();
            if (const char* d = switches::get("BOTW360_DUMP_MEM")) gpu_pages::dump(d);
            plat::log_flush();
            _Exit(0);
        }
    }
}
}  // namespace os
