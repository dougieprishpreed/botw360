// A small SPIR-V module writer for the Latte shader translator: the sections in the order the specification lays
// them out (2.4, "Logical Layout of a Module"), types and constants made once each.
#pragma once

#include <stdint.h>

#include <map>
#include <string>
#include <vector>

namespace latte::spv {

enum Op : uint16_t {
    OpName = 5, OpExtInstImport = 11, OpExtInst = 12, OpMemoryModel = 14, OpEntryPoint = 15, OpExecutionMode = 16,
    OpCapability = 17, OpTypeVoid = 19, OpTypeBool = 20, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23,
    OpTypeImage = 25, OpTypeSampledImage = 27, OpTypeArray = 28, OpTypeStruct = 30, OpTypePointer = 32,
    OpTypeFunction = 33, OpConstantTrue = 41, OpConstantFalse = 42, OpConstant = 43, OpConstantComposite = 44,
    OpFunction = 54, OpFunctionEnd = 56, OpVariable = 59, OpLoad = 61, OpStore = 62, OpAccessChain = 65,
    OpDecorate = 71, OpMemberDecorate = 72, OpVectorShuffle = 79, OpCompositeConstruct = 80,
    OpCompositeExtract = 81, OpCompositeInsert = 82, OpSampledImage = 86, OpImageSampleImplicitLod = 87,
    OpImageSampleExplicitLod = 88, OpImageSampleDrefImplicitLod = 89, OpImageSampleDrefExplicitLod = 90,
    OpImageFetch = 95, OpImage = 100, OpImageQuerySizeLod = 103, OpConvertFToU = 109, OpConvertFToS = 110,
    OpConvertSToF = 111, OpConvertUToF = 112, OpBitcast = 124, OpSNegate = 126, OpFNegate = 127, OpIAdd = 128,
    OpFAdd = 129, OpISub = 130, OpFSub = 131, OpIMul = 132, OpFMul = 133, OpFDiv = 136, OpFMod = 141,
    OpVectorTimesScalar = 142, OpDot = 148, OpLogicalOr = 166, OpLogicalAnd = 167, OpLogicalNot = 168,
    OpSelect = 169, OpIEqual = 170, OpINotEqual = 171, OpSGreaterThan = 173, OpSGreaterThanEqual = 175,
    OpFOrdEqual = 180, OpFOrdNotEqual = 182, OpFOrdLessThan = 184, OpFOrdGreaterThan = 186,
    OpFOrdLessThanEqual = 188, OpFOrdGreaterThanEqual = 190, OpShiftRightLogical = 194, OpShiftRightArithmetic = 195, OpShiftLeftLogical = 196,
    OpBitwiseOr = 197, OpBitwiseXor = 198, OpBitwiseAnd = 199, OpNot = 200, OpDPdx = 207, OpDPdy = 208,
    OpSelectionMerge = 247, OpLabel = 248, OpBranch = 249, OpBranchConditional = 250, OpKill = 252, OpReturn = 253,
};

// GLSL.std.450 extended instructions
enum Glsl : uint32_t {
    GlslRoundEven = 2, GlslTrunc = 3, GlslFAbs = 4, GlslFSign = 6, GlslFloor = 8, GlslCeil = 9, GlslFract = 10,
    GlslSin = 13, GlslCos = 14, GlslExp2 = 29, GlslLog2 = 30, GlslSqrt = 31, GlslInverseSqrt = 32, GlslFMin = 37,
    GlslFMax = 40, GlslFClamp = 43, GlslStep = 48, GlslFma = 50,
};

enum StorageClass : uint32_t { UniformConstant = 0, Input = 1, Uniform = 2, Output = 3, Private = 6, Function = 7 };
enum Decoration : uint32_t {
    Block = 2, ArrayStride = 6, BuiltIn = 11, Flat = 14, Location = 30, Binding = 33, DescriptorSet = 34, Offset = 35,
};
enum BuiltInKind : uint32_t { Position = 0, PointSize = 1, FragCoord = 15, FrontFacing = 17, VertexIndex = 42,
                              InstanceIndex = 43 };

class Module {
public:
    explicit Module(bool fragment);

    uint32_t id() { return next_++; }

    // types
    uint32_t t_void();
    uint32_t t_bool();
    uint32_t t_float();
    uint32_t t_int();
    uint32_t t_uint();
    uint32_t t_vec(uint32_t component, uint32_t n);
    uint32_t t_ptr(uint32_t storage, uint32_t type);
    uint32_t t_array(uint32_t element, uint32_t n, uint32_t stride);  // stride 0: no ArrayStride
    uint32_t t_image2d();  // float, 2D, sampled
    uint32_t t_image(uint32_t dim, bool depth);  // dim: 1 2D, 2 3D, 3 cube
    // a struct of one member at offset 0, decorated Block: a type of its own each call, for each block's own layout
    uint32_t t_block(uint32_t member);
    uint32_t t_sampled(uint32_t image);
    uint32_t t_fn_void();

    // constants
    uint32_t c_float(float v);
    uint32_t c_int(int32_t v);
    uint32_t c_uint(uint32_t v);
    uint32_t c_bool(bool v);
    uint32_t c_vec4(float x, float y, float z, float w);

    // globals
    uint32_t var(uint32_t storage, uint32_t type);  // pointer type made here; returns the variable
    void decorate(uint32_t target, uint32_t decoration, std::initializer_list<uint32_t> args = {});
    void member_decorate(uint32_t type, uint32_t member, uint32_t decoration, std::initializer_list<uint32_t> args = {});
    void name(uint32_t target, const std::string& n);
    void interface_var(uint32_t v) { interface_.push_back(v); }
    void execution_mode(uint32_t mode) { modes_.push_back(mode); }

    // instructions in the function body
    uint32_t op(uint16_t opcode, uint32_t result_type, std::initializer_list<uint32_t> args);
    uint32_t op(uint16_t opcode, uint32_t result_type, const std::vector<uint32_t>& args);
    void op_void(uint16_t opcode, std::initializer_list<uint32_t> args);
    uint32_t glsl(uint32_t result_type, uint32_t inst, std::initializer_list<uint32_t> args);
    uint32_t label();             // a new block: OpLabel, returns its id
    void label_at(uint32_t id);   // OpLabel with an id made earlier

    std::vector<uint32_t> finish();  // the module; the body ends in OpReturn

private:
    static void emit(std::vector<uint32_t>& s, uint16_t opcode, std::initializer_list<uint32_t> w);
    static void emit(std::vector<uint32_t>& s, uint16_t opcode, const std::vector<uint32_t>& w);
    bool fragment_;
    uint32_t next_ = 1;
    uint32_t glsl_ = 0, main_ = 0;
    std::vector<uint32_t> names_, decorations_, globals_, body_;
    std::vector<uint32_t> interface_, modes_;
    std::map<std::vector<uint32_t>, uint32_t> types_;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> consts_;
    std::map<std::vector<uint32_t>, uint32_t> composites_;
};
}  // namespace latte::spv
