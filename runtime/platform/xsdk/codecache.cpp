// The console's code cache (docs/ARCHITECTURE.md, "Code size").
//
// The XEX holds the guest functions a test-host run needed. Every other one is a stub calling rt_page_in, and its code
// is in data/code.pak (tools/xsdk/codepack.py), grouped in modules of one translation unit each. The first call to
// any function of a module reads the module into the image's .jit pool (jit_pool.S), adds the load address to its
// absolute references to itself, flushes it from the data cache and publishes its functions; the call then goes on
// into it. Its calls out reach the main image through islands the packer made, so every module loads anywhere.
//
// Version 1 never evicts: a full pool stops the title with a report (the sizes come from test-host coverage).
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <mutex>
#include <string>
#include <vector>

#include "../../include/ppc.h"
#include "../../src/log.h"
#include "../../src/os.h"

extern "C" {
#include "xsdk/jit.h"
}

namespace {
struct FuncRow {
    uint32_t addr;
    uint16_t module, pad;
    uint32_t offset;
};
struct ModRow {
    uint32_t offset, size, bss, nrel;
};

std::mutex g_mu;
int g_fd = -1;
bool g_tried = false;
std::vector<FuncRow> g_funcs;
std::vector<ModRow> g_mods;
std::vector<uint8_t*> g_base;  // per module, once loaded
uint8_t* g_pool = nullptr;
size_t g_pool_bytes = 0, g_pool_used = 0;
uint32_t g_loads = 0;

// Loaded functions: guest address -> host code, open addressing, never removed (no eviction yet).
constexpr uint32_t kBits = 18, kMask = (1u << kBits) - 1;
struct Slot {
    uint32_t addr;
    GuestFn fn;
};
// From the heap when the pack opens, not .bss: the image's end is what the console refuses (xsdk-xex-image-limit).
Slot* g_loaded = nullptr;

uint32_t hash(uint32_t a) { return ((a >> 2) * 0x9E3779B1u) >> (32 - kBits); }

GuestFn find_loaded(uint32_t a) {
    const Slot* const t = __atomic_load_n(&g_loaded, __ATOMIC_ACQUIRE);
    if (!t) return nullptr;
    for (uint32_t i = hash(a);; i = (i + 1) & kMask) {
        const uint32_t k = __atomic_load_n(&t[i].addr, __ATOMIC_ACQUIRE);
        if (k == a) return t[i].fn;
        if (!k) return nullptr;
    }
}

void publish(uint32_t a, GuestFn fn) {
    for (uint32_t i = hash(a);; i = (i + 1) & kMask) {
        if (g_loaded[i].addr == a) return;
        if (!g_loaded[i].addr) {
            g_loaded[i].fn = fn;
            __atomic_store_n(&g_loaded[i].addr, a, __ATOMIC_RELEASE);
            return;
        }
    }
}

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

bool read_at(uint32_t off, void* dst, uint32_t bytes) {
    // one read per call: newlib's fread would go to the drive 1 KB at a time (xsdk-stdio-and-edram-traps)
    if (lseek(g_fd, (off_t)off, SEEK_SET) != (off_t)off) return false;
    uint8_t* d = (uint8_t*)dst;
    while (bytes) {
        const ssize_t n = read(g_fd, d, bytes);
        if (n <= 0) return false;
        d += n;
        bytes -= (uint32_t)n;
    }
    return true;
}

bool open_pack() {
    g_tried = true;
    const std::string path = g_game_root + "/code.pak";
    LOG("[code] opening %s", path.c_str());
    g_fd = open(path.c_str(), O_RDONLY);
    if (g_fd < 0) {
        LOG("[code] no %s: functions left out of the XEX can't run", path.c_str());
        return false;
    }
    uint8_t h[40];
    if (!read_at(0, h, sizeof h) || memcmp(h, "B3CP", 4) != 0 || be32(h + 4) != 1) {
        LOG("[code] %s is not a code pack of this version", path.c_str());
        return false;
    }
    const uint32_t nchecks = be32(h + 8), nmods = be32(h + 12), nfuncs = be32(h + 16);
    const uint32_t ftab = be32(h + 20), mtab = be32(h + 24), ctab = be32(h + 28);
    std::vector<uint8_t> t(12u * nfuncs + 16u * nmods + 8u * nchecks);
    if (!read_at(ftab, t.data(), 12u * nfuncs) || !read_at(mtab, t.data() + 12u * nfuncs, 16u * nmods) ||
        !read_at(ctab, t.data() + 12u * nfuncs + 16u * nmods, 8u * nchecks)) {
        LOG("[code] %s is cut short", path.c_str());
        return false;
    }
    // the pack was made against one build of the XEX: the code words it recorded must be ours
    const uint8_t* c = t.data() + 12u * nfuncs + 16u * nmods;
    for (uint32_t i = 0; i < nchecks; i++) {
        const uint32_t at = be32(c + 8 * i), want = be32(c + 8 * i + 4);
        if (*(const volatile uint32_t*)(uintptr_t)at != want) {
            LOG("[code] %s belongs to another build of default.xex (code at %08x differs): build it again with this "
                "XEX", path.c_str(), at);
            return false;
        }
    }
    g_funcs.resize(nfuncs);
    memcpy(g_funcs.data(), t.data(), 12u * nfuncs);  // big-endian host: the rows are already in order
    g_mods.resize(nmods);
    memcpy(g_mods.data(), t.data() + 12u * nfuncs, 16u * nmods);
    g_base.assign(nmods, nullptr);
    Slot* const table = (Slot*)calloc(1u << kBits, sizeof(Slot));
    if (!table) {
        LOG("[code] no memory for the loaded-function table");
        return false;
    }
    __atomic_store_n(&g_loaded, table, __ATOMIC_RELEASE);
    void* pool = nullptr;
    xsdk_jit_pool(&pool, &g_pool_bytes);
    g_pool = (uint8_t*)pool;
    LOG("[code] %s: %u functions in %u modules; pool %p, %u MB", path.c_str(), nfuncs, nmods, pool,
        (unsigned)(g_pool_bytes >> 20));
    return g_pool_bytes != 0;
}

const FuncRow* find_row(uint32_t a) {
    size_t lo = 0, hi = g_funcs.size();
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (g_funcs[mid].addr < a) lo = mid + 1;
        else hi = mid;
    }
    return lo < g_funcs.size() && g_funcs[lo].addr == a ? &g_funcs[lo] : nullptr;
}

void apply(uint8_t* p, uint32_t type, uint32_t v) {
    switch (type) {
    case 1: memcpy(p, &v, 4); break;                                               // ADDR32 (big-endian host)
    case 3: case 4: { const uint16_t h = (uint16_t)v; memcpy(p, &h, 2); } break;    // ADDR16, ADDR16_LO
    case 5: { const uint16_t h = (uint16_t)(v >> 16); memcpy(p, &h, 2); } break;    // ADDR16_HI
    case 6: { const uint16_t h = (uint16_t)((v + 0x8000) >> 16); memcpy(p, &h, 2); } break;  // ADDR16_HA
    }
}

// Under g_mu: the module in the pool, its functions published. False with the reason logged.
bool load_module(uint32_t m) {
    if (g_base[m]) return true;
    const ModRow& r = g_mods[m];
    const size_t need = ((size_t)r.size + r.bss + 127) & ~(size_t)127;
    if (g_pool_used + need > g_pool_bytes) {
        LOG("FATAL: [code] the code cache is full (%u of %u MB, %u modules loaded) loading module %u",
            (unsigned)(g_pool_used >> 20), (unsigned)(g_pool_bytes >> 20), g_loads, m);
        return false;
    }
    uint8_t* base = g_pool + g_pool_used;
    const uint64_t t0 = rt_timebase();
    std::vector<uint8_t> rel(8u * r.nrel);
    if (!read_at(r.offset, base, r.size) || !read_at(r.offset + r.size, rel.data(), 8u * r.nrel)) {
        LOG("FATAL: [code] reading module %u failed", m);
        return false;
    }
    memset(base + r.size, 0, r.bss);
    const uint32_t b = (uint32_t)(uintptr_t)base;
    for (uint32_t i = 0; i < r.nrel; i++) {
        const uint32_t w = be32(&rel[8 * i]), add = be32(&rel[8 * i + 4]);
        apply(base + (w >> 8), w & 0xFF, b + add);
    }
    xsdk_code_flush(base, r.size + r.bss);
    __asm__ volatile("sync" ::: "memory");
    g_pool_used += need;
    g_base[m] = base;
    g_loads++;
    // every function of the module, so a later call skips the search
    for (const FuncRow& row : g_funcs)
        if (row.module == m) publish(row.addr, (GuestFn)(void*)(base + row.offset));
    // the drive read is the stall a player sees: its time is in each line (rt_timebase counts the Wii U's
    // 62.15625 MHz, so us = ticks * 32 / 1989)
    if (g_loads <= 64 || (g_loads & 63) == 0)
        LOG("[code] module %u loaded at %p (%u KB) in %u us; %u modules, %u of %u MB", m, (void*)base,
            (r.size + r.bss) >> 10, (unsigned)((rt_timebase() - t0) * 32 / 1989), g_loads,
            (unsigned)(g_pool_used >> 20), (unsigned)(g_pool_bytes >> 20));
    return true;
}
}  // namespace

extern "C" void rt_page_in(PPCContext* c, uint32_t addr) {
    GuestFn fn = find_loaded(addr);
    if (!fn) {
        std::lock_guard<std::mutex> l(g_mu);
        fn = find_loaded(addr);
        if (!fn) {
            if (!g_tried) {
                LOG("[code] first call to a function in the pack: %08x (lr %08x)", addr, c->lr);
                open_pack();
            }
            const FuncRow* row = g_fd >= 0 && g_pool ? find_row(addr) : nullptr;
            if (!row || !load_module(row->module)) rt_cold(c, addr);
            fn = find_loaded(addr);
        }
    }
    // the code was written by whichever thread loaded it: discard anything this one prefetched (xsdk GUIDE, .jit)
    __asm__ volatile("isync" ::: "memory");
    fn(c);
}
