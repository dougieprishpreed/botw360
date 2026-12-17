#!/usr/bin/env python3
"""codepack: the console's paged code, from the left-out functions' objects (tools/recompile.py BOTW360_PAGED).

The XEX holds the functions a test-host run needed (docs/ARCHITECTURE.md, "Code size"); every other guest function is
a stub there that calls rt_page_in. This packs the other functions' compiled units (cold_NNNN.cpp.o, xsdk GCC, -Os,
non-PIC, -G 0) into code.pak, which the runtime loads a module at a time into the image's .jit pool
(runtime/src/codecache.cpp).

Everything that can be settled here is: a module's own branches are applied; its absolute references to the main image
(the runtime, helpers, other guest functions' stubs) are applied with the addresses in the main ELF's symbol table; its
calls into the main image go through islands at the module's end (lis/addi/mtctr/bctr), so they reach however far the
pool is from their target. Left for the loader: absolute references to the module itself (ADDR32, ADDR16_HA/LO/HI),
the module's load address added. The pack is only valid for the ELF it was made against: it carries the first word of
code at up to 64 of the main-image functions it calls, which the runtime compares with its own before using it.

    codepack.py <main elf> <out code.pak> <cold objects...>

Format (big-endian):
  header   'B3CP', version 1, check count, module count, function count, the function, module and check tables' offsets
  funcs    sorted (guest address, module, offset of the function in the module) x function count
  checks   (address, the word of code there) x check count
  modules  (file offset, size, bss bytes, relocation count) x module count
  each module: its bytes (text, read-only data, data; islands at the end of text), then its relocations, each
           (offset in the module << 8 | type) and an addend (the target's offset in the module)
"""
import struct
import sys

R_PPC_ADDR32, R_PPC_ADDR16, R_PPC_ADDR16_LO, R_PPC_ADDR16_HI, R_PPC_ADDR16_HA = 1, 3, 4, 5, 6
R_PPC_REL24, R_PPC_REL14, R_PPC_REL32 = 10, 11, 26
R_PPC_REL14_BRTAKEN, R_PPC_REL14_BRNTAKEN = 12, 13
ABS_TYPES = {R_PPC_ADDR32, R_PPC_ADDR16, R_PPC_ADDR16_LO, R_PPC_ADDR16_HI, R_PPC_ADDR16_HA}
SHF_ALLOC, SHF_EXEC = 2, 4
SHT_PROGBITS, SHT_SYMTAB, SHT_RELA, SHT_NOBITS = 1, 2, 4, 8


class Elf:
    def __init__(self, path):
        self.data = data = open(path, "rb").read()
        if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 2:
            raise SystemExit(f"codepack: {path}: not a 32-bit big-endian ELF")
        shoff, = struct.unpack_from(">I", data, 32)
        shentsize, shnum, shstrndx = struct.unpack_from(">HHH", data, 46)
        self.sections = []
        for k in range(shnum):
            name, typ, flags, addr, off, size, link, info, align, entsize = struct.unpack_from(
                ">10I", data, shoff + k * shentsize)
            self.sections.append(dict(name=name, type=typ, flags=flags, addr=addr, off=off, size=size, link=link,
                                      info=info, align=max(align, 1), entsize=entsize, index=k))
        strs = self.sections[shstrndx]
        for s in self.sections:
            s["name"] = self.cstr(strs["off"] + s["name"])
        self.symbols = []
        for s in self.sections:
            if s["type"] == SHT_SYMTAB:
                strtab = self.sections[s["link"]]
                for k in range(s["size"] // 16):
                    nm, value, size, info, other, shndx = struct.unpack_from(">IIIBBH", data, s["off"] + 16 * k)
                    self.symbols.append(dict(name=self.cstr(strtab["off"] + nm), value=value, size=size,
                                             bind=info >> 4, type=info & 15, shndx=shndx))

    def cstr(self, off):
        end = self.data.index(b"\0", off)
        return self.data[off:end].decode("ascii", "replace")


def align_up(v, a):
    return (v + a - 1) & ~(a - 1)


def build_module(obj, main_syms, problems, used):
    """(bytes, bss, [(offset, type, addend)], {guest address: offset}) for one object."""
    elf = Elf(obj)
    alloc = [s for s in elf.sections if s["flags"] & SHF_ALLOC and s["size"] and not s["name"].startswith(".eh_frame")]
    order = sorted(alloc, key=lambda s: (0 if s["flags"] & SHF_EXEC else 1 if s["type"] == SHT_PROGBITS else 2,
                                         s["index"]))
    # calls out of the module (REL24 to an undefined symbol) each get an island
    calls_out = set()
    for rs in elf.sections:
        if rs["type"] != SHT_RELA or not any(s["index"] == rs["info"] for s in alloc):
            continue
        for k in range(rs["size"] // 12):
            r_off, r_info, r_add = struct.unpack_from(">IIi", elf.data, rs["off"] + 12 * k)
            sym = elf.symbols[r_info >> 8]
            if (r_info & 0xFF) == R_PPC_REL24 and sym["shndx"] == 0:
                calls_out.add((sym["name"], r_add))
    islands = {target: k for k, target in enumerate(sorted(calls_out))}
    # one pass: text, the islands, data and read-only data, then bss (not stored)
    base = {}
    pos = 0
    for s in order:
        if s["flags"] & SHF_EXEC:
            pos = align_up(pos, s["align"])
            base[s["index"]] = pos
            pos += s["size"]
    island_base = align_up(pos, 16)
    pos = island_base + 16 * len(islands)
    for s in order:
        if not s["flags"] & SHF_EXEC and s["type"] != SHT_NOBITS:
            pos = align_up(pos, s["align"])
            base[s["index"]] = pos
            pos += s["size"]
    size = align_up(pos, 16)
    pos = size
    for s in order:
        if s["type"] == SHT_NOBITS:
            pos = align_up(pos, s["align"])
            base[s["index"]] = pos
            pos += s["size"]
    bss = pos - size
    blob = bytearray(size)
    for s in order:
        if s["type"] != SHT_NOBITS:
            blob[base[s["index"]]:base[s["index"]] + s["size"]] = elf.data[s["off"]:s["off"] + s["size"]]

    def resolve(sym):
        """('local', module offset) or ('abs', address) or None."""
        if sym["shndx"] in base:
            return ("local", base[sym["shndx"]] + sym["value"])
        if sym["shndx"] == 0:
            a = main_syms.get(sym["name"])
            if a is None:
                problems.append(f"{obj}: undefined {sym['name']}")
                return None
            used.add(a)
            return ("abs", a)
        if sym["shndx"] == 0xFFF1:  # SHN_ABS
            return ("abs", sym["value"])
        problems.append(f"{obj}: symbol {sym['name']} in an unpacked section {sym['shndx']}")
        return None

    for (name, add), k in islands.items():
        a = main_syms.get(name)
        if a is None:
            problems.append(f"{obj}: undefined {name}")
            a = 0
        used.add(a)
        t = (a + add) & 0xFFFFFFFF
        ha, lo = ((t + 0x8000) >> 16) & 0xFFFF, t & 0xFFFF
        struct.pack_into(">4I", blob, island_base + 16 * k,
                         0x3D800000 | ha,           # lis   r12,ha
                         0x398C0000 | lo,           # addi  r12,r12,lo
                         0x7D8903A6,                # mtctr r12
                         0x4E800420)                # bctr
    relocs = []
    for rs in elf.sections:
        if rs["type"] != SHT_RELA or rs["info"] not in base:
            continue
        sec_base = base[rs["info"]]
        for k in range(rs["size"] // 12):
            r_off, r_info, r_add = struct.unpack_from(">IIi", elf.data, rs["off"] + 12 * k)
            typ, sym = r_info & 0xFF, elf.symbols[r_info >> 8]
            p = sec_base + r_off
            if typ == R_PPC_REL24 and sym["shndx"] == 0:
                t, kind = island_base + 16 * islands[(sym["name"], r_add)], "local"
            else:
                got = resolve(sym)
                if got is None:
                    continue
                kind, t = got
                t = (t + r_add) & 0xFFFFFFFF
            word, = struct.unpack_from(">I", blob, p & ~3) if typ not in (R_PPC_ADDR16, R_PPC_ADDR16_LO,
                                                                         R_PPC_ADDR16_HI, R_PPC_ADDR16_HA) else (0,)
            if typ in (R_PPC_REL24, R_PPC_REL14, R_PPC_REL14_BRTAKEN, R_PPC_REL14_BRNTAKEN, R_PPC_REL32):
                if kind != "local":
                    problems.append(f"{obj}: PC-relative {typ} to the main image ({sym['name']})")
                    continue
                d = (t - p) & 0xFFFFFFFF
                sd = d - (1 << 32) if d & 0x80000000 else d
                if typ == R_PPC_REL24:
                    if not -(1 << 25) <= sd < (1 << 25):
                        problems.append(f"{obj}: branch out of range in one module")
                    struct.pack_into(">I", blob, p, (word & 0xFC000003) | (d & 0x03FFFFFC))
                elif typ == R_PPC_REL32:
                    struct.pack_into(">I", blob, p, d)
                else:
                    struct.pack_into(">I", blob, p, (word & 0xFFFF0003) | (d & 0xFFFC))
            elif typ in ABS_TYPES:
                if kind == "local":
                    relocs.append((p, typ, t))
                else:
                    apply_abs(blob, p, typ, t)
            else:
                problems.append(f"{obj}: relocation type {typ} ({sym['name']})")
    funcs = {}
    for sym in elf.symbols:
        if sym["type"] == 2 and sym["shndx"] in base and sym["name"].startswith("f_") and len(sym["name"]) == 10:
            funcs[int(sym["name"][2:], 16)] = base[sym["shndx"]] + sym["value"]
    return bytes(blob), bss, relocs, funcs


def apply_abs(blob, p, typ, v):
    if typ == R_PPC_ADDR32:
        struct.pack_into(">I", blob, p, v)
    elif typ in (R_PPC_ADDR16, R_PPC_ADDR16_LO):
        struct.pack_into(">H", blob, p, v & 0xFFFF)
    elif typ == R_PPC_ADDR16_HI:
        struct.pack_into(">H", blob, p, (v >> 16) & 0xFFFF)
    elif typ == R_PPC_ADDR16_HA:
        struct.pack_into(">H", blob, p, ((v + 0x8000) >> 16) & 0xFFFF)


def main():
    if len(sys.argv) < 4:
        print(__doc__, file=sys.stderr)
        return 2
    main_elf, out, objs = sys.argv[1], sys.argv[2], sys.argv[3:]
    elf = Elf(main_elf)
    main_syms = {s["name"]: s["value"] for s in elf.symbols if s["shndx"] != 0 and s["name"]}
    problems = []
    used = set()
    modules, funcs = [], []
    for m, obj in enumerate(objs):
        blob, bss, relocs, fns = build_module(obj, main_syms, problems, used)
        modules.append((blob, bss, relocs))
        funcs += [(a, m, off) for a, off in fns.items()]
    if problems:
        print("\n".join(problems[:50]), file=sys.stderr)
        raise SystemExit(f"codepack: {len(problems)} problems")
    funcs.sort()
    # the checks: code words at main-image functions the pack calls, spread over the image
    texts = [x for x in elf.sections if x["flags"] & SHF_EXEC and x["type"] == SHT_PROGBITS]
    code_targets = sorted(a for a in used if any(x["addr"] <= a < x["addr"] + x["size"] for x in texts))
    picks = code_targets[::max(1, len(code_targets) // 64)][:64]
    checks = []
    for a in picks:
        x = next(x for x in texts if x["addr"] <= a < x["addr"] + x["size"])
        checks.append((a, struct.unpack_from(">I", elf.data, x["off"] + a - x["addr"])[0]))
    head = 40
    ftab = head
    mtab = ftab + 12 * len(funcs)
    ctab = mtab + 16 * len(modules)
    pos = align_up(ctab + 8 * len(checks), 128)
    body = bytearray()
    mrows = []
    for blob, bss, relocs in modules:
        off = pos + len(body)
        body += blob
        for p, typ, add in relocs:
            body += struct.pack(">II", (p << 8) | typ, add)
        mrows.append((off, len(blob), bss, len(relocs)))
        body += b"\0" * (align_up(len(body), 128) - len(body))
    with open(out, "wb") as f:
        f.write(struct.pack(">4sIIIIIII8x", b"B3CP", 1, len(checks), len(modules), len(funcs), ftab, mtab, ctab))
        for a, m, off in funcs:
            f.write(struct.pack(">IHHI", a, m, 0, off))
        for row in mrows:
            f.write(struct.pack(">4I", *row))
        for a, w in checks:
            f.write(struct.pack(">II", a, w))
        f.write(b"\0" * (pos - (ctab + 8 * len(checks))))
        f.write(body)
    total = sum(len(b) for b, _, _ in modules)
    print(f"codepack: {len(modules)} modules, {len(funcs)} functions, {total / 2**20:.1f} MB of code and data, "
          f"{sum(len(r) for _, _, r in modules)} load-time relocations -> {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
