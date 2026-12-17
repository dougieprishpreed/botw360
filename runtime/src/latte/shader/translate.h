// Latte (R700) shader programs to SPIR-V that xost's compiler (xsc) lowers for Xenos.
//
// Xenos has float ALUs only: no integer registers and no bit operations, and xsc takes integers as float-backed
// values. So the translation carries an integer as its value in a float (5 is 5.0f, a DX10 true -1.0f), not as its
// bits. A register keeps two views, made when something reads them: the float its bits are, and the integer they
// are. Constants and uniforms have both; a float computed has no integer view, and reading one (floatBitsToInt) is
// refused but for the sign-bit masks compilers use for abs and negate; an integer computed read as a float is taken
// as its value and counted. Integer arithmetic, compares and selects on values below 2^24 are exact that way, and so
// are shifts by constants, masks and bit field extracts, as float arithmetic on powers of two.
//
// Flow control is flattened. The active mask and its stack (R700 ISA 3.6) become booleans, and each register write a
// select on the active mask; JUMPs, which only skip work for groups with no pixel active, are ignored. Loops are
// refused for now.
//
// Bindings, in the interface's descriptor set, numbered from 0 in the order the shader first reads each resource
// (vulkan4xenon has bindings 0 to 31 a set): Result::bindings says what each is. A uniform block n (or the constant
// file, 0); its integer view, the same words converted to float(int32); texture slot n; or the textures' sizes, for
// unnormalized coordinates and size queries, a block whose row k holds slot tex_info_slots[k]'s width, height, depth
// and levels.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

#include "r700.h"

namespace latte::shader {

enum class Stage { Vertex, Pixel, Geometry };

struct BindingUse {
    enum Kind : uint8_t { Block, IntBlock, Texture, TexInfo };
    Kind kind;
    uint8_t index;  // block bank or texture slot
    bool shadow;    // a texture sampled with a compare
};

enum class TexDim : uint8_t { Tex2D, Tex2DArray, Tex3D, TexCube, Tex1D };

struct Interface {
    Stage kind = Stage::Pixel;
    uint8_t descriptor_set = 0;  // the set the shader's bindings are in
    bool uniform_blocks = true;  // the GX2 shader mode: uniform blocks (kcache banks), or the constant file
    // vertex: the registers the fetch shader fills (CALL_FS), one input each at its location
    struct Attrib {
        enum Kind : uint8_t {
            Unknown,  // as a float or an integer, the one value either way (a header alone doesn't say)
            Float,
            Int,      // an integer format: the input arrives as its value (a scaled format)
        };
        uint8_t gpr, location;
        Kind kind;
        // the register's x, y, z and w: the input's component 0-3, or 4 for 0 and 5 for 1 (the fetch's destination
        // swizzle, where the GPU reads the guest's attribute as it is)
        uint8_t swz[4] = {0, 1, 2, 3};
    };
    std::vector<Attrib> attribs;
    // vertex: parameter export n goes to location param_location[n] (0xFF: no pixel shader reads it)
    uint8_t param_location[32];
    // vertex: OpenGL's clip space (z from -w to w) to Vulkan's (0 to w)
    bool clip_z_half = true;
    // vertex: y negated, so a viewport whose y scale is negative (GX2's) can be set with a positive height
    bool flip_y = false;
    // pixel: R0 to R(num_inputs - 1) hold the interpolants at these locations
    uint8_t num_inputs = 0;
    uint8_t input_location[32];
    bool input_flat[32];
    // pixel: the window position in a register (SPI_PS_IN_CONTROL_0 POSITION_ENA/ADDR), the facing in a channel
    // (SPI_PS_IN_CONTROL_1 FRONT_FACE_ENA/CHAN/ALL_BITS/ADDR)
    int8_t position_gpr = -1;
    int8_t face_gpr = -1;
    uint8_t face_chan = 0;
    bool face_all_bits = false;
    // pixel: the alpha test (SX_ALPHA_TEST_CONTROL, SX_ALPHA_REF), fixed function on Latte: target 0's alpha against
    // the reference, the pixel discarded where it fails; 7 (ALWAYS) when off
    uint8_t alpha_func = 7;
    float alpha_ref = 0.0f;
    // what each texture slot holds; samplers compare (shadow) when SAMPLE_C* reads them
    TexDim tex_dim[32];
    // each block's size in vec4s when known (the GX2 shader's uniform block table), for reads at run-time indices
    uint16_t block_vec4s[16];
    // vertex: locations the pixel shader reads that no parameter export fills, and the constant each takes there
    // (SPI_PS_INPUT_CNTL DEFAULT_VAL: 0 (0,0,0,0), 1 (0,0,0,1), 2 (1,1,1,0), 3 (1,1,1,1)); -1 none
    int8_t default_input[32];
    Interface() {
        for (int i = 0; i < 32; i++) {
            param_location[i] = (uint8_t)i;
            input_location[i] = (uint8_t)i;
            input_flat[i] = false;
            tex_dim[i] = TexDim::Tex2D;
            default_input[i] = -1;
        }
        for (int i = 0; i < 16; i++) block_vec4s[i] = 0;
    }
};

struct Result {
    std::vector<uint32_t> spirv;
    std::string error;
    std::string where;  // the control flow instruction and ALU group the error is in
    std::vector<BindingUse> bindings;  // binding n is bindings[n]
    uint32_t blocks = 0;      // bit n: block n read
    uint32_t int_blocks = 0;  // bit n: block n read as integers
    uint32_t textures = 0;    // bit n: texture slot n sampled
    bool tex_info = false;    // the sizes block read
    uint16_t block_vec4s[16] = {};      // how much of each block the shader declares
    uint16_t int_block_vec4s[16] = {};  // and of each integer view
    // Xenos has 256 float constants a stage, so a block read at fixed places declares only the vec4s it reads: row k
    // of the declared block is vec4 block_rows[n][k] of block n. Empty: the block as it is, from vec4 0 (one read at
    // a run-time index). The same for the integer views; the texture sizes' row k is slot tex_info_slots[k]'s.
    std::vector<uint16_t> block_rows[16], int_block_rows[16];
    std::vector<uint8_t> tex_info_slots;
    uint8_t outputs = 0;      // pixel: bit n, colour target n written
    bool kills = false;
    // approximations taken
    uint32_t int_read_as_float = 0;  // an integer computed read as a float: its value, not its bits
    uint32_t or_as_add = 0;          // OR_INT of fields that may overlap
    uint32_t array_as_2d = 0;        // a 2D array texture sampled at layer 0
    uint32_t dropped_mrt = 0;        // colour exports to targets 4-7, past Xenos's four, left out
    uint32_t dropped_stream = 0;     // stream-out (MEM_STREAM) writes left out: no transform feedback yet
};

// The interface a GX2 shader header (GX2VertexShader / GX2PixelShader, big-endian) describes on its own: attribute
// registers from the semantic table and locations by index. The draw path links a pair by semantics instead.
bool interface_from_gx2_header(Interface& iface, const uint8_t* header, size_t bytes);

// The interfaces a draw's registers give, as GX2SetVertexShader and GX2SetPixelShader leave the context registers.
// regs: the register file, indexed by register address. The pixel shader's inputs take locations 0 to n-1 in their
// order; the vertex shader exports each parameter at the location of the input with its semantic, drops the others,
// and writes the default of each input none fills. Attributes take the locations of their semantic table entries.
struct PsInputs {
    uint8_t n = 0;
    uint8_t semantic[32] = {};
    uint8_t default_val[32] = {};
};
PsInputs ps_inputs_from_regs(const uint32_t* regs);
void ps_interface_from_regs(Interface& iface, const uint32_t* regs);
void vs_interface_from_regs(Interface& iface, const uint32_t* regs, const PsInputs& ps);
// texture slot n's dimension (SQ_TEX_RESOURCE_WORD0 DIM) for slots a stage's resources hold
void tex_dims_from_regs(Interface& iface, const uint32_t* regs, uint32_t resource_base);

bool translate(const r700::Program& program, const Interface& iface, Result& out);
}  // namespace latte::shader
