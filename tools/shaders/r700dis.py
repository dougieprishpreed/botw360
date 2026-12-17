"""Disassembler for the game's Latte (R700) shader programs, as the test host captures them.

    python -I tools/shaders/r700dis.py <captured .bin> [...]

A capture (BOTW360_DUMP_SHADERS=1, runtime/src/gx2/GX2_Shader.cpp) is: big-endian header size, program size, the GX2
shader header, then the program in little-endian words. Field layouts follow AMD's "R700-Family Instruction Set
Architecture" (2009): control flow 9.1-9.4, ALU 9.5, vertex fetch 9.6, texture fetch 9.7.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from census import OP2, OP3, CF_NAMES  # noqa: E402

CHAN = "xyzw"
SEL = "xyzw01?_"  # destination/source select of fetches and exports: 4 = 0, 5 = 1, 7 = masked
ALU_CF = {8: "ALU", 9: "ALU_PUSH_BEFORE", 10: "ALU_POP_AFTER", 11: "ALU_POP2_AFTER", 13: "ALU_CONTINUE",
          14: "ALU_BREAK", 15: "ALU_ELSE_AFTER"}
TEX_OPS = {0x00: "VTX_FETCH", 0x01: "VTX_SEMANTIC", 0x03: "LD", 0x04: "GET_TEXTURE_RESINFO",
           0x05: "GET_NUMBER_OF_SAMPLES", 0x06: "GET_LOD", 0x07: "GET_GRADIENTS_H", 0x08: "GET_GRADIENTS_V",
           0x09: "GET_LERP", 0x0B: "SET_GRADIENTS_H", 0x0C: "SET_GRADIENTS_V", 0x0D: "PASS", 0x0E: "SET_CUBEMAP_INDEX",
           0x10: "SAMPLE", 0x11: "SAMPLE_L", 0x12: "SAMPLE_LB", 0x13: "SAMPLE_LZ", 0x14: "SAMPLE_G", 0x15: "SAMPLE_G_L",
           0x16: "SAMPLE_G_LB", 0x17: "SAMPLE_G_LZ", 0x18: "SAMPLE_C", 0x19: "SAMPLE_C_L", 0x1A: "SAMPLE_C_LB",
           0x1B: "SAMPLE_C_LZ", 0x1C: "SAMPLE_C_G", 0x1D: "SAMPLE_C_G_L", 0x1E: "SAMPLE_C_G_LB", 0x1F: "SAMPLE_C_G_LZ"}
EXPORT_TYPE = {0: "PIXEL", 1: "POS", 2: "PARAM"}


def src_name(sel, chan, neg, absv, rel, literals):
    if sel < 128:
        s = f"R{sel}{'[AR]' if rel else ''}.{CHAN[chan]}"
    elif sel < 160:
        s = f"KC0[{sel - 128}].{CHAN[chan]}"
    elif sel < 192:
        s = f"KC1[{sel - 160}].{CHAN[chan]}"
    elif sel == 248:
        s = "0"
    elif sel == 249:
        s = "1.0"
    elif sel == 250:
        s = "1i"
    elif sel == 251:
        s = "-1i"
    elif sel == 252:
        s = "0.5"
    elif sel == 253:
        v = literals[chan] if chan < len(literals) else 0
        f = struct.unpack("<f", struct.pack("<I", v))[0]
        s = f"0x{v:08X}({f:g})"
    elif sel == 254:
        s = f"PV.{CHAN[chan]}"
    elif sel == 255:
        s = f"PS"
    elif sel >= 256:
        s = f"C{sel - 256}{'[AR]' if rel else ''}.{CHAN[chan]}"
    else:
        s = f"?{sel}.{CHAN[chan]}"
    if absv:
        s = f"|{s}|"
    if neg:
        s = "-" + s
    return s


def alu_clause(w, addr, count, out):
    slot, k = addr, 0
    group = []
    while k < count:
        a0, a1 = w[slot * 2], w[slot * 2 + 1]
        slot += 1
        k += 1
        group.append((a0, a1))
        if (a0 >> 31) & 1:
            # literals: as many 64-bit words as the highest literal channel needs
            lit_hi = -1
            for b0, b1 in group:
                srcs = [(b0 & 0x1FF, (b0 >> 10) & 3), ((b0 >> 13) & 0x1FF, (b0 >> 23) & 3)]
                if ((b1 >> 13) & 0x1F) >= 8:
                    srcs.append((b1 & 0x1FF, (b1 >> 10) & 3))
                for s, c in srcs:
                    if s == 253:
                        lit_hi = max(lit_hi, c)
            literals = []
            if lit_hi >= 0:
                n = 2 if lit_hi < 2 else 4
                literals = [w[slot * 2 + i] for i in range(n)]
                slot += n // 2
            unit = 0
            for b0, b1 in group:
                op3 = (b1 >> 13) & 0x1F
                dst_chan = (b1 >> 29) & 3
                dst = f"R{(b1 >> 21) & 0x7F}{'[AR]' if (b1 >> 28) & 1 else ''}.{CHAN[dst_chan]}"
                clamp = "_SAT" if (b1 >> 31) & 1 else ""
                srcs = [src_name(b0 & 0x1FF, (b0 >> 10) & 3, (b0 >> 12) & 1, 0 if op3 >= 8 else b1 & 1, (b0 >> 9) & 1,
                                 literals),
                        src_name((b0 >> 13) & 0x1FF, (b0 >> 23) & 3, (b0 >> 25) & 1, 0 if op3 >= 8 else (b1 >> 1) & 1,
                                 (b0 >> 22) & 1, literals)]
                if op3 >= 8:
                    name = OP3.get(op3, f"OP3_{op3:x}")
                    srcs.append(src_name(b1 & 0x1FF, (b1 >> 10) & 3, (b1 >> 12) & 1, 0, (b1 >> 9) & 1, literals))
                else:
                    name = OP2.get((b1 >> 7) & 0x7FF, f"OP2_{(b1 >> 7) & 0x7FF:x}")
                    if not (b1 >> 4) & 1:
                        dst = "____"
                    nsrc = 1 if name in ONE_SRC else 2
                    srcs = srcs[:nsrc]
                    omod = (b1 >> 5) & 3
                    if omod:
                        clamp += ["", "*2", "*4", "/2"][omod]
                    if (b1 >> 3) & 1:
                        clamp += " UPD_PRED"
                    if (b1 >> 2) & 1:
                        clamp += " UPD_EXEC"
                pred = (b0 >> 29) & 3
                p = ["", "", " (if PRED)", " (if !PRED)"][pred]
                unit_name = CHAN[dst_chan] if unit < 4 and name not in TRANS else "t"
                out.append(f"      {unit_name}: {name}{clamp} {dst}, {', '.join(srcs)}{p}")
                unit += 1
            if literals:
                out.append(f"      literals {' '.join(f'{v:08X}' for v in literals)}")
            out.append("")
            group = []


ONE_SRC = {"MOV", "FRACT", "TRUNC", "CEIL", "RNDNE", "FLOOR", "MOVA", "MOVA_FLOOR", "MOVA_INT", "NOP", "NOT_INT",
           "EXP_IEEE", "LOG_CLAMPED", "LOG_IEEE", "RECIP_CLAMPED", "RECIP_FF", "RECIP_IEEE", "RECIPSQRT_CLAMPED",
           "RECIPSQRT_FF", "RECIPSQRT_IEEE", "SQRT_IEEE", "FLT_TO_INT", "INT_TO_FLT", "UINT_TO_FLT", "SIN", "COS",
           "RECIP_INT", "RECIP_UINT", "FLT_TO_UINT", "PRED_SET_INV", "PRED_SET_POP", "PRED_SET_CLR",
           "PRED_SET_RESTORE", "MOVA_GPR_INT"}
TRANS = {"EXP_IEEE", "LOG_CLAMPED", "LOG_IEEE", "RECIP_CLAMPED", "RECIP_FF", "RECIP_IEEE", "RECIPSQRT_CLAMPED",
         "RECIPSQRT_FF", "RECIPSQRT_IEEE", "SQRT_IEEE", "FLT_TO_INT", "INT_TO_FLT", "UINT_TO_FLT", "SIN", "COS",
         "MULLO_INT", "MULHI_INT", "MULLO_UINT", "MULHI_UINT", "RECIP_INT", "RECIP_UINT", "FLT_TO_UINT", "ASHR_INT",
         "LSHR_INT", "LSHL_INT"}


def fetch_clause(w, addr, count, kind, out):
    for i in range(count):
        q = addr * 2 + i * 4
        f0, f1, f2 = w[q], w[q + 1], w[q + 2]
        if kind == "VTX":
            op = f0 & 0x1F
            dst = f"R{f1 & 0x7F}.{''.join(SEL[(f1 >> (9 + 3 * c)) & 7] for c in range(4))}"
            src = f"R{(f0 >> 16) & 0x7F}.{CHAN[(f0 >> 24) & 3]}"
            fmt = (f1 >> 22) & 0x3F
            numf = ["norm", "int", "scaled"][(f1 >> 28) & 3] if (f1 >> 28) & 3 < 3 else "?"
            sign = "signed" if (f1 >> 30) & 1 else "unsigned"
            out.append(f"      {TEX_OPS.get(op, f'VTX_{op:x}')} {dst}, {src} buffer {(f0 >> 8) & 0xFF} "
                       f"offset {f2 & 0xFFFF} fmt {fmt} {numf} {sign} endian {(f2 >> 16) & 3}"
                       f"{' const_fields' if (f1 >> 21) & 1 else ''}")
        else:
            op = f0 & 0x1F
            dst = f"R{f1 & 0x7F}.{''.join(SEL[(f1 >> (9 + 3 * c)) & 7] for c in range(4))}"
            src = f"R{(f0 >> 16) & 0x7F}.{''.join(SEL[(f2 >> (20 + 3 * c)) & 7] for c in range(4))}"
            lod_bias = (f1 >> 21) & 0x7F
            ctype = "".join("n" if (f1 >> (28 + c)) & 1 else "u" for c in range(4))
            offs = [(f2 >> (5 * c)) & 0x1F for c in range(3)]
            out.append(f"      {TEX_OPS.get(op, f'TEX_{op:x}')} {dst}, {src} t{(f0 >> 8) & 0xFF} s{(f2 >> 15) & 0x1F}"
                       f"{f' bias {lod_bias}' if lod_bias else ''} coords {ctype}"
                       f"{f' offset {offs}' if any(offs) else ''}")


def disassemble(prog):
    n = len(prog) // 4
    w = struct.unpack_from(f"<{n}I", prog)
    out = []
    i = 0
    while i * 2 + 1 < n and i < 4096:
        w0, w1 = w[i * 2], w[i * 2 + 1]
        here = i
        i += 1
        if (w1 >> 29) & 1:
            op = (w1 >> 26) & 0xF
            addr, count = w0 & 0x3FFFFF, ((w1 >> 18) & 0x7F) + 1
            kb0, kb1 = (w0 >> 22) & 0xF, (w0 >> 26) & 0xF
            km0, km1 = (w0 >> 30) & 3, w1 & 3
            ka0, ka1 = (w1 >> 2) & 0xFF, (w1 >> 10) & 0xFF
            kc = []
            if km0:
                kc.append(f"KC0=bank{kb0}[{ka0 * 16}..+{16 * km0}]")
            if km1:
                kc.append(f"KC1=bank{kb1}[{ka1 * 16}..+{16 * km1}]")
            out.append(f"{here:02d} {ALU_CF.get(op, f'ALU_{op}')} @{addr} x{count} {' '.join(kc)}")
            alu_clause(w, addr, count, out)
            continue
        op = (w1 >> 23) & 0x7F
        name = CF_NAMES.get(op, f"CF_{op:x}")
        end = (w1 >> 21) & 1
        if name in ("EXPORT", "EXPORT_DONE"):
            typ = (w0 >> 13) & 3
            base = w0 & 0x1FFF
            gpr = (w0 >> 15) & 0x7F
            sw = "".join(SEL[(w1 >> (3 * c)) & 7] for c in range(4))
            burst = ((w1 >> 17) & 0xF) + 1
            out.append(f"{here:02d} {name} {EXPORT_TYPE.get(typ, typ)}{base} R{gpr}.{sw}"
                       f"{f' burst {burst}' if burst > 1 else ''}{' END' if end else ''}")
        elif name in ("TEX", "VTX", "VTX_TC"):
            count = ((w1 >> 10) & 7) + 1 + (8 if (w1 >> 19) & 1 else 0)
            addr = w0
            out.append(f"{here:02d} {name} @{addr} x{count}{' END' if end else ''}")
            fetch_clause(w, addr, count, "TEX" if name == "TEX" else "VTX", out)
        else:
            cond = (w1 >> 8) & 3
            pop = w1 & 7
            extra = ""
            if name in ("JUMP", "ELSE", "LOOP_START", "LOOP_START_DX10", "LOOP_START_NO_AL", "LOOP_END",
                        "LOOP_CONTINUE", "LOOP_BREAK", "POP_JUMP", "CALL", "CALL_FS", "POP"):
                extra = f" @{w0} pop {pop} cond {cond}"
            if name.startswith("LOOP"):
                extra += f" const {(w1 >> 3) & 0x1F}"
            out.append(f"{here:02d} {name}{extra}{' END' if end else ''}")
        if end:
            break
    return out


def main(argv):
    if not argv:
        raise SystemExit(__doc__)
    for path in argv:
        d = open(path, "rb").read()
        hsize, psize = struct.unpack_from(">II", d, 0)
        prog = d[8 + hsize:8 + hsize + psize]
        print(f"== {path} ({psize} bytes)")
        print("\n".join(disassemble(prog)))


if __name__ == "__main__":
    main(sys.argv[1:])
