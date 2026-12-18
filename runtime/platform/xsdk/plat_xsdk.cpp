// botw360 platform layer for the Xbox 360 (xSDK, Xenon in 32-bit mode). platform.h has the contracts.
//
// Guest memory is identity-mapped (ppc.h PPC_GUEST_OFFSET 0), in mem.h's layout B: the window 0x08000000 ..
// 0x10000000 + MEM2 and the overlay arena after it, in the title's 4 KB-page space, and MEM2's default heap in the
// 64 KB-page space from 0x40000000. They are reserved first thing (xsdk_title_preheap, before xsdk's heap takes
// address space) and committed where they are first touched:
// the fault handler commits 64 KB and the access runs again. That is forever360's design (its rehost_xsdk.c, proved on
// hardware: hw10-hw53), cut down to what botw360's runtime needs. Kernel calls on guest buffers touch the pages first
// (mem_touch, xsdk_file_buffer_hook): the kernel's own access to a reserved page fails the call instead of faulting.
#include "../../src/platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/input/input.h"
#include "../../src/io_counters.h"
#include "../../src/mem.h"
#include "../../src/pager.h"
#include "../../src/switches.h"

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
// (tools/xsdk/patches/0002-heap-reserve-limit.patch), in 4 KB pages: the 64 KB-page space (0009-heap-large-pages) is
// the game's heap's. A 64 KB-page reservation with no address starts at 0x40000000 (forever360's 48 MB heap took
// 0x40000000-0x43000000 on hardware and its next one came at 0x43000000).
extern "C" const uint32_t xsdk_heap_reserve_limit = 0x07700000u;  // ends 0x07F10000
extern "C" const uint32_t xsdk_heap_large_pages = 0;

namespace {
void tail_put(const char* line);  // the status screen's tail, with no lock (below)
constexpr uint32_t kLow = mem::kWindow;  // runtime area, locked cache, MEM1, foreground bucket
constexpr uint32_t kLowSize = mem::kMem2 - mem::kWindow;
// MEM2 (the RPX's data) and the overlay arena after it; the title's 4 KB-page address space ends at 0x2FFF0000.
constexpr uint32_t kMid = mem::kMem2, kMidSize = mem::kMem2LoSize + mem::kOverlaySize;
static_assert(kMid + kMidSize <= 0x2FFF0000u, "MEM2 and the overlay arena fit the title's 4 KB-page space");
// MEM2's default heap: from 0x40000000, as much as reserves of the 768 MB below the kernel's thread stacks
// (0x70000000); pages come as the game touches them, so what counts is the memory touched, not this.
constexpr uint32_t kHeap = 0x40000000u, kHeapMax = 0x30000000u, kHeapMin = 0x10000000u;
uint32_t s_heap_size;
constexpr uint32_t kChunk = 0x10000u;

int s_large_test = -1;  // 64 KB pages: -1 not run, 0 failed, 1 passed
bool s_large[3];
NTSTATUS s_status[3];
volatile uint32_t s_demand_commits, s_commit_failures, s_in_fault;

bool in_window(uint32_t a) { return (a >= kLow && a < kMid + kMidSize) || (a >= kHeap && a - kHeap < s_heap_size); }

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

bool large_at(uint32_t a) { return a < kMid ? s_large[0] : a < kHeap ? s_large[1] : s_large[2]; }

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
    if (code == 0xC0000005u && nparams > 1 && !s_in_fault && (pager::fault(p1) || demand_commit(p1))) {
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
    // integers only: a float in snprintf would allocate (newlib's dtoa), and this thread may hold the heap's lock
    char line[200];
    snprintf(line, sizeof line, "[fault] code %08X at %08X lr %08X on hardware thread %u; %s %08X (%u demand commits, %u failed)",
             (unsigned)code, (unsigned)iar, (unsigned)lr, (unsigned)xsdk_thread_hardware_thread(),
             code == 0xC0000005u ? (p0 ? "write to" : "read of") : "parameter", (unsigned)(nparams > 1 ? p1 : p0),
             (unsigned)s_demand_commits, (unsigned)s_commit_failures);
    xsdk_log_write("%s", line);
    tail_put(line);
    snprintf(line, sizeof line, "[fault] r1 %08X r3 %08X r4 %08X r5 %08X r30 %08X r31 %08X", (unsigned)gpr(ctx, 1),
             (unsigned)gpr(ctx, 3), (unsigned)gpr(ctx, 4), (unsigned)gpr(ctx, 5), (unsigned)gpr(ctx, 30),
             (unsigned)gpr(ctx, 31));
    xsdk_log_write("%s", line);
    tail_put(line);
    // the host back chain: xsdk's 32-bit frames keep it at 0 and the return address at 4
    uint32_t frame = gpr(ctx, 1);
    for (unsigned i = 0; i < 16 && frame >= 0x00070000u && frame < 0x7FFF0000u && !(frame & 3); i++) {
        const uint32_t next = rd32(frame);
        if (next <= frame || next - frame > 0x40000u) break;
        xsdk_log_write("[fault] frame %u %08X: return %08X", i, (unsigned)next, (unsigned)rd32(next + 4));
        frame = next;
    }
    xsdk_log_write("[fault] ending the title");
    tail_put("[fault] ending the title");
    // the log writer may be inside a slow write to the drive: wait for it a while, not for ever
    for (int i = 0; i < 100 && !xsdk_log_try_flush(); i++) (void)xsdk_thread_sleep(20);
    XamLoaderTerminateTitle();
    return kContinueSearch;
}
}  // namespace

// Before xsdk's heap exists (tools/xsdk/patches/0001-title-preheap-hook.patch): the guest window, reserved.
extern "C" void xsdk_title_preheap(void);
extern "C" void xsdk_title_preheap(void) {
    large_selftest();
    const struct { uint32_t addr, size; } r[2] = {{kLow, kLowSize}, {kMid, kMidSize}};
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
    // the heap: only 64 KB pages exist there
    for (uint32_t want = kHeapMax; want >= kHeapMin; want -= 0x01000000u) {
        void* base = (void*)(uintptr_t)kHeap;
        uint32_t size = want;
        s_status[2] = NtAllocateVirtualMemory(&base, &size, MEM_RESERVE | MEM_LARGE_PAGES, PAGE_READWRITE, 0);
        if (NT_SUCCESS(s_status[2]) && (uintptr_t)base == kHeap) {
            s_large[2] = true;
            s_heap_size = want;
            break;
        }
    }
}

// xsdk patch 0006: a file read's or write's buffer just before the kernel takes it. A guest page the game never
// touched is still only reserved, and the kernel's access to it would fail the call: a read of a byte a page commits
// each first.
extern "C" void xsdk_file_buffer_hook(const void* buffer, size_t length_bytes);
extern "C" void xsdk_file_buffer_hook(const void* buffer, size_t length_bytes) {
    const uint32_t a = (uint32_t)(uintptr_t)buffer;
    if (!length_bytes || !in_window(a)) return;
    pager::kernel_access(a, length_bytes);  // in, and kept while the call runs
    plat::mem_touch(a, length_bytes, false);
}

namespace plat {
uint32_t mem2_size() { return mem::kMem2LoSize; }

void heap_region(uint32_t* base, uint32_t* size) {
    *base = s_heap_size ? kHeap : 0;
    *size = s_heap_size;
}

void mem_init() {
    xsdk_log_write("[mem] 64 KB pages: self-test %s; window %08X +%X %s (0x%08X), MEM2 and overlay arena %08X +%X %s "
                   "(0x%08X), MEM2's heap %08X +%u MB %s (0x%08X)",
                   s_large_test == 1 ? "passed" : "FAILED", (unsigned)kLow, (unsigned)kLowSize,
                   s_large[0] ? "large" : "4 KB", (unsigned)s_status[0], (unsigned)kMid, (unsigned)kMidSize,
                   s_large[1] ? "large" : "4 KB", (unsigned)s_status[1], (unsigned)kHeap, (unsigned)(s_heap_size >> 20),
                   s_heap_size ? "reserved" : "NOT RESERVED", (unsigned)s_status[2]);
}

bool mem_touch(uint32_t addr, size_t bytes, bool) {
    // a read faults a reserved page in (fault_handler); writing the byte back could undo another thread's store
    for (uint32_t a = addr & ~0xFFFu; a < addr + bytes; a += 0x1000u) (void)*(volatile const uint8_t*)(uintptr_t)a;
    return true;
}

uint64_t mem_committed() { return (uint64_t)s_demand_commits * kChunk; }

// ---- paging (platform.h, pager.cpp) -------------------------------------------------------------------------------
bool chunk_commit(uint32_t a) { return commit_chunk(a); }
bool chunk_decommit(uint32_t a) {
    void* base = (void*)(uintptr_t)a;
    uint32_t size = kChunk;
    return NT_SUCCESS(NtFreeVirtualMemory(&base, &size, MEM_DECOMMIT, 0));
}
bool chunk_protect(uint32_t a, int access) {
    void* base = (void*)(uintptr_t)a;
    uint32_t size = kChunk, old = 0;
    const uint32_t p = access == 2 ? PAGE_READWRITE : access == 1 ? PAGE_READONLY : PAGE_NOACCESS;
    return NT_SUCCESS(NtProtectVirtualMemory(&base, &size, p, &old, 0));
}
// One view of memory: the chunk is committed and filled with every other thread stopped (world_stop, below). Nothing
// in the stop logs or takes an xsdk lock: a stopped thread may hold one.
bool chunk_fill(uint32_t a, const void* src) {
    world_stop();
    const bool ok = commit_chunk(a);
    if (ok) memcpy((void*)(uintptr_t)a, src, kChunk);
    world_start();
    return ok;
}

// Stopping the world: NtSuspendThread (xboxkrnl 0xFC) and NtResumeThread (0xF5) on every registered thread. A
// suspension is an APC: it takes hold as the thread next enters the kernel, takes an interrupt or is switched in, and a
// thread inside a kernel call finishes it first (so no stopped thread holds a kernel lock the pager's calls need).
// To know it took hold, a spinner thread at the top priority on each other hardware thread runs once after the
// suspensions are queued: it switches out whatever ran there, and that thread meets its suspension before it runs
// title code again. The pager still compares what it copied before it decommits (pager.cpp evict).
namespace {
HANDLE s_spin_ev[XSDK_HARDWARE_THREADS];
volatile uint32_t s_spin_seen;
bool s_spin_up = false;
uint32_t s_spin_late = 0;  // stops that went on without every spinner (a thread above them held its hardware thread)

uint32_t spinner(void* v) {
    const uint32_t hw = (uint32_t)(uintptr_t)v;
    for (;;)
        if (NT_SUCCESS(NtWaitForSingleObjectEx(s_spin_ev[hw], USER_MODE, 0, nullptr)))
            __atomic_fetch_add(&s_spin_seen, 1u, __ATOMIC_RELEASE);
    return 0;
}

uint32_t stop_watch(void*);

void spinners_start() {
    for (uint32_t hw = 0; hw < XSDK_HARDWARE_THREADS; hw++)
        if (!NT_SUCCESS(NtCreateEvent(&s_spin_ev[hw], nullptr, SYNCHRONIZATION_EVENT, 0))) return;
    for (uint32_t hw = 0; hw < XSDK_HARDWARE_THREADS; hw++) {
        HANDLE h = 0;
        if (!NT_SUCCESS(xsdk_thread_create_on(&h, 16 * 1024, spinner, (void*)(uintptr_t)hw, hw))) return;
        (void)xsdk_thread_set_priority(h, XSDK_PRIORITY_MAX, nullptr);
    }
    s_spin_up = true;
    HANDLE w = 0;
    if (NT_SUCCESS(xsdk_thread_create_on(&w, 16 * 1024, stop_watch, nullptr, 5))) {
        (void)xsdk_thread_set_priority(w, XSDK_PRIORITY_MAX, nullptr);
        NtClose(w);
    }
}

// Every other hardware thread has switched to its spinner once.
void spinners_sweep() {
    if (!s_spin_up) return;
    const uint32_t me = xsdk_thread_hardware_thread();
    uint32_t want = 0;
    __atomic_store_n(&s_spin_seen, 0u, __ATOMIC_RELEASE);
    for (uint32_t hw = 0; hw < XSDK_HARDWARE_THREADS; hw++)
        if (hw != me) {
            (void)NtSetEvent(s_spin_ev[hw], nullptr);
            want++;
        }
    // a spinner a few microseconds away; one held off by a thread above it, up to that thread's next wait
    for (uint32_t i = 0; __atomic_load_n(&s_spin_seen, __ATOMIC_ACQUIRE) < want; i++) {
        if (i >= 20000) {  // ~20 ms: go on as the plain suspension would
            s_spin_late++;
            return;
        }
        if (i >= 64) (void)xsdk_thread_sleep(0);
    }
}

typedef NTSTATUS (*SuspendFn)(HANDLE thread, uint32_t* previous_count);
SuspendFn s_suspend, s_resume;
constexpr int kMaxThreads = 512;
HANDLE s_th[kMaxThreads];
pthread_t s_pt[kMaxThreads];
volatile uint32_t s_th_used[kMaxThreads];
volatile uint32_t s_th_lock;
pthread_key_t s_th_key;
bool s_resumed[kMaxThreads];
// the status screen's view of the stops: when the one under way began (0: none), how many, the longest (ms), how many
// the watch ended (stop_watch)
volatile uint32_t s_stop_since, s_stops, s_stop_max, s_stop_breaks;

void th_lock() {
    while (__atomic_exchange_n(&s_th_lock, 1u, __ATOMIC_ACQUIRE)) (void)xsdk_thread_sleep(0);
}
void th_unlock() { __atomic_store_n(&s_th_lock, 0u, __ATOMIC_RELEASE); }
void th_detach(void* v) {
    const int i = (int)(intptr_t)v - 1;
    th_lock();
    if (i >= 0 && i < kMaxThreads) s_th_used[i] = 0;
    th_unlock();
}
}  // namespace

void thread_attach() {
    static bool once = [] {
        HANDLE kernel = 0;
        void* f = nullptr;
        if (XexGetModuleHandle("xboxkrnl.exe", &kernel) == 0) {
            if (XexGetProcedureAddress(kernel, 0xFC, &f) >= 0) s_suspend = (SuspendFn)f;
            if (XexGetProcedureAddress(kernel, 0xF5, &f) >= 0) s_resume = (SuspendFn)f;
        }
        pthread_key_create(&s_th_key, th_detach);
        spinners_start();
        xsdk_log_write("[pager] NtSuspendThread %s, NtResumeThread %s, spinners %s", s_suspend ? "found" : "MISSING",
                       s_resume ? "found" : "MISSING", s_spin_up ? "up" : "NOT STARTED");
        return true;
    }();
    (void)once;
    if (pthread_getspecific(s_th_key)) return;
    th_lock();
    for (int i = 0; i < kMaxThreads; i++)
        if (!s_th_used[i]) {
            s_pt[i] = pthread_self();
            s_th[i] = xsdk_pthread_handle(s_pt[i]);
            s_th_used[i] = 1;
            pthread_setspecific(s_th_key, (void*)(intptr_t)(i + 1));
            break;
        }
    th_unlock();
}

void world_stop() {
    th_lock();
    s_stop_since = io_counters::now_ms() | 1u;
    // BOTW360_PAGER_NOSTOP=1 (test, Xenia only): no suspensions. Xenia suspends a thread at once, inside its own kernel
    // calls too, so a stop there can hang on a lock a stopped thread holds; the console's suspension is an APC that
    // waits for the kernel call to end. Xenia's read-only pages do fault writes, which keeps a chunk being copied
    // right; the console's don't, so it needs the stop.
    static const bool nostop = switches::on("BOTW360_PAGER_NOSTOP");
    if (nostop) return;
    const pthread_t self = pthread_self();
    for (int i = 0; i < kMaxThreads; i++) {
        uint32_t prev = 0;
        const bool stopped = s_th_used[i] && s_suspend && s_resume && !pthread_equal(s_pt[i], self) &&
                             NT_SUCCESS(s_suspend(s_th[i], &prev));
        __atomic_store_n(&s_resumed[i], stopped, __ATOMIC_RELEASE);
    }
    spinners_sweep();
}

uint32_t world_stop_late() { return s_spin_late; }

void world_start() {
    for (int i = 0; i < kMaxThreads; i++) {
        uint32_t prev = 0;
        if (__atomic_exchange_n(&s_resumed[i], false, __ATOMIC_ACQ_REL)) (void)s_resume(s_th[i], &prev);
    }
    const uint32_t took = io_counters::now_ms() - s_stop_since;
    if (took > s_stop_max) s_stop_max = took;
    s_stops = s_stops + 1;
    s_stop_since = 0;
    th_unlock();
}

// A stop is a few milliseconds (32 chunks copied, or one filled). One that goes on for a second is waiting on
// something a stopped thread holds: this thread, never stopped itself, resumes them, so that the stopper gets it back
// and the title goes on. The copies of that stop may be off: evict compares what it copied and keeps such a chunk; a
// fill another thread saw half done is the one thing it can't catch. Each one is logged and counted on the status
// screen ("broken").
namespace {
constexpr uint32_t kStopBreakMs = 1000;
uint32_t stop_watch(void*) {
    for (;;) {
        (void)xsdk_thread_sleep(100);
        const uint32_t since = s_stop_since;
        if (!since || io_counters::now_ms() - since < kStopBreakMs) continue;
        uint32_t n = 0;
        for (int i = 0; i < kMaxThreads; i++) {
            uint32_t prev = 0;
            if (__atomic_exchange_n(&s_resumed[i], false, __ATOMIC_ACQ_REL)) {
                (void)s_resume(s_th[i], &prev);
                n++;
            }
        }
        if (!n) continue;
        s_stop_breaks = s_stop_breaks + 1;
        xsdk_log_write("[pager] a stop of the world went on for %u ms: its %u threads were resumed (%u so far)",
                       (unsigned)(io_counters::now_ms() - since), (unsigned)n, (unsigned)s_stop_breaks);
    }
    return 0;
}
}  // namespace

// The swap file, by the kernel's own calls: no xsdk lock is taken in a fault (a thread may fault holding one).
namespace {
HANDLE s_swap = 0;
}
bool swap_open(const char* path) {
    char k[256];
    size_t n = 0;
    for (const char* p = path; *p && n + 1 < sizeof k; p++) k[n++] = *p == '/' ? '\\' : *p;
    k[n] = 0;
    ANSI_STRING name = {(uint16_t)n, (uint16_t)(n + 1), k};
    OBJECT_ATTRIBUTES attributes = {OB_DOS_DEVICES, &name, 0};
    IO_STATUS_BLOCK io;
    const NTSTATUS st = NtCreateFile(&s_swap, (uint32_t)GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &attributes, &io,
                                     nullptr, FILE_ATTRIBUTE_NORMAL, 0, FILE_OVERWRITE_IF,
                                     FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);
    if (!NT_SUCCESS(st)) {
        xsdk_log_write("[pager] swap file %s: NtCreateFile 0x%08X", k, (unsigned)st);
        s_swap = 0;
        return false;
    }
    return true;
}
bool swap_write(uint64_t off, const void* src, uint32_t n) {
    IO_STATUS_BLOCK io;
    return s_swap && NT_SUCCESS(NtWriteFile(s_swap, 0, nullptr, nullptr, &io, src, n, &off)) && io.information == n;
}
bool swap_read(uint64_t off, void* dst, uint32_t n) {
    IO_STATUS_BLOCK io;
    return s_swap && NT_SUCCESS(NtReadFile(s_swap, 0, nullptr, nullptr, &io, dst, n, &off)) && io.information == n;
}

uint64_t host_free_bytes() {
    MM_QUERY_STATISTICS_RESULT st;
    memset(&st, 0, sizeof st);
    st.size = sizeof st;
    if (!NT_SUCCESS(MmQueryStatistics(&st))) return 0;
    return (uint64_t)st.title.available_pages << 12;
}

// BOTW360_COMMIT_ALL=1 (botw360.ini): every guest region committed now, no fault handler and no pager. For emulators
// that don't hand guest access faults to the title's handler (Xenia), where the PC's memory makes it affordable; the
// console can't commit 1.3 GB.
bool commit_all() {
    const struct { uint32_t addr, size; bool large; } r[3] = {
        {kLow, kLowSize, s_large[0]}, {kMid, kMidSize, s_large[1]}, {kHeap, s_heap_size, s_large[2]}};
    for (const auto& x : r) {
        if (!x.size) continue;
        void* base = (void*)(uintptr_t)x.addr;
        uint32_t size = x.size;
        const NTSTATUS st =
            NtAllocateVirtualMemory(&base, &size, MEM_COMMIT | (x.large ? MEM_LARGE_PAGES : 0u), PAGE_READWRITE, 0);
        xsdk_log_write("[mem] committed %08X +%u MB: 0x%08X", (unsigned)x.addr, (unsigned)(x.size >> 20), (unsigned)st);
        if (!NT_SUCCESS(st)) return false;
        __atomic_fetch_add(&s_demand_commits, x.size / kChunk, __ATOMIC_RELAXED);
    }
    return true;
}

void install_fault_handler() {
    if (switches::on("BOTW360_COMMIT_ALL")) {
        xsdk_log_write("[fault] BOTW360_COMMIT_ALL: guest memory committed up front %s, no fault handler",
                       commit_all() ? "(all of it)" : "FAILED");
        return;
    }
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

// ---- controllers ----
// The first connected controller is the GamePad. Face buttons keep their labels (BotW-Native's Xbox layout: A is
// A), triggers are ZL/ZR, bumpers L/R, Start/Back are +/-, the stick clicks are the stick buttons.
namespace {
int s_pad_user = -1;
float stick(int16_t v) {
    const float f = v < 0 ? v / 32768.0f : v / 32767.0f;
    const float dz = 0.24f;  // XInput's left-stick dead zone, 7849/32767
    if (f > -dz && f < dz) return 0.0f;
    return f > 0 ? (f - dz) / (1 - dz) : (f + dz) / (1 - dz);
}
}  // namespace

bool pad_read(uint32_t* buttons, float* lx, float* ly, float* rx, float* ry) {
    INPUT_STATE st;
    bool got = s_pad_user >= 0 && XamInputGetState((uint32_t)s_pad_user, 0, &st) == 0;
    for (int u = 0; !got && u < 4; u++)
        if (XamInputGetState((uint32_t)u, 0, &st) == 0) {
            s_pad_user = u;
            got = true;
        }
    if (!got) {
        s_pad_user = -1;
        return false;
    }
    const INPUT_GAMEPAD& g = st.gamepad;
    uint32_t b = 0;
    const struct { uint16_t x; uint32_t v; } map[] = {
        {INPUT_GAMEPAD_A, input::BTN_A}, {INPUT_GAMEPAD_B, input::BTN_B}, {INPUT_GAMEPAD_X, input::BTN_X},
        {INPUT_GAMEPAD_Y, input::BTN_Y}, {INPUT_GAMEPAD_LEFT_SHOULDER, input::BTN_L},
        {INPUT_GAMEPAD_RIGHT_SHOULDER, input::BTN_R}, {INPUT_GAMEPAD_START, input::BTN_PLUS},
        {INPUT_GAMEPAD_BACK, input::BTN_MINUS}, {INPUT_GAMEPAD_LEFT_THUMB, input::BTN_STICK_L},
        {INPUT_GAMEPAD_RIGHT_THUMB, input::BTN_STICK_R}, {INPUT_GAMEPAD_DPAD_UP, input::BTN_UP},
        {INPUT_GAMEPAD_DPAD_DOWN, input::BTN_DOWN}, {INPUT_GAMEPAD_DPAD_LEFT, input::BTN_LEFT},
        {INPUT_GAMEPAD_DPAD_RIGHT, input::BTN_RIGHT},
    };
    for (const auto& m : map)
        if (g.buttons & m.x) b |= m.v;
    if (g.left_trigger > 30) b |= input::BTN_ZL;  // XInput's trigger threshold
    if (g.right_trigger > 30) b |= input::BTN_ZR;
    *buttons = b;
    *lx = stick(g.thumb_lx);
    *ly = stick(g.thumb_ly);
    *rx = stick(g.thumb_rx);
    *ry = stick(g.thumb_ry);
    return true;
}

void pad_rumble(bool on) {
    static bool s_on = false;
    if (on == s_on || s_pad_user < 0) return;
    s_on = on;
    INPUT_VIBRATION v = {(uint16_t)(on ? 0x6000 : 0), (uint16_t)(on ? 0x6000 : 0)};
    XamInputSetState((uint32_t)s_pad_user, 0, &v);
}
}  // namespace plat

// ---- the status screen ----------------------------------------------------------------------------------------------
// Until the game draws, the title shows its log's last lines at 720p, about 20 frames a second: the console needs frames
// presented for the Guide to open, and the screen says how far boot got without the USB stick. The renderer takes the
// GPU and the display over at its first frame (plat::display_release).
// Three lines above the log say what the title is doing right now, read with no lock: time, free memory, the pager, the
// stops of the world, the locks, file reads in flight, the log writer, and how long ago a normal-priority thread last
// ran on each hardware thread. A photo of a stalled screen tells a deadlock, a read stuck on the drive, memory running
// out and a whole-console stop (the screen itself stops) apart.
// The log's ring goes to the drive from a thread of its own (log_writer), flushed every 2 s while lines come and every
// 10 s anyway: the drive's cache would otherwise lose the last seconds of lines when a frozen console is switched off.
namespace {
constexpr int kTailLines = 30, kTailChars = 124;
char s_tail[kTailLines][kTailChars];
volatile uint32_t s_tail_next;
// 0 the status screen shows, 1 the renderer asks for the display, 2 given up, 3 asked back
volatile uint32_t s_display_state;
volatile uint32_t s_pump_since;                      // the log writer's current write began (ms; 0: idle)
volatile uint32_t s_pulse_ms[XSDK_HARDWARE_THREADS];  // each hardware thread's pulse thread last ran (ms)

void tail_put(const char* line) {
    const uint32_t k = __atomic_fetch_add(&s_tail_next, 1, __ATOMIC_RELAXED);
    strncpy(s_tail[k % kTailLines], line, kTailChars - 1);
    s_tail[k % kTailLines][kTailChars - 1] = 0;
}

uint32_t pulse_thread(void* v) {
    const uint32_t hw = (uint32_t)(uintptr_t)v;
    for (;;) {
        s_pulse_ms[hw] = io_counters::now_ms();
        (void)xsdk_thread_sleep(100);
    }
    return 0;
}

uint32_t log_writer(void*) {
    uint32_t last_flush = io_counters::now_ms(), lines_flushed = 0;
    for (;;) {
        s_pump_since = io_counters::now_ms() | 1u;
        xsdk_log_pump();
        const uint32_t now = io_counters::now_ms(), lines = s_tail_next;
        if ((lines != lines_flushed && now - last_flush >= 2000) || now - last_flush >= 10000) {
            (void)xsdk_log_try_flush();
            last_flush = now;
            lines_flushed = lines;
        }
        s_pump_since = 0;
        (void)xsdk_thread_sleep(50);
    }
    return 0;
}

NTSTATUS status_open(uint32_t& w, uint32_t& h) {
    NTSTATUS st = xsdk_gpu_open();
    if (NT_SUCCESS(st)) st = xsdk_present_open(XSDK_DISPLAY_720P, 2, 1, &w, &h);
    if (NT_SUCCESS(st)) st = xsdk_text_open();
    if (!NT_SUCCESS(st)) xsdk_log_write("[status] no status screen: 0x%08X", (unsigned)st);
    return st;
}

// tenths of a second, as "12.3"
struct Tenths {
    char s[16];
    explicit Tenths(uint32_t ms) { snprintf(s, sizeof s, "%u.%u", (unsigned)(ms / 1000), (unsigned)(ms % 1000 / 100)); }
};

// The three state lines, each within the screen's 124 columns. Integers only: a float in snprintf allocates (newlib's
// dtoa), and a stuck thread may hold the heap's lock.
constexpr int kStateLines = 3;
void state_lines(char (*out)[kTailChars * 2], uint32_t now, uint32_t start, uint32_t line_at) {
    constexpr size_t n = kTailChars * 2;
    static uint32_t log_owner = 0, log_owner_since = 0;
    const uint32_t owner = xsdk_log_lock_owner();
    if (owner != log_owner) {
        log_owner = owner;
        log_owner_since = now;
    }
    pager::Snapshot p{};
    pager::snapshot(&p);
    const uint32_t stop = plat::s_stop_since, pump = s_pump_since;
    uint32_t gpu_used = 0, gpu_pool = 0, gpu_out = 0;
    (void)plat::gpu_memory(&gpu_used, &gpu_pool, &gpu_out);
    snprintf(out[0], n, "%s s | last line %s s ago | free %u MB | pager %u MB (probation %u) ring %u swap %u | gpu %u/%u MB +%u",
             Tenths(now - start).s, Tenths(now - line_at).s, (unsigned)(plat::host_free_bytes() >> 20), p.resident_mb,
             p.probation_mb, p.ring_mb, p.swap_mb, gpu_used, gpu_pool, gpu_out);
    snprintf(out[1], n, "stop %s (%u, longest %u ms, late %u, broken %u) | out %u back %u, reclaims %u (%u empty), lock %s, evict %s",
             stop ? Tenths(now - stop).s : "-", (unsigned)plat::s_stops, (unsigned)plat::s_stop_max,
             (unsigned)plat::world_stop_late(), (unsigned)plat::s_stop_breaks, p.out, p.back, p.reclaims,
             p.reclaim_fails, p.locked ? "held" : "free", p.evicting ? "yes" : "no");
    char hw[80];
    int k = 0;
    for (int i = 0; i < XSDK_HARDWARE_THREADS; i++)
        k += snprintf(hw + k, sizeof hw - k, " %s", Tenths(now - s_pulse_ms[i]).s);
    snprintf(out[2], n, "log lock %s, write %s | reads %u in flight (latest %s s ago), %u done | hw thread ages%s",
             owner ? Tenths(now - log_owner_since).s : "no", pump ? Tenths(now - pump).s : "-",
             (unsigned)io_counters::reads_in_flight.load(), Tenths(now - io_counters::read_started_ms.load()).s,
             (unsigned)io_counters::reads_done.load(), hw);
}

uint32_t status_thread(void*) {
    xsdk_log_write("[status] log %s", xsdk_log_path() ? xsdk_log_path() : "(none)");
    for (uint32_t hw = 0; hw < XSDK_HARDWARE_THREADS; hw++) {
        HANDLE h = 0;
        s_pulse_ms[hw] = io_counters::now_ms();
        if (NT_SUCCESS(xsdk_thread_create_on(&h, 16u << 10, pulse_thread, (void*)(uintptr_t)hw, hw))) NtClose(h);
    }
    uint32_t w = 0, h = 0;
    NTSTATUS st = status_open(w, h);
    const uint32_t start = io_counters::now_ms();
    uint32_t seen_lines = s_tail_next, line_at = start, logged_at = 0;
    for (uint32_t frame = 0;; frame++) {
        const uint32_t now = io_counters::now_ms();
        if (s_tail_next != seen_lines) {
            seen_lines = s_tail_next;
            line_at = now;
        }
        // nothing logged for 8 s: the state lines go into the log too, every 5 s, when its lock is free (a thread
        // stuck holding it would stop this one too)
        if (now - line_at >= 8000 && now - logged_at >= 5000 && !xsdk_log_lock_owner()) {
            char st_lines[kStateLines][kTailChars * 2];
            state_lines(st_lines, now, start, line_at);
            for (int i = 0; i < kStateLines; i++) xsdk_log_write("[status] stalled: %s", st_lines[i]);
            logged_at = now;
        }
        const uint32_t ask = __atomic_load_n(&s_display_state, __ATOMIC_ACQUIRE);
        if (ask == 1) {
            if (NT_SUCCESS(st)) {
                xsdk_text_close();
                xsdk_present_close();
                (void)xsdk_gpu_close();
            }
            st = (NTSTATUS)0xC0000001;  // STATUS_UNSUCCESSFUL
            xsdk_log_write("[status] the renderer has the display");
            __atomic_store_n(&s_display_state, 2, __ATOMIC_RELEASE);
        } else if (ask == 3) {
            st = status_open(w, h);
            __atomic_store_n(&s_display_state, 0, __ATOMIC_RELEASE);
        }
        if (!NT_SUCCESS(st)) {
            (void)xsdk_thread_sleep(50);
            continue;
        }
        uint32_t address;
        if (!NT_SUCCESS(xsdk_present_begin(&address, 5000))) continue;
        xsdk_gpu_set_target(w, h);
        xsdk_text_draw(40, 24, 2, 0xFFE8D9A8, "botw360");
        xsdk_text_draw(200, 34, 1, 0xFF9AA4B0, "loading - the log is beside default.xex");
        char st_lines[kStateLines][kTailChars * 2];
        state_lines(st_lines, now, start, line_at);
        for (int i = 0; i < kStateLines; i++) {
            st_lines[i][kTailChars - 1] = 0;
            xsdk_text_draw(40, 62 + 21 * i, 1, 0xFF80C8FFu, st_lines[i]);
        }
        constexpr int kShown = kTailLines - 5;
        const uint32_t next = s_tail_next;
        int y = 137;
        for (int i = 0; i < kShown; i++) {
            const uint32_t k = next - (uint32_t)kShown + (uint32_t)i;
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
void display_release() {
    __atomic_store_n(&s_display_state, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 400 && __atomic_load_n(&s_display_state, __ATOMIC_ACQUIRE) != 2; i++) (void)xsdk_thread_sleep(5);
}
void display_reclaim() { __atomic_store_n(&s_display_state, 3, __ATOMIC_RELEASE); }

// The renderer's GPU memory in one piece (xsdk patch 0012), taken before the pager and the game spread over the rest of
// memory: every GPU allocation is physically contiguous. In the fifth candidate the renderer started at 95 s with
// about 50 MB free, which its two 24 MB upload rings took, and its swapchain then failed. BOTW360_GPU_POOL_MB sets the
// pool (0: none).
void gpu_reserve() {
    constexpr uint32_t kDefaultMB = 96;
    const char* v = switches::get("BOTW360_GPU_POOL_MB");
    const uint32_t mb = v ? (uint32_t)atoi(v) : kDefaultMB;
    if (!mb) return;
    const NTSTATUS st = xsdk_gpu_pool(mb << 20);
    xsdk_log_write("[gpu] pool of %u MB: %s (0x%08X); %u MB free after it", (unsigned)mb,
                   NT_SUCCESS(st) ? "taken" : "NOT TAKEN", (unsigned)st, (unsigned)(host_free_bytes() >> 20));
}
bool gpu_memory(uint32_t* used_mb, uint32_t* pool_mb, uint32_t* out_mb) {
    XsdkGpuPoolStats s;
    xsdk_gpu_pool_stats(&s);
    if (!s.bytes) return false;
    *used_mb = s.used >> 20;
    *pool_mb = s.bytes >> 20;
    *out_mb = s.out_bytes >> 20;
    return true;
}

void log_line(const char* line) {
    xsdk_log_write("%s", line);
    tail_put(line);
}
}  // namespace plat

int botw360_main(int argc, char** argv);

int main(int argc, char** argv) {
    // log lines through a ring in memory, so a thread that logs never waits on the USB drive (xsdk-logging-costs)
    (void)xsdk_log_ring_start(1u << 20);
    HANDLE status = 0, writer = 0;
    if (NT_SUCCESS(xsdk_thread_create_on(&writer, 64u << 10, log_writer, nullptr, 3))) NtClose(writer);
    if (NT_SUCCESS(xsdk_thread_create_on(&status, 256u << 10, status_thread, nullptr, 3))) NtClose(status);
    const int r = botw360_main(argc, argv);
    plat::log_line(r == 0 ? "botw360: the game returned; leave through the Guide"
                          : "botw360: stopped (see above); leave through the Guide");
    xsdk_log_flush();
    for (;;) (void)xsdk_thread_sleep(1000);
}
