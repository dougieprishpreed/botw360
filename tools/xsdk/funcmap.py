#!/usr/bin/env python3
"""Function bounds of a console build for the botw360 Xenia fork (docs/XENIA.md).

Xenia finds where a guest function ends by scanning for a return that nothing branches past. GCC's forward tail calls
(a plain `b` to another function) read to it as branches inside the function, so one "function" ran on through every
tail call's target: an 83 MB translation that never finished. This writes every FUNC symbol of the build's ELF as
exact bounds, which the fork's --function_map loads instead of guessing.

Output: "B3FM", u32 count, then count pairs of u32 (start, end exclusive), little-endian, sorted by start.
Usage: funcmap.py <elf> <out.bin>
"""
import struct
import sys


def functions(path):
    data = open(path, "rb").read()
    if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 2:
        raise SystemExit(f"{path}: not a 32-bit big-endian ELF")
    shoff, = struct.unpack_from(">I", data, 0x20)
    shentsize, shnum = struct.unpack_from(">HH", data, 0x2E)
    sections = [struct.unpack_from(">IIIIIIIIII", data, shoff + i * shentsize) for i in range(shnum)]
    out = {}
    for name, typ, flags, addr, off, size, link, info, align, entsize in sections:
        if typ != 2:  # SHT_SYMTAB
            continue
        for i in range(size // 16):
            _, value, sz, st_info, _, shndx = struct.unpack_from(">IIIBBH", data, off + i * 16)
            if st_info & 0xF != 2 or not sz or not value:  # STT_FUNC with a size
                continue
            end = value + sz
            if out.get(value, 0) < end:
                out[value] = end
    return sorted(out.items())


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    funcs = functions(sys.argv[1])
    with open(sys.argv[2], "wb") as f:
        f.write(b"B3FM" + struct.pack("<I", len(funcs)))
        for start, end in funcs:
            f.write(struct.pack("<II", start, end))
    biggest = max(funcs, key=lambda p: p[1] - p[0])
    print(f"{len(funcs)} functions -> {sys.argv[2]}; largest {biggest[0]:08X} {(biggest[1] - biggest[0]) // 1024} KB")


if __name__ == "__main__":
    main()
