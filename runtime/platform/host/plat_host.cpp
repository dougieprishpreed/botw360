// Platform layer for the Linux test host (x86-64): the guest space is one MAP_NORESERVE mapping
// (mem.cpp), pages appear on first touch, logs go to stderr and runtime.log.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <string>

#include "../../src/log.h"
#include "../../src/mem.h"
#include "../../src/platform.h"
#include "../../src/switches.h"
#include "ppc.h"

namespace plat {
namespace {
std::mutex g_log_mu;
FILE* g_log_file = nullptr;
}  // namespace

namespace {
bool layout_b() {
    const char* l = switches::get("BOTW360_LAYOUT");
    return l && (l[0] == 'B' || l[0] == 'b');
}
}  // namespace

uint32_t mem2_size() {
    if (layout_b()) return mem::kMem2LoSize;
    const char* e = getenv("BOTW360_MEM2_MB");
    uint32_t mb = e ? (uint32_t)atoi(e) : 1024;
    if (mb < 64 || mb > 1024) mb = 1024;
    return mb << 20;
}

// as on the console: from 0x40000000, ending at most at 0x70000000 (where its kernel puts thread stacks)
void heap_region(uint32_t* base, uint32_t* size) {
    *base = *size = 0;
    if (!layout_b()) return;
    const char* e = switches::get("BOTW360_HEAP_MB");
    uint32_t mb = e ? (uint32_t)atoi(e) : 768;
    if (mb < 64 || mb > 768) mb = 768;
    *base = 0x40000000u;
    *size = mb << 20;
    // BOTW360_HEAP_BASE (hex): the heap elsewhere, to test how the game treats its addresses
    if (const char* b = switches::get("BOTW360_HEAP_BASE")) *base = (uint32_t)strtoul(b, nullptr, 16);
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

// ---- paging (platform.h): the test host's guest space is one anonymous mapping (mem.cpp) -------------------------
bool chunk_commit(uint32_t a) { return mprotect(g_mem + a, 0x10000, PROT_READ | PROT_WRITE) == 0; }
bool chunk_decommit(uint32_t a) {
    // inaccessible first: if that fails the chunk keeps its bytes and the pager keeps it resident
    if (mprotect(g_mem + a, 0x10000, PROT_NONE) != 0) return false;
    madvise(g_mem + a, 0x10000, MADV_DONTNEED);
    return true;
}
bool chunk_protect(uint32_t a, int access) {
    return mprotect(g_mem + a, 0x10000, access == 2 ? PROT_READ | PROT_WRITE : access == 1 ? PROT_READ : PROT_NONE) == 0;
}
// Filled in a mapping of its own, then moved into place in one step (mremap replaces the old pages at once).
bool chunk_fill(uint32_t a, const void* src) {
    void* t = mmap(nullptr, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (t == MAP_FAILED) return false;
    memcpy(t, src, 0x10000);
    if (mremap(t, 0x10000, 0x10000, MREMAP_MAYMOVE | MREMAP_FIXED, g_mem + a) == MAP_FAILED) {
        munmap(t, 0x10000);
        return false;
    }
    return true;
}

// Stopping the world: SIGUSR1 parks each registered thread in its handler until world_start. A thread blocked in a
// system call takes the signal and goes back to the call after (SA_RESTART).
namespace {
constexpr int kMaxThreads = 1024;
pthread_t g_th[kMaxThreads];
std::atomic<bool> g_th_used[kMaxThreads];
std::atomic<int> g_th_lock{0};
pthread_key_t g_th_key;
std::atomic<int> g_stopped{0};
std::atomic<bool> g_stop{false};

void th_lock() {
    for (;;) {
        int z = 0;
        if (g_th_lock.compare_exchange_weak(z, 1, std::memory_order_acquire)) return;
        sched_yield();
    }
}
void th_unlock() { g_th_lock.store(0, std::memory_order_release); }

void on_stop(int) {
    const int e = errno;
    g_stopped.fetch_add(1);
    while (g_stop.load(std::memory_order_acquire)) sched_yield();
    g_stopped.fetch_sub(1);
    errno = e;
}

void th_detach(void* v) {
    const int i = (int)(intptr_t)v - 1;
    th_lock();
    if (i >= 0 && i < kMaxThreads) g_th_used[i].store(false);
    th_unlock();
}
}  // namespace

void thread_attach() {
    static bool once = [] {
        struct sigaction sa = {};
        sa.sa_handler = on_stop;
        sa.sa_flags = SA_RESTART;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGUSR1, &sa, nullptr);
        pthread_key_create(&g_th_key, th_detach);
        return true;
    }();
    (void)once;
    if (pthread_getspecific(g_th_key)) return;
    th_lock();
    for (int i = 0; i < kMaxThreads; i++)
        if (!g_th_used[i].load()) {
            g_th[i] = pthread_self();
            g_th_used[i].store(true);
            pthread_setspecific(g_th_key, (void*)(intptr_t)(i + 1));
            break;
        }
    th_unlock();
}

void world_stop() {
    th_lock();
    // BOTW360_PAGER_NOSTOP (test): no signals. The host's read-only protection already keeps writers out of a chunk
    // being copied; the console's doesn't (its READONLY doesn't fault writes), so it stops its threads.
    static const bool nostop = switches::on("BOTW360_PAGER_NOSTOP");
    if (nostop) return;
    g_stop.store(true, std::memory_order_release);
    const pthread_t self = pthread_self();
    int n = 0;
    for (int i = 0; i < kMaxThreads; i++)
        if (g_th_used[i].load() && !pthread_equal(g_th[i], self) && pthread_kill(g_th[i], SIGUSR1) == 0) n++;
    for (int spins = 0; g_stopped.load() < n && spins < 2000000; spins++) sched_yield();
}

uint32_t world_stop_late() { return 0; }

void world_start() {
    g_stop.store(false, std::memory_order_release);
    while (g_stopped.load() > 0) sched_yield();
    th_unlock();
}

namespace {
int g_swap_fd = -1;
}
bool swap_open(const char* path) {
    g_swap_fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    return g_swap_fd >= 0;
}
bool swap_write(uint64_t off, const void* src, uint32_t n) {
    return g_swap_fd >= 0 && pwrite(g_swap_fd, src, n, (off_t)off) == (ssize_t)n;
}
bool swap_read(uint64_t off, void* dst, uint32_t n) {
    return g_swap_fd >= 0 && pread(g_swap_fd, dst, n, (off_t)off) == (ssize_t)n;
}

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
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}  // the pager's world stop interrupts sleeps
}

// The test host plays nothing: the AX mix runs paced by the clock.
bool audio_open() { return false; }
void audio_push(const int16_t*, int) {}
int audio_queued_frames() { return 0; }
bool pad_read(uint32_t*, float*, float*, float*, float*) { return false; }
void pad_rumble(bool) {}
void display_release() {}
void display_reclaim() {}
void gpu_reserve() {}
bool gpu_memory(uint32_t*, uint32_t*, uint32_t*) { return false; }
}  // namespace plat
