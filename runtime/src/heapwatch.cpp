// BOTW360_HEAP_WATCH=1 (diagnostic): the game's sead heap tree, sampled every 250 ms. For each ExpHeap the used bytes
// (size less its free blocks) and their peak are kept; heapwatch::report() logs every heap of 1 MB or more with its
// size, use now and peak use. It is how the resource heap trims (imm.cpp) were sized: touched pages overstate what a
// heap needs (freed blocks stay touched) and understate it where the GPU, which skips draws here, writes.
//
// Layouts (v208, read from heap dumps): sead::Heap +0x0C vtable, +0x10 name (char*), +0x20 size, +0x28 child list
// head {prev, next}, +0x30 child count, +0x34 node offset in the child. sead::ExpHeap +0x98 free list head, +0xA0
// free block count; a block is {prev, next, u16 magic, u16 alignment, u32 size}. sead::HeapMgr's root heaps:
// count at 0x10549724, array pointer at 0x1054972C.
#include "heapwatch.h"

#include <stdint.h>
#include <string.h>

#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include "log.h"
#include "mem.h"
#include "switches.h"

namespace heapwatch {
namespace {

constexpr uint32_t kRootCount = 0x10549724u, kRootArray = 0x1054972Cu;
constexpr uint32_t kExpHeapVtable = 0x10260D2Cu;

struct Stat {
    uint32_t size = 0, used = 0, peak = 0;
    bool exp = false;
    int depth = 0;
};
std::mutex g_lock;
std::map<std::string, Stat> g_stats;  // key: "parent/name"
bool g_on = false;

uint32_t rd(uint32_t a) { return mem::readable(a, 4) ? mem::r32(a) : 0; }

std::string name_at(uint32_t p) {
    std::string s;
    for (uint32_t i = 0; p && i < 63 && mem::readable(p + i, 1); i++) {
        char c = (char)mem::r8(p + i);
        if (!c) break;
        s += (c >= 32 && c < 127) ? c : '?';
    }
    return s.empty() ? std::string("?") : s;
}

void walk(uint32_t h, const std::string& parent, int depth) {
    if (!h || depth > 10 || !mem::readable(h, 0xB8)) return;
    const uint32_t vt = rd(h + 0x0C), size = rd(h + 0x20);
    const std::string key = parent + "/" + name_at(rd(h + 0x10));
    Stat& st = g_stats[key];
    st.size = size;
    st.depth = depth;
    if (vt == kExpHeapVtable) {
        st.exp = true;
        uint64_t free = 0;
        const uint32_t head = h + 0x98, n = rd(h + 0xA0);
        uint32_t node = rd(head + 4);
        for (uint32_t i = 0; i < n && node && node != head; i++) {
            free += rd(node + 0x0C);
            node = rd(node + 4);
        }
        st.used = free < size ? size - (uint32_t)free : 0;
        if (st.used > st.peak) st.peak = st.used;
    }
    const uint32_t head = h + 0x28, count = rd(h + 0x30), off = rd(h + 0x34);
    uint32_t node = rd(head + 4);
    for (uint32_t i = 0; i < count && i < 4096 && node && node != head; i++) {
        walk(node - off, key, depth + 1);
        node = rd(node + 4);
    }
}

void sample() {
    const uint32_t n = rd(kRootCount), arr = rd(kRootArray);
    if (!n || n > 8 || !arr) return;
    std::lock_guard<std::mutex> g(g_lock);
    for (uint32_t i = 0; i < n; i++) walk(rd(arr + 4 * i), "", 0);
}

}  // namespace

void start() {
    if (!switches::on("BOTW360_HEAP_WATCH")) return;
    g_on = true;
    std::thread([] {
        for (;;) {
            sample();
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
    }).detach();
}

void report() {
    if (!g_on) return;
    std::lock_guard<std::mutex> g(g_lock);
    LOG("[heapwatch] heaps of 1 MB or more: size, used now, peak used (MB; ExpHeaps only for use)");
    for (auto& [k, st] : g_stats) {
        if (st.size < (1u << 20)) continue;
        if (st.exp)
            LOG("[heapwatch] %8.2f %8.2f %8.2f  %s", st.size / 1048576.0, st.used / 1048576.0, st.peak / 1048576.0,
                k.c_str());
        else
            LOG("[heapwatch] %8.2f        -        -  %s", st.size / 1048576.0, k.c_str());
    }
}

}  // namespace heapwatch
