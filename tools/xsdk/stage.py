"""Stage a console build: default.xex and code.pak into a folder 360convert has prepared, then check the folder.

    python -I tools\\xsdk\\stage.py <botw360 folder> [<build dir>] [--shaders <cache dir>]

<botw360 folder> is 360convert's output (data\\, user\\). <build dir> holds default.xex and, for a paged build,
code.pak (the functions left out of default.xex; it goes to data\\). Without <build dir> the folder is only checked.
<cache dir> is tools/shaders/v4x_precompile's output: its xsc-<version> folders (the compiled shaders, refused.txt)
go to user\\shaders, where vulkan4xenon looks for them.

The checks: every name in the folder fits FATX (42 characters), no file reaches FAT32's 4 GB limit, data\\ has the
game's code, meta and packs (tools/convert360/datapack.py; their index and sizes are checked) and no loose content.
Nothing in the folder is deleted.
"""
import os
import shutil
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "convert360"))
import datapack  # noqa: E402
import gamefiles  # noqa: E402

FAT32_MAX = 4 * 2**30 - 1


def copy_if_changed(src, dst):
    st = os.stat(src)
    try:
        dt = os.stat(dst)
        if dt.st_size == st.st_size and int(dt.st_mtime) == int(st.st_mtime):
            return False
    except FileNotFoundError:
        pass
    shutil.copyfile(src, dst + ".part")
    os.replace(dst + ".part", dst)
    os.utime(dst, (st.st_atime, st.st_mtime))
    return True


def check(folder):
    problems, files, total = [], 0, 0
    for dp, dn, fn in os.walk(folder):
        for n in dn + fn:
            if len(n) > gamefiles.FATX_MAX:
                problems.append(f"name longer than {gamefiles.FATX_MAX} characters (FATX): {os.path.join(dp, n)}")
        for n in fn:
            size = os.path.getsize(os.path.join(dp, n))
            files += 1
            total += size
            if size > FAT32_MAX:
                problems.append(f"file of 4 GB or more (FAT32): {os.path.join(dp, n)}")
    for need in ("data/code/U-King.rpx", "data/game.idx", "data/meta/meta.xml", "default.xex"):
        if not os.path.exists(os.path.join(folder, *need.split("/"))):
            problems.append(f"missing: {need}")
    for loose in ("content", "aoc"):
        if os.path.isdir(os.path.join(folder, "data", loose)):
            problems.append(f"data/{loose} is a loose copy the packs replace (360convert removes it)")
    if os.path.exists(os.path.join(folder, "data", "game.idx")):
        datapack.check(os.path.join(folder, "data"))
    return problems, files, total


def main(argv):
    if len(argv) < 1:
        raise SystemExit(__doc__)
    shaders = None
    if "--shaders" in argv:
        i = argv.index("--shaders")
        shaders = argv[i + 1]
        argv = argv[:i] + argv[i + 2:]
    folder = argv[0]
    build = argv[1] if len(argv) > 1 else None
    if build:
        xex = os.path.join(build, "default.xex")
        if not os.path.isfile(xex):
            raise SystemExit(f"stage: no default.xex in {build}")
        print(f"default.xex: {'copied' if copy_if_changed(xex, os.path.join(folder, 'default.xex')) else 'unchanged'}"
              f" ({os.path.getsize(xex) / 2**20:.1f} MB)")
        pak = os.path.join(build, "code.pak")
        if os.path.isfile(pak):
            dst = os.path.join(folder, "data", "code.pak")
            print(f"code.pak: {'copied' if copy_if_changed(pak, dst) else 'unchanged'}"
                  f" ({os.path.getsize(pak) / 2**20:.1f} MB)")
        else:
            print("code.pak: none in the build (a build without paging holds all its code in default.xex)")
    if shaders:
        for ver in sorted(os.listdir(shaders)):
            src = os.path.join(shaders, ver)
            if not (ver.startswith("xsc-") and os.path.isdir(src)):
                continue
            dst = os.path.join(folder, "user", "shaders", ver)
            os.makedirs(dst, exist_ok=True)
            names = os.listdir(src)
            copied = sum(copy_if_changed(os.path.join(src, n), os.path.join(dst, n)) for n in names)
            print(f"shaders {ver}: {len(names)} files, {copied} copied")
    problems, files, total = check(folder)
    print(f"{folder}: {files} files, {total / 2**30:.2f} GB")
    for p in problems:
        print("  " + p)
    if problems:
        raise SystemExit(f"stage: {len(problems)} problems")
    print("ok: every name fits FATX, no file reaches 4 GB")


if __name__ == "__main__":
    main(sys.argv[1:])
