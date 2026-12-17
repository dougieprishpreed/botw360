"""The game's files as botw360 sees them: the base game, overlaid by update v208, plus the DLC.

Inputs are extracted (decrypted) title folders, each holding code/, content/ and meta/:
  base    00050000101C9400 (the disc or eShop game)
  update  0005000E101C9400 v208 (1.5.0): required, the recompiled code is this version's
  dlc     0005000C101C9400 (optional): content/0010, 0011, 0012

The merged view maps a runtime path to the file that provides it:
  code/<f>, meta/<f>     the update's, else the base's
  content/<f>            the update's, else the base's
  aoc/<f>                the DLC's content/<f> (the runtime mounts it as /vol/aoc<title id>)

`python -I gamefiles.py link BASE UPDATE [DLC] OUT` builds OUT as a hard-linked tree of that view
(no copies) for the Linux test host. tools/convert360/convert360.py packs the same view for the console.
"""
import hashlib
import os
import sys

V208_RPX_SHA256 = "ba58da5b95ce929e005d058ceb08b9b2788d1ab2bbc8a6c189bbadca0bb34d30"


def _walk(root):
    for d, _, files in os.walk(root):
        for f in files:
            full = os.path.join(d, f)
            yield os.path.relpath(full, root).replace(os.sep, "/"), full


def check_title(path, what):
    for sub in ("code", "content", "meta"):
        if not os.path.isdir(os.path.join(path, sub)) and not (what == "DLC" and sub == "code"):
            raise SystemExit(f"{what} folder {path} has no {sub}/ folder")


def rpx_sha256(update):
    h = hashlib.sha256()
    with open(os.path.join(update, "code", "U-King.rpx"), "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


# FATX, the Xbox 360's internal drive, takes names of at most 42 characters, and BotW has about 2,000 longer ones
# (v208 actor packs such as AscendingCurrent_FireRelic_Storage.sbactorpack). A longer name is stored as its first 33
# characters, '~' and the FNV-1a 32 hash of the lowercased name in 8 hex digits; longnames.txt beside content/ lists
# the full names, and the runtime maps both ways (runtime/src/coreinit/fs.cpp).
FATX_MAX = 42
LONGNAMES = "longnames.txt"


def fatx_name(name):
    if len(name) <= FATX_MAX:
        return name
    h = 0x811C9DC5
    for b in name.lower().encode("utf-8"):
        h = ((h ^ b) * 0x01000193) & 0xFFFFFFFF
    return f"{name[:FATX_MAX - 9]}~{h:08x}"


def fatx_rel(rel):
    """A runtime path with each part stored the way FATX takes it; also returns the long parts it changed."""
    parts = rel.split("/")
    return "/".join(fatx_name(p) for p in parts), [p for p in parts if len(p) > FATX_MAX]


def merged(base, update, dlc=None):
    """{runtime path: source file}, update over base, DLC under aoc/."""
    out = {}
    for top in ("code", "meta", "content"):
        for root in (base, update):
            src = os.path.join(root, top)
            if os.path.isdir(src):
                for rel, full in _walk(src):
                    out[f"{top}/{rel}"] = full
    if dlc:
        src = os.path.join(dlc, "content")
        for rel, full in _walk(src):
            out[f"aoc/{rel}"] = full
    return out


def link_tree(files, out):
    made = kept = 0
    for rel, src in files.items():
        dst = os.path.join(out, *rel.split("/"))
        if os.path.exists(dst):
            if os.path.samefile(dst, src):
                kept += 1
                continue
            os.remove(dst)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        os.link(src, dst)
        made += 1
    return made, kept


def main(argv):
    if len(argv) < 5 or argv[1] != "link":
        print(__doc__)
        return 2
    base, update = argv[2], argv[3]
    dlc = argv[4] if len(argv) > 5 else None
    out = argv[-1]
    check_title(base, "base game")
    check_title(update, "update")
    if dlc:
        check_title(dlc, "DLC")
    if rpx_sha256(update) != V208_RPX_SHA256:
        raise SystemExit("the update's U-King.rpx is not v208 (1.5.0)")
    files = merged(base, update, dlc)
    made, kept = link_tree(files, out)
    print(f"{len(files)} files: {made} linked, {kept} already there -> {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
