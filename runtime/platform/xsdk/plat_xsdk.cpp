// botw360 platform layer for the Xbox 360 (xSDK, Xenon in 32-bit mode). platform.h has the contracts.
//
// Guest memory is identity-mapped (ppc.h PPC_GUEST_OFFSET 0): the window 0x08000000 .. 0x10000000 + MEM2 is reserved
// first thing (xsdk_title_preheap, before xsdk's heap takes address space) and committed where it is first touched:
// the fault handler commits 64 KB and the access runs again. That is forever360's design (its rehost_xsdk.c, proved on
// hardware: hw10-hw53), cut down to what botw360's runtime needs. Kernel calls on guest buffers touch the pages first
// (mem_touch, xsdk_file_buffer_hook): the kernel's own access to a reserved page fails the call instead of faulting.
#include "../../src/platform.h"

#include <stdio.h>
#include <string.h>

#include "../../src/mem.h"

#include <pthread.h>

#include <atomic>

extern "C" {
#include "xsdk/audio.h"
#include "xsdk/gpu.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"
#include "xsdk/present.h"
#include "xsdk/text.h"
#include "xsdk/thread.h"
}

// xsdk's heap (newlib sbrk, the runtime's own allocations) from 0x00810000 up to this, below the guest window
// (tools/xsdk/patches/0002-heap-reserve-limit.patch), in 64 KB pages where it can (0009-heap-large-pages).
extern "C" const uint32_t xsdk_heap_reserve_limit = 0x07700000u;  // ends 0x07F10000
extern "C" const uint32_t xsdk_heap_large_pages = 1;

namespace {
constexpr uint32_t kLow = mem::kWindow;  // runtime area, locked cache, MEM1, foreground bucket
constexpr uint32_t kLowSize = mem::kMem2 - mem::kWindow;
// MEM2 and the overlay arena after it, as large as the title's 4 KB-page address space allows (it ends at 0x2FFF0000):
// pages come as the game touches them, so what counts is the memory touched, not this.
constexpr uint32_t kMem2Max = 0x1FF00000u;
constexpr uint32_t kChunk = 0x10000u;

int s_large_test = -1;  // 64 KB pages: -1 not run, 0 failed, 1 passed
bool s_large[2];
NTSTATUS s_status[2];
volatile uint32_t s_demand_commits, s_commit_failures, s_in_fault;

bool in_window(uint32_t a) { return a >= kLow && a < mem::kMem2 + kMem2Max; }

void large_selftest() {
    void* b = nullptr;
    uint32_t sz = 0x20000u;
    s_large_test = 0;
    if (!NT_SUCCESS(NtAllocateVirtualMemory(&b, &sz, MEM_RESERVE | MEM_LARGE_PAGES, PAGE_READWRITE, 0)) || !b) return;
    void* c = b;
    uint32_t cs = kChunk;
    if (NT_SUCCESS(NtAllocateVirtualMemory(&c, &cs, MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE, 0))) {
        volatile uint32_t* const w = (volatile uint32_t*)b;
        w[0] = 0xB0770360u;
        w[0x3FFF] = 0x12345678u;
        s_large_test = w[0] == 0xB0770360u && w[0x3FFF] == 0x12345678u;
    }
    void* f = b;
    uint32_t fs = 0;
    (void)NtFreeVirtualMemory(&f, &fs, MEM_RELEASE, 0);
}

bool large_at(uint32_t a) { return a < mem::kMem2 ? s_large[0] : s_large[1]; }

bool commit_chunk(uint32_t a) {
    void* base = (void*)(uintptr_t)(a & ~(kChunk - 1));
    uint32_t size = kChunk;
    const bool ok = NT_SUCCESS(
        NtAllocateVirtualMemory(&base, &size, MEM_COMMIT | (large_at(a) ? MEM_LARGE_PAGES : 0u), PAGE_READWRITE, 0));
    if (ok)
        __atomic_fetch_add(&s_demand_commits, 1, __ATOMIC_RELAXED);
    else
        __atomic_fetch_add(&s_commit_failures, 1, __ATOMIC_RELAXED);
    return ok;
}

int page_committed(uint32_t a) {
    MEMORY_BASIC_INFORMATION mbi;
    memset(&mbi, 0, sizeof mbi);
    if (!NT_SUCCESS(NtQueryVirtualMemory(a & ~0xFFFu, &mbi, 0))) return -1;
    return mbi.state == MEM_COMMIT;
}

// ---- CPU faults (forever360 rehost_xsdk.c; docs/ARCHITECTURE.md) -----------------------------------------------
// RtlSetVectoredExceptionHandler (xboxkrnl 0x36D), given the handler as both arguments, has the kernel call it on the
// faulting thread with r3 pointing to { record, context }: the record is an EXCEPTION_RECORD (code, flags, nested,
// address, parameter count, parameters); the context holds IAR at 0x08, LR at 0x0C and r0-r31 as doublewords from 0x18.
enum { kOrdinalSetHandler = 0x36D, kContinueSearch = 0, kContinueExecution = -1, kFaultLoop = 4096 };
typedef uint32_t (*SetHandlerFn)(uint32_t first, uint32_t handler);
volatile uint32_t s_loop_iar, s_loop_addr, s_loop_n;

uint32_t rd32(uint32_t a) { return *(volatile const uint32_t*)(uintptr_t)a; }
uint32_t gpr(uint32_t ctx, unsigned r) { return rd32(ctx + 0x18 + 8 * r + 4); }

bool is_fault_code(uint32_t code) {
    switch (code) {
    case 0xC0000005u: case 0xC000001Du: case 0xC0000096u: case 0x80000002u: case 0x80000001u:
    case 0xC0000094u: case 0xC0000095u: case 0xC00000FDu: case 0xC0000025u: case 0xC0000026u:
        return true;
    default:
        return code >= 0xC000008Cu && code <= 0xC0000093u;
    }
}
// The kernel's and XAM's code (0x80000000-0x81FFFFFF) raise exceptions their own handlers take.
bool in_title_code(uint32_t iar) { return iar < 0x80000000u || iar >= 0x82000000u; }

// 1: a chunk was committed (or the page was already there: another thread got it first, or an access straddled into
// the next page, which is committed too); 0: not ours, or out of memory.
int demand_commit(uint32_t a) {
    if (!in_window(a)) return 0;
    if (page_committed(a) == 1) {
        const uint32_t next = (a | 0xFFFu) + 1u;
        if ((a & 0xFFFu) >= 0xF80u && in_window(next) && page_committed(next) == 0) return commit_chunk(next);
        return 1;
    }
    return commit_chunk(a);
}

int32_t fault_handler(uint32_t first, uint32_t, uint32_t, uint32_t) {
    const uint32_t rec = rd32(first), ctx = rd32(first + 4);
    const uint32_t code = rd32(rec), nparams = rd32(rec + 16);
    const uint32_t p0 = nparams > 0 ? rd32(rec + 20) : 0, p1 = nparams > 1 ? rd32(rec + 24) : 0;
    const uint32_t iar = rd32(ctx + 0x08), lr = rd32(ctx + 0x0C);
    if (code == 0xC0000005u && nparams > 1 && !s_in_fault && demand_commit(p1)) {
        if (iar != s_loop_iar || p1 != s_loop_addr) {
            s_loop_iar = iar;
            s_loop_addr = p1;
            s_loop_n = 0;
            return kContinueExecution;
        }
        if (++s_loop_n < kFaultLoop) return kContinueExecution;
        // the same access faulting over and over with every commit succeeding: reported below, the title ends
    }
    if (!is_fault_code(code) || !in_title_code(iar)) return kContinueSearch;
    if (__atomic_exchange_n(&s_in_fault, 1, __ATOMIC_ACQUIRE)) return kContinueSearch;
    xsdk_log_write("[fault] code %08X at %08X lr %08X on hardware thread %u; %s %08X (%u demand commits, %u failed)",
                   (unsigned)code, (unsigned)iar, (unsigned)lr, (unsigned)xsdk_thread_hardware_thread(),
                   code == 0xC0000005u ? (p0 ? "write to" : "read of") : "parameter", (unsigned)(nparams > 1 ? p1 : p0),
                   (unsigned)s_demand_commits, (unsigned)s_commit_failures);
    xsdk_log_write("[fault] r1 %08X r3 %08X r4 %08X r5 %08X r30 %08X r31 %08X", (unsigned)gpr(ctx, 1),
                   (unsigned)gpr(ctx, 3), (unsigned)gpr(ctx, 4), (unsigned)gpr(ctx, 5), (unsigned)gpr(ctx, 30),
                   (unsigned)gpr(ctx, 31));
    // the host back chain: xsdk's 32-bit frames keep it at 0 and the return address at 4
    uint32_t frame = gpr(ctx, 1);
    for (unsigned i = 0; i < 16 && frame >= 0x00070000u && frame < 0x7FFF0000u && !(frame & 3); i++) {
        const uint32_t next = rd32(frame);
        if (next <= frame || next - frame > 0x40000u) break;
        xsdk_log_write("[fault] frame %u %08X: return %08X", i, (unsigned)next, (unsigned)rd32(next + 4));
        frame = next;
    }
    xsdk_log_write("[fault] ending the title");
    xsdk_log_flush();
    XamLoaderTerminateTitle();
    return kContinueSearch;
}
}  // namespace

// Before xsdk's heap exists (tools/xsdk/patches/0001-title-preheap-hook.patch): the guest window, reserved.
extern "C" void xsdk_title_preheap(void);
extern "C" void xsdk_title_preheap(void) {
    large_selftest();
    const struct { uint32_t addr, size; } r[2] = {{kLow, kLowSize}, {mem::kMem2, kMem2Max}};
    for (int i = 0; i < 2; i++) {
        void* base = (void*)(uintptr_t)r[i].addr;
        uint32_t size = r[i].size;
        s_large[i] = false;
        if (s_large_test == 1) {
            s_status[i] = NtAllocateVirtualMemory(&base, &size, MEM_RESERVE | MEM_LARGE_PAGES, PAGE_READWRITE, 0);
            s_large[i] = NT_SUCCESS(s_status[i]);
            base = (void*)(uintptr_t)r[i].addr;
            size = r[i].size;
        }
        if (!s_large[i]) s_status[i] = NtAllocateVirtualMemory(&base, &size, MEM_RESERVE, PAGE_READWRITE, 0);
    }
}

// xsdk patch 0006: a file read's or write's buffer just before the kernel takes it. A guest page the game never
// touched is still only reserved, and the kernel's access to it would fail the call: a read of a byte a page commits
// each first.
extern "C" void xsdk_file_buffer_hook(const void* buffer, size_t length_bytes);
extern "C" void xsdk_file_buffer_hook(const void* buffer, size_t length_bytes) {
    const uint32_t a = (uint32_t)(uintptr_t)buffer;
    if (length_bytes && in_window(a)) plat::mem_touch(a, length_bytes, false);
}

namespace plat {
// The game's MEM2 is the reserved range less the overlay arena at its top (mem.h kOverlay).
static_assert(mem::kOverlay == mem::kMem2 + kMem2Max - mem::kOverlaySize, "the overlay arena ends the MEM2 reservation");
uint32_t mem2_size() { return kMem2Max - mem::kOverlaySize; }

void mem_init() {
    xsdk_log_write("[mem] 64 KB pages: self-test %s; window %08X +%X %s (0x%08X), MEM2 %08X +%X %s (0x%08X)",
                   s_large_test == 1 ? "passed" : "FAILED", (unsigned)kLow, (unsigned)kLowSize,
                   s_large[0] ? "large" : "4 KB", (unsigned)s_status[0], (unsigned)mem::kMem2, (unsigned)kMem2Max,
                   s_large[1] ? "large" : "4 KB", (unsigned)s_status[1]);
}

bool mem_touch(uint32_t addr, size_t bytes, bool) {
    // a read faults a reserved page in (fault_handler); writing the byte back could undo another thread's store
    for (uint32_t a = addr & ~0xFFFu; a < addr + bytes; a += 0x1000u) (void)*(volatile const uint8_t*)(uintptr_t)a;
    return true;
}

uint64_t mem_committed() { return (uint64_t)s_demand_commits * kChunk; }

uint64_t host_free_bytes() {
    MM_QUERY_STATISTICS_RESULT st;
    memset(&st, 0, sizeof st);
    st.size = sizeof st;
    if (!NT_SUCCESS(MmQueryStatistics(&st))) return 0;
    return (uint64_t)st.title.available_pages << 12;
}

void install_fault_handler() {
    HANDLE kernel = 0;
    void* set = nullptr;
    const uint32_t err = XexGetModuleHandle("xboxkrnl.exe", &kernel);
    if (err != 0 || XexGetProcedureAddress(kernel, kOrdinalSetHandler, &set) < 0 || !set) {
        xsdk_log_write("[fault] no RtlSetVectoredExceptionHandler (0x%08X): guest memory can't come on first touch",
                       (unsigned)err);
        return;
    }
    const uint32_t h = (uint32_t)(uintptr_t)fault_handler;
    const uint32_t r = ((SetHandlerFn)set)(h, h);
    // the window's first chunk, faulted in: the handler works or the title stops here with a reason
    volatile uint32_t* probe = (volatile uint32_t*)(uintptr_t)(mem::kSysEnd - kChunk);
    const uint32_t before = s_demand_commits;
    probe[0] = 0xB0770360u;
    xsdk_log_write("[fault] handler set (0x%08X); first-touch self-test %s", (unsigned)r,
                   probe[0] == 0xB0770360u && s_demand_commits == before + 1 ? "passed" : "FAILED");
}

void log_line(const char* line);  // below, with the status screen
void log_flush() { xsdk_log_flush(); }

// Beside the XEX: the converted game in data\ (360convert.cmd), saves and logs in user\.
const char* default_game_root() { return "game:/data"; }
const char* default_user_root() { return "game:/user"; }

void set_hardware_thread(int hw) {
    if (hw >= 0 && hw < XSDK_HARDWARE_THREADS) (void)xsdk_thread_move((uint32_t)hw);
}

void sleep_us(uint64_t us) {
    if (us >= 1000) {
        (void)xsdk_thread_sleep((uint32_t)((us + 999) / 1000));
        return;
    }
    (void)xsdk_thread_sleep(0);
}

// ---- sound: AX's 48 kHz stereo s16 mix -> a ring -> a feeder thread -> xsdk_audio's 256-sample float frames ------
namespace {
constexpr uint32_t kRingFrames = 48000 / 4;  // 250 ms of stereo frames
int16_t g_ring[kRingFrames * 2];
std::atomic<uint32_t> g_ring_w{0}, g_ring_r{0};  // frame counters (wrap), single writer and single reader
bool g_audio_up = false;

void* audio_feeder(void*) {
    plat::set_hardware_thread(5);
    for (;;) {
        float* f = nullptr;
        const NTSTATUS st = xsdk_audio_next_frame(1000, &f);
        if (st == STATUS_INVALID_HANDLE) return nullptr;
        if (!NT_SUCCESS(st) || !f) continue;
        const uint32_t r = g_ring_r.load(std::memory_order_relaxed);
        const uint32_t avail = g_ring_w.load(std::memory_order_acquire) - r;
        const uint32_t n = avail < XSDK_AUDIO_FRAME_SAMPLES ? avail : XSDK_AUDIO_FRAME_SAMPLES;
        memset(f, 0, sizeof(float) * XSDK_AUDIO_FRAME_FLOATS);
        float* left = f + XSDK_AUDIO_FRONT_LEFT * XSDK_AUDIO_FRAME_SAMPLES;
        float* right = f + XSDK_AUDIO_FRONT_RIGHT * XSDK_AUDIO_FRAME_SAMPLES;
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t k = (r + i) % kRingFrames;
            left[i] = g_ring[2 * k] * (1.0f / 32768.0f);
            right[i] = g_ring[2 * k + 1] * (1.0f / 32768.0f);
        }
        g_ring_r.store(r + n, std::memory_order_release);
        xsdk_audio_queue_frame();
    }
}
}  // namespace

bool audio_open() {
    if (!NT_SUCCESS(xsdk_audio_open(0))) return false;
    pthread_t th;
    if (pthread_create(&th, nullptr, audio_feeder, nullptr) != 0) return false;
    pthread_detach(th);
    g_audio_up = true;
    return true;
}

void audio_push(const int16_t* stereo, int frames) {
    uint32_t w = g_ring_w.load(std::memory_order_relaxed);
    const uint32_t r = g_ring_r.load(std::memory_order_acquire);
    for (int i = 0; i < frames && w - r < kRingFrames; i++, w++) {
        const uint32_t k = w % kRingFrames;
        g_ring[2 * k] = stereo[2 * i];
        g_ring[2 * k + 1] = stereo[2 * i + 1];
    }
    g_ring_w.store(w, std::memory_order_release);
}

int audio_queued_frames() {
    return g_audio_up ? (int)(g_ring_w.load(std::memory_order_acquire) - g_ring_r.load(std::memory_order_acquire))
                      : 0;
}
}  // namespace plat

// ---- the status screen ----------------------------------------------------------------------------------------------
// Until the game draws (the renderer is still to come), the title shows its log's last lines at 720p, about 20 frames
// a second: the console needs frames presented for the Guide to open, and the screen says how far boot got without the
// USB stick. The same thread pumps the log's ring to the drive (xsdk patch 0008).
namespace {
constexpr int kTailLines = 30, kTailChars = 124;
char s_tail[kTailLines][kTailChars];
volatile uint32_t s_tail_next;

uint32_t status_thread(void*) {
    xsdk_log_write("[status] log %s", xsdk_log_path() ? xsdk_log_path() : "(none)");
    NTSTATUS st = xsdk_gpu_open();
    uint32_t w = 0, h = 0;
    if (NT_SUCCESS(st)) st = xsdk_present_open(XSDK_DISPLAY_720P, 2, 1, &w, &h);
    if (NT_SUCCESS(st)) st = xsdk_text_open();
    if (!NT_SUCCESS(st)) xsdk_log_write("[status] no status screen: 0x%08X", (unsigned)st);
    for (uint32_t frame = 0;; frame++) {
        xsdk_log_pump();
        if (!NT_SUCCESS(st)) {
            (void)xsdk_thread_sleep(50);
            continue;
        }
        uint32_t address;
        if (!NT_SUCCESS(xsdk_present_begin(&address, 5000))) continue;
        xsdk_gpu_set_target(w, h);
        xsdk_text_draw(40, 24, 2, 0xFFE8D9A8, "botw360");
        xsdk_text_draw(200, 34, 1, 0xFF9AA4B0, "boot probe - the renderer is still to come; the log is beside default.xex");
        const uint32_t next = s_tail_next;
        int y = 80;
        for (int i = 0; i < kTailLines - 2; i++) {
            const uint32_t k = next - (uint32_t)(kTailLines - 2) + (uint32_t)i;
            if ((int32_t)k < 0) continue;
            char line[kTailChars];
            memcpy(line, s_tail[k % kTailLines], kTailChars);
            line[kTailChars - 1] = 0;
            xsdk_text_draw(40, y, 1, strncmp(line, "FATAL", 5) == 0 || strstr(line, "[fault]") ? 0xFFFF8070u : 0xFFD0D0D0u,
                           line);
            y += 21;
        }
        xsdk_gpu_resolve(address, w, h, 0xFF101418);
        xsdk_present_end();
        (void)xsdk_thread_sleep(40);
    }
    return 0;
}
}  // namespace

namespace plat {
void log_line(const char* line) {
    xsdk_log_write("%s", line);
    const uint32_t k = __atomic_fetch_add(&s_tail_next, 1, __ATOMIC_RELAXED);
    strncpy(s_tail[k % kTailLines], line, kTailChars - 1);
    s_tail[k % kTailLines][kTailChars - 1] = 0;
}
}  // namespace plat

int botw360_main(int argc, char** argv);

int main(int argc, char** argv) {
    // log lines through a ring in memory, so a thread that logs never waits on the USB drive (xsdk-logging-costs)
    (void)xsdk_log_ring_start(1u << 20);
    HANDLE status = 0;
    if (NT_SUCCESS(xsdk_thread_create_on(&status, 256u << 10, status_thread, nullptr, 3))) NtClose(status);
    const int r = botw360_main(argc, argv);
    plat::log_line(r == 0 ? "botw360: the game returned; leave through the Guide"
                          : "botw360: stopped (see above); leave through the Guide");
    xsdk_log_flush();
    for (;;) (void)xsdk_thread_sleep(1000);
}
