// The game's data packs: see packfs.h. The index (tools/convert360/datapack.py writes it, little-endian):
//   0   "B360PAK1"
//   8   u32 version (1), u32 packs, u32 files, u32 name bytes, u32 alignment, u32 0
//   32  u64 each pack's size
//       16 bytes a file, sorted by the ASCII-lowercased path: u32 name offset, u16 name length, u16 pack,
//       u32 offset in the pack / alignment, u32 size
//       the paths, "content/Actor/Pack/X.sbactorpack" or "aoc/0010/...", as the game names them
// Lookups are a binary search in the lowercased order (the game's names differ from its requests in case); a
// directory is the run of paths it prefixes.
#include "packfs.h"

#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#if !defined(_WIN32)
#include <unistd.h>
#endif

#include <algorithm>
#include <mutex>

#include "log.h"

namespace packfs {
namespace {
constexpr size_t kHeader = 32, kEntry = 16;
constexpr size_t kReadPiece = 4u << 20;  // a read of more is made in pieces of this (the drive's other users get turns)

std::string g_root;          // the game folder, '/'-separated
std::vector<uint8_t> g_idx;  // the index file
uint32_t g_files = 0, g_align = 1;
const uint8_t* g_entries = nullptr;
const char* g_names = nullptr;
#if defined(_WIN32)
std::vector<FILE*> g_packs;
std::mutex g_read_lock;
#else
std::vector<int> g_packs;
#endif

uint32_t le16(const uint8_t* p) { return p[0] | (uint32_t)p[1] << 8; }
uint32_t le32(const uint8_t* p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
uint64_t le64(const uint8_t* p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

struct E {
    const char* name;
    uint32_t name_len, pack;
    uint64_t offset, size;
};
E entry(uint32_t i) {
    const uint8_t* p = g_entries + (size_t)i * kEntry;
    return {g_names + le32(p), le16(p + 4), le16(p + 6), (uint64_t)le32(p + 8) * g_align, le32(p + 12)};
}

char low(char c) { return (char)tolower((unsigned char)c); }

// the entry's lowercased path against q (lowercased): <0, 0, >0; with prefix, whether q begins it
int compare(uint32_t i, const std::string& q) {
    const E e = entry(i);
    const size_t n = std::min<size_t>(e.name_len, q.size());
    for (size_t k = 0; k < n; k++) {
        const unsigned char a = (unsigned char)low(e.name[k]), b = (unsigned char)q[k];
        if (a != b) return a < b ? -1 : 1;
    }
    return e.name_len < q.size() ? -1 : e.name_len > q.size() ? 1 : 0;
}
bool starts(uint32_t i, const std::string& q) {
    const E e = entry(i);
    if (e.name_len < q.size()) return false;
    for (size_t k = 0; k < q.size(); k++)
        if (low(e.name[k]) != q[k]) return false;
    return true;
}
uint32_t lower_bound(const std::string& q) {
    uint32_t lo = 0, hi = g_files;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (compare(mid, q) < 0) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

// a host path as the index names it, lowercased ("content/actor/..."), or false when it is not in a packed tree
bool rel_of(const std::string& host, std::string& rel) {
    if (g_packs.empty() || host.size() < g_root.size() + 1) return false;
    for (size_t k = 0; k < g_root.size(); k++) {
        const char c = host[k] == '\\' ? '/' : host[k];
        if (low(c) != low(g_root[k])) return false;
    }
    if (host[g_root.size()] != '/' && host[g_root.size()] != '\\') return false;
    rel.clear();
    for (size_t k = g_root.size() + 1; k < host.size(); k++) {
        const char c = host[k] == '\\' ? '/' : low(host[k]);
        if (c == '/' && (rel.empty() || rel.back() == '/')) continue;
        rel += c;
    }
    while (!rel.empty() && rel.back() == '/') rel.pop_back();
    auto top = [&](const char* t) {
        const size_t n = strlen(t);
        return rel.compare(0, n, t) == 0 && (rel.size() == n || rel[n] == '/');
    };
    return top("content") || top("aoc");
}
}  // namespace

void init(const std::string& game_root) {
    g_root = game_root;
    for (char& c : g_root)
        if (c == '\\') c = '/';
    while (!g_root.empty() && g_root.back() == '/') g_root.pop_back();
    const std::string idx = g_root + "/game.idx";
    FILE* f = fopen(idx.c_str(), "rb");
    if (!f) return;
    std::vector<uint8_t> data;
    uint8_t buf[1 << 16];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) data.insert(data.end(), buf, buf + n);
    fclose(f);
    if (data.size() < kHeader || memcmp(data.data(), "B360PAK1", 8) != 0 || le32(&data[8]) != 1) {
        LOG("packs: %s is not a botw360 pack index (version 1); the loose files are read", idx.c_str());
        return;
    }
    const uint32_t packs = le32(&data[12]), files = le32(&data[16]), names = le32(&data[20]), align = le32(&data[24]);
    const size_t need = kHeader + (size_t)packs * 8 + (size_t)files * kEntry + names;
    if (data.size() < need || !align || !packs) {
        LOG("packs: %s is cut short (%zu bytes of %zu)", idx.c_str(), data.size(), need);
        return;
    }
    g_idx = std::move(data);
    g_files = files;
    g_align = align;
    g_entries = g_idx.data() + kHeader + (size_t)packs * 8;
    g_names = (const char*)g_entries + (size_t)files * kEntry;
    uint64_t total = 0;
    for (uint32_t i = 0; i < packs; i++) {
        char name[32];
        snprintf(name, sizeof name, "/game.%03u", i);
        const std::string path = g_root + name;
#if defined(_WIN32)
        FILE* p = fopen(path.c_str(), "rb");
        const bool ok = p != nullptr;
#else
        const int p = ::open(path.c_str(), O_RDONLY);
        const bool ok = p >= 0;
#endif
        if (!ok) {
            LOG("packs: %s is missing; the loose files are read", path.c_str());
#if defined(_WIN32)
            for (FILE* q : g_packs) fclose(q);
#else
            for (int q : g_packs) ::close(q);
#endif
            g_packs.clear();
            return;
        }
        g_packs.push_back(p);
        total += le64(&g_idx[kHeader + (size_t)i * 8]);
    }
    LOG("packs: %u files of content and aoc in %u packs (%.2f GB), index %zu KB", files, packs, total / 1073741824.0,
        g_idx.size() >> 10);
}

bool active() { return !g_packs.empty(); }

bool covers(const std::string& host) {
    std::string rel;
    return rel_of(host, rel);
}

Info stat(const std::string& host) {
    Info info;
    std::string rel;
    if (!rel_of(host, rel)) return info;
    uint32_t i = lower_bound(rel);
    if (i < g_files && compare(i, rel) == 0) {
        info.found = true;
        info.size = entry(i).size;
        return info;
    }
    rel += '/';
    i = lower_bound(rel);
    if (i < g_files && starts(i, rel)) info.found = info.dir = true;
    return info;
}

bool list(const std::string& host, std::vector<Entry>& out) {
    out.clear();
    std::string rel;
    if (!rel_of(host, rel)) return false;
    rel += '/';
    uint32_t i = lower_bound(rel);
    if (i >= g_files || !starts(i, rel)) return false;
    for (; i < g_files && starts(i, rel); i++) {
        const E e = entry(i);
        const char* rest = e.name + rel.size();
        const size_t len = e.name_len - rel.size();
        const char* slash = (const char*)memchr(rest, '/', len);
        if (!slash) {
            out.push_back({std::string(rest, len), false, e.size});
            continue;
        }
        std::string child(rest, (size_t)(slash - rest));
        if (!out.empty() && out.back().dir && out.back().name.size() == child.size() &&
            std::equal(child.begin(), child.end(), out.back().name.begin(), [](char a, char b) { return low(a) == low(b); }))
            continue;  // a directory's paths are one run in the order
        out.push_back({std::move(child), true, 0});
    }
    return true;
}

int32_t open(const std::string& host) {
    std::string rel;
    if (!rel_of(host, rel)) return -1;
    const uint32_t i = lower_bound(rel);
    return i < g_files && compare(i, rel) == 0 ? (int32_t)i : -1;
}

uint64_t size(int32_t file) { return file >= 0 && (uint32_t)file < g_files ? entry((uint32_t)file).size : 0; }

size_t read(int32_t file, uint64_t pos, void* dst, size_t n) {
    if (file < 0 || (uint32_t)file >= g_files) return 0;
    const E e = entry((uint32_t)file);
    if (pos >= e.size) return 0;
    if (n > e.size - pos) n = (size_t)(e.size - pos);
    const uint64_t at = e.offset + pos;
    size_t done = 0;
#if defined(_WIN32)
    std::lock_guard<std::mutex> l(g_read_lock);
    FILE* f = g_packs[e.pack];
    if (_fseeki64(f, (__int64)at, SEEK_SET) != 0) return 0;
    done = fread(dst, 1, n, f);
#else
    const int fd = g_packs[e.pack];
    while (done < n) {
        const size_t want = std::min(n - done, kReadPiece);
        const ssize_t got = pread(fd, (uint8_t*)dst + done, want, (off_t)(at + done));
        if (got <= 0) break;
        done += (size_t)got;
    }
#endif
    return done;
}
}  // namespace packfs
