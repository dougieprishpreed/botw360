"""Memory census of a guest memory dump: how much a console with 512 MB could keep, drop or compress.

    python -I tools/mem/memcensus.py <dump prefix>

The test host writes the dump at the end of a run with BOTW360_DUMP_MEM=<prefix> and BOTW360_GPU_PAGES=1
(runtime/src/gpu_pages.cpp): <prefix>.mem2 (MEM2 from 0x10000000), <prefix>.ovl (the overlay arena from 0xA0000000)
and <prefix>.kind (one byte a 4 KB page from address 0: 0 CPU data, 1 vertices, 2 texture, 3 shader, 4 indices).

The console commits guest memory in 64 KB chunks, so it is counted in those:
- zero: nothing but zeros (free to drop)
- GPU: every page with data in it was handed to the GPU (texture, vertex or index data the CPU no longer reads)
- file: every page with data is GPU data or still holds what a file read put there (it could be read again)
- CPU: the rest, compressed chunk by chunk with LZ4 (the console's candidate) and zlib level 1 for comparison,
  with the chunk's GPU pages zeroed first (dropped, they compress to nothing).
"""
import mmap
import os
import sys
import zlib

import lz4.block

CHUNK = 64 << 10
PAGE = 4 << 10
REGIONS = ((".mem2", 0x10000000, "MEM2"), (".ovl", 0xA0000000, "overlay"))


def census(prefix):
    kind = open(prefix + ".kind", "rb").read()
    grand = {}
    for ext, base, name in REGIONS:
        path = prefix + ext
        if not os.path.exists(path):
            continue
        size = os.path.getsize(path)
        with open(path, "rb") as f:
            m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
            zero = gpu = filed = cpu = mixed = 0
            lz4_bytes = zlib_bytes = 0
            mixed_cpu_lz4 = 0
            buckets = [0] * 6  # LZ4 ratio <1.5, <2, <3, <5, <10, >=10
            for off in range(0, size, CHUNK):
                c = m[off:off + CHUNK]
                if not c.strip(b"\0"):
                    zero += 1
                    continue
                kinds = []
                for p in range(0, CHUNK, PAGE):
                    pg = c[p:p + PAGE]
                    if not pg.strip(b"\0"):
                        continue
                    a = base + off + p
                    kinds.append(kind[a // PAGE] if a // PAGE < len(kind) else 0)
                if all(k and k != 5 for k in kinds):
                    gpu += 1
                    continue
                if all(k for k in kinds):
                    filed += 1
                    continue
                if any(k and k != 5 for k in kinds):
                    b = bytearray(c)
                    for p in range(0, CHUNK, PAGE):
                        a = base + off + p
                        if kind[a // PAGE] not in (0, 5):
                            b[p:p + PAGE] = bytes(PAGE)
                    c = bytes(b)
                n = len(lz4.block.compress(c, store_size=False))
                z = len(zlib.compress(c, 1))
                if any(k and k != 5 for k in kinds):
                    mixed += 1
                    mixed_cpu_lz4 += n
                else:
                    cpu += 1
                lz4_bytes += n
                zlib_bytes += z
                r = CHUNK / max(n, 1)
                buckets[0 if r < 1.5 else 1 if r < 2 else 2 if r < 3 else 3 if r < 5 else 4 if r < 10 else 5] += 1
            m.close()
        mb = CHUNK / 1048576
        data = cpu + mixed
        print(f"{name}: {size >> 20} MB: zero {zero * mb:.0f} MB, GPU-only {gpu * mb:.1f} MB, "
              f"file-backed {filed * mb:.1f} MB, CPU {cpu * mb:.1f} MB, mixed {mixed * mb:.1f} MB")
        if data:
            print(f"  CPU + mixed {data * mb:.1f} MB -> LZ4 {lz4_bytes / 1048576:.1f} MB "
                  f"({data * CHUNK / lz4_bytes:.2f}x), zlib-1 {zlib_bytes / 1048576:.1f} MB "
                  f"({data * CHUNK / zlib_bytes:.2f}x)")
            print("  chunks by LZ4 ratio: <1.5x %d, 1.5-2x %d, 2-3x %d, 3-5x %d, 5-10x %d, >=10x %d" % tuple(buckets))
        grand[name] = (gpu * mb, data * mb, lz4_bytes / 1048576, filed * mb)
    g = sum(v[0] for v in grand.values())
    d = sum(v[1] for v in grand.values())
    z = sum(v[2] for v in grand.values())
    fb = sum(v[3] for v in grand.values())
    print(f"all: GPU-only {g:.1f} MB, file-backed {fb:.1f} MB, CPU {d:.1f} MB (LZ4 {z:.1f} MB)")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    census(sys.argv[1])
