// R700 microcode decoder (r700.h).
#include "r700.h"

#include <stdio.h>

namespace latte::r700 {
namespace {

struct Words {
    const uint8_t* p;
    size_t n;  // 32-bit words
    uint32_t at(size_t i) const {
        if (i >= n) return 0;
        const uint8_t* q = p + i * 4;
        return (uint32_t)q[0] | (uint32_t)q[1] << 8 | (uint32_t)q[2] << 16 | (uint32_t)q[3] << 24;
    }
};

uint32_t bits(uint32_t w, int lo, int n) { return (w >> lo) & ((1u << n) - 1); }

bool decode_alu_clause(const Words& w, Cf& cf, std::string& err) {
    // COUNT counts 64-bit slots, literals included (9.3)
    const size_t end = (size_t)cf.addr + cf.count;
    size_t slot = cf.addr;
    Group g;
    while (slot < end) {
        if (slot * 2 + 1 >= w.n) {
            err = "ALU clause runs past the program";
            return false;
        }
        const uint32_t a0 = w.at(slot * 2), a1 = w.at(slot * 2 + 1);
        slot++;
        Alu a;
        a.src[0].sel = (uint16_t)bits(a0, 0, 9);
        a.src[0].rel = bits(a0, 9, 1);
        a.src[0].chan = (uint8_t)bits(a0, 10, 2);
        a.src[0].neg = bits(a0, 12, 1);
        a.src[1].sel = (uint16_t)bits(a0, 13, 9);
        a.src[1].rel = bits(a0, 22, 1);
        a.src[1].chan = (uint8_t)bits(a0, 23, 2);
        a.src[1].neg = bits(a0, 25, 1);
        a.index_mode = (uint8_t)bits(a0, 26, 3);
        a.pred_sel = (uint8_t)bits(a0, 29, 2);
        const bool last = bits(a0, 31, 1);
        const uint32_t op3 = bits(a1, 13, 5);
        if (op3 >= 8) {
            a.op3 = true;
            a.op = (uint16_t)op3;
            a.nsrc = 3;
            a.src[2].sel = (uint16_t)bits(a1, 0, 9);
            a.src[2].rel = bits(a1, 9, 1);
            a.src[2].chan = (uint8_t)bits(a1, 10, 2);
            a.src[2].neg = bits(a1, 12, 1);
            a.write = true;
        } else {
            a.op = (uint16_t)bits(a1, 7, 11);
            a.nsrc = (uint8_t)op2_sources(a.op);
            a.src[0].abs = bits(a1, 0, 1);
            a.src[1].abs = bits(a1, 1, 1);
            a.update_exec = bits(a1, 2, 1);
            a.update_pred = bits(a1, 3, 1);
            a.write = bits(a1, 4, 1);
            a.omod = (uint8_t)bits(a1, 5, 2);
        }
        a.dst_gpr = (uint8_t)bits(a1, 21, 7);
        a.dst_rel = bits(a1, 28, 1);
        a.dst_chan = (uint8_t)bits(a1, 29, 2);
        a.clamp = bits(a1, 31, 1);
        g.alu.push_back(a);
        if (!last) {
            if (g.alu.size() > 5) {
                err = "an ALU group of more than five instructions";
                return false;
            }
            continue;
        }
        // units (4.7.2): a vector op takes its destination channel's unit unless an earlier one has it
        bool taken[5] = {};
        int lit_hi = -1;
        for (Alu& x : g.alu) {
            if (!x.op3 && trans_only(x.op)) {
                x.unit = 4;
            } else if (!taken[x.dst_chan]) {
                x.unit = x.dst_chan;
            } else {
                x.unit = 4;
            }
            if (taken[x.unit]) {
                err = "two ALU instructions in one unit";
                return false;
            }
            taken[x.unit] = true;
            for (int s = 0; s < x.nsrc; s++)
                if (x.src[s].sel == kSelLiteral && (int)x.src[s].chan > lit_hi) lit_hi = x.src[s].chan;
        }
        if (lit_hi >= 0) {
            const int nlit = lit_hi < 2 ? 2 : 4;
            if (slot * 2 + nlit > w.n) {
                err = "literals run past the program";
                return false;
            }
            uint32_t lit[4] = {};
            for (int i = 0; i < nlit; i++) lit[i] = w.at(slot * 2 + i);
            slot += nlit / 2;
            for (Alu& x : g.alu)
                for (int s = 0; s < x.nsrc; s++)
                    if (x.src[s].sel == kSelLiteral) x.src[s].literal = lit[x.src[s].chan];
        }
        cf.groups.push_back(std::move(g));
        g = Group();
    }
    if (!g.alu.empty()) {
        err = "an ALU clause ends inside a group";
        return false;
    }
    return true;
}

void decode_vtx(uint32_t f0, uint32_t f1, uint32_t f2, Fetch& f) {
    f.vtx = true;
    f.op = (uint8_t)bits(f0, 0, 5);
    f.fetch_type = (uint8_t)bits(f0, 5, 2);
    f.resource = (uint8_t)bits(f0, 8, 8);
    f.src_gpr = (uint8_t)bits(f0, 16, 7);
    f.src_rel = bits(f0, 23, 1);
    f.src_sel[0] = (uint8_t)bits(f0, 24, 2);
    f.mega_fetch_count = (uint8_t)bits(f0, 26, 6);
    f.dst_gpr = (uint8_t)bits(f1, 0, 7);
    f.dst_rel = bits(f1, 7, 1);
    for (int c = 0; c < 4; c++) f.dst_sel[c] = (uint8_t)bits(f1, 9 + 3 * c, 3);
    f.use_const_fields = bits(f1, 21, 1);
    f.data_format = (uint8_t)bits(f1, 22, 6);
    f.num_format = (uint8_t)bits(f1, 28, 2);
    f.format_signed = bits(f1, 30, 1);
    f.srf_mode = bits(f1, 31, 1);
    f.offset_bytes = bits(f2, 0, 16);
    f.endian = (uint8_t)bits(f2, 16, 2);
}

void decode_tex(uint32_t f0, uint32_t f1, uint32_t f2, Fetch& f) {
    f.vtx = false;
    f.op = (uint8_t)bits(f0, 0, 5);
    f.resource = (uint8_t)bits(f0, 8, 8);
    f.src_gpr = (uint8_t)bits(f0, 16, 7);
    f.src_rel = bits(f0, 23, 1);
    f.dst_gpr = (uint8_t)bits(f1, 0, 7);
    f.dst_rel = bits(f1, 7, 1);
    for (int c = 0; c < 4; c++) f.dst_sel[c] = (uint8_t)bits(f1, 9 + 3 * c, 3);
    const uint32_t lb = bits(f1, 21, 7);
    f.lod_bias = (int8_t)(lb & 0x40 ? (int)lb - 128 : (int)lb);
    f.coord_normalized = (uint8_t)bits(f1, 28, 4);
    for (int c = 0; c < 3; c++) {
        const uint32_t o = bits(f2, 5 * c, 5);
        f.offset[c] = (int8_t)(o & 0x10 ? (int)o - 32 : (int)o);
    }
    f.sampler = (uint8_t)bits(f2, 15, 5);
    for (int c = 0; c < 4; c++) f.src_sel[c] = (uint8_t)bits(f2, 20 + 3 * c, 3);
}

bool decode_fetch_clause(const Words& w, Cf& cf, std::string& err) {
    for (uint32_t i = 0; i < cf.count; i++) {
        const size_t q = (size_t)cf.addr * 2 + i * 4;
        if (q + 3 > w.n) {
            err = "fetch clause runs past the program";
            return false;
        }
        Fetch f;
        const uint32_t f0 = w.at(q), f1 = w.at(q + 1), f2 = w.at(q + 2);
        // a VTX clause holds vertex fetches; a TEX clause texture fetches and VTX_FETCH, a buffer read in the vertex
        // fetch layout
        if (cf.inst != CF_TEX || bits(f0, 0, 5) == VTX_FETCH)
            decode_vtx(f0, f1, f2, f);
        else
            decode_tex(f0, f1, f2, f);
        cf.fetches.push_back(f);
    }
    return true;
}

}  // namespace

bool trans_only(uint16_t op) {
    switch (op) {
        case EXP_IEEE: case LOG_CLAMPED: case LOG_IEEE: case RECIP_CLAMPED: case RECIP_FF: case RECIP_IEEE:
        case RECIPSQRT_CLAMPED: case RECIPSQRT_FF: case RECIPSQRT_IEEE: case SQRT_IEEE: case SIN: case COS:
        case FLT_TO_INT: case INT_TO_FLT: case UINT_TO_FLT: case FLT_TO_UINT: case MULLO_INT: case MULHI_INT:
        case MULLO_UINT: case MULHI_UINT: case RECIP_INT: case RECIP_UINT:
            return true;
        default:
            return false;
    }
}

int op2_sources(uint16_t op) {
    switch (op) {
        case MOV: case FRACT: case TRUNC: case CEIL: case RNDNE: case FLOOR: case MOVA: case MOVA_FLOOR: case MOVA_INT:
        case NOP: case NOT_INT: case EXP_IEEE: case LOG_CLAMPED: case LOG_IEEE: case RECIP_CLAMPED: case RECIP_FF:
        case RECIP_IEEE: case RECIPSQRT_CLAMPED: case RECIPSQRT_FF: case RECIPSQRT_IEEE: case SQRT_IEEE:
        case FLT_TO_INT: case INT_TO_FLT: case UINT_TO_FLT: case SIN: case COS: case RECIP_INT: case RECIP_UINT:
        case FLT_TO_UINT: case PRED_SET_INV: case PRED_SET_POP: case PRED_SET_CLR: case PRED_SET_RESTORE:
        case MOVA_GPR_INT:
            return 1;
        default:
            return 2;
    }
}

bool decode(const uint8_t* program, size_t bytes, Program& out) {
    out = Program();
    const Words w{program, bytes / 4};
    for (size_t i = 0; i * 2 + 1 < w.n; i++) {
        if (i >= 4096) {
            out.error = "no END_OF_PROGRAM in 4096 control flow instructions";
            return false;
        }
        const uint32_t w0 = w.at(i * 2), w1 = w.at(i * 2 + 1);
        Cf cf;
        if (bits(w1, 29, 1)) {
            cf.alu = true;
            cf.inst = (uint8_t)bits(w1, 26, 4);
            cf.addr = bits(w0, 0, 22);
            cf.kc[0].bank = (uint8_t)bits(w0, 22, 4);
            cf.kc[1].bank = (uint8_t)bits(w0, 26, 4);
            cf.kc[0].mode = (uint8_t)bits(w0, 30, 2);
            cf.kc[1].mode = (uint8_t)bits(w1, 0, 2);
            cf.kc[0].addr = (uint16_t)(bits(w1, 2, 8) * 16);
            cf.kc[1].addr = (uint16_t)(bits(w1, 10, 8) * 16);
            cf.count = bits(w1, 18, 7) + 1;
            cf.whole_quad = bits(w1, 30, 1);
            cf.barrier = bits(w1, 31, 1);
            if (!decode_alu_clause(w, cf, out.error)) return false;
            out.cf.push_back(std::move(cf));
            continue;
        }
        cf.inst = (uint8_t)bits(w1, 23, 7);
        cf.end = bits(w1, 21, 1);
        cf.valid_pixel_mode = bits(w1, 22, 1);
        cf.whole_quad = bits(w1, 30, 1);
        cf.barrier = bits(w1, 31, 1);
        if (cf.inst == CF_EXPORT || cf.inst == CF_EXPORT_DONE || (cf.inst >= CF_MEM_STREAM0 && cf.inst <= CF_MEM_RING)) {
            cf.array_base = (uint16_t)bits(w0, 0, 13);
            cf.exp_type = (uint8_t)bits(w0, 13, 2);
            cf.rw_gpr = (uint8_t)bits(w0, 15, 7);
            cf.rw_rel = bits(w0, 22, 1);
            for (int c = 0; c < 4; c++) cf.sel[c] = (uint8_t)bits(w1, 3 * c, 3);
            cf.burst = (uint8_t)(bits(w1, 17, 4) + 1);
        } else {
            cf.addr = w0;
            cf.pop_count = (uint8_t)bits(w1, 0, 3);
            cf.cf_const = (uint8_t)bits(w1, 3, 5);
            cf.cond = (uint8_t)bits(w1, 8, 2);
            cf.count = (bits(w1, 10, 3) | bits(w1, 19, 1) << 3) + 1;
            if (cf.inst == CF_TEX || cf.inst == CF_VTX || cf.inst == CF_VTX_TC) {
                if (!decode_fetch_clause(w, cf, out.error)) return false;
            }
        }
        // a subroutine (a fetch shader) ends at its RETURN, without END_OF_PROGRAM
        const bool end = cf.end || cf.inst == CF_RETURN;
        out.cf.push_back(std::move(cf));
        if (end) return true;
    }
    out.error = "the program ends without END_OF_PROGRAM";
    return false;
}

const char* op2_name(uint16_t op) {
    switch (op) {
#define N(x) case x: return #x;
        N(ADD) N(MUL) N(MUL_IEEE) N(MAX) N(MIN) N(MAX_DX10) N(MIN_DX10) N(SETE) N(SETGT) N(SETGE) N(SETNE)
        N(SETE_DX10) N(SETGT_DX10) N(SETGE_DX10) N(SETNE_DX10) N(FRACT) N(TRUNC) N(CEIL) N(RNDNE) N(FLOOR) N(MOVA)
        N(MOVA_FLOOR) N(MOVA_INT) N(MOV) N(NOP) N(PRED_SETGT_UINT) N(PRED_SETGE_UINT) N(PRED_SETE) N(PRED_SETGT)
        N(PRED_SETGE) N(PRED_SETNE) N(PRED_SET_INV) N(PRED_SET_POP) N(PRED_SET_CLR) N(PRED_SET_RESTORE)
        N(PRED_SETE_PUSH) N(PRED_SETGT_PUSH) N(PRED_SETGE_PUSH) N(PRED_SETNE_PUSH) N(KILLE) N(KILLGT) N(KILLGE)
        N(KILLNE) N(AND_INT) N(OR_INT) N(XOR_INT) N(NOT_INT) N(ADD_INT) N(SUB_INT) N(MAX_INT) N(MIN_INT) N(MAX_UINT)
        N(MIN_UINT) N(SETE_INT) N(SETGT_INT) N(SETGE_INT) N(SETNE_INT) N(SETGT_UINT) N(SETGE_UINT) N(KILLGT_UINT)
        N(KILLGE_UINT) N(PRED_SETE_INT) N(PRED_SETGT_INT) N(PRED_SETGE_INT) N(PRED_SETNE_INT) N(KILLE_INT)
        N(KILLGT_INT) N(KILLGE_INT) N(KILLNE_INT) N(PRED_SETE_PUSH_INT) N(PRED_SETGT_PUSH_INT) N(PRED_SETGE_PUSH_INT)
        N(PRED_SETNE_PUSH_INT) N(PRED_SETLT_PUSH_INT) N(PRED_SETLE_PUSH_INT) N(DOT4) N(DOT4_IEEE) N(CUBE) N(MAX4)
        N(MOVA_GPR_INT) N(EXP_IEEE) N(LOG_CLAMPED) N(LOG_IEEE) N(RECIP_CLAMPED) N(RECIP_FF) N(RECIP_IEEE)
        N(RECIPSQRT_CLAMPED) N(RECIPSQRT_FF) N(RECIPSQRT_IEEE) N(SQRT_IEEE) N(FLT_TO_INT) N(INT_TO_FLT) N(UINT_TO_FLT)
        N(SIN) N(COS) N(ASHR_INT) N(LSHR_INT) N(LSHL_INT) N(MULLO_INT) N(MULHI_INT) N(MULLO_UINT) N(MULHI_UINT)
        N(RECIP_INT) N(RECIP_UINT) N(FLT_TO_UINT)
#undef N
        default: {
            static thread_local char b[16];
            snprintf(b, sizeof b, "OP2_%x", op);
            return b;
        }
    }
}

const char* op3_name(uint8_t op) {
    switch (op) {
#define N(x) case x: return #x;
        N(BFE_UINT) N(BFE_INT) N(BFI_INT) N(FMA) N(MULADD) N(MULADD_M2) N(MULADD_M4) N(MULADD_D2) N(MULADD_IEEE)
        N(MULADD_IEEE_M2) N(MULADD_IEEE_M4) N(MULADD_IEEE_D2) N(CNDE) N(CNDGT) N(CNDGE) N(CNDE_INT) N(CNDGT_INT)
        N(CNDGE_INT)
#undef N
        default: {
            static thread_local char b[16];
            snprintf(b, sizeof b, "OP3_%x", op);
            return b;
        }
    }
}

const char* cf_name(const Cf& cf) {
    if (cf.alu) {
        switch (cf.inst) {
            case CF_ALU: return "ALU";
            case CF_ALU_PUSH_BEFORE: return "ALU_PUSH_BEFORE";
            case CF_ALU_POP_AFTER: return "ALU_POP_AFTER";
            case CF_ALU_POP2_AFTER: return "ALU_POP2_AFTER";
            case CF_ALU_CONTINUE: return "ALU_CONTINUE";
            case CF_ALU_BREAK: return "ALU_BREAK";
            case CF_ALU_ELSE_AFTER: return "ALU_ELSE_AFTER";
            default: return "ALU_?";
        }
    }
    static const char* names[] = {"NOP", "TEX", "VTX", "VTX_TC", "LOOP_START", "LOOP_END", "LOOP_START_DX10",
                                  "LOOP_START_NO_AL", "LOOP_CONTINUE", "LOOP_BREAK", "JUMP", "PUSH", "PUSH_ELSE",
                                  "ELSE", "POP", "POP_JUMP", "POP_PUSH", "POP_PUSH_ELSE", "CALL", "CALL_FS", "RETURN",
                                  "EMIT_VERTEX", "EMIT_CUT_VERTEX", "CUT_VERTEX", "KILL", "?19", "WAIT_ACK", "TC_ACK",
                                  "VC_ACK", "JUMPTABLE", "GLOBAL_WAVE_SYNC", "HALT", "MEM_STREAM0", "MEM_STREAM1",
                                  "MEM_STREAM2", "MEM_STREAM3", "MEM_SCRATCH", "MEM_REDUCTION", "MEM_RING", "EXPORT",
                                  "EXPORT_DONE"};
    return cf.inst < sizeof names / sizeof *names ? names[cf.inst] : "CF_?";
}

const char* fetch_name(uint8_t op) {
    switch (op) {
        case VTX_FETCH: return "VTX_FETCH";
        case VTX_SEMANTIC: return "VTX_SEMANTIC";
        case TEX_LD: return "LD";
        case TEX_GET_TEXTURE_RESINFO: return "GET_TEXTURE_RESINFO";
        case TEX_GET_NUMBER_OF_SAMPLES: return "GET_NUMBER_OF_SAMPLES";
        case TEX_GET_LOD: return "GET_LOD";
        case TEX_GET_GRADIENTS_H: return "GET_GRADIENTS_H";
        case TEX_GET_GRADIENTS_V: return "GET_GRADIENTS_V";
        case TEX_SET_GRADIENTS_H: return "SET_GRADIENTS_H";
        case TEX_SET_GRADIENTS_V: return "SET_GRADIENTS_V";
        case TEX_PASS: return "PASS";
        case TEX_SET_CUBEMAP_INDEX: return "SET_CUBEMAP_INDEX";
        case TEX_FETCH4: return "FETCH4";
        case TEX_SAMPLE: return "SAMPLE";
        case TEX_SAMPLE_L: return "SAMPLE_L";
        case TEX_SAMPLE_LB: return "SAMPLE_LB";
        case TEX_SAMPLE_LZ: return "SAMPLE_LZ";
        case TEX_SAMPLE_G: return "SAMPLE_G";
        case TEX_SAMPLE_G_L: return "SAMPLE_G_L";
        case TEX_SAMPLE_G_LB: return "SAMPLE_G_LB";
        case TEX_SAMPLE_G_LZ: return "SAMPLE_G_LZ";
        case TEX_SAMPLE_C: return "SAMPLE_C";
        case TEX_SAMPLE_C_L: return "SAMPLE_C_L";
        case TEX_SAMPLE_C_LB: return "SAMPLE_C_LB";
        case TEX_SAMPLE_C_LZ: return "SAMPLE_C_LZ";
        case TEX_SAMPLE_C_G: return "SAMPLE_C_G";
        case TEX_SAMPLE_C_G_L: return "SAMPLE_C_G_L";
        case TEX_SAMPLE_C_G_LB: return "SAMPLE_C_G_LB";
        case TEX_SAMPLE_C_G_LZ: return "SAMPLE_C_G_LZ";
        default: return "FETCH_?";
    }
}
}  // namespace latte::r700
