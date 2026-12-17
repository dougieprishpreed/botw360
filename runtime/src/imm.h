// Game constants the recompiled code takes from the runtime instead of its own instructions
// (tools/recomp/codegen.py IMM_PATCH): where the overlay arena's heap goes and how big the cache heaps are.
// Set once, before the game starts (imm::init, called by mem::init).
#pragma once
#include <stdint.h>

extern "C" uint32_t botw360_imm[];

namespace imm {
enum : int {
    kOverlaySize,      // the overlay arena's heap (the game: 448 MB at 0xA0000000)
    kOverlayBase,
    kResS,             // ForResourceS, bytes (148 MB)
    kResL,             // ForResourceL, bytes less 1 MB (the game: 0x10E00000, then +2 MB -1 MB: 271 MB)
    kResLOther,        // the same in the game's other memory setting (0x0EB00000: 236 MB)
    kCompactedMB,      // CompactedHeap(Main), MB (105)
    kCompactedOtherMB, // the same in the game's other memory setting (135)
    kStarterPack,      // StarterPackMgr's arena in ForResourceL, bytes (150 MB): the bootup and title packs
    kSound,            // SoundResource, bytes less 0x3000 (the game adds it: 47.5 MB)
    kPreActorCache,    // StagePreActorCache, bytes (22 MB)
    kHavok,            // HavokMainHeap, bytes (30 MB)
    kPlacementMB,      // PlacementMgr, MB less 5 (85: the game adds 5, and takes 15 off under one of its flags)
    kPlacementOtherMB, // the same in the game's smaller stage setting (75)
    kCount
};
void init();
}  // namespace imm
