// botw360 entry: map guest memory, load U-King.rpx, initialise Cafe OS state and run the game's
// entry point on its own host thread. The host main thread keeps the heartbeat ([beat] lines).
// Derived from BotW-Native's main.cpp (MIT, see THIRD_PARTY.md); the window, mods, launcher and
// benchmark paths are gone, the platform layer (platform.h) does the rest.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>

#include "gpu_pages.h"
#include "hle.h"
#include "loader.h"
#include "os.h"
#include "heapwatch.h"
#include "coreinit/packfs.h"
#include "pager.h"
#include "platform.h"
#include "region.h"
#include "switches.h"
#include "thread.h"

extern "C" int g_trace_hle;
std::string g_game_root;   // contains code/, content/, meta/
std::string g_user_root;   // saves, logs
bool g_headless = true;
bool g_mute = false;
int g_run_seconds = 0;     // --seconds N: exit after N seconds (tests)
float g_render_scale = 1;
int g_target_fps = 30;     // the game's own pacing
uint64_t g_trace_from = 0, g_trace_to = 0;

extern "C" PPC_NORETURN void rt_fatal_exit(void) {
    plat::log_flush();
    _Exit(3);
}

#if !defined(__XSDK__)
#include <errno.h>
#include <signal.h>
static void on_fault(int sig, siginfo_t* si, void*) {
    uintptr_t a = (uintptr_t)si->si_addr, base = (uintptr_t)g_mem;
    if (a >= base && a < base + (1ull << 32) + 0x10000) {
        const uint32_t g = (uint32_t)(a - base);
        const int e = errno;  // the pager's system calls must not change what the interrupted code sees
        if (pager::fault(g)) {  // a chunk the pager took out: it is back, the access runs again
            errno = e;
            return;
        }
        if (g >= loader::main_module().text_start && g < loader::main_module().text_end)
            LOG("FATAL: signal %d: guest read of its own code at %08x (not in guest memory: loader.cpp)", sig, g);
        else LOG("FATAL: signal %d: guest memory access at %08x", sig, g);
    }
    else
        LOG("FATAL: signal %d: host access at %p", sig, (void*)a);
    // BOTW360_DUMP_MEM: guest memory as it was at the fault (tools/mem/memcensus.py, the heap scans)
    if (const char* d = switches::get("BOTW360_DUMP_MEM")) gpu_pages::dump(d);
    heapwatch::report();
    threads::GuestThread* t = threads::current();
    rt_trap(t ? &t->ctx : nullptr, 0, "signal (ctx registers may be stale)");
}
#endif

int botw360_main(int argc, char** argv) {
    g_user_root = plat::default_user_root();
    g_game_root = plat::default_game_root();
    LOG("botw360 (%s)", PPC_HOST_BE ? "Xbox 360" : "test host");
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--game" && i + 1 < argc) g_game_root = argv[++i];
        else if (a == "--user" && i + 1 < argc) g_user_root = argv[++i];
        else if (a == "--trace") g_log_level = 1;
        else if (a == "--trace-hle") g_trace_hle = 1;
        else if (a == "--mute") g_mute = true;
        else if (a == "--seconds" && i + 1 < argc) g_run_seconds = atoi(argv[++i]);
    }
    LOG("game %s, user %s", g_game_root.c_str(), g_user_root.c_str());
    // the same through botw360.ini, for runs without a command line (the console, Xenia)
    if (const char* s = switches::get("BOTW360_SECONDS")) g_run_seconds = atoi(s);
    if (switches::on("BOTW360_TRACE_HLE")) g_trace_hle = 1;
#if !defined(__XSDK__)
    struct sigaction sa = {};
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
#endif
    plat::install_fault_handler();
    plat::gpu_reserve();
    packfs::init(g_game_root);
    region::init(g_game_root, "");
    mem::init();
    pager::init();
    pager::thread_attach();
    heapwatch::start();
    dispatch::init();
    if (!loader::load_main(g_game_root + "/code/U-King.rpx")) {
        LOG("cannot load %s/code/U-King.rpx", g_game_root.c_str());
        plat::log_flush();
        return 2;
    }
    os::init();
    uint32_t argv_g = os::build_argv("U-King.rpx");
    // what the console has left for guest memory, the GPU and the pager's ring once the runtime and the loader are in
    LOG("memory: %llu MB free after the loader", (unsigned long long)(plat::host_free_bytes() >> 20));
    threads::start_main(loader::main_module().entry, 1, argv_g, loader::main_module().stack_size);
    os::host_main_loop();  // returns when the game exits or the time limit is reached
    plat::log_flush();
    return 0;
}

#if !defined(__XSDK__)
int main(int argc, char** argv) { return botw360_main(argc, argv); }
#endif
