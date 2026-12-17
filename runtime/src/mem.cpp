// Guest memory (botw360). Derived from BotW-Native's mem.cpp (MIT, see THIRD_PARTY.md); the host
// placement is botw360's own (mem.h).
#include "mem.h"
#include "gpu_pages.h"
#include "imm.h"
#include "pager.h"
#include "switches.h"

#include <stdlib.h>

#include <stdio.h>

#include <map>
#include <vector>
#include <mutex>

#include "log.h"
#include "platform.h"

#if !defined(__XSDK__)
#include <sys/mman.h>
uint8_t* g_mem = nullptr;
#else
uint8_t* g_mem = PPC_MEMBASE;
#endif
uint8_t* memory_base = nullptr;  // Cemu-compat alias of g_mem

namespace mem {
namespace {
uint32_t g_mem2_size = 0;
uint32_t g_heap_base = 0, g_heap_size = 0;  // layout B (mem.h)
// First-fit allocator over [kSysBase, kSysEnd); runtime allocations are few and long-lived.
std::mutex g_lock;
std::map<uint32_t, uint32_t> g_free = {{kSysBase, kSysEnd - kSysBase}};  // addr -> size
std::map<uint32_t, uint32_t> g_used;
}  // namespace

void init() {
    plat::heap_region(&g_heap_base, &g_heap_size);
    g_mem2_size = plat::mem2_size();
#if !defined(__XSDK__)
    size_t size = (1ull << 32) + 0x10000;  // + guard so accesses near 0xFFFFFFFF stay in bounds
    void* p = mmap(nullptr, size, PROT_NONE, MAP_ANON | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
        LOG("FATAL: cannot reserve the 4 GB guest address space");
        abort();
    }
    g_mem = (uint8_t*)p;
    // Only the ranges the console maps are accessible: null pointers, text reads and stray addresses
    // fault here as they would there.
    if (mprotect(g_mem + kWindow, (size_t)kMem2 + g_mem2_size - kWindow, PROT_READ | PROT_WRITE) != 0 ||
        mprotect(g_mem + overlay_base(), kOverlaySize, PROT_READ | PROT_WRITE) != 0 ||
        (g_heap_size && mprotect(g_mem + g_heap_base, g_heap_size, PROT_READ | PROT_WRITE) != 0)) {
        LOG("FATAL: cannot map the guest window");
        abort();
    }
#endif
    memory_base = g_mem;
    plat::mem_init();
    LOG("guest memory at %p: layout %c, window %08x-%08x (MEM2 %u MB), overlay arena %08x-%08x, MEM2's heap %08x-%08x",
        (void*)g_mem, layout_b() ? 'B' : 'A', kWindow, kMem2 + g_mem2_size, g_mem2_size >> 20, overlay_base(),
        overlay_base() + kOverlaySize, layout_b() ? g_heap_base : kMem2, layout_b() ? g_heap_base + g_heap_size
                                                                                    : kMem2 + g_mem2_size);
    imm::init();
}

bool layout_b() { return g_heap_size != 0; }
uint32_t overlay_base() {
#if !defined(__XSDK__)
    // BOTW360_OVERLAY_BASE (hex, test host): the overlay arena somewhere else, to tell layout changes apart
    static const uint32_t over = [] {
        const char* v = switches::get("BOTW360_OVERLAY_BASE");
        return v && *v ? (uint32_t)strtoul(v, nullptr, 16) : 0u;
    }();
    if (over) return over;
#endif
    return layout_b() ? kMem2 + kMem2LoSize : 0xA0000000u;
}
uint32_t heap_base() { return g_heap_base; }
uint32_t heap_size() { return g_heap_size; }

bool commit(uint32_t addr, size_t bytes, bool write) {
    if (bytes == 0) return true;
    uint64_t end = (uint64_t)addr + bytes;
    if (end > (1ull << 32) || !readable(addr, (uint32_t)bytes)) return false;
    return plat::mem_touch(addr, bytes, write);
}

uint64_t committed_bytes() { return plat::mem_committed(); }

void log_regions(const char* when) {
#if !defined(__XSDK__)
    struct R { const char* name; uint32_t b, n; };
    const R rs[] = {{"runtime", kRuntime, kRuntimeEnd - kRuntime}, {"MEM1", kMem1, kMem1Size},
                    {"bucket", kFgBucket, kFgBucketSize}, {"MEM2", kMem2, g_mem2_size},
                    {"overlay", overlay_base(), kOverlaySize}, {"heap", g_heap_base, g_heap_size}};
    char line[512];
    int k = snprintf(line, sizeof line, "[mem] %s resident:", when);
    uint64_t total = 0;
    std::vector<unsigned char> v;
    // and of those, the pages holding anything but zeros: the game zero-fills big heaps it fills later, so this is
    // the memory a console that commits pages on first touch would need if those clears were skipped
    uint64_t total_data = 0;
    for (const R& r : rs) {
        if (!r.n) continue;
        v.assign(r.n >> 12, 0);
        uint64_t res = 0, data = 0;
        // reading pages would mark them used (BOTW360_WS) or bring them back (the pager)
        static const bool scan = !switches::get("BOTW360_WS") && !pager::enabled();
        if (mincore(g_mem + r.b, r.n, v.data()) == 0)
            for (size_t i = 0; i < v.size(); i++) {
                if (!(v[i] & 1)) continue;
                res++;
                if (!scan) continue;
                const uint64_t* q = (const uint64_t*)(g_mem + r.b + (i << 12));
                for (int w = 0; w < 512; w++)
                    if (q[w]) {
                        data++;
                        break;
                    }
            }
        res <<= 12;
        data <<= 12;
        total += res;
        total_data += data;
        k += snprintf(line + k, sizeof line - k, " %s %.1f (%.1f data),", r.name, res / 1048576.0, data / 1048576.0);
    }
    snprintf(line + k, sizeof line - k, " total %.1f MB (%.1f MB not zero)", total / 1048576.0,
             total_data / 1048576.0);
    LOG("%s", line);
    gpu_pages::report();
#else
    (void)when;
#endif
}

uint32_t sys_alloc(uint32_t size, uint32_t align) {
    std::lock_guard<std::mutex> l(g_lock);
    size = (size + 15) & ~15u;
    if (align < 16) align = 16;
    for (auto it = g_free.begin(); it != g_free.end(); ++it) {
        uint32_t a = (it->first + align - 1) & ~(align - 1);
        uint32_t pad = a - it->first;
        if (it->second < pad + size) continue;
        uint32_t base = it->first, len = it->second;
        g_free.erase(it);
        if (pad) g_free[base] = pad;
        if (len > pad + size) g_free[a + size] = len - pad - size;
        g_used[a] = size;
        commit(a, size, true);
        memset(host(a), 0, size);
        return a;
    }
    LOG("FATAL: runtime guest heap exhausted (size %x)", size);
    abort();
}

void sys_free(uint32_t addr) {
    std::lock_guard<std::mutex> l(g_lock);
    auto it = g_used.find(addr);
    if (it == g_used.end()) return;
    uint32_t a = addr, s = it->second;
    g_used.erase(it);
    auto nx = g_free.lower_bound(a);
    if (nx != g_free.end() && nx->first == a + s) {
        s += nx->second;
        g_free.erase(nx);
    }
    auto pv = g_free.lower_bound(a);
    if (pv != g_free.begin()) {
        --pv;
        if (pv->first + pv->second == a) {
            pv->second += s;
            return;
        }
    }
    g_free[a] = s;
}

// The guest ranges botw360 maps on every target (mem.h). Anything else is a bad guest pointer.
bool readable(uint32_t addr, uint32_t bytes) {
    if (bytes == 0) return false;
    uint64_t a = addr, e = a + bytes;
    struct R { uint64_t b, e; };
    static const R ranges[] = {
        {kFgBucket, (uint64_t)kFgBucket + kFgBucketSize},
        {kRuntime, kRuntimeEnd},
        {kMem1, (uint64_t)kMem1 + kMem1Size},
        {kLockedCache, (uint64_t)kLockedCache + kLockedCacheSize},
    };
    if (a >= kMem2 && e <= (uint64_t)kMem2 + g_mem2_size) return true;
    if (a >= overlay_base() && e <= (uint64_t)overlay_base() + kOverlaySize) return true;
    if (a >= g_heap_base && e <= (uint64_t)g_heap_base + g_heap_size) return true;
    for (const R& r : ranges)
        if (a >= r.b && e <= r.e) return true;
    return false;
}

uint32_t mem2_size() { return g_mem2_size; }

uint32_t sys_strdup(const char* s) {
    size_t n = strlen(s) + 1;
    uint32_t a = sys_alloc((uint32_t)n, 4);
    memcpy(host(a), s, n);
    return a;
}
}  // namespace mem

// Host pointer inside the guest space (Cemu-derived code hands Cafe pointers to memcpy).
void memory_commit_span(const void* ptr, size_t bytes) {
    if (!ptr || bytes == 0) return;
    mem::commit(mem::guest(ptr), bytes, true);
}
