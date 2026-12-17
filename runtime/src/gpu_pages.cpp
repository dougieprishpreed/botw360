#include "gpu_pages.h"

#include <stdio.h>

#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "log.h"
#include "mem.h"
#include "switches.h"

namespace gpu_pages {
namespace {
constexpr uint32_t kPage = 4096, kPages = 1u << 20;
// what a page was given to the GPU as: 0 nothing, 1 vertex data, 2 texture, 3 shader, 4 index data; 5 a file's bytes
std::vector<uint8_t> g_kind;
std::vector<uint32_t> g_hash;
std::mutex g_mu;
uint64_t g_noted[6];
std::unordered_set<uint64_t> g_seen;  // ranges marked since the last report

bool enabled() {
    static const bool on = switches::on("BOTW360_GPU_PAGES");
    return on;
}

uint32_t page_hash(uint32_t page) {
    const uint64_t* q = (const uint64_t*)mem::host(page * kPage);
    uint64_t h = 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < 512; i++) h = (h ^ q[i]) * 0xFF51AFD7ED558CCDull;
    return (uint32_t)(h ^ (h >> 32));
}
}  // namespace

void add(uint8_t kind, uint32_t addr, uint32_t size) {
    if (!mem::readable(addr, size)) return;  // GX2InitTextureRegs may run before the image pointer is set
    const uint64_t end = (uint64_t)addr + size;
    const uint32_t first = (addr + kPage - 1) / kPage, last = (uint32_t)(end / kPage);  // whole pages only
    if (g_kind.empty()) {
        g_kind.assign(kPages, 0);
        g_hash.assign(kPages, 0);
    }
    for (uint32_t p = first; p < last && p < kPages; p++) {
        if (g_kind[p] == kind) continue;
        if (!g_kind[p]) g_noted[kind] += kPage;
        g_kind[p] = kind;
        g_hash[p] = page_hash(p);
    }
}

void note(uint32_t flags, uint32_t addr, uint32_t size) {
    if (!enabled() || !size || size > (64u << 20)) return;
    const uint8_t kind = (flags & 2) ? 2 : (flags & 1) ? 1 : (flags & 8) ? 3 : 0;
    if (!kind) return;
    std::lock_guard<std::mutex> l(g_mu);
    add(kind, addr, size);
}

void mark_file(uint32_t addr, uint32_t size) {
    if (!enabled() || !addr || !size) return;
    std::lock_guard<std::mutex> l(g_mu);
    add(5, addr, size);
}

void mark(int kind, uint32_t addr, uint32_t size) {
    if (!enabled() || !addr || !size || size > (64u << 20)) return;
    std::lock_guard<std::mutex> l(g_mu);
    if (!g_seen.insert(((uint64_t)addr << 32) | size).second) return;
    add((uint8_t)kind, addr, size);
}

void report() {
    if (!enabled() || g_kind.empty()) return;
    std::lock_guard<std::mutex> l(g_mu);
    g_seen.clear();
    uint64_t same[6] = {}, changed = 0;
    for (uint32_t p = 0; p < kPages; p++) {
        if (!g_kind[p]) continue;
        if (page_hash(p) == g_hash[p])
            same[g_kind[p]] += kPage;
        else {
            changed += kPage;
            g_kind[p] = 0;  // reused for something else since
        }
    }
    const double M = 1048576.0;
    LOG("[gpu-pages] still as given to the GPU: textures %.1f MB, vertices %.1f MB, indices %.1f MB, shaders %.1f MB; "
        "as read from files %.1f MB (%.1f MB reused since; given in all: textures %.1f, vertices %.1f, indices %.1f, "
        "shaders %.1f, file reads %.1f MB)",
        same[2] / M, same[1] / M, same[4] / M, same[3] / M, same[5] / M, changed / M, g_noted[2] / M, g_noted[1] / M,
        g_noted[4] / M, g_noted[3] / M, g_noted[5] / M);
}
void dump(const char* path) {
    std::lock_guard<std::mutex> l(g_mu);
    struct R { const char* ext; uint32_t b, n; };
    const R rs[] = {{".mem2", mem::kMem2, mem::mem2_size()}, {".ovl", mem::overlay_base(), mem::kOverlaySize},
                    {".heap", mem::heap_base(), mem::heap_size()}};
    for (const R& r : rs) {
        if (!r.n) continue;
        std::string f = std::string(path) + r.ext;
        if (FILE* o = fopen(f.c_str(), "wb")) {
            fwrite(mem::host(r.b), 1, r.n, o);
            fclose(o);
        }
    }
    std::string f = std::string(path) + ".kind";
    if (FILE* o = fopen(f.c_str(), "wb")) {
        if (!g_kind.empty()) fwrite(g_kind.data(), 1, g_kind.size(), o);
        fclose(o);
    }
    LOG("[gpu-pages] guest memory dumped to %s.*", path);
}
}  // namespace gpu_pages
