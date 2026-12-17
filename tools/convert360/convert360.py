"""360convert: prepares your own copy of The Legend of Zelda: Breath of the Wild (Wii U) for botw360 on the Xbox 360.

360convert.cmd runs this. It asks for (a file dialog, a folder dialog, or the command line):
  1. the game: your disc image (.wux or .wud), or a folder holding its decrypted code/, content/ and meta/;
  2. update v208 (title 0005000E101C9400, game version 1.5.0), decrypted: required, the port's code is this version;
  3. the DLC (0005000C101C9400), decrypted: optional (Cancel skips it);
  4. where to put it: the folder that holds (or will hold) default.xex, normally the USB drive's botw360 folder.
It writes there
  data/code, data/meta     the update's (U-King.rpx is checked against the version the port was built for)
  data/game.idx, game.000, ...
                           the game's content (the update's files where it has them) and the DLC's, packed into a
                           few files under 2 GB (datapack.py): 53,000 loose files copy to a USB drive for hours and
                           are slow to open on the console. The DLC's voices in languages the USA release cannot
                           choose are left out.
  user/                    saves and logs (made once, never cleared)
A run again copies only what changed and keeps packs made from the same files. Loose content and aoc folders an
earlier 360convert wrote are removed once the packs are made.

A disc image is decrypted with Maschell's JWUDTool (github.com/Maschell/JWUDTool, GPL-3.0; not part of botw360), which
needs Java 8 or later. Put JWUDTool-0.4.jar beside 360convert.cmd or the image, and the keys beside the image:
common.key (the Wii U common key) and game.key (the disc's key), each 16 bytes or 32 hex digits. Nothing is downloaded.

    360convert.cmd [GAME] [UPDATE] [DLC|-] [OUT] [--no-pause]
"""
import ctypes
import glob
import os
import shutil
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import datapack  # noqa: E402
import gamefiles  # noqa: E402

BASE_TITLE = "00050000101C9400"


# ---- dialogs ------------------------------------------------------------------------------------------------------
def choose_file(title, filt):
    class OPENFILENAMEW(ctypes.Structure):
        _fields_ = [("lStructSize", ctypes.c_uint32), ("hwndOwner", ctypes.c_void_p), ("hInstance", ctypes.c_void_p),
                    ("lpstrFilter", ctypes.c_wchar_p), ("lpstrCustomFilter", ctypes.c_wchar_p),
                    ("nMaxCustFilter", ctypes.c_uint32), ("nFilterIndex", ctypes.c_uint32),
                    ("lpstrFile", ctypes.c_wchar_p), ("nMaxFile", ctypes.c_uint32),
                    ("lpstrFileTitle", ctypes.c_wchar_p), ("nMaxFileTitle", ctypes.c_uint32),
                    ("lpstrInitialDir", ctypes.c_wchar_p), ("lpstrTitle", ctypes.c_wchar_p),
                    ("Flags", ctypes.c_uint32), ("nFileOffset", ctypes.c_uint16), ("nFileExtension", ctypes.c_uint16),
                    ("lpstrDefExt", ctypes.c_wchar_p), ("lCustData", ctypes.c_void_p), ("lpfnHook", ctypes.c_void_p),
                    ("lpTemplateName", ctypes.c_wchar_p), ("pvReserved", ctypes.c_void_p),
                    ("dwReserved", ctypes.c_uint32), ("FlagsEx", ctypes.c_uint32)]
    buf = ctypes.create_unicode_buffer(1024)
    ofn = OPENFILENAMEW()
    ofn.lStructSize = ctypes.sizeof(OPENFILENAMEW)
    ofn.lpstrFilter = filt
    ofn.nFilterIndex = 1
    ofn.lpstrFile = ctypes.cast(buf, ctypes.c_wchar_p)
    ofn.nMaxFile = len(buf)
    ofn.lpstrTitle = title
    ofn.Flags = 0x00001000 | 0x00000800 | 0x00080000 | 0x00000008  # file and path must exist, explorer, keep cwd
    if not ctypes.windll.comdlg32.GetOpenFileNameW(ctypes.byref(ofn)):
        return None
    return buf.value


def choose_folder(title):
    class BROWSEINFOW(ctypes.Structure):
        _fields_ = [("hwndOwner", ctypes.c_void_p), ("pidlRoot", ctypes.c_void_p), ("pszDisplayName", ctypes.c_wchar_p),
                    ("lpszTitle", ctypes.c_wchar_p), ("ulFlags", ctypes.c_uint32), ("lpfn", ctypes.c_void_p),
                    ("lParam", ctypes.c_void_p), ("iImage", ctypes.c_int)]
    shell32, ole32 = ctypes.windll.shell32, ctypes.windll.ole32
    ole32.CoInitialize(None)
    name = ctypes.create_unicode_buffer(260)
    bi = BROWSEINFOW()
    bi.pszDisplayName = ctypes.cast(name, ctypes.c_wchar_p)
    bi.lpszTitle = title
    bi.ulFlags = 0x0001 | 0x0040  # file-system folders only, the new dialog (with "Make New Folder")
    shell32.SHBrowseForFolderW.restype = ctypes.c_void_p
    pidl = shell32.SHBrowseForFolderW(ctypes.byref(bi))
    if not pidl:
        return None
    path = ctypes.create_unicode_buffer(1024)
    ok = shell32.SHGetPathFromIDListW(ctypes.c_void_p(pidl), path)
    ole32.CoTaskMemFree(ctypes.c_void_p(pidl))
    return path.value if ok else None


def ask(prompt, picker):
    print(prompt)
    try:
        got = picker()
    except (AttributeError, OSError):  # no dialogs (not Windows): typed instead
        got = input("  path: ").strip().strip('"') or None
    print("  ->", got or "(none)")
    return got


# ---- the disc image -----------------------------------------------------------------------------------------------
def read_key(path):
    data = open(path, "rb").read()
    if len(data) == 16:
        return data.hex().upper()
    text = data.decode("ascii", "ignore").strip()
    if len(text) == 32 and all(c in "0123456789abcdefABCDEF" for c in text):
        return text.upper()
    raise SystemExit(f"360convert: {path} holds no 16-byte key (16 bytes, or 32 hex digits)")


def find_one(patterns, dirs):
    for d in dirs:
        for p in patterns:
            hits = sorted(glob.glob(os.path.join(d, p)))
            if hits:
                return hits[0]
    return None


def decrypt_image(image, work):
    """Decrypts the image's game partition with JWUDTool into work/; returns the folder holding code/ content/ meta/."""
    dirs = [os.path.dirname(os.path.abspath(image)), os.path.dirname(HERE), HERE, os.getcwd()]
    jar = find_one(["JWUDTool*.jar"], dirs)
    if not jar:
        raise SystemExit("360convert: JWUDTool-0.4.jar not found beside the image or 360convert.cmd "
                         "(github.com/Maschell/JWUDTool releases)")
    java = shutil.which("java")
    if not java:
        raise SystemExit("360convert: Java is needed to decrypt the image (java.com, version 8 or later)")
    common = find_one(["common.key"], dirs)
    disc = find_one(["game.key", "disc.key", "*.key"], [os.path.dirname(os.path.abspath(image))])
    if disc and common and os.path.samefile(disc, common):
        disc = None
    if not common or not disc:
        raise SystemExit("360convert: put common.key (the Wii U common key) and game.key (the disc's key) beside the "
                         "image")
    out = os.path.join(work, "decrypted")
    print(f"Decrypting {os.path.basename(image)} with {os.path.basename(jar)} (about 10 minutes)...")
    cmd = [java, "-jar", jar, "-commonkey", read_key(common), "-titleKey", read_key(disc), "-in", image, "-out", out,
           "-decrypt"]
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
    with open(os.path.join(work, "jwudtool.log"), "w", encoding="utf-8") as f:
        f.write(r.stdout)
    hits = [d for d in glob.glob(os.path.join(out, "GM" + BASE_TITLE + "*")) if os.path.isdir(os.path.join(d, "code"))]
    if r.returncode != 0 or not hits:
        raise SystemExit(f"360convert: JWUDTool failed (exit {r.returncode}); its output is in "
                         f"{os.path.join(work, 'jwudtool.log')}")
    return hits[0]


# ---- copying ------------------------------------------------------------------------------------------------------
def copy_tree(files, out):
    total = sum(os.path.getsize(src) for src in files.values())
    done = copied = 0
    t0 = last = time.time()
    longs = set()
    for rel, src in sorted(files.items()):
        disk, changed = gamefiles.fatx_rel(rel)
        longs.update(changed)
        dst = os.path.join(out, disk.replace("/", os.sep))
        st = os.stat(src)
        try:
            dt = os.stat(dst)
            same = dt.st_size == st.st_size and int(dt.st_mtime) >= int(st.st_mtime)
        except FileNotFoundError:
            same = False
        if not same:
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copyfile(src, dst + ".part")
            os.replace(dst + ".part", dst)
            os.utime(dst, (st.st_atime, st.st_mtime))
            copied += 1
        done += st.st_size
        if time.time() - last > 2:
            last = time.time()
            rate = done / max(last - t0, 1e-3) / 2**20
            print(f"\r  {done / 2**30:5.1f} of {total / 2**30:.1f} GB ({rate:.0f} MB/s)   ", end="", flush=True)
    print(f"\r  {total / 2**30:.1f} GB in {len(files)} files ({copied} copied)                    ")
    # the full names of the ones stored shortened for FATX (gamefiles.fatx_name), when there are any
    names = os.path.join(out, gamefiles.LONGNAMES)
    if longs:
        with open(names, "w", encoding="utf-8", newline="\n") as f:
            f.writelines(n + "\n" for n in sorted(longs))
        print(f"  {len(longs)} names longer than {gamefiles.FATX_MAX} characters stored shortened (FATX)")
    elif os.path.exists(names):
        os.remove(names)


def remove_loose(data):
    """The loose content and aoc folders an earlier 360convert wrote, now in the packs."""
    for name in ("content", "aoc"):
        path = os.path.join(data, name)
        if os.path.isdir(path):
            print(f"  removing the loose {name} folder an earlier run wrote (now in the packs)")
            shutil.rmtree(path)


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    print("360convert for botw360: your own Breath of the Wild for the Xbox 360 port\n")
    game = args[0] if len(args) > 0 else ask(
        "1. The game: your disc image (.wux or .wud). Cancel to pick a decrypted game folder instead.",
        lambda: choose_file("Breath of the Wild: your disc image",
                            "Wii U disc image (*.wux;*.wud)\0*.wux;*.wud\0All files\0*.*\0\0"))
    if not game:
        game = ask("   The decrypted game folder (holding code, content and meta)",
                   lambda: choose_folder("Breath of the Wild: the decrypted game folder (code, content, meta)"))
    update = args[1] if len(args) > 1 else ask(
        "2. Update v208 (1.5.0), decrypted: the folder holding code, content and meta",
        lambda: choose_folder("Breath of the Wild update v208 (0005000E101C9400): code, content, meta"))
    dlc = args[2] if len(args) > 2 else ask(
        "3. The DLC, decrypted (optional: Cancel to go without)",
        lambda: choose_folder("Breath of the Wild DLC (0005000C101C9400): content (Cancel: none)"))
    if dlc == "-":
        dlc = None
    out = args[3] if len(args) > 3 else ask(
        "4. Where default.xex is (or will be): the botw360 folder on your USB drive",
        lambda: choose_folder("The botw360 folder (where default.xex goes)"))
    if not game or not update or not out:
        raise SystemExit("360convert: the game, update v208 and the output folder are needed")

    gamefiles.check_title(update, "update")
    sha = gamefiles.rpx_sha256(update)
    if sha != gamefiles.V208_RPX_SHA256:
        raise SystemExit(f"360convert: {update}\\code\\U-King.rpx is not update v208's (sha256 {sha}); "
                         "botw360 is built for v208 (1.5.0)")
    if dlc:
        gamefiles.check_title(dlc, "DLC")
    os.makedirs(out, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="360convert-", dir=out) as work:
        base = game
        if os.path.isfile(game):
            base = decrypt_image(game, work)
        gamefiles.check_title(base, "game")
        files = gamefiles.merged(base, update, dlc)
        data = os.path.join(out, "data")
        loose = {rel: src for rel, src in files.items() if not rel.startswith(datapack.TREES)}
        print(f"Copying the game's code and metadata to {data}")
        copy_tree(loose, data)
        print(f"Packing the game's content{' and the DLC' if dlc else ''} into {data}")
        datapack.build(files, data, skip=datapack.unreachable_voice)
        remove_loose(data)
    os.makedirs(os.path.join(out, "user"), exist_ok=True)
    with open(os.path.join(out, "README.txt"), "w", encoding="utf-8") as f:
        f.write("botw360: Breath of the Wild for the Xbox 360, prepared by 360convert from your own copy.\n"
                "default.xex goes beside data\\ and user\\ (README.md in the botw360 sources says how to build it).\n"
                "Copy this folder to the console's drive. user\\ holds saves and logs.\n")
    print("\nDone. Put default.xex beside data\\ and copy the folder to your console's drive.")


if __name__ == "__main__":
    try:
        main()
    finally:
        if "--no-pause" not in sys.argv and sys.stdin and sys.stdin.isatty():
            input("\nPress Enter to close.")
