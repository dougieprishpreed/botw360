# Building botw360

Everything game-derived is made from your own copy, on your machine, and stays out of git (`.gitignore`): `game/`
(your files and keys), `work/` (the merged game tree, the generated C++, test-host output), `deps/`.

## What you need

- Windows 10 or 11 with WSL 2, and a Linux distro with clang, cmake, ninja, rsync, git and python3.
- The xSDK toolchain (GCC 15.3 for `powerpc-xsdk-elf`) at `/opt/ctr360-xsdk/toolchain`, built with xSDK's
  `tools/toolchain/build.sh`. `XSDK_TOOLCHAIN` in `cmake/xsdk.cmake` points elsewhere if yours is somewhere else.
- Python 3.11 or later on Windows (for the recompiler and 360convert).
- The game: base game, update v208 and (optional) the DLC, decrypted (`360convert.cmd` can decrypt a disc image).

## 1. The game's files

    python -I tools\convert360\gamefiles.py link <base> <update v208> [<dlc>] work\game

makes `work/game` as a tree of hard links (no copies) with `code/`, `content/`, `meta/` and `aoc/`, and checks that
`code/U-King.rpx` is v208's.

## 2. Recompile

    python -I tools\recompile.py work\game\code\U-King.rpx work\generated

writes `work/generated` (about 750 MB). `BOTW360_LOCALS=0` turns locals mode off (docs/ARCHITECTURE.md).

## 3. The test host

    wsl -d <distro> -- bash /mnt/<path to botw360>/tools/build.sh host -j6

builds `/opt/botw360-xsdk/build-host/botw360` (about two hours the first time; units only rebuild when they change).
Run it headless:

    /opt/botw360-xsdk/build-host/botw360 --game <botw360>/work/game --user <dir> --seconds 120 --mute

Its log goes to `runtime.log` in the current folder (or `$BOTW360_LOG`); `<dir>/cover.bin` records which guest
functions ran.

## 4. The console

    wsl -d <distro> -- bash /mnt/<path to botw360>/tools/xsdk/fetch_deps.sh

fetches xSDK and vulkan4xenon at their pinned commits, applies `tools/xsdk/patches/` and builds both. Then generate a
console set from a test-host run's coverage: the functions that ran, and what they call, go in `default.xex`; the
rest go to `code.pak`, which the console loads a module of at a time when the game first calls into it
(docs/ARCHITECTURE.md, "Code size"):

    set BOTW360_LOCALS=1
    set BOTW360_RESIDENT=<dir>\cover.bin
    set BOTW360_PAGED=1
    python -I tools\recompile.py work\game\code\U-King.rpx work\generated-console
    wsl -d <distro> -- env BOTW360_GEN=generated-console bash /mnt/<path to botw360>/tools/build.sh xsdk -j6

The build ends with `image_check.py` (it fails when the image would end past what the console starts),
`/opt/botw360-xsdk/build-xsdk-generated-console/default.xex` and, beside it, `code.pak`. Its modules are
compiled from `work/generated-console/cold` (about 600 MB of C++), so it is the long part;
`BOTW360_CMAKE_ARGS=-DBOTW360_CODEPAK=OFF` leaves it out, for a quicker check of `default.xex` alone. `tools/build.sh
xsdk --runtime-only` builds the runtime alone, as a check of the console platform layer.

## 5. The shader cache

The console compiles a shader it does not find in its cache, which for BotW's larger shaders takes minutes, so the
cache is made on the PC:

1. A test-host run with the renderer and `BOTW360_SPIRV_DUMP=1` saves every shader it meets as SPIR-V in
   `<user>/spirv` (docs/ARCHITECTURE.md, "The test host"). The further the route goes, the more shaders it holds.
2. `tools/shaders/build_v4x_precompile.sh` builds `v4x_precompile` against the PC build of the same xsc sources the
   console has.
3. `v4x_precompile <spirv folder> /opt/botw360-xsdk/shader-cache --threads 6` compiles them (about 6 minutes for 600
   shaders). A second run compiles only the new ones and skips those listed in `refused.txt`.

## 6. On the console

Run `360convert.cmd` for the drive's `botw360` folder (it packs the game into `data/game.*`), then

    python -I tools\xsdk\stage.py <the botw360 folder> \\wsl$\<distro>\opt\botw360-xsdk\build-xsdk-generated-console --shaders \\wsl$\<distro>\opt\botw360-xsdk\shader-cache

puts `default.xex` beside `data/` and `user/`, `code.pak` in `data/` and the shader cache in `user/shaders`, and
checks the packs and that every name fits the console's drive (FATX: 42 characters). Start `default.xex`.
`default.log` beside it, and the status screen, show how far it got.
