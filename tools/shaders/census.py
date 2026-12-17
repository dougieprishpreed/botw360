"""Shader census: what the game's R600 (Latte) shaders ask of a GPU without integer ALUs (Xenos).

    python -I tools/shaders/census.py <dir of captured shaders> [--list N]

The test host captures each distinct shader the game binds (BOTW360_DUMP_SHADERS=1, runtime/src/gx2/GX2_Shader.cpp):
<user>/shaders/<v|p|g>_<hash>.bin = big-endian header size, program size, the GX2 shader header, the program.
Programs are R700 microcode in little-endian words (as the GPU reads them). Decoding follows AMD's R600/R700 ISA
documents, as BotW-Native's tools/shaders/src/r600.cpp does.

Xenos has float ALUs only. An R600 integer op can still be carried out in floats when its values are small
integers (counters, indices, flags from constants); a bitwise op on the bits of a float, or a value that does not fit
in a float's 24-bit mantissa, cannot. This reports which shaders use which integer ops, so the renderer knows what
it has to handle.
"""
import os
import struct
import sys
from collections import Counter

OP2 = {
    0x00: "ADD", 0x01: "MUL", 0x02: "MUL_IEEE", 0x03: "MAX", 0x04: "MIN", 0x05: "MAX_DX10", 0x06: "MIN_DX10",
    0x08: "SETE", 0x09: "SETGT", 0x0A: "SETGE", 0x0B: "SETNE", 0x0C: "SETE_DX10", 0x0D: "SETGT_DX10",
    0x0E: "SETGE_DX10", 0x0F: "SETNE_DX10", 0x10: "FRACT", 0x11: "TRUNC", 0x12: "CEIL", 0x13: "RNDNE", 0x14: "FLOOR",
    0x15: "MOVA", 0x16: "MOVA_FLOOR", 0x18: "MOVA_INT", 0x19: "MOV", 0x1A: "NOP", 0x1E: "PRED_SETGT_UINT",
    0x1F: "PRED_SETGE_UINT", 0x20: "PRED_SETE", 0x21: "PRED_SETGT", 0x22: "PRED_SETGE", 0x23: "PRED_SETNE",
    0x24: "PRED_SET_INV", 0x25: "PRED_SET_POP", 0x26: "PRED_SET_CLR", 0x27: "PRED_SET_RESTORE",
    0x28: "PRED_SETE_PUSH", 0x29: "PRED_SETGT_PUSH", 0x2A: "PRED_SETGE_PUSH", 0x2B: "PRED_SETNE_PUSH",
    0x2C: "KILLE", 0x2D: "KILLGT", 0x2E: "KILLGE", 0x2F: "KILLNE", 0x30: "AND_INT", 0x31: "OR_INT", 0x32: "XOR_INT",
    0x33: "NOT_INT", 0x34: "ADD_INT", 0x35: "SUB_INT", 0x36: "MAX_INT", 0x37: "MIN_INT", 0x38: "MAX_UINT",
    0x39: "MIN_UINT", 0x3A: "SETE_INT", 0x3B: "SETGT_INT", 0x3C: "SETGE_INT", 0x3D: "SETNE_INT", 0x3E: "SETGT_UINT",
    0x3F: "SETGE_UINT", 0x40: "KILLGT_UINT", 0x41: "KILLGE_UINT", 0x42: "PRED_SETE_INT", 0x43: "PRED_SETGT_INT",
    0x44: "PRED_SETGE_INT", 0x45: "PRED_SETNE_INT", 0x46: "KILLE_INT", 0x47: "KILLGT_INT", 0x48: "KILLGE_INT",
    0x49: "KILLNE_INT", 0x4A: "PRED_SETE_PUSH_INT", 0x4B: "PRED_SETGT_PUSH_INT", 0x4C: "PRED_SETGE_PUSH_INT",
    0x4D: "PRED_SETNE_PUSH_INT", 0x4E: "PRED_SETLT_PUSH_INT", 0x4F: "PRED_SETLE_PUSH_INT", 0x50: "DOT4",
    0x51: "DOT4_IEEE", 0x52: "CUBE", 0x53: "MAX4", 0x60: "MOVA_GPR_INT", 0x61: "EXP_IEEE", 0x62: "LOG_CLAMPED",
    0x63: "LOG_IEEE", 0x64: "RECIP_CLAMPED", 0x65: "RECIP_FF", 0x66: "RECIP_IEEE", 0x67: "RECIPSQRT_CLAMPED",
    0x68: "RECIPSQRT_FF", 0x69: "RECIPSQRT_IEEE", 0x6A: "SQRT_IEEE", 0x6B: "FLT_TO_INT", 0x6C: "INT_TO_FLT",
    0x6D: "UINT_TO_FLT", 0x6E: "SIN", 0x6F: "COS", 0x70: "ASHR_INT", 0x71: "LSHR_INT", 0x72: "LSHL_INT",
    0x73: "MULLO_INT", 0x74: "MULHI_INT", 0x75: "MULLO_UINT", 0x76: "MULHI_UINT", 0x77: "RECIP_INT",
    0x78: "RECIP_UINT", 0x79: "FLT_TO_UINT",
}
OP3 = {0x08: "BFE_UINT", 0x09: "BFE_INT", 0x0A: "BFI_INT", 0x0C: "MULADD_IEEE?", 0x10: "MULADD",
       0x11: "MULADD_M2", 0x12: "MULADD_M4", 0x13: "MULADD_D2", 0x14: "MULADD_IEEE", 0x15: "MULADD_IEEE_M2",
       0x16: "MULADD_IEEE_M4", 0x17: "MULADD_IEEE_D2", 0x18: "CNDE", 0x19: "CNDGT", 0x1A: "CNDGE",
       0x1C: "CNDE_INT", 0x1D: "CNDGT_INT", 0x1E: "CNDGE_INT"}

# integer ops a float-only GPU can carry out when the values are small integers
ARITH_INT = {"ADD_INT", "SUB_INT", "MAX_INT", "MIN_INT", "MAX_UINT", "MIN_UINT", "SETE_INT", "SETGT_INT",
             "SETGE_INT", "SETNE_INT", "SETGT_UINT", "SETGE_UINT", "PRED_SETE_INT", "PRED_SETGT_INT",
             "PRED_SETGE_INT", "PRED_SETNE_INT", "PRED_SETGT_UINT", "PRED_SETGE_UINT", "KILLE_INT", "KILLGT_INT",
             "KILLGE_INT", "KILLNE_INT", "KILLGT_UINT", "KILLGE_UINT", "CNDE_INT", "CNDGT_INT", "CNDGE_INT",
             "FLT_TO_INT", "FLT_TO_UINT", "INT_TO_FLT", "UINT_TO_FLT", "MOVA_INT", "MOVA_GPR_INT", "MULLO_INT",
             "MULLO_UINT", "PRED_SETE_PUSH_INT", "PRED_SETGT_PUSH_INT", "PRED_SETGE_PUSH_INT", "PRED_SETNE_PUSH_INT",
             "PRED_SETLT_PUSH_INT", "PRED_SETLE_PUSH_INT"}
# bit operations: only expressible on a float GPU for known small ranges (shift by a constant = scale)
BIT_INT = {"AND_INT", "OR_INT", "XOR_INT", "NOT_INT", "ASHR_INT", "LSHR_INT", "LSHL_INT", "MULHI_INT", "MULHI_UINT",
           "RECIP_INT", "RECIP_UINT", "BFE_UINT", "BFE_INT", "BFI_INT"}

CF_ALU_OPS = {0x8, 0x9, 0xA, 0xB, 0xC, 0xD, 0xE, 0xF}  # (w1 >> 26) & 0xF of an ALU CF word
CF_NAMES = {0x00: "NOP", 0x01: "TEX", 0x02: "VTX", 0x03: "VTX_TC", 0x04: "LOOP_START", 0x05: "LOOP_END",
            0x06: "LOOP_START_DX10", 0x07: "LOOP_START_NO_AL", 0x08: "LOOP_CONTINUE", 0x09: "LOOP_BREAK",
            0x0A: "JUMP", 0x0B: "PUSH", 0x0C: "PUSH_ELSE", 0x0D: "ELSE", 0x0E: "POP", 0x0F: "POP_JUMP",
            0x10: "POP_PUSH", 0x11: "POP_PUSH_ELSE", 0x12: "CALL", 0x13: "CALL_FS", 0x14: "RETURN", 0x15: "EMIT_VERTEX",
            0x16: "EMIT_CUT_VERTEX", 0x17: "CUT_VERTEX", 0x18: "KILL", 0x1A: "WAIT_ACK", 0x1B: "TC_ACK",
            0x1C: "VC_ACK", 0x1D: "JUMPTABLE", 0x1E: "GLOBAL_WAVE_SYNC", 0x1F: "HALT", 0x20: "MEM_STREAM0",
            0x21: "MEM_STREAM1", 0x22: "MEM_STREAM2", 0x23: "MEM_STREAM3", 0x24: "MEM_SCRATCH", 0x25: "MEM_REDUCTION",
            0x26: "MEM_RING", 0x27: "EXPORT", 0x28: "EXPORT_DONE"}
SRC_LITERAL = 253


def decode(prog):
    """(alu op names Counter, cf op names Counter, gprs used, ok)"""
    n = len(prog) // 4
    w = struct.unpack_from(f"<{n}I", prog)
    alu, cfs = Counter(), Counter()
    gprs = 0
    i, ok = 0, True
    seen_end = False
    while i * 2 + 1 < n and not seen_end and i < 4096:
        w0, w1 = w[i * 2], w[i * 2 + 1]
        i += 1
        if ((w1 >> 23) & 0x7F) >= 0x40:  # ALU clause
            op = (w1 >> 26) & 0xF
            cfs["ALU" if op == 8 else f"ALU_{op:x}"] += 1
            addr, count = w0 & 0x3FFFFF, ((w1 >> 18) & 0x7F) + 1
            k = 0
            slot = addr
            lit_chans = 0
            while k < count:
                if slot * 2 + 1 >= n:
                    ok = False
                    break
                a0, a1 = w[slot * 2], w[slot * 2 + 1]
                slot += 1
                k += 1
                srcs = [a0 & 0x1FF, (a0 >> 13) & 0x1FF]
                chans = [(a0 >> 10) & 3, (a0 >> 23) & 3]
                op3 = (a1 >> 13) & 0x1F
                if op3 >= 8:
                    name = OP3.get(op3, f"OP3_{op3:x}")
                    srcs.append(a1 & 0x1FF)
                    chans.append((a1 >> 10) & 3)
                else:
                    name = OP2.get((a1 >> 7) & 0x7FF, f"OP2_{(a1 >> 7) & 0x7FF:x}")
                alu[name] += 1
                gprs = max(gprs, ((a1 >> 21) & 0x7F) + 1 if ((a1 >> 21) & 0x7F) < 124 else 0)
                for s, c in zip(srcs, chans):
                    if s == SRC_LITERAL:
                        lit_chans |= 1 << c
                if (a0 >> 31) & 1:  # last in group: literals follow
                    if lit_chans:
                        lits = 4 if lit_chans & 0xC else 2
                        slot += lits // 2
                    lit_chans = 0
            continue
        op = (w1 >> 23) & 0x7F
        name = CF_NAMES.get(op, f"CF_{op:x}")
        cfs[name] += 1
        if (w1 >> 21) & 1:  # END_OF_PROGRAM
            seen_end = True
    return alu, cfs, gprs, ok


def main(argv):
    if not argv:
        raise SystemExit(__doc__)
    folder = argv[0]
    nlist = int(argv[argv.index("--list") + 1]) if "--list" in argv else 0
    kinds = Counter()
    total_ops = Counter()
    shaders_with = Counter()
    per = []
    for name in sorted(os.listdir(folder)):
        if not name.endswith(".bin"):
            continue
        d = open(os.path.join(folder, name), "rb").read()
        hsize, psize = struct.unpack_from(">II", d, 0)
        prog = d[8 + hsize:8 + hsize + psize]
        alu, cfs, gprs, ok = decode(prog)
        kind = name[0]
        kinds[kind] += 1
        total_ops.update(alu)
        ints = sorted(o for o in alu if o in ARITH_INT)
        bits = sorted(o for o in alu if o in BIT_INT)
        for o in set(alu):
            shaders_with[o] += 1
        per.append((name, kind, sum(alu.values()), gprs, ints, bits, ok, cfs))
    n = len(per)
    print(f"{n} shaders: " + ", ".join(f"{k}={v}" for k, v in sorted(kinds.items())))
    if not n:
        return
    with_int = sum(1 for p in per if p[4])
    with_bits = sum(1 for p in per if p[5])
    loops = sum(1 for p in per if any(c.startswith("LOOP") for c in p[7]))
    branches = sum(1 for p in per if any(c in ("JUMP", "ELSE", "POP_JUMP", "PUSH", "ALU_9", "ALU_a") for c in p[7]))
    bad = sum(1 for p in per if not p[6])
    print(f"  integer arithmetic: {with_int} shaders; bit operations: {with_bits}; loops: {loops}; "
          f"branches: {branches}; decode problems: {bad}")
    sizes = sorted(p[2] for p in per)
    print(f"  ALU instructions per shader: median {sizes[n // 2]}, 90% {sizes[n * 9 // 10]}, max {sizes[-1]}")
    g = sorted(p[3] for p in per)
    print(f"  GPRs: median {g[n // 2]}, 90% {g[n * 9 // 10]}, max {g[-1]}")
    print("  integer/bit ops, by shaders using them:")
    for o, c in sorted(shaders_with.items(), key=lambda x: -x[1]):
        if o in ARITH_INT or o in BIT_INT:
            print(f"    {o:20s} {c:5d} shaders, {total_ops[o]:7d} uses{'  (bit)' if o in BIT_INT else ''}")
    unknown = [o for o in total_ops if o.startswith(("OP2_", "OP3_"))]
    if unknown:
        print("  unknown ops:", unknown)
    for p in per[:nlist]:
        print(p[0], p[2], p[3], p[4], p[5])


if __name__ == "__main__":
    main(sys.argv[1:])
