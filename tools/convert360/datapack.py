"""botw360's data packs: the game's content/ and aoc/ (about 53,000 files) in a few large files.

The console reads them through one index (runtime/src/coreinit/packfs.cpp): opening a file is a search in memory, and
reading it is one read of a pack at its place. Loose, each file is a directory search on the USB drive and reads in
small pieces, and copying the folder to the drive takes hours; packed, it is a handful of large files.

    data/game.idx        the index: every file's path, pack, place and size
    data/game.000 ...    the packs, each under 2 GB (FAT32 takes files under 4 GB; the console's file offsets are
                         32-bit), each file starting on a 2 KB boundary, in path order (a folder's files together)
    data/game.stamp      what the packs were made from: a run again with the same files keeps them

`python -I datapack.py check <data dir>` reads the index and checks the packs' sizes.

Index layout (little-endian):
    0   "B360PAK1"
    8   u32 version (1), u32 packs, u32 files, u32 name bytes, u32 alignment, u32 0
    32  u64 each pack's size
        16 bytes a file, sorted by the ASCII-lowercased path: u32 name offset, u16 name length, u16 pack,
        u32 place in the pack / alignment, u32 size
        the paths ("content/Actor/Pack/X.sbactorpack"), ASCII, as the game names them
"""
import hashlib
import os
import struct
import sys
import time

MAGIC = b"B360PAK1"
VERSION = 1
ALIGN = 2048
PACK_MAX = 0x7FF00000  # just under 2 GB
INDEX, STAMP = "game.idx", "game.stamp"
TREES = ("content/", "aoc/")

# Voice languages the USA release (00050000101C9400, the one botw360 is built for) can choose: English, Spanish and
# French, whose voices are EUfr's. The DLC carries every region's voices; the others are never read.
USA_VOICES = {"usen", "uses", "usfr", "eufr", "common"}


def unreachable_voice(rel):
    """The DLC's voice folders of languages the USA release cannot choose (aoc/<id>/Voice/<lang>/...)."""
    parts = rel.split("/")
    return (len(parts) > 4 and parts[0] == "aoc" and parts[2].lower() == "voice"
            and parts[3].lower() not in USA_VOICES)


def pack_name(i):
    return f"game.{i:03d}"


def plan(files, skip=None):
    """[(rel, src, size)] of content/ and aoc/, in index order."""
    out = []
    for rel, src in files.items():
        if not rel.startswith(TREES) or (skip and skip(rel)):
            continue
        if not rel.isascii():
            raise SystemExit(f"datapack: a path that is not ASCII: {rel}")
        out.append((rel, src, os.path.getsize(src)))
    out.sort(key=lambda e: e[0].lower().encode("ascii"))
    return out


def stamp_of(entries):
    h = hashlib.sha256()
    h.update(f"v{VERSION} align {ALIGN} max {PACK_MAX}\n".encode())
    for rel, src, size in entries:
        h.update(f"{rel}\t{size}\t{int(os.stat(src).st_mtime)}\n".encode())
    return h.hexdigest()


def layout(entries):
    """Each file's (pack, place) and each pack's size."""
    places, sizes = [], [0]
    for rel, _, size in entries:
        if size > PACK_MAX:
            raise SystemExit(f"datapack: {rel} is too large for a pack ({size} bytes)")
        at = -(-sizes[-1] // ALIGN) * ALIGN
        if at + size > PACK_MAX:
            sizes.append(0)
            at = 0
        places.append((len(sizes) - 1, at))
        sizes[-1] = at + size
    return places, sizes


def index_bytes(entries, places, sizes):
    names = bytearray()
    table = bytearray()
    for (rel, _, size), (pack, at) in zip(entries, places):
        name = rel.encode("ascii")
        table += struct.pack("<IHHII", len(names), len(name), pack, at // ALIGN, size)
        names += name
    head = MAGIC + struct.pack("<IIIIII", VERSION, len(sizes), len(entries), len(names), ALIGN, 0)
    return head + b"".join(struct.pack("<Q", s) for s in sizes) + bytes(table) + bytes(names)


def up_to_date(out, stamp, sizes):
    try:
        with open(os.path.join(out, STAMP), encoding="ascii") as f:
            if f.read().strip() != stamp:
                return False
        if not os.path.isfile(os.path.join(out, INDEX)):
            return False
        return all(os.path.getsize(os.path.join(out, pack_name(i))) == s for i, s in enumerate(sizes))
    except OSError:
        return False


def build(files, out, skip=None):
    """Writes the packs and the index into out (the data folder); returns (files, bytes, packs)."""
    entries = plan(files, skip)
    places, sizes = layout(entries)
    stamp = stamp_of(entries)
    total = sum(e[2] for e in entries)
    os.makedirs(out, exist_ok=True)
    if up_to_date(out, stamp, sizes):
        print(f"  packs up to date: {len(entries)} files in {len(sizes)} packs ({total / 2**30:.2f} GB)")
        return len(entries), total, len(sizes)
    try:
        os.remove(os.path.join(out, STAMP))  # a run that stops part way is not taken for a finished one
    except FileNotFoundError:
        pass
    t0 = last = time.time()
    done = 0
    pack, f = -1, None
    for (rel, src, size), (p, at) in zip(entries, places):
        if p != pack:
            if f:
                f.close()
                os.replace(os.path.join(out, pack_name(pack)) + ".part", os.path.join(out, pack_name(pack)))
            pack = p
            f = open(os.path.join(out, pack_name(pack)) + ".part", "wb")
        if f.tell() < at:
            f.write(b"\0" * (at - f.tell()))
        with open(src, "rb") as s:
            while True:
                block = s.read(8 << 20)
                if not block:
                    break
                f.write(block)
        if f.tell() != at + size:
            raise SystemExit(f"datapack: {src} changed while it was packed")
        done += size
        if time.time() - last > 2:
            last = time.time()
            rate = done / max(last - t0, 1e-3) / 2**20
            print(f"\r  {done / 2**30:5.1f} of {total / 2**30:.1f} GB ({rate:.0f} MB/s)   ", end="", flush=True)
    if f:
        f.close()
        os.replace(os.path.join(out, pack_name(pack)) + ".part", os.path.join(out, pack_name(pack)))
    # packs past the new last one, from a larger earlier set
    i = len(sizes)
    while os.path.exists(os.path.join(out, pack_name(i))):
        os.remove(os.path.join(out, pack_name(i)))
        i += 1
    with open(os.path.join(out, INDEX) + ".part", "wb") as f:
        f.write(index_bytes(entries, places, sizes))
    os.replace(os.path.join(out, INDEX) + ".part", os.path.join(out, INDEX))
    with open(os.path.join(out, STAMP), "w", encoding="ascii") as f:
        f.write(stamp + "\n")
    print(f"\r  {total / 2**30:.2f} GB in {len(entries)} files -> {len(sizes)} packs                    ")
    return len(entries), total, len(sizes)


def check(out):
    data = open(os.path.join(out, INDEX), "rb").read()
    if data[:8] != MAGIC:
        raise SystemExit("datapack: not a pack index")
    version, packs, files, names, align, _ = struct.unpack_from("<IIIIII", data, 8)
    sizes = struct.unpack_from(f"<{packs}Q", data, 32)
    table = 32 + 8 * packs
    blob = table + 16 * files
    prev = b""
    for i in range(files):
        no, nl, pack, at, size = struct.unpack_from("<IHHII", data, table + 16 * i)
        name = data[blob + no:blob + no + nl]
        if name.lower() < prev:
            raise SystemExit(f"datapack: the index is out of order at {name!r}")
        prev = name.lower()
        if at * align + size > sizes[pack]:
            raise SystemExit(f"datapack: {name!r} runs past pack {pack}")
    for i, s in enumerate(sizes):
        real = os.path.getsize(os.path.join(out, pack_name(i)))
        if real != s:
            raise SystemExit(f"datapack: {pack_name(i)} is {real} bytes, the index says {s}")
    print(f"{out}: {files} files in {packs} packs ({sum(sizes) / 2**30:.2f} GB), index {len(data) >> 10} KB: ok")


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "check":
        check(sys.argv[2])
    else:
        print(__doc__)
        sys.exit(2)
