#!/usr/bin/env python3
"""Fails a console build whose XEX image would end past what the Xbox 360 starts.

The kernel maps a title's image from 0x82000000; past about 0x8C000000 the dashboard says the game "could not be
started" (the largest image known to start ended at 0x8BBD0000; xsdk-xex-image-limit). The image's end is its last
loadable segment's, .jit (@nobits) included. Usage: image_check.py <elf>
"""
import struct
import sys

LIMIT = 0x8BBD0000


def main() -> int:
    with open(sys.argv[1], "rb") as f:
        data = f.read()
    if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 2:
        print("image_check: not a 32-bit big-endian ELF", file=sys.stderr)
        return 1
    phoff, = struct.unpack_from(">I", data, 28)
    phentsize, phnum = struct.unpack_from(">HH", data, 42)
    lo, hi, text = 0xFFFFFFFF, 0, 0
    for k in range(phnum):
        p_type, _off, vaddr, _pa, filesz, memsz, flags, _al = struct.unpack_from(">8I", data, phoff + k * phentsize)
        if p_type != 1 or memsz == 0:
            continue
        lo, hi = min(lo, vaddr), max(hi, vaddr + memsz)
        if flags & 1:
            text += memsz
    print(f"image_check: image {lo:08x}-{hi:08x} ({(hi - lo) / 2**20:.1f} MB, executable {text / 2**20:.1f} MB), "
          f"limit {LIMIT:08x} ({'OK' if hi <= LIMIT else 'TOO LARGE'})")
    return 0 if hi <= LIMIT else 1


if __name__ == "__main__":
    sys.exit(main())
