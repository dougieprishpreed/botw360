# botw360

The Legend of Zelda: Breath of the Wild (Wii U, version 1.5.0) recompiled for the Xbox 360, built with the open-source
[xSDK](https://github.com/xenosworks/xsdk) and vulkan4xenon (no Microsoft XDK).

## Status

Early research. The game's PowerPC code (201,784 functions) is translated to C++ and builds for a Linux test host and
for the console. The renderer draws the game's frames on the test host; on the console it has not been seen running
yet. It is not playable.

## What you need

- An Xbox 360 that runs homebrew, and a USB drive with about 15 GB free.
- Your own copy of the game: the Wii U disc image (`.wux` or `.wud`) with its keys, or the game already decrypted,
  plus update v208 (1.5.0) decrypted. The DLC is optional.
- To decrypt a disc image: Java 8 or later and JWUDTool 0.4 (github.com/Maschell/JWUDTool), beside `360convert.cmd`.
- A `default.xex` you built yourself (docs/BUILDING.md).

## Preparing the game

1. Run `360convert.cmd`. It asks for the disc image (or the decrypted game folder), then the update v208 folder, the DLC
   folder (Cancel skips it), and the folder to put everything in. The game's files go into a few large packs
   (`data\game.000` and on, with `data\game.idx`), which copy to a USB drive quickly and load quickly on the console.
2. Put `default.xex` in the same folder, beside `data` and `user`, the `code.pak` your build made in `data`, and the
   shader cache in `user\shaders` (`tools\xsdk\stage.py` does all three and checks the folder).
3. Start `default.xex` from your homebrew launcher.

The log (`default.log` beside `default.xex`; the run before keeps `default.prev.log`) says how far it got. A report of what happened is welcome on the issue
tracker, with that log attached.

## Acknowledgements

- The authors of BotW-Native / BotW Recompiled, whose recompiler and Wii U runtime this port starts from.
- The Cemu project's authors, for the Wii U emulator whose research and GPU address code this port uses.
- The authors of xSDK and vulkan4xenon, which make Xbox 360 homebrew possible without Microsoft's SDK.
- The authors of XenonRecomp, whose register handling the code generator follows.
- The zeldaret/botw decompilation project, whose reconstructed sources explain the game's heaps and resource cache.
- The authors of JWUDTool, which `360convert` uses to decrypt a disc image.
- Nintendo, for Breath of the Wild.

THIRD_PARTY.md has the licences.

Build botw360 from your own game and keep it to yourself: the repository holds no game data, and a built `default.xex`
contains code translated from the game. botw360 is not affiliated with or endorsed by Nintendo or Microsoft.
