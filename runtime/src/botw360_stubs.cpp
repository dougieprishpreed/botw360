// Stand-ins for BotW-Native subsystems botw360 does not carry (yet): the PC mod/graphic-pack overlay,
// the benchmark harness and Cemu's GPU buffer cache. Each keeps the behaviour of "feature absent".
#include <stdint.h>
#include <stdio.h>

#include <string>

#include "bench/bench.h"
#include "coreinit/mods.h"
#include "ppc.h"

#if defined(BOTW360_COVERAGE)
extern "C" uint8_t g_cover[PPC_COVER_BYTES];
uint8_t g_cover[PPC_COVER_BYTES];
#endif

namespace bench {
void on_swap() {}
}  // namespace bench

// Cemu's buffer cache re-uploads GPU buffers the CPU flushed; nothing is cached while nothing is drawn.
void LatteBufferCache_notifyDCFlush(uint32_t, uint32_t) {}

namespace mods {
namespace {
bool starts_with(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }
}  // namespace
// No overlay: every guest path falls through to the game data.
Query query(const std::string&) { return {}; }
ListStatus list_dir(const std::string&, std::vector<DirItem>&) { return ListStatus::NotVolume; }
bool read_only_volume(const std::string& g) {
    return starts_with(g, "/vol/content") || starts_with(g, "/vol/code") || starts_with(g, "/vol/meta") ||
           starts_with(g, "/vol/aoc");
}
void note_opened(const std::string&) {}
FILE* fopen_utf8(const std::string& p, const char* mode) { return fopen(p.c_str(), mode); }
bool dlc_ready() { return false; }
uint64_t aoc_title_id() { return 0; }
std::string aoc_mount_path() { return {}; }
bool owns_content(uint16_t) { return false; }
}  // namespace mods
