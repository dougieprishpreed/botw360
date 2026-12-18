// SPIR-V module writer (spirv.h).
#include "spirv.h"

#include <string.h>

namespace latte::spv {

Module::Module(bool fragment) : fragment_(fragment) {
    glsl_ = id();
    main_ = id();
}

void Module::emit(std::vector<uint32_t>& s, uint16_t opcode, std::initializer_list<uint32_t> w) {
    s.push_back((uint32_t)(w.size() + 1) << 16 | opcode);
    s.insert(s.end(), w.begin(), w.end());
}
void Module::emit(std::vector<uint32_t>& s, uint16_t opcode, const std::vector<uint32_t>& w) {
    s.push_back((uint32_t)(w.size() + 1) << 16 | opcode);
    s.insert(s.end(), w.begin(), w.end());
}

namespace {
// a type's key: its opcode and operands without the result id
uint32_t make_type(std::map<std::vector<uint32_t>, uint32_t>& types, std::vector<uint32_t>& globals, Module& m,
                   std::vector<uint32_t> key) {
    auto it = types.find(key);
    if (it != types.end()) return it->second;
    const uint32_t r = m.id();
    std::vector<uint32_t> w;
    w.push_back(r);
    w.insert(w.end(), key.begin() + 1, key.end());
    globals.push_back((uint32_t)(w.size() + 1) << 16 | key[0]);
    globals.insert(globals.end(), w.begin(), w.end());
    types[key] = r;
    return r;
}
}  // namespace

uint32_t Module::t_void() { return make_type(types_, globals_, *this, {OpTypeVoid}); }
uint32_t Module::t_bool() { return make_type(types_, globals_, *this, {OpTypeBool}); }
uint32_t Module::t_float() { return make_type(types_, globals_, *this, {OpTypeFloat, 32}); }
uint32_t Module::t_int() { return make_type(types_, globals_, *this, {OpTypeInt, 32, 1}); }
uint32_t Module::t_uint() { return make_type(types_, globals_, *this, {OpTypeInt, 32, 0}); }
uint32_t Module::t_vec(uint32_t c, uint32_t n) { return make_type(types_, globals_, *this, {OpTypeVector, c, n}); }
uint32_t Module::t_ptr(uint32_t storage, uint32_t type) {
    return make_type(types_, globals_, *this, {OpTypePointer, storage, type});
}
uint32_t Module::t_array(uint32_t element, uint32_t n, uint32_t stride) {
    const uint32_t len = c_uint(n);
    // arrays with and without a stride are different types
    auto key = std::vector<uint32_t>{OpTypeArray, element, len, stride};
    auto it = types_.find(key);
    if (it != types_.end()) return it->second;
    const uint32_t r = id();
    emit(globals_, OpTypeArray, {r, element, len});
    if (stride) decorate(r, ArrayStride, {stride});
    types_[key] = r;
    return r;
}
uint32_t Module::t_image2d() {
    // float, 2D, not depth, not arrayed, single sampled, sampled with a sampler, format unknown
    return make_type(types_, globals_, *this, {OpTypeImage, t_float(), 1, 0, 0, 0, 1, 0});
}
uint32_t Module::t_image(uint32_t dim, bool depth) {
    return make_type(types_, globals_, *this, {OpTypeImage, t_float(), dim, depth ? 1u : 0u, 0, 0, 1, 0});
}
uint32_t Module::t_block(uint32_t member) {
    const uint32_t r = id();
    emit(globals_, OpTypeStruct, {r, member});
    decorate(r, Block);
    member_decorate(r, 0, Offset, {0});
    return r;
}
uint32_t Module::t_sampled(uint32_t image) { return make_type(types_, globals_, *this, {OpTypeSampledImage, image}); }
uint32_t Module::t_fn_void() { return make_type(types_, globals_, *this, {OpTypeFunction, t_void()}); }

uint32_t Module::c_float(float v) {
    uint32_t bits;
    memcpy(&bits, &v, 4);
    const auto key = std::make_pair(t_float(), bits);
    auto it = consts_.find(key);
    if (it != consts_.end()) return it->second;
    const uint32_t r = id();
    emit(globals_, OpConstant, {t_float(), r, bits});
    consts_[key] = r;
    return r;
}
uint32_t Module::c_int(int32_t v) {
    const auto key = std::make_pair(t_int(), (uint32_t)v);
    auto it = consts_.find(key);
    if (it != consts_.end()) return it->second;
    const uint32_t r = id();
    emit(globals_, OpConstant, {t_int(), r, (uint32_t)v});
    consts_[key] = r;
    return r;
}
uint32_t Module::c_uint(uint32_t v) {
    const auto key = std::make_pair(t_uint(), v);
    auto it = consts_.find(key);
    if (it != consts_.end()) return it->second;
    const uint32_t r = id();
    emit(globals_, OpConstant, {t_uint(), r, v});
    consts_[key] = r;
    return r;
}
uint32_t Module::c_bool(bool v) {
    const auto key = std::make_pair(t_bool(), (uint32_t)v);
    auto it = consts_.find(key);
    if (it != consts_.end()) return it->second;
    const uint32_t r = id();
    emit(globals_, v ? OpConstantTrue : OpConstantFalse, {t_bool(), r});
    consts_[key] = r;
    return r;
}
uint32_t Module::c_vec4(float x, float y, float z, float w) {
    const uint32_t v4 = t_vec(t_float(), 4);
    std::vector<uint32_t> key = {v4, c_float(x), c_float(y), c_float(z), c_float(w)};
    auto it = composites_.find(key);
    if (it != composites_.end()) return it->second;
    const uint32_t r = id();
    emit(globals_, OpConstantComposite, {v4, r, key[1], key[2], key[3], key[4]});
    composites_[key] = r;
    return r;
}

uint32_t Module::var(uint32_t storage, uint32_t type) {
    const uint32_t p = t_ptr(storage, type);
    const uint32_t r = id();
    emit(globals_, OpVariable, {p, r, storage});
    return r;
}
void Module::decorate(uint32_t target, uint32_t decoration, std::initializer_list<uint32_t> args) {
    std::vector<uint32_t> w = {target, decoration};
    w.insert(w.end(), args.begin(), args.end());
    emit(decorations_, OpDecorate, w);
}
void Module::member_decorate(uint32_t type, uint32_t member, uint32_t decoration,
                             std::initializer_list<uint32_t> args) {
    std::vector<uint32_t> w = {type, member, decoration};
    w.insert(w.end(), args.begin(), args.end());
    emit(decorations_, OpMemberDecorate, w);
}
// A SPIR-V literal string: four bytes a word, the first in the low byte, NUL-ended and zero-padded. Packed byte by
// byte, not with memcpy: the big-endian 360 had every word reversed (garbled names and, as the module's words
// differed, shader hashes that matched none of the test host's precompiled cache, 2026-12-17).
static void pack_string(std::vector<uint32_t>& w, const char* s, size_t n) {
    const size_t at = w.size();
    w.resize(at + n / 4 + 1, 0);
    for (size_t i = 0; i < n; i++) w[at + i / 4] |= (uint32_t)(uint8_t)s[i] << (8 * (i % 4));
}

void Module::name(uint32_t target, const std::string& n) {
    std::vector<uint32_t> w = {target};
    pack_string(w, n.data(), n.size());
    emit(names_, OpName, w);
}

uint32_t Module::op(uint16_t opcode, uint32_t result_type, std::initializer_list<uint32_t> args) {
    const uint32_t r = id();
    std::vector<uint32_t> w = {result_type, r};
    w.insert(w.end(), args.begin(), args.end());
    emit(body_, opcode, w);
    return r;
}
uint32_t Module::op(uint16_t opcode, uint32_t result_type, const std::vector<uint32_t>& args) {
    const uint32_t r = id();
    std::vector<uint32_t> w = {result_type, r};
    w.insert(w.end(), args.begin(), args.end());
    emit(body_, opcode, w);
    return r;
}
void Module::op_void(uint16_t opcode, std::initializer_list<uint32_t> args) { emit(body_, opcode, args); }
uint32_t Module::glsl(uint32_t result_type, uint32_t inst, std::initializer_list<uint32_t> args) {
    const uint32_t r = id();
    std::vector<uint32_t> w = {result_type, r, glsl_, inst};
    w.insert(w.end(), args.begin(), args.end());
    emit(body_, OpExtInst, w);
    return r;
}
uint32_t Module::label() {
    const uint32_t r = id();
    emit(body_, OpLabel, {r});
    return r;
}
void Module::label_at(uint32_t r) { emit(body_, OpLabel, {r}); }

std::vector<uint32_t> Module::finish() {
    emit(body_, OpReturn, {});
    emit(body_, OpFunctionEnd, {});
    const uint32_t fn_type = t_fn_void();
    std::vector<uint32_t> out = {0x07230203u, 0x00010000u, 0, 0, 0};
    emit(out, OpCapability, {1});  // Shader
    {
        std::vector<uint32_t> w = {glsl_};
        const char* s = "GLSL.std.450";
        pack_string(w, s, strlen(s));
        emit(out, OpExtInstImport, w);
    }
    emit(out, OpMemoryModel, {0, 1});  // Logical, GLSL450
    {
        std::vector<uint32_t> w = {fragment_ ? 4u : 0u, main_};  // Fragment / Vertex
        w.push_back(0x6E69616Du);  // "main"
        w.push_back(0);
        w.insert(w.end(), interface_.begin(), interface_.end());
        emit(out, OpEntryPoint, w);
    }
    if (fragment_) emit(out, OpExecutionMode, {main_, 7});  // OriginUpperLeft
    for (uint32_t mode : modes_) emit(out, OpExecutionMode, {main_, mode});
    out.insert(out.end(), names_.begin(), names_.end());
    out.insert(out.end(), decorations_.begin(), decorations_.end());
    out.insert(out.end(), globals_.begin(), globals_.end());
    emit(out, OpFunction, {t_void(), main_, 0, fn_type});
    out.insert(out.end(), body_.begin(), body_.end());
    out[3] = next_;  // bound
    return out;
}
}  // namespace latte::spv
