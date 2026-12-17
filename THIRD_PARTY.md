# Third-party code and credits

botw360 contains no game data. Everything game-derived (the RPX, the generated C++, the built XEX, the converted
files) is made on the user's machine from their own copy and is ignored by git.

## In this repository

| What | Where | Licence |
|---|---|---|
| BotW-Native / BotW Recompiled: the recompiler (analysis, PowerPC to C++ code generation) and the Wii U runtime (coreinit, GX2, the Latte command processor's structures, input, audio, the loader) this port starts from | `tools/recomp/`, `tools/recompile.py`, `runtime/` (files say where they derive from it) | MIT, `runtime/LICENSE.BotW-Native.txt` (Copyright (c) 2026 Ishaan Kalra) |
| Cemu: the Wii U GPU's address library (surface tiling) and compatibility types, through BotW-Native | `runtime/src/latte/addrlib/`, `runtime/src/compat/` | MPL-2.0, `runtime/LICENSE.MPL-2.0.txt`; these files stay under MPL-2.0 |
| XenonRecomp (hedge-dev): the approach of keeping registers the ABI never carries between functions in C locals | `tools/recomp/codegen.py` (`Generator.localize`) | MIT; the approach only, no code copied |
| zeldaret/botw (the Breath of the Wild decompilation): how the game's heaps, OverlayArena and StarterPackMgr work, consulted to size the console's heaps | `runtime/src/imm.cpp`, `runtime/src/heapwatch.cpp` | reference only, no code copied |
| forever360 (this project's sibling): the console platform layer's demand-commit fault handler and memory reservation, the xSDK patch queue and the record-form launcher | `runtime/platform/xsdk/`, `tools/xsdk/` | the user's own |

## Fetched at build time (not in the repository)

| What | Pinned | Licence |
|---|---|---|
| xSDK | xenosworks/xsdk 9e6de98, with `tools/xsdk/patches/` | MIT (Copyright (c) 2026 Mena) |
| vulkan4xenon | 2901d33 | MIT (Copyright (c) 2026 Mena) |
| zlib | v1.3.1 | zlib licence |

## Used by 360convert, not distributed

| What | Licence |
|---|---|
| JWUDTool (Maschell), decrypts a Wii U disc image when the player has one | GPL-3.0; the player downloads it themselves |
