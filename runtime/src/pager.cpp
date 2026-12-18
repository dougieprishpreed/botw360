// Guest memory paging (pager.h; docs/ARCHITECTURE.md, "Memory paging").
//
// Every 64 KB chunk of a managed range has a state:
//   absent    never committed (or given back while all zero): the next access commits it zero-filled
//   resident  committed, read-write
//   probation committed but inaccessible: the sweep wants to know whether anything still uses it. An access faults
//             and makes it resident again ("hot", so the next sweep passes it by)
//   staged    copied out to a staging slot and decommitted, waiting for the pager to compress it
//   stored    compressed in the RAM ring (a circular log: the oldest entries go to the swap file to make room)
//   disk      in a 64 KB slot of the swap file
// The fault path (any thread; on the test host a SIGSEGV handler) and the pager thread change states under one spin
// lock; the fault path allocates nothing and logs nothing.
#include "pager.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <atomic>
#include <string>

#include "log.h"
#include "mem.h"
#include "pager_lz4.h"
#include "platform.h"
#include "switches.h"

extern std::string g_user_root;

namespace pager {
namespace {
constexpr uint32_t kChunk = 0x10000, kShift = 16, kChunks = 1u << 16;
constexpr uint32_t kStageSlots = 32;          // chunks copied out per stop of the world (2 MB)
constexpr uint32_t kProbationMs = 400;        // untouched this long on probation: it goes
// kernel_access: no probation for this long, and for the transfer at 8 MB/s on top. File reads come in pieces of at
// most 4 MB (fs.cpp), so a lease ends a few seconds after its read rather than pinning a whole big file's memory.
constexpr uint32_t kLeaseMs = 2000;
constexpr uint32_t kSwapSlots = 0x7FFF;       // < 2 GB: the console's newlib and FAT32 keep offsets 32-bit

enum : uint8_t { kUnmanaged = 0, kAbsent, kResident, kProbation, kStaged, kStored, kDisk };

struct Chunk {
    uint8_t state;
    uint8_t hot;   // came back by a fault since the sweep last passed
    uint8_t raw;   // stored uncompressed
    uint8_t pad;
    uint32_t lease;  // ms
    uint32_t since;  // ms, on probation since
    uint32_t loc;    // staged: slot; stored: ring offset; disk: swap slot
    uint32_t len;    // stored, disk: bytes
};

bool g_on = false;
Chunk* g_c = nullptr;
uint32_t* g_managed = nullptr;  // managed chunk indices, ascending (the sweep's clock face)
uint32_t g_nmanaged = 0;

// budget: the test host's resident chunks; the console's free memory less a reserve
uint32_t g_budget = 0;         // chunks (test host)
uint64_t g_reserve = 0;        // bytes (console)
// Below this (console: free memory; test host: resident chunks over the budget by a quarter) a thread about to commit
// a chunk takes chunks out itself first (reclaim): a burst of commits outruns the pager thread's 20 ms rounds.
uint64_t g_floor = 0;
std::atomic<uint32_t> g_resident{0};  // managed chunks committed (resident or on probation)
std::atomic<uint32_t> g_probation{0};

uint8_t* g_stage = nullptr;     // kStageSlots x 64 KB
uint8_t* g_cbuf = nullptr;      // compression output (pager thread)
uint8_t* g_dbuf = nullptr;      // swap reads (fault path, under the lock)
uint8_t* g_fill = nullptr;      // a chunk put together before it goes back in (bring_in, under the lock)
uint8_t* g_ring = nullptr;
uint32_t g_ring_size = 0, g_head = 0, g_tail = 0, g_wrap = 0, g_ring_used = 0;  // g_wrap: where data before 0 ends
uint8_t* g_slot_used = nullptr; // swap slots
uint32_t g_slot_hint = 0, g_slots_used = 0;
bool g_swap = false;

// BOTW360_PAGER_VERIFY=1 (test host): a checksum of every chunk taken out, checked when it comes back. A mismatch is
// counted in the fault path (which can't log) and reported by the pager thread.
bool g_verify = false;
// BOTW360_PAGER_WATCH=<hex address> (test host): the chunk holding it logs each change of state, and the pager
// thread logs when the word's value changes (read only while the chunk is resident).
uint32_t g_watch = 0, g_watch_idx = UINT32_MAX;
std::atomic<uint32_t> g_watch_log[256], g_watch_ms[256];
std::atomic<uint32_t> g_watch_n{0};
uint32_t now_ms();
inline void watch_note(uint32_t idx, uint32_t from, uint32_t to, uint32_t why) {
    if (idx != g_watch_idx) return;
    const uint32_t n = g_watch_n.fetch_add(1);
    if (n < 256) {
        g_watch_log[n] = (from << 24) | (to << 16) | (why << 8);
        g_watch_ms[n] = now_ms();
    }
}
uint64_t* g_sum = nullptr;
uint64_t g_zero_sum = 0;
std::atomic<uint32_t> g_bad{0}, g_bad_first{0};
uint64_t chunk_sum(const uint8_t* p) {
    const uint64_t* q = (const uint64_t*)p;
    uint64_t h = 0xcbf29ce484222325ull, h2 = 0x9e3779b97f4a7c15ull;
    for (uint32_t i = 0; i < 0x10000 / 8; i++) {
        h = (h ^ q[i]) * 0x100000001b3ull;
        h2 += q[i] * (i * 2 + 1);
    }
    return h ^ (h2 << 1);
}

std::atomic<int> g_lock{0};
inline void relax() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__powerpc__) || defined(__PPC__)
    __asm__ volatile("or 1,1,1\n\tor 2,2,2" ::: "memory");  // low then medium thread priority (Xenon SMT)
#endif
}
void lock() {
    for (uint32_t spins = 0;;) {
        int z = 0;
        if (g_lock.compare_exchange_weak(z, 1, std::memory_order_acquire)) return;
        while (g_lock.load(std::memory_order_relaxed)) {
            relax();
            // the holder may be switched out on this hardware thread or waiting on the drive (a swap read): let it run
            if (++spins > 4000) plat::sleep_us(0);
        }
    }
}
void unlock() { g_lock.store(0, std::memory_order_release); }

uint64_t now_us() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
uint32_t now_ms() { return (uint32_t)(now_us() / 1000); }

// stats, since the last report
struct Stats {
    uint32_t back_probation, back_absent, back_staged, back_ring, back_disk, evicted, zero, spilled, aborted;
    uint64_t disk_us, ring_us;
} g_st;
// since the start, for the console's status screen (snapshot); reclaims: rounds a committing thread ran (reclaim)
std::atomic<uint32_t> g_total_out{0}, g_total_back{0}, g_reclaims{0}, g_reclaim_fails{0};

inline uint8_t* chunk_ptr(uint32_t idx) { return mem::host(idx << kShift); }

uint32_t slot_alloc() {
    for (uint32_t n = 0; n < kSwapSlots; n++) {
        const uint32_t s = (g_slot_hint + n) % kSwapSlots;
        if (!g_slot_used[s]) {
            g_slot_used[s] = 1;
            g_slot_hint = s + 1;
            g_slots_used++;
            return s;
        }
    }
    return UINT32_MAX;
}
void slot_free(uint32_t s) {
    if (s < kSwapSlots && g_slot_used[s]) {
        g_slot_used[s] = 0;
        g_slots_used--;
        if (s < g_slot_hint) g_slot_hint = s;  // lowest first: the file stays as short as it can
    }
}

// Under the lock: brings chunk idx in (any state) and leaves it resident. False when it can't (out of memory, a swap
// read failed): the caller's access faults again and the platform reports it.
bool bring_in(uint32_t idx) {
    Chunk& c = g_c[idx];
    const uint32_t a = idx << kShift;
    const uint8_t* from = nullptr;  // what a restored chunk's bytes come from (absent: zeros)
    switch (c.state) {
    case kResident:
        return true;
    case kProbation:
        if (!plat::chunk_protect(a, 2)) return false;
        watch_note(idx, c.state, kResident, 1);
        c.state = kResident;
        c.hot = 1;
        g_probation--;
        g_st.back_probation++;
        g_total_back++;
        return true;
    case kAbsent:
        if (!plat::chunk_commit(a)) return false;
        g_st.back_absent++;
        break;
    // the bytes are put together first and the chunk appears with all of them (plat::chunk_fill)
    case kStaged:
        from = g_stage + (size_t)c.loc * kChunk;
        if (!plat::chunk_fill(a, from)) return false;
        g_st.back_staged++;
        break;
    case kStored: {
        const uint64_t t0 = now_us();
        const uint8_t* src = g_ring + c.loc + 8;
        if (!c.raw && !pager_lz4::decompress(src, c.len, g_fill, kChunk)) {
            LOG("[pager] FATAL: chunk %08x does not decompress from the ring", a);
            return false;
        }
        from = c.raw ? src : g_fill;
        if (!plat::chunk_fill(a, from)) return false;
        g_st.back_ring++;
        g_st.ring_us += now_us() - t0;
        break;
    }
    case kDisk: {
        const uint64_t t0 = now_us();
        if (!plat::swap_read((uint64_t)c.loc * kChunk, c.raw ? g_fill : g_dbuf, c.len)) return false;
        if (!c.raw && !pager_lz4::decompress(g_dbuf, c.len, g_fill, kChunk)) return false;
        from = g_fill;
        if (!plat::chunk_fill(a, from)) return false;
        slot_free(c.loc);
        g_st.back_disk++;
        g_st.disk_us += now_us() - t0;
        break;
    }
    default:
        return false;
    }
    watch_note(idx, c.state, kResident, 2);
    // the bytes it came back from, not the chunk: once in place, a thread that doesn't fault may write it already
    if (g_verify && g_sum[idx] != (from ? chunk_sum(from) : g_zero_sum)) {
        if (g_bad.fetch_add(1) == 0) g_bad_first = a;
    }
    c.state = kResident;
    c.hot = 1;
    g_resident++;
    g_total_back++;
    return true;
}

// ---- the ring ---------------------------------------------------------------------------------------------------
// Entries: { uint32 chunk index, uint32 bytes } then the bytes, 16-aligned. Written at g_head, retired from g_tail;
// g_wrap marks the end of the data written before g_head went back to 0. Only the pager thread moves g_head and
// g_tail; the fault path reads entries a stored chunk points to.
inline uint32_t entry_bytes(uint32_t n) { return (8 + n + 15) & ~15u; }

// Retires the oldest entry: its chunk, if it still lives there, goes to the swap file. False when it can't.
bool retire_one() {
    if (g_ring_used == 0) return false;
    if (g_tail >= g_wrap) {  // the data written before the wrap is all retired
        g_tail = 0;
        g_wrap = g_ring_size;
    }
    uint32_t idx, n;
    memcpy(&idx, g_ring + g_tail, 4);
    memcpy(&n, g_ring + g_tail + 4, 4);
    lock();
    const bool live = idx < kChunks && g_c[idx].state == kStored && g_c[idx].loc == g_tail;
    uint32_t slot = UINT32_MAX;
    if (live && (!g_swap || (slot = slot_alloc()) == UINT32_MAX)) {
        unlock();
        return false;
    }
    unlock();
    if (live) {
        // the entry stays readable until g_tail moves past it, so the write runs unlocked
        const bool ok = plat::swap_write((uint64_t)slot * kChunk, g_ring + g_tail + 8, n);
        lock();
        if (ok && g_c[idx].state == kStored && g_c[idx].loc == g_tail) {
            watch_note(idx, kStored, kDisk, 7);
            g_c[idx].state = kDisk;
            g_c[idx].loc = slot;
            g_st.spilled++;
        } else {
            slot_free(slot);
        }
        unlock();
        if (!ok) {
            LOG("[pager] the swap file can't be written: paging to it stops");
            g_swap = false;
            return false;
        }
    }
    const uint32_t e = entry_bytes(n);
    g_tail += e;
    g_ring_used -= e;
    if (g_ring_used == 0) {
        g_head = g_tail = 0;
        g_wrap = g_ring_size;
    } else if (g_tail >= g_wrap) {
        g_tail = 0;
        g_wrap = g_ring_size;
    }
    return true;
}

// Room for an entry of e bytes; returns its offset (the caller moves g_head past it once it is written) or
// UINT32_MAX. Unwrapped, the data is [g_tail, g_head); wrapped, [g_tail, g_wrap) and [0, g_head).
uint32_t ring_reserve(uint32_t e) {
    for (;;) {
        if (g_ring_used == 0) {
            g_head = g_tail = 0;
            g_wrap = g_ring_size;
            return e <= g_ring_size ? 0 : UINT32_MAX;
        }
        if (g_wrap == g_ring_size) {
            if (g_ring_size - g_head >= e) return g_head;
            if (g_tail > e) {
                g_wrap = g_head;
                g_head = 0;
                return 0;
            }
        } else if (g_tail - g_head > e) {
            return g_head;
        }
        if (!retire_one()) return UINT32_MAX;
    }
}

// ---- eviction ---------------------------------------------------------------------------------------------------
uint32_t g_hand = 0, g_evict_hand = 0;

// Puts up to `want` resident chunks nobody used since the last pass on probation.
void sweep(uint32_t want, uint32_t now) {
    uint32_t steps = g_nmanaged, put = 0;
    while (steps-- && put < want) {
        const uint32_t idx = g_managed[g_hand];
        g_hand = (g_hand + 1) % g_nmanaged;
        Chunk& c = g_c[idx];
        if (c.state != kResident || (int32_t)(c.lease - now) > 0) continue;
        if (c.hot) {
            c.hot = 0;
            continue;
        }
        lock();
        if (c.state == kResident && !c.hot && plat::chunk_protect(idx << kShift, 0)) {
            watch_note(idx, c.state, kProbation, 3);
            c.state = kProbation;
            c.since = now;
            g_probation++;
            put++;
        }
        unlock();
    }
}

bool all_zero(const uint8_t* p) {
    const uint64_t* q = (const uint64_t*)p;
    for (uint32_t i = 0; i < kChunk / 8; i++)
        if (q[i]) return false;
    return true;
}

// Takes up to kStageSlots chunks that stayed on probation at least min_age ms out; returns how many went. One evictor
// at a time (evict_lock): the staging slots are shared.
uint32_t evict(uint32_t want, uint32_t now, uint32_t min_age = kProbationMs) {
    uint32_t cand[kStageSlots], n = 0;
    for (uint32_t steps = g_nmanaged; steps-- && n < want && n < kStageSlots;) {
        const uint32_t idx = g_managed[g_evict_hand];
        g_evict_hand = (g_evict_hand + 1) % g_nmanaged;
        const Chunk& c = g_c[idx];
        if (c.state == kProbation && now - c.since >= min_age && (int32_t)(c.lease - now) <= 0) cand[n++] = idx;
    }
    if (!n) return 0;
    uint32_t staged[kStageSlots], ns = 0;
    lock();
    plat::world_stop();
    for (uint32_t i = 0; i < n; i++) {
        Chunk& c = g_c[cand[i]];
        const uint32_t a = cand[i] << kShift;
        if (c.state != kProbation || !plat::chunk_protect(a, 1)) continue;
        uint8_t* dst = g_stage + (size_t)ns * kChunk;
        memcpy(dst, chunk_ptr(cand[i]), kChunk);
        // a thread the stop didn't reach yet (the console's suspension takes effect at the thread's next kernel
        // entry) would show here; keep the chunk then
        if (memcmp(dst, chunk_ptr(cand[i]), kChunk) != 0 || !plat::chunk_decommit(a)) {
            plat::chunk_protect(a, 2);
            c.state = kResident;
            c.hot = 1;
            g_probation--;
            g_st.aborted++;
            continue;
        }
        if (g_verify) g_sum[cand[i]] = chunk_sum(dst);
        watch_note(cand[i], c.state, kStaged, 4);
        c.state = kStaged;
        c.loc = ns;
        g_probation--;
        g_resident--;
        staged[ns++] = cand[i];
    }
    plat::world_start();
    unlock();
    // compress outside the stop; a fault meanwhile copies the chunk back from its slot (bring_in)
    for (uint32_t i = 0; i < ns; i++) {
        const uint32_t idx = staged[i];
        const uint8_t* src = g_stage + (size_t)i * kChunk;
        if (all_zero(src)) {
            lock();
            if (g_c[idx].state == kStaged && g_c[idx].loc == i) {
                watch_note(idx, kStaged, kAbsent, 5);
                g_c[idx].state = kAbsent;
                g_st.zero++;
                g_total_out++;
            }
            unlock();
            continue;
        }
        uint32_t len = (uint32_t)pager_lz4::compress(src, kChunk, g_cbuf, kChunk - kChunk / 16);
        const bool raw = len == 0;
        if (raw) len = kChunk;
        const uint32_t e = entry_bytes(len);
        const uint32_t off = ring_reserve(e);
        if (off == UINT32_MAX) {  // nowhere to put it: back in, as it was
            lock();
            if (g_c[idx].state == kStaged && g_c[idx].loc == i) bring_in(idx);
            unlock();
            continue;
        }
        // the entry's bytes go in unlocked: nothing reads [off, off + e) before g_head moves past it
        memcpy(g_ring + off, &idx, 4);
        memcpy(g_ring + off + 4, &len, 4);
        memcpy(g_ring + off + 8, raw ? src : g_cbuf, len);
        lock();
        if (g_c[idx].state == kStaged && g_c[idx].loc == i) {
            watch_note(idx, kStaged, kStored, 6);
            g_c[idx].state = kStored;
            g_c[idx].loc = off;
            g_c[idx].len = len;
            g_c[idx].raw = raw;
            g_head = off + e;
            g_ring_used += e;
            g_st.evicted++;
            g_total_out++;
        }
        unlock();
    }
    return ns;
}

// how many chunks to take out now (0: none)
uint32_t pressure() {
    if (g_budget) {
        const uint32_t r = g_resident.load();
        return r > g_budget ? r - g_budget + 16 : 0;
    }
    const uint64_t free_b = plat::host_free_bytes();
    if (!free_b || free_b >= g_reserve) return 0;
    return (uint32_t)((g_reserve - free_b) >> kShift) + 16;
}

// Below the floor: a commit now would eat into what the kernel and the GPU need (console), or the budget is overrun
// by a quarter (test host).
bool below_floor() {
    if (g_budget) return g_resident.load() > g_budget + g_budget / 4;
    const uint64_t free_b = plat::host_free_bytes();
    return free_b && free_b < g_floor;
}

std::atomic<int> g_evict_busy{0};
void evict_lock() {
    for (;;) {
        int z = 0;
        if (g_evict_busy.compare_exchange_weak(z, 1, std::memory_order_acquire)) return;
        plat::sleep_us(100);
    }
}
void evict_unlock() { g_evict_busy.store(0, std::memory_order_release); }

// A thread about to commit a chunk with memory below the floor (or after a commit failed: force) takes chunks out
// itself rather than wait for the pager thread. Called with nothing of the pager's held; it stops the world like the
// pager thread does, and allocates and logs nothing (it may run in the fault path).
void reclaim(bool force) {
    evict_lock();
    if (force || below_floor()) {
        const uint32_t now = now_ms();
        constexpr uint32_t want = kStageSlots;
        const uint32_t prob = g_probation.load();
        if (prob < want * 2) sweep(want * 2 - prob, now);
        // chunks just put on probation go too: the stop and the compare keep them right, a hot one faults back
        const uint32_t got = evict(want, now, 0);
        g_reclaims++;
        if (!got) g_reclaim_fails++;
    }
    evict_unlock();
}

inline bool needs_commit(uint8_t s) { return s == kAbsent || s >= kStaged; }

void watch_poll() {
    static uint32_t last_v = 0xDEADBEEF, last_n = 0;
    const uint32_t n = g_watch_n.load();
    for (; last_n < n && last_n < 256; last_n++) {
        const uint32_t e = g_watch_log[last_n];
        LOG("[pager] watch %08x: chunk %u -> %u (%u) at %u ms", g_watch, e >> 24, (e >> 16) & 0xFF, (e >> 8) & 0xFF,
            g_watch_ms[last_n].load());
    }
    lock();
    const bool res = g_c[g_watch_idx].state == kResident;
    const uint32_t v = res ? mem::r32(g_watch) : last_v;
    unlock();
    if (v != last_v) {
        LOG("[pager] watch %08x = %08x", g_watch, v);
        last_v = v;
    }
}

void report(uint32_t now) {
    static uint32_t last = 0;
    if (now - last < 10000) return;
    last = now;
    uint32_t n[8] = {};
    for (uint32_t i = 0; i < g_nmanaged; i++) n[g_c[g_managed[i]].state]++;
    lock();
    const Stats s = g_st;
    g_st = Stats{};
    unlock();
    const uint32_t back = s.back_probation + s.back_absent + s.back_staged + s.back_ring + s.back_disk;
    if (const uint32_t late = plat::world_stop_late()) LOG("[pager] %u stops went on before every thread switched", late);
    if (g_verify)
        LOG("[pager] verify: %u chunks came back different from what went out (first %08x)", g_bad.load(),
            g_bad_first.load());
    static uint32_t last_reclaims = 0, last_fails = 0;
    const uint32_t rc = g_reclaims.load(), rf = g_reclaim_fails.load();
    LOG("[pager] resident %u MB (probation %u MB), ring %u MB of %u (%u chunks), swap %u MB (%u chunks), absent %u MB; "
        "last 10 s: %u out (%u all zero, %u kept: written during the copy), %u to swap; %u back (probation %u, new %u, "
        "staged %u, ring %u at %.0f us, swap %u at %.0f us); %u reclaims by committing threads (%u found nothing); "
        "%llu MB free%s",
        (n[kResident] + n[kProbation]) >> 4, n[kProbation] >> 4, g_ring_used >> 20, g_ring_size >> 20, n[kStored],
        g_slots_used >> 4, n[kDisk], n[kAbsent] >> 4, s.evicted + s.zero, s.zero, s.aborted, s.spilled, back,
        s.back_probation, s.back_absent, s.back_staged, s.back_ring, s.back_ring ? (double)s.ring_us / s.back_ring : 0.0,
        s.back_disk, s.back_disk ? (double)s.disk_us / s.back_disk : 0.0, rc - last_reclaims, rf - last_fails,
        (unsigned long long)(plat::host_free_bytes() >> 20), g_budget ? "" : " (console budget)");
    last_reclaims = rc;
    last_fails = rf;
}

void* pager_main(void*) {
    plat::set_hardware_thread(3);
    for (;;) {
        plat::sleep_us(20000);
        const uint32_t now = now_ms();
        uint32_t want = pressure();
        if (want) {
            static bool said = false;
            if (!said) {
                said = true;
                if (g_budget)
                    LOG("[pager] %u MB resident, over the %u MB budget: chunks start going out", g_resident.load() >> 4,
                        g_budget >> 4);
                else
                    LOG("[pager] memory short (%llu MB free, keeping %llu): chunks start going out",
                        (unsigned long long)(plat::host_free_bytes() >> 20), (unsigned long long)(g_reserve >> 20));
            }
            evict_lock();
            // enough on probation that the evictor finds candidates next round too
            const uint32_t prob = g_probation.load();
            if (prob < want * 2 + 64) sweep(want * 2 + 64 - prob, now);
            while (want) {
                const uint32_t got = evict(want, now_ms());
                if (!got) break;
                want = got >= want ? 0 : want - got;
            }
            evict_unlock();
        }
        if (g_watch) watch_poll();
        report(now);
    }
    return nullptr;
}

void add_range(uint32_t base, uint32_t size) {
    for (uint32_t a = base; a < base + size && a >= base; a += kChunk) {
        const uint32_t idx = a >> kShift;
        if (g_c[idx].state != kUnmanaged) continue;
        g_c[idx].state = kAbsent;
        g_managed[g_nmanaged++] = idx;
    }
}

uint8_t* big(size_t n) {
    void* p = nullptr;
    if (posix_memalign(&p, 128, n) != 0) return nullptr;
    memset(p, 0, n);
    return (uint8_t*)p;
}
}  // namespace

bool enabled() { return g_on; }

void init() {
#if defined(__XSDK__)
    const char* off = switches::get("BOTW360_PAGER");
    // all of guest memory committed up front (plat_xsdk.cpp): nothing to page
    const bool on = !(off && off[0] == '0') && !switches::on("BOTW360_COMMIT_ALL");
    const uint32_t ring_mb = 48;
#else
    const char* mb = switches::get("BOTW360_PAGER_MB");
    const bool on = mb && atoi(mb) > 0;
    const char* rmb = switches::get("BOTW360_PAGER_RING_MB");
    const uint32_t ring_mb = rmb && atoi(rmb) > 0 ? (uint32_t)atoi(rmb) : 48;
    if (on) g_budget = (uint32_t)atoi(mb) << 4;
#endif
    if (!on) return;
    const char* res = switches::get("BOTW360_PAGER_RESERVE_MB");
    g_reserve = (uint64_t)(res && atoi(res) > 0 ? atoi(res) : 64) << 20;
    const char* fl = switches::get("BOTW360_PAGER_FLOOR_MB");
    g_floor = fl && atoi(fl) > 0 ? (uint64_t)atoi(fl) << 20 : g_reserve / 2;
    g_c = (Chunk*)big(sizeof(Chunk) * kChunks);
    g_managed = (uint32_t*)big(sizeof(uint32_t) * kChunks);
    g_stage = big((size_t)kStageSlots * kChunk);
    g_cbuf = big(kChunk);
    g_dbuf = big(kChunk);
    g_fill = big(kChunk);
    g_ring_size = ring_mb << 20;
    g_ring = big(g_ring_size);
    g_slot_used = big(kSwapSlots);
    if (!g_c || !g_managed || !g_stage || !g_cbuf || !g_dbuf || !g_fill || !g_ring || !g_slot_used) {
        LOG("[pager] not enough memory for its tables: off");
        return;
    }
    g_wrap = g_ring_size;
#if !defined(__XSDK__)
    if (switches::on("BOTW360_PAGER_VERIFY")) {
        g_sum = (uint64_t*)big(sizeof(uint64_t) * kChunks);
        g_verify = g_sum != nullptr;
        if (g_verify) {
            uint8_t* z = big(kChunk);
            const uint64_t zs = chunk_sum(z);
            g_zero_sum = zs;
            free(z);
            for (uint32_t i = 0; i < kChunks; i++) g_sum[i] = zs;  // absent: comes back zero-filled
        }
    }
#endif
    if (const char* w = switches::get("BOTW360_PAGER_WATCH")) {
        g_watch = (uint32_t)strtoul(w, nullptr, 16);
        g_watch_idx = g_watch >> kShift;
    }
    add_range(mem::kMem2, mem::mem2_size());
    add_range(mem::overlay_base(), mem::kOverlaySize);
    if (mem::layout_b()) add_range(mem::heap_base(), mem::heap_size());
    // Nothing in them is committed yet (before the loader): every chunk starts absent. The test host's mapping is
    // all accessible until now.
#if !defined(__XSDK__)
    for (uint32_t i = 0; i < g_nmanaged; i++) plat::chunk_decommit(g_managed[i] << kShift);
#endif
    const char* sw = switches::get("BOTW360_SWAP");  // the file's path (default: in the user folder)
    const std::string swap = sw && *sw ? std::string(sw) : g_user_root + "/botw360.swap";
    g_swap = plat::swap_open(swap.c_str());
    g_on = true;
    thread_attach();
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    if (pthread_create(&th, &attr, pager_main, nullptr) != 0) {
        LOG("[pager] no thread: off");
        g_on = false;
        return;
    }
    pthread_detach(th);
    LOG("[pager] on: %u MB managed (%u MB resident now), %s, ring %u MB, swap file %s%s; %llu MB free now",
        g_nmanaged >> 4, g_resident.load() >> 4,
        g_budget ? (std::string("budget ") + std::to_string(g_budget >> 4) + " MB").c_str()
                 : (std::string("keeping ") + std::to_string(g_reserve >> 20) + " MB free, committing threads make room "
                                "below " + std::to_string(g_floor >> 20)).c_str(),
        ring_mb, swap.c_str(), g_swap ? "" : " (could not be opened: no swapping)",
        (unsigned long long)(plat::host_free_bytes() >> 20));
}

bool fault(uint32_t addr) {
    if (!g_on) return false;
    const uint32_t idx = addr >> kShift;
    if (g_c[idx].state == kUnmanaged) return false;
    for (int tries = 0;; tries++) {
        // a commit with memory short: room first (the state read unlocked is a hint; bring_in decides under the lock)
        if (needs_commit(g_c[idx].state) && below_floor()) reclaim(false);
        lock();
        const bool ok = bring_in(idx);
        const bool commit = needs_commit(g_c[idx].state);
        unlock();
        // a commit that failed (out of memory): take chunks out whatever the floor says, a few times, before the
        // platform reports the fault
        if (ok || !commit || tries >= 4) return ok;
        reclaim(true);
    }
}

void kernel_access(uint32_t addr, size_t bytes) {
    if (!g_on || !bytes) return;
    // as long as the slowest drive (the console's USB, 1 KB requests: ~4 MB/s) takes, and some
    const uint32_t until = now_ms() + kLeaseMs + (uint32_t)(bytes / 8000);
    for (uint64_t a = addr & ~(uint64_t)(kChunk - 1); a < (uint64_t)addr + bytes; a += kChunk) {
        const uint32_t idx = (uint32_t)(a >> kShift);
        if (g_c[idx].state == kUnmanaged) continue;
        for (int tries = 0;; tries++) {
            if (needs_commit(g_c[idx].state) && below_floor()) reclaim(false);
            lock();
            if ((int32_t)(g_c[idx].lease - until) < 0) g_c[idx].lease = until;
            const bool ok = bring_in(idx);
            const bool commit = needs_commit(g_c[idx].state);
            unlock();
            if (ok || !commit || tries >= 4) break;
            reclaim(true);
        }
    }
}

void thread_attach() { plat::thread_attach(); }

void snapshot(Snapshot* s) {
    s->on = g_on;
    s->resident_mb = g_resident.load() >> 4;
    s->probation_mb = g_probation.load() >> 4;
    s->ring_mb = g_ring_used >> 20;
    s->swap_mb = g_slots_used >> 4;
    s->out = g_total_out.load();
    s->back = g_total_back.load();
    s->reclaims = g_reclaims.load();
    s->reclaim_fails = g_reclaim_fails.load();
    s->locked = g_lock.load(std::memory_order_relaxed) != 0;
    s->evicting = g_evict_busy.load(std::memory_order_relaxed) != 0;
}

void fatal_report() {
    if (!g_on) return;
    if (g_verify)
        LOG("[pager] verify: %u chunks came back different from what went out (first %08x)", g_bad.load(),
            g_bad_first.load());
    if (const uint32_t late = plat::world_stop_late()) LOG("[pager] %u stops went on before every thread switched", late);
    if (g_watch) {
        watch_poll();
        LOG("[pager] watch %08x: chunk state %u, value %08x", g_watch, g_c[g_watch_idx].state, mem::r32(g_watch));
    }
}
}  // namespace pager
