// Game constants the recompiled code reads from here (imm.h, tools/recomp/codegen.py IMM_PATCH).
//
// The resource heaps are the game's file cache: ResourceMgrTask makes each loaded file's heap in ForResourceL (files
// over 512 KB) or ForResourceS, and when one doesn't fit the arena frees cached files nobody holds and tries again
// (ksys::OverlayArena::makeDualHeap, zeldaret/botw). The Wii U's sizes fill most of its 1 GB. The console's layout B
// (mem.h) has 768 MB of address space for MEM2's heaps, where the game asks for a 950 MB root heap, so its fixed-size
// heaps start smaller there: less cache, more reloading.
//
// What has to fit (BOTW360_HEAP_WATCH on the test host's route, 330 s from boot into the game; notes/HANDOFF.md):
// - The root heap holds KingSystem (785.5 MB, its heaps fixed) and uking::frm::System, which takes what is left. Its
//   GameScene needs PlacementMgr + 70 MB (UiHeap 21.5, Terrain Scene 20, OpenWorldStage's other heaps 18, ...).
//   PlacementMgr is 90 MB (65-90 in the game's own variants); the route touched 35.5 MB of it.
// - StarterPackMgr's arena holds the bootup and title packs through the title screen: 121.4 MB peak (127.5 with the
//   DLC's AocMainField.pack). It lives in ForResourceL, whose peak with the 150 MB arena was 230.8 MB of 271; below
//   that the title's layouts no longer load and the boot stalls (L 222 with the 150 MB arena).
// - ForResourceS peaked at 113.3 MB of 148, SoundResource's Audio at 28.3 MB of 47.5.
// - StagePreActorCache is not a cache to trim: at 20 MB actor creation failed on the title stage (runB8).
// Layout B's defaults take 157.5 MB from KingSystem, so frm::System gets ~135.5 MB of a 768 MB root heap, and
// PlacementMgr 60 MB: GameScene needs ~130. BOTW360_STARTER_MB, BOTW360_RES_L_MB, BOTW360_RES_S_MB,
// BOTW360_COMPACTED_MB, BOTW360_SOUND_MB, BOTW360_PREACTOR_MB, BOTW360_HAVOK_MB and BOTW360_PLACEMENT_MB set them
// on either target.
#include "imm.h"

#include <stdlib.h>

#include "log.h"
#include "mem.h"
#include "switches.h"

extern "C" {
uint32_t botw360_imm[imm::kCount] = {0x1C000000u, 0xA0000000u, 0x09400000u, 0x10E00000u, 0x0EB00000u, 105u, 135u,
                                     0x09600000u, 0x02F80000u, 0x01600000u, 0x01E00000u, 85u, 75u};
}

namespace imm {
namespace {
// what a layout-B target starts with (MB), from the measurements above
constexpr uint32_t kBStarter = 132, kBResL = 230, kBResS = 88, kBCompacted = 62, kBSound = 34, kBPreActor = 22,
                   kBPlacement = 60;

uint32_t mb_switch(const char* name, uint32_t dflt, uint32_t lo, uint32_t hi) {
    const char* v = switches::get(name);
    if (!v || !*v) return dflt;
    const long n = strtol(v, nullptr, 10);
    return n < (long)lo ? lo : n > (long)hi ? hi : (uint32_t)n;
}
uint32_t min_u(uint32_t a, uint32_t b) { return a < b ? a : b; }
}  // namespace

void init() {
    botw360_imm[kOverlaySize] = mem::overlay_size();
    botw360_imm[kOverlayBase] = mem::overlay_base();
    const bool b = mem::layout_b();
    const uint32_t starter = mb_switch("BOTW360_STARTER_MB", b ? kBStarter : 150, 128, 150);
    const uint32_t res_l = mb_switch("BOTW360_RES_L_MB", b ? kBResL : 271, starter + 40, 271);
    const uint32_t res_s = mb_switch("BOTW360_RES_S_MB", b ? kBResS : 148, 16, 148);
    const uint32_t compacted = mb_switch("BOTW360_COMPACTED_MB", b ? kBCompacted : 105, 16, 135);
    const uint32_t sound = mb_switch("BOTW360_SOUND_MB", b ? kBSound : 0, 24, 47);  // 0: the game's 47.5 MB
    const uint32_t preactor = mb_switch("BOTW360_PREACTOR_MB", b ? kBPreActor : 22, 8, 22);
    const uint32_t placement = mb_switch("BOTW360_PLACEMENT_MB", b ? kBPlacement : 90, 40, 90);
    const uint32_t havok = mb_switch("BOTW360_HAVOK_MB", 30, 16, 30);
    botw360_imm[kResS] = res_s << 20;
    botw360_imm[kResL] = (res_l - 1) << 20;
    botw360_imm[kResLOther] = min_u(0x0EB00000u, (res_l - 1) << 20);
    botw360_imm[kCompactedMB] = compacted;
    botw360_imm[kCompactedOtherMB] = min_u(135, compacted);
    botw360_imm[kStarterPack] = starter << 20;
    if (sound) botw360_imm[kSound] = (sound << 20) - 0x3000u;
    botw360_imm[kPreActorCache] = preactor << 20;
    botw360_imm[kHavok] = havok << 20;
    botw360_imm[kPlacementMB] = placement - 5;
    botw360_imm[kPlacementOtherMB] = min_u(75, placement - 5);
    LOG("[imm] overlay arena %08x +%u MB; resource heaps L %u MB (StarterPackMgr %u), S %u MB, CompactedHeap(Main) "
        "%u MB; SoundResource %.1f MB, StagePreActorCache %u MB, HavokMainHeap %u MB, PlacementMgr %u MB",
        mem::overlay_base(), mem::overlay_size() >> 20, res_l, starter, res_s, compacted,
        (botw360_imm[kSound] + 0x3000u) / 1048576.0, preactor, havok, placement);
    if (b && mem::heap_size() < 0x30000000u)
        LOG("[imm] MEM2's heap is %u MB, short of the 768 MB these sizes are for: the game's frm::System gets %u MB less",
            mem::heap_size() >> 20, (0x30000000u - mem::heap_size()) >> 20);
}
}  // namespace imm
