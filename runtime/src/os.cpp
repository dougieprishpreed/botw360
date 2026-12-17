#include "os.h"

#include <stdio.h>
#include <stdlib.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>

#include "hle.h"
#include "platform.h"
#include "latte/latte.h"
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

void host_main_loop() {
    uint64_t last_frames = 0;
    for (int s = 1;; s++) {
        plat::sleep_us(1000000);
        if (s % 5 == 0) {
            uint64_t f = latte::frames();
            LOG("[beat] %ds frames %llu (+%llu) draws skipped %llu, guest touched %llu MB, host free %llu MB", s,
                (unsigned long long)f, (unsigned long long)(f - last_frames),
                (unsigned long long)latte::skipped_draws(), (unsigned long long)(mem::committed_bytes() >> 20),
                (unsigned long long)(plat::host_free_bytes() >> 20));
            last_frames = f;
        }
        if (s % 30 == 0) mem::log_regions("periodic");
#if defined(BOTW360_COVERAGE)
        if (s % 30 == 0) dump_coverage();
#endif
        if (g_run_seconds && s >= g_run_seconds) {
            LOG("time limit reached");
#if defined(BOTW360_COVERAGE)
            dump_coverage();
#endif
            threads::dump();
            threads::log_stack_use();
            mem::log_regions("at the end");
            plat::log_flush();
            _Exit(0);
        }
    }
}
}  // namespace os
