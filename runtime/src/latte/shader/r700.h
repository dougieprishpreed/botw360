// Latte's shader programs (R700 microcode), decoded.
//
// Field layouts and semantics: AMD, "R700-Family Instruction Set Architecture" (March 2009): control flow 9.1-9.4,
// ALU 9.5, vertex fetch 9.6, texture fetch 9.7; slot assignment 4.7.2; the predicate and the active mask 4.6 and 3.
// This file and r700_decode.cpp stand alone (no runtime headers), so tools/shaders builds them for the PC too.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

namespace latte::r700 {

// ALU source selects (9.5)
enum : uint16_t {
    kSelGprEnd = 128,      // 0-127 GPRs
    kSelKc0 = 128,         // 128-159: kcache bank 0
    kSelKc1 = 160,         // 160-191: kcache bank 1
    kSelZero = 248,
    kSelOne = 249,         // 1.0f
    kSelOneInt = 250,      // 1
    kSelMinusOneInt = 251, // -1
    kSelHalf = 252,        // 0.5f
    kSelLiteral = 253,
    kSelPv = 254,
    kSelPs = 255,
    kSelCfile = 256,       // 256-511: the constant file (uniform-register shaders)
};

// OP2 codes (ALU_INST, 11 bits) the translator names; the rest keep their numbers.
enum Op2 : uint16_t {
    ADD = 0x00, MUL = 0x01, MUL_IEEE = 0x02, MAX = 0x03, MIN = 0x04, MAX_DX10 = 0x05, MIN_DX10 = 0x06,
    SETE = 0x08, SETGT = 0x09, SETGE = 0x0A, SETNE = 0x0B, SETE_DX10 = 0x0C, SETGT_DX10 = 0x0D, SETGE_DX10 = 0x0E,
    SETNE_DX10 = 0x0F, FRACT = 0x10, TRUNC = 0x11, CEIL = 0x12, RNDNE = 0x13, FLOOR = 0x14, MOVA = 0x15,
    MOVA_FLOOR = 0x16, MOVA_INT = 0x18, MOV = 0x19, NOP = 0x1A, PRED_SETGT_UINT = 0x1E, PRED_SETGE_UINT = 0x1F,
    PRED_SETE = 0x20, PRED_SETGT = 0x21, PRED_SETGE = 0x22, PRED_SETNE = 0x23, PRED_SET_INV = 0x24,
    PRED_SET_POP = 0x25, PRED_SET_CLR = 0x26, PRED_SET_RESTORE = 0x27, PRED_SETE_PUSH = 0x28,
    PRED_SETGT_PUSH = 0x29, PRED_SETGE_PUSH = 0x2A, PRED_SETNE_PUSH = 0x2B, KILLE = 0x2C, KILLGT = 0x2D,
    KILLGE = 0x2E, KILLNE = 0x2F, AND_INT = 0x30, OR_INT = 0x31, XOR_INT = 0x32, NOT_INT = 0x33, ADD_INT = 0x34,
    SUB_INT = 0x35, MAX_INT = 0x36, MIN_INT = 0x37, MAX_UINT = 0x38, MIN_UINT = 0x39, SETE_INT = 0x3A,
    SETGT_INT = 0x3B, SETGE_INT = 0x3C, SETNE_INT = 0x3D, SETGT_UINT = 0x3E, SETGE_UINT = 0x3F, KILLGT_UINT = 0x40,
    KILLGE_UINT = 0x41, PRED_SETE_INT = 0x42, PRED_SETGT_INT = 0x43, PRED_SETGE_INT = 0x44, PRED_SETNE_INT = 0x45,
    KILLE_INT = 0x46, KILLGT_INT = 0x47, KILLGE_INT = 0x48, KILLNE_INT = 0x49, PRED_SETE_PUSH_INT = 0x4A,
    PRED_SETGT_PUSH_INT = 0x4B, PRED_SETGE_PUSH_INT = 0x4C, PRED_SETNE_PUSH_INT = 0x4D, PRED_SETLT_PUSH_INT = 0x4E,
    PRED_SETLE_PUSH_INT = 0x4F, DOT4 = 0x50, DOT4_IEEE = 0x51, CUBE = 0x52, MAX4 = 0x53, MOVA_GPR_INT = 0x60,
    EXP_IEEE = 0x61, LOG_CLAMPED = 0x62, LOG_IEEE = 0x63, RECIP_CLAMPED = 0x64, RECIP_FF = 0x65, RECIP_IEEE = 0x66,
    RECIPSQRT_CLAMPED = 0x67, RECIPSQRT_FF = 0x68, RECIPSQRT_IEEE = 0x69, SQRT_IEEE = 0x6A, FLT_TO_INT = 0x6B,
    INT_TO_FLT = 0x6C, UINT_TO_FLT = 0x6D, SIN = 0x6E, COS = 0x6F, ASHR_INT = 0x70, LSHR_INT = 0x71, LSHL_INT = 0x72,
    MULLO_INT = 0x73, MULHI_INT = 0x74, MULLO_UINT = 0x75, MULHI_UINT = 0x76, RECIP_INT = 0x77, RECIP_UINT = 0x78,
    FLT_TO_UINT = 0x79,
};
// OP3 codes (5 bits)
enum Op3 : uint8_t {
    BFE_UINT = 0x08, BFE_INT = 0x09, BFI_INT = 0x0A, FMA = 0x0B, MULADD = 0x10, MULADD_M2 = 0x11, MULADD_M4 = 0x12,
    MULADD_D2 = 0x13, MULADD_IEEE = 0x14, MULADD_IEEE_M2 = 0x15, MULADD_IEEE_M4 = 0x16, MULADD_IEEE_D2 = 0x17,
    CNDE = 0x18, CNDGT = 0x19, CNDGE = 0x1A, CNDE_INT = 0x1C, CNDGT_INT = 0x1D, CNDGE_INT = 0x1E,
};

struct Src {
    uint16_t sel = 0;
    uint8_t chan = 0;
    bool neg = false, abs = false, rel = false;
    uint32_t literal = 0;  // sel == kSelLiteral: the group's literal for chan
};

struct Alu {
    bool op3 = false;
    uint16_t op = 0;     // OP2 or OP3 code
    uint8_t unit = 0;    // 0-3 x y z w, 4 t (4.7.2)
    uint8_t nsrc = 0;
    Src src[3];
    uint8_t dst_gpr = 0, dst_chan = 0;
    bool dst_rel = false;
    bool write = true;   // OP3 always writes; OP2 by WRITE_MASK
    bool clamp = false;
    uint8_t omod = 0;    // 1 *2, 2 *4, 3 /2
    uint8_t pred_sel = 0;  // 2 (PRED_SEL_ZERO): only where the predicate is clear, 3 (PRED_SEL_ONE): only where set
    bool update_pred = false, update_exec = false;
    uint8_t index_mode = 0;
};

struct Group {
    std::vector<Alu> alu;
};

struct Kcache {
    uint8_t mode = 0;   // 0 unused, 1 sixteen constants, 2 thirty-two, 3 thirty-two (locked loop index)
    uint8_t bank = 0;   // the uniform block
    uint16_t addr = 0;  // first constant (in vec4s): KCACHE_ADDR * 16
};

struct Fetch {
    bool vtx = false;  // a vertex/buffer fetch (VTX clause, or VTX_FETCH in a TEX clause)
    uint8_t op = 0;    // TEX_INST / VTX_INST
    uint8_t resource = 0, sampler = 0;
    uint8_t src_gpr = 0, dst_gpr = 0;
    bool src_rel = false, dst_rel = false;
    uint8_t src_sel[4] = {0, 1, 2, 3};  // 0-3 xyzw, 4 0, 5 1, 7 masked
    uint8_t dst_sel[4] = {0, 1, 2, 3};
    // texture fetches
    int8_t lod_bias = 0;            // 1/16ths? (7-bit signed, 3.4 fixed point in the ISA)
    uint8_t coord_normalized = 0xF; // bit per component: normalized coordinates
    int8_t offset[3] = {0, 0, 0};
    // vertex fetches
    uint8_t fetch_type = 0;         // 0 per vertex, 1 per instance, 2 no index offset
    uint8_t data_format = 0, num_format = 0;
    bool format_signed = false, srf_mode = false, use_const_fields = false;
    uint8_t endian = 0;
    uint8_t mega_fetch_count = 0;
    uint32_t offset_bytes = 0;
};

struct Cf {
    bool alu = false;
    uint8_t inst = 0;    // CF_INST: 7 bits, or the ALU CF's 4 bits when alu
    uint32_t addr = 0;
    uint32_t count = 0;
    uint8_t pop_count = 0, cf_const = 0, cond = 0;
    bool end = false, barrier = false, valid_pixel_mode = false, whole_quad = false;
    Kcache kc[2];
    // exports
    uint8_t exp_type = 0;      // 0 pixel, 1 position, 2 parameter
    uint16_t array_base = 0;
    uint8_t rw_gpr = 0;
    bool rw_rel = false;
    uint8_t sel[4] = {0, 1, 2, 3};
    uint8_t burst = 1;
    // clause contents
    std::vector<Group> groups;
    std::vector<Fetch> fetches;
};

// CF_INST values (9.2)
enum CfInst : uint8_t {
    CF_NOP = 0x00, CF_TEX = 0x01, CF_VTX = 0x02, CF_VTX_TC = 0x03, CF_LOOP_START = 0x04, CF_LOOP_END = 0x05,
    CF_LOOP_START_DX10 = 0x06, CF_LOOP_START_NO_AL = 0x07, CF_LOOP_CONTINUE = 0x08, CF_LOOP_BREAK = 0x09,
    CF_JUMP = 0x0A, CF_PUSH = 0x0B, CF_PUSH_ELSE = 0x0C, CF_ELSE = 0x0D, CF_POP = 0x0E, CF_POP_JUMP = 0x0F,
    CF_POP_PUSH = 0x10, CF_POP_PUSH_ELSE = 0x11, CF_CALL = 0x12, CF_CALL_FS = 0x13, CF_RETURN = 0x14,
    CF_EMIT_VERTEX = 0x15, CF_EMIT_CUT_VERTEX = 0x16, CF_CUT_VERTEX = 0x17, CF_KILL = 0x18, CF_WAIT_ACK = 0x1A,
    CF_TC_ACK = 0x1B, CF_VC_ACK = 0x1C, CF_JUMPTABLE = 0x1D, CF_GLOBAL_WAVE_SYNC = 0x1E, CF_HALT = 0x1F,
    CF_MEM_STREAM0 = 0x20, CF_MEM_STREAM1 = 0x21, CF_MEM_STREAM2 = 0x22, CF_MEM_STREAM3 = 0x23,
    CF_MEM_SCRATCH = 0x24, CF_MEM_REDUCTION = 0x25, CF_MEM_RING = 0x26, CF_EXPORT = 0x27, CF_EXPORT_DONE = 0x28,
};
// ALU CF_INST values (9.3)
enum AluCfInst : uint8_t {
    CF_ALU = 8, CF_ALU_PUSH_BEFORE = 9, CF_ALU_POP_AFTER = 10, CF_ALU_POP2_AFTER = 11, CF_ALU_CONTINUE = 13,
    CF_ALU_BREAK = 14, CF_ALU_ELSE_AFTER = 15,
};
// texture and vertex fetch instructions (9.6, 9.7)
enum FetchInst : uint8_t {
    VTX_FETCH = 0x00, VTX_SEMANTIC = 0x01, TEX_LD = 0x03, TEX_GET_TEXTURE_RESINFO = 0x04, TEX_GET_NUMBER_OF_SAMPLES = 0x05,
    TEX_GET_LOD = 0x06, TEX_GET_GRADIENTS_H = 0x07, TEX_GET_GRADIENTS_V = 0x08, TEX_SET_GRADIENTS_H = 0x0B,
    TEX_SET_GRADIENTS_V = 0x0C, TEX_PASS = 0x0D, TEX_SET_CUBEMAP_INDEX = 0x0E, TEX_FETCH4 = 0x0F, TEX_SAMPLE = 0x10, TEX_SAMPLE_L = 0x11,
    TEX_SAMPLE_LB = 0x12, TEX_SAMPLE_LZ = 0x13, TEX_SAMPLE_G = 0x14, TEX_SAMPLE_G_L = 0x15, TEX_SAMPLE_G_LB = 0x16,
    TEX_SAMPLE_G_LZ = 0x17, TEX_SAMPLE_C = 0x18, TEX_SAMPLE_C_L = 0x19, TEX_SAMPLE_C_LB = 0x1A, TEX_SAMPLE_C_LZ = 0x1B,
    TEX_SAMPLE_C_G = 0x1C, TEX_SAMPLE_C_G_L = 0x1D, TEX_SAMPLE_C_G_LB = 0x1E, TEX_SAMPLE_C_G_LZ = 0x1F,
};

struct Program {
    std::vector<Cf> cf;
    std::string error;  // why decoding stopped, empty when it reached END_OF_PROGRAM
};

// program: the microcode in little-endian 32-bit words, as the GPU reads it.
bool decode(const uint8_t* program, size_t bytes, Program& out);

// Names for logs and the disassembly tools/shaders prints.
const char* op2_name(uint16_t op);
const char* op3_name(uint8_t op);
const char* cf_name(const Cf& cf);
const char* fetch_name(uint8_t op);
// ops the trans unit alone carries out (4.7.2)
bool trans_only(uint16_t op2);
// how many sources an OP2 reads
int op2_sources(uint16_t op2);
}  // namespace latte::r700
