// Latte (R700) shader programs to SPIR-V for xsc (translate.h).
//
// R700 semantics: AMD, "R700-Family Instruction Set Architecture" (2009). An ALU group's instructions all read the
// registers as they were before the group (4.7); PV and PS are the previous group's vector and trans results, written
// or not (4.7.3). PRED_SET* writes 0.0 where its test holds and 1.0 where not, and sets the predicate to the test;
// an UPDATE_EXEC_MASK takes effect when the clause ends. SIN and COS take revolutions, [-0.5, 0.5].
#include "translate.h"

#include <float.h>
#include <stdlib.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <tuple>

#include "spirv.h"

namespace latte::shader {
namespace {

using namespace latte::r700;
using spv::Module;

uint32_t rd_be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

float bits_float(uint32_t b) {
    float f;
    memcpy(&f, &b, 4);
    return f;
}

// A register's value. Its views, the float its bits are and the integer they are, are made when read.
struct Node;
using V = std::shared_ptr<Node>;
struct Node {
    enum Src : uint8_t { Bits, Uniform, Float, Int, Select, VertexId, InstanceId } src = Bits;
    uint32_t bits = 0;                  // Bits
    uint8_t bank = 0, chan = 0;         // Uniform
    uint16_t index = 0;
    V dyn;                              // Uniform: a run-time vec4 index added to index
    uint32_t cond = 0;                  // Select: cond ? a : b
    V a, b;
    uint32_t f = 0, i = 0;              // the views made so far
    uint32_t truth = 0;                 // a bool: the value isn't 0 (compares set it)
    bool is_bool = false;               // an integer 0 or -1
    uint8_t lowzero = 0;                // low bits known clear
    uint8_t width = 32;                 // a value known to be below 2^width, not negative
    uint32_t xvec = 0;                  // a view that is lane xcomp of the vector xvec (a packed register)
    uint8_t xcomp = 0;
    uint32_t pow2 = 0;                  // an Int that is 2^pow2, pow2 a float exponent computed at run time
};

struct Fail {
    std::string why;
};

// what a first pass found each block view read: the vec4s, and whether at a run-time index
struct Usage {
    uint16_t n[2][16] = {};
    bool dyn[2][16] = {};
    std::set<uint16_t> rows[2][16];  // the vec4s read at fixed places
    std::set<uint8_t> tex_slots;     // the texture sizes read
};

// where translation is, for the error
thread_local int cur_cf_ = -1, cur_group_ = -1;

constexpr uint32_t kTrue = 0xFFFFFFFFu;  // an active mask or predicate known true everywhere
constexpr int kDefaultDynamicVec4s = 64;  // a block read at run-time indices whose size the caller didn't give

class Translator {
public:
    Translator(const Program& p, const Interface& i, Result& r, Usage& usage, bool measuring)
        : p_(p), if_(i), r_(r), use_(usage), measuring_(measuring), m_(i.kind == Stage::Pixel) {}

    void run();

private:
    // ---- types and constants ----
    uint32_t tf() { return m_.t_float(); }
    uint32_t tv2() { return m_.t_vec(m_.t_float(), 2); }
    uint32_t tv3() { return m_.t_vec(m_.t_float(), 3); }
    uint32_t tv4() { return m_.t_vec(m_.t_float(), 4); }
    uint32_t tb() { return m_.t_bool(); }
    uint32_t ti() { return m_.t_int(); }
    uint32_t kf(float v) { return m_.c_float(v); }

    [[noreturn]] void fail(const std::string& why) { throw Fail{why}; }

    // ---- values ----
    V bits(uint32_t b) {
        V v = std::make_shared<Node>();
        v->src = Node::Bits;
        v->bits = b;
        v->is_bool = b == 0 || b == 0xFFFFFFFFu;
        if (b == 0) v->width = 0;
        else if (!(b >> 31)) {
            v->width = (uint8_t)(32 - __builtin_clz(b));
            v->lowzero = (uint8_t)__builtin_ctz(b);
        }
        return v;
    }
    V fval(uint32_t f) {
        V v = std::make_shared<Node>();
        v->src = Node::Float;
        v->f = f;
        return v;
    }
    V ival(uint32_t i, uint8_t width = 32) {
        V v = std::make_shared<Node>();
        v->src = Node::Int;
        v->i = i;
        v->width = width;
        return v;
    }
    V bool_val(uint32_t truth) {  // a DX10 bool: -1 where truth holds, 0 elsewhere
        V v = std::make_shared<Node>();
        v->src = Node::Select;
        v->cond = truth;
        v->a = bits(0xFFFFFFFFu);
        v->b = bits(0);
        v->truth = truth;
        v->is_bool = true;
        return v;
    }
    V fbool_val(uint32_t truth, float t, float f) {  // 1.0/0.0 compares
        V v = fval(sel(truth, kf(t), kf(f)));
        v->truth = t != 0.0f ? truth : 0;
        return v;
    }
    V select_node(uint32_t cond, const V& a, const V& b) {
        if (cond == kTrue || a == b) return a;
        V v = std::make_shared<Node>();
        v->src = Node::Select;
        v->cond = cond;
        v->a = a;
        v->b = b;
        v->is_bool = a->is_bool && b->is_bool;
        v->lowzero = a->lowzero < b->lowzero ? a->lowzero : b->lowzero;
        v->width = a->width > b->width ? a->width : b->width;
        return v;
    }
    uint32_t F(const V& v);
    uint32_t I(const V& v, const char* why);
    uint32_t truth(const V& v, bool as_int);
    bool is_const(const V& v) { return v->src == Node::Bits; }
    // a float computed, with no integer view
    bool floaty(const V& v) {
        if (v->src == Node::Float) return !v->i;
        if (v->src == Node::Select) return floaty(v->a) || floaty(v->b);
        return false;
    }
    // An integer compare. A float's bits compare as the float does where compilers test them, against 0 or for
    // equality, and as an approximation elsewhere: -0.0 and NaNs aside.
    uint32_t icmp_v(uint16_t op, const V& a, const V& b, bool uns, const char* why) {
        if (floaty(a) || floaty(b)) return cmp(op, F(a), F(b));
        uint32_t x = I(a, why), y = I(b, why);
        if (uns) {
            x = to_unsigned(x);
            y = to_unsigned(y);
        }
        return cmp(op, x, y);
    }

    uint32_t sel(uint32_t cond, uint32_t a, uint32_t b, uint32_t type = 0) {
        if (cond == kTrue || a == b) return a;
        return m_.op(spv::OpSelect, type ? type : tf(), {cond, a, b});
    }
    uint32_t land(uint32_t a, uint32_t b) {
        if (a == kTrue) return b;
        if (b == kTrue) return a;
        const uint32_t r = m_.op(spv::OpLogicalAnd, tb(), {a, b});
        and_parts_[r] = {a, b};
        return r;
    }
    // Whether mask m holds only where c does: m is c, or an AND with c among its parts.
    bool implies(uint32_t m, uint32_t c) {
        if (m == c || c == kTrue) return true;
        auto it = and_parts_.find(m);
        return it != and_parts_.end() && (implies(it->second.first, c) || implies(it->second.second, c));
    }
    // A register as an instruction under the active mask reads it. A write under a mask left select(mask, new, old);
    // where the active mask implies that mask, the old value shows only in lanes whose results every write here masks
    // away, so the new one stands for it: an integer written in an if then reads as one there, though the register
    // held a float before.
    V active_view(V v) {
        static const bool off = getenv("LATTE_NOVIEW") != nullptr;
        if (off) return v;
        while (v->src == Node::Select && act_ != kTrue && implies(act_, v->cond)) v = v->a;
        return v;
    }
    uint32_t lor(uint32_t a, uint32_t b) {
        if (a == kTrue || b == kTrue) return kTrue;
        return m_.op(spv::OpLogicalOr, tb(), {a, b});
    }
    uint32_t lnot(uint32_t a) {
        if (a == kTrue) return m_.c_bool(false);
        return m_.op(spv::OpLogicalNot, tb(), {a});
    }
    uint32_t cmp(uint16_t op, uint32_t a, uint32_t b) { return m_.op(op, tb(), {a, b}); }
    uint32_t fop(uint16_t op, uint32_t a, uint32_t b) { return m_.op(op, tf(), {a, b}); }
    uint32_t g1(uint32_t inst, uint32_t a) { return m_.glsl(tf(), inst, {a}); }
    uint32_t g2(uint32_t inst, uint32_t a, uint32_t b) { return m_.glsl(tf(), inst, {a, b}); }
    uint32_t mul(uint32_t a, float k) { return k == 1.0f ? a : fop(spv::OpFMul, a, kf(k)); }
    uint32_t floor_(uint32_t a) { return g1(spv::GlslFloor, a); }
    // x mod 2^n for an integer value, two's complement's bits for negative x too
    uint32_t mod_pow2(uint32_t x, int n) {
        if (n <= 0) return kf(0);
        return fop(spv::OpFSub, x, mul(floor_(mul(x, ldexpf(1.0f, -n))), ldexpf(1.0f, n)));
    }
    uint32_t to_unsigned(uint32_t v) {  // an integer value read as unsigned: -1 is 2^32 - 1
        const uint32_t neg = cmp(spv::OpFOrdLessThan, v, kf(0));
        return sel(neg, fop(spv::OpFAdd, v, kf(4294967296.0f)), v);
    }

    // ---- uniforms ----
    uint32_t block_var(uint8_t bank, bool ints);
    uint32_t uniform_vec4(uint8_t bank, bool ints, uint16_t index, const V& dyn);

    // ---- ALU ----
    V read_src(const Cf& cf, const Alu& a, int s);
    uint32_t srcf(const Cf& cf, const Alu& a, int s);  // the float view with the source's abs and neg
    V src_mod(const Cf& cf, const Alu& a, int s) {     // the value, as a float only where modifiers change it
        const Src& src = a.src[s];
        if (!src.abs && !src.neg) return read_src(cf, a, s);
        return fval(srcf(cf, a, s));
    }
    uint32_t srci(const Cf& cf, const Alu& a, int s) { return I(read_src(cf, a, s), op_name(a)); }
    const char* op_name(const Alu& a) { return a.op3 ? op3_name((uint8_t)a.op) : op2_name(a.op); }
    void alu_clause(const Cf& cf);
    V alu_op(const Cf& cf, const Alu& a, const Group& g, uint32_t& pred_out, uint32_t& exec_out, V& ar_out);
    V group_op(const Cf& cf, const Alu& a, const Group& g);
    V op_and(const V& a, const V& b);
    V op_or(const V& a, const V& b);
    V op_xor(const V& a, const V& b);
    V op_shift(uint16_t op, const V& a, const V& n);
    V op_bfe(const V& x, const V& off, const V& w, bool sign);
    uint32_t mask_bits(uint32_t x, uint32_t mask);

    // ---- fetches ----
    void fetch_clause(const Cf& cf);
    void texture_fetch(const Fetch& f);
    void buffer_fetch(const Fetch& f);
    uint32_t texture_var(uint8_t slot, bool shadow);
    uint32_t tex_size(uint8_t slot);  // vec4 width, height, depth, levels
    uint32_t fetch_src(const Fetch& f, int c) {
        const uint8_t s = f.src_sel[c];
        if (s < 4) return F(active_view(gpr_[f.src_gpr][s]));
        if (s == 4) return kf(0);
        if (s == 5) return kf(1);
        return kf(0);
    }
    void write_fetch(const Fetch& f, const V* comp);  // comp[0..3]: the result's xyzw

    // ---- control flow, inputs and exports ----
    void push() { stack_.push_back(act_); }
    void pop(int n) {
        if (n <= 0) return;
        if ((int)stack_.size() < n) fail("the active mask stack pops more than it pushed");
        act_ = stack_[stack_.size() - n];
        stack_.resize(stack_.size() - n);
    }
    void do_else() {
        const uint32_t top = stack_.empty() ? kTrue : stack_.back();
        act_ = land(top, lnot(act_));
    }
    void write_gpr(int gpr, int chan, const V& v, uint32_t cond) {
        gpr_[gpr][chan] = select_node(cond, v, gpr_[gpr][chan]);
        written_[gpr] = true;
    }
    void pack_written();
    // "v isn't 0", its bits tested, through selects
    uint32_t nonzero(const V& v);
    void export_(const Cf& cf);
    void call_fs();
    void inputs();
    void outputs();
    void store_output(uint32_t key);
    uint32_t out_var(uint32_t key, uint32_t type, uint32_t location, int builtin);
    void bind(uint32_t var, BindingUse::Kind kind, uint8_t index, bool shadow = false);

    const Program& p_;
    const Interface& if_;
    Result& r_;
    Usage& use_;
    bool measuring_;
    Module m_;

    V gpr_[128][4];
    bool written_[128] = {};
    V pv_[4], ps_;
    V ar_[4];
    uint32_t act_ = kTrue, pred_ = kTrue;
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> and_parts_;  // land()'s results: the masks it joined
    std::vector<uint32_t> stack_;
    uint32_t killed_ = 0;
    uint32_t grad_h_ = 0, grad_v_ = 0;
    // a group's DOT4/CUBE/MAX4 results, which its four vector units share
    std::vector<V> group_shared_;

    uint32_t block_vars_[2][16] = {};
    std::map<std::tuple<uint8_t, bool, uint16_t, uint32_t>, uint32_t> loaded_;
    uint32_t tex_vars_[32] = {}, tex_shadow_[32] = {};
    uint32_t tex_info_var_ = 0;
    uint32_t vertex_id_ = 0, instance_id_ = 0;

    // exports, stored when the shader ends: key 0-31 parameter or colour target, 60 position, 61 depth
    std::map<uint32_t, uint32_t> out_[4];  // per component
    std::map<uint32_t, uint32_t> out_vars_;
    std::map<uint32_t, bool> exported_, stored_;
    bool depth_mode_ = false;
};

// ---- views -----------------------------------------------------------------------------------------------------

uint32_t Translator::F(const V& v) {
    if (v->f) return v->f;
    switch (v->src) {
        case Node::Bits: v->f = kf(bits_float(v->bits)); break;
        case Node::Uniform:
            v->f = m_.op(spv::OpCompositeExtract, tf(), {uniform_vec4(v->bank, false, v->index, v->dyn), v->chan});
            break;
        case Node::Float: break;
        case Node::Int:
            r_.int_read_as_float++;
            return v->i;
        case Node::Select: v->f = sel(v->cond, F(v->a), F(v->b)); break;
        case Node::VertexId:
        case Node::InstanceId:
            r_.int_read_as_float++;
            return I(v, "");
    }
    return v->f;
}

uint32_t Translator::I(const V& v, const char* why) {
    if (v->i) return v->i;
    switch (v->src) {
        case Node::Bits: v->i = kf((float)(int32_t)v->bits); break;
        case Node::Uniform:
            v->i = m_.op(spv::OpCompositeExtract, tf(), {uniform_vec4(v->bank, true, v->index, v->dyn), v->chan});
            break;
        case Node::Float: fail(std::string("a float's bits read as an integer (") + why + ")");
        case Node::Int: break;
        case Node::Select: v->i = sel(v->cond, I(v->a, why), I(v->b, why)); break;
        case Node::VertexId:
        case Node::InstanceId: {
            uint32_t& var = v->src == Node::VertexId ? vertex_id_ : instance_id_;
            if (!var) {
                var = m_.var(spv::Input, ti());
                m_.decorate(var, spv::BuiltIn, {v->src == Node::VertexId ? spv::VertexIndex : spv::InstanceIndex});
                m_.interface_var(var);
            }
            v->i = m_.op(spv::OpConvertSToF, tf(), {m_.op(spv::OpLoad, ti(), {var})});
            break;
        }
    }
    return v->i;
}

uint32_t Translator::truth(const V& v, bool as_int) {
    if (v->truth) return v->truth;
    if (v->src == Node::Bits) {
        const bool t = as_int ? v->bits != 0 : bits_float(v->bits) != 0.0f;
        return t ? kTrue : m_.c_bool(false);
    }
    if (as_int || v->src == Node::Int) return cmp(spv::OpFOrdNotEqual, I(v, "a test"), kf(0));
    return cmp(spv::OpFOrdNotEqual, F(v), kf(0));
}

// ---- uniforms ------------------------------------------------------------------------------------------------------

void Translator::bind(uint32_t var, BindingUse::Kind kind, uint8_t index, bool shadow) {
    const uint32_t n = (uint32_t)r_.bindings.size();
    if (n >= 32 && !measuring_) fail("more than 32 resources");
    r_.bindings.push_back({kind, index, shadow});
    m_.decorate(var, spv::DescriptorSet, {if_.descriptor_set});
    m_.decorate(var, spv::Binding, {n});
}

uint32_t Translator::block_var(uint8_t bank, bool ints) {
    uint32_t& var = block_vars_[ints][bank];
    if (var) return var;
    uint32_t n;
    if (measuring_) {
        n = 4096;
    } else if (use_.dyn[ints][bank]) {
        n = if_.block_vec4s[bank] ? if_.block_vec4s[bank] : kDefaultDynamicVec4s;
        if (n < use_.n[ints][bank]) n = use_.n[ints][bank];
    } else {
        // only the vec4s read, in order
        std::vector<uint16_t>& rows = ints ? r_.int_block_rows[bank] : r_.block_rows[bank];
        rows.assign(use_.rows[ints][bank].begin(), use_.rows[ints][bank].end());
        if (rows.empty()) rows.push_back(0);
        n = (uint32_t)rows.size();
    }
    const uint32_t st = m_.t_block(m_.t_array(tv4(), n, 16));
    var = m_.var(spv::Uniform, st);
    bind(var, ints ? BindingUse::IntBlock : BindingUse::Block, bank);
    if (ints) {
        r_.int_blocks |= 1u << bank;
        r_.int_block_vec4s[bank] = (uint16_t)n;
    } else {
        r_.blocks |= 1u << bank;
        r_.block_vec4s[bank] = (uint16_t)n;
    }
    return var;
}

uint32_t Translator::uniform_vec4(uint8_t bank, bool ints, uint16_t index, const V& dyn) {
    bank &= 15;
    uint32_t dyn_id = 0;
    if (dyn) {
        if (dyn->src == Node::Bits) {
            index = (uint16_t)(index + (int32_t)dyn->bits);
        } else {
            dyn_id = I(dyn, "a uniform index");
        }
    }
    if (dyn_id) {
        use_.dyn[ints][bank] = true;
        if (index + 1u > use_.n[ints][bank]) use_.n[ints][bank] = (uint16_t)(index + 1);
    } else {
        if (index + 1u > use_.n[ints][bank]) use_.n[ints][bank] = (uint16_t)(index + 1);
        if (measuring_) use_.rows[ints][bank].insert(index);
    }
    const auto key = std::make_tuple(bank, ints, index, dyn_id);
    auto it = loaded_.find(key);
    if (it != loaded_.end()) return it->second;
    const uint32_t var = block_var(bank, ints);
    uint32_t idx;
    if (dyn_id) {
        idx = m_.op(spv::OpConvertFToS, ti(), {dyn_id});
        if (index) idx = m_.op(spv::OpIAdd, ti(), {idx, m_.c_int(index)});
    } else if (measuring_ || use_.dyn[ints][bank]) {
        idx = m_.c_int(index);
    } else {
        // its row in the compacted block
        const std::set<uint16_t>& rows = use_.rows[ints][bank];
        idx = m_.c_int((int32_t)std::distance(rows.begin(), rows.find(index)));
    }
    const uint32_t ptr = m_.op(spv::OpAccessChain, m_.t_ptr(spv::Uniform, tv4()), {var, m_.c_int(0), idx});
    const uint32_t v = m_.op(spv::OpLoad, tv4(), {ptr});
    loaded_[key] = v;
    return v;
}

// ---- registers -----------------------------------------------------------------------------------------------------

// xsc gives each value a register of its own, so four lanes computed apart take four where the R700 took one. A
// register written in a clause is gathered into one vector when the clause ends, and its lanes read from that.
// Opt-in (LATTE_PACK=1): with xsc's optimiser, which packs values into register components itself, it measured worse.
void Translator::pack_written() {
    static const bool on = getenv("LATTE_PACK") != nullptr;
    if (!on) return;
    for (int r = 0; r < 128; r++) {
        if (!written_[r]) continue;
        written_[r] = false;
        uint32_t id[4] = {};
        bool as_int[4] = {};
        int lanes = 0, in_place = 0;
        uint32_t same_vec = 0;
        for (int c = 0; c < 4; c++) {
            const V& v = gpr_[r][c];
            switch (v->src) {
                case Node::Float: id[c] = v->f; break;
                case Node::Int: id[c] = v->i; as_int[c] = true; break;
                case Node::Select:
                    if (v->f) id[c] = v->f;
                    else if (v->i) {
                        id[c] = v->i;
                        as_int[c] = true;
                    } else if (floaty(v)) {
                        id[c] = F(v);
                    } else if (v->a->src == Node::Int || v->b->src == Node::Int || v->is_bool) {
                        id[c] = I(v, "a register gathered");
                        as_int[c] = true;
                    }
                    break;
                default: break;
            }
            if (!id[c]) continue;
            lanes++;
            if (v->xvec && v->xcomp == c && (same_vec == 0 || same_vec == v->xvec)) {
                same_vec = v->xvec;
                in_place++;
            }
        }
        if (lanes < 2 || in_place == lanes) continue;
        uint32_t comp[4];
        for (int c = 0; c < 4; c++) comp[c] = id[c] ? id[c] : kf(0);
        const uint32_t vec = m_.op(spv::OpCompositeConstruct, tv4(), {comp[0], comp[1], comp[2], comp[3]});
        for (int c = 0; c < 4; c++) {
            if (!id[c]) continue;
            V n = std::make_shared<Node>(*gpr_[r][c]);
            const uint32_t e = m_.op(spv::OpCompositeExtract, tf(), {vec, (uint32_t)c});
            if (as_int[c]) {
                n->i = e;
                if (n->src == Node::Select && !n->f) {
                    // keep the select's float view lazy on the original
                }
            } else {
                n->f = e;
            }
            n->xvec = vec;
            n->xcomp = (uint8_t)c;
            gpr_[r][c] = n;
        }
    }
}

uint32_t Translator::nonzero(const V& v) {
    if (v->truth) return v->truth;
    switch (v->src) {
        case Node::Bits: return v->bits ? kTrue : m_.c_bool(false);
        case Node::Float:
            if (v->i) return cmp(spv::OpFOrdNotEqual, v->i, kf(0));
            return cmp(spv::OpFOrdNotEqual, v->f, kf(0));
        case Node::Select: {
            const uint32_t a = nonzero(v->a), b = nonzero(v->b);
            if (a == b) return a;
            const uint32_t ta = a == kTrue ? m_.c_bool(true) : a, tb_ = b == kTrue ? m_.c_bool(true) : b;
            return sel(v->cond, ta, tb_, tb());
        }
        default: return cmp(spv::OpFOrdNotEqual, I(v, "a test"), kf(0));
    }
}

// ---- ALU sources ---------------------------------------------------------------------------------------------------

V Translator::read_src(const Cf& cf, const Alu& a, int s) {
    const Src& src = a.src[s];
    V rel;
    if (src.rel) {
        switch (a.index_mode) {
            case 0: case 1: case 2: case 3: rel = ar_[a.index_mode]; break;
            case 6: rel = ar_[0]; break;
            default: fail("an index by the loop counter");
        }
        if (!rel) fail("an index before MOVA");
    }
    if (src.sel < kSelGprEnd) {
        if (src.rel) fail("a register at a run-time index");
        return active_view(gpr_[src.sel][src.chan]);
    }
    if (src.sel >= kSelKc0 && src.sel < kSelKc1 + 32) {
        const Kcache& kc = cf.kc[src.sel < kSelKc1 ? 0 : 1];
        if (kc.mode == 0) fail("a constant from an unlocked kcache bank");
        V v = std::make_shared<Node>();
        v->src = Node::Uniform;
        v->bank = kc.bank;
        v->index = (uint16_t)(kc.addr + (src.sel - (src.sel < kSelKc1 ? kSelKc0 : kSelKc1)));
        v->chan = src.chan;
        v->dyn = rel;
        return v;
    }
    if (src.sel >= kSelCfile) {
        V v = std::make_shared<Node>();
        v->src = Node::Uniform;
        v->bank = 0;
        v->index = (uint16_t)(src.sel - kSelCfile);
        v->chan = src.chan;
        v->dyn = rel;
        return v;
    }
    switch (src.sel) {
        case kSelZero: return bits(0);
        case kSelOne: return bits(0x3F800000u);
        case kSelOneInt: return bits(1);
        case kSelMinusOneInt: return bits(0xFFFFFFFFu);
        case kSelHalf: return bits(0x3F000000u);
        case kSelLiteral: return bits(src.literal);
        case kSelPv:
            if (!pv_[src.chan]) fail("PV before a group wrote it");
            return pv_[src.chan];
        case kSelPs:
            if (!ps_) fail("PS before a group wrote it");
            return ps_;
        default: {
            char b[48];
            snprintf(b, sizeof b, "ALU source select %u", src.sel);
            fail(b);
        }
    }
}

uint32_t Translator::srcf(const Cf& cf, const Alu& a, int s) {
    uint32_t v = F(read_src(cf, a, s));
    if (a.src[s].abs) v = g1(spv::GlslFAbs, v);
    if (a.src[s].neg) v = m_.op(spv::OpFNegate, tf(), {v});
    return v;
}

// ---- bit operations on integer values --------------------------------------------------------------------------

// x & mask, a sum over the mask's runs of bits: each run lo..hi-1 is (x mod 2^hi) - (x mod 2^lo), and one up to bit
// 31 x - (x mod 2^lo), which keeps a negative x's sign
uint32_t Translator::mask_bits(uint32_t x, uint32_t mask) {
    uint32_t sum = 0;
    int bit = 0;
    while (bit < 32) {
        if (!(mask >> bit & 1)) {
            bit++;
            continue;
        }
        const int lo = bit;
        while (bit < 32 && (mask >> bit & 1)) bit++;
        const int hi = bit;
        uint32_t term;
        if (hi == 32) term = lo ? fop(spv::OpFSub, x, mod_pow2(x, lo)) : x;
        else term = lo ? fop(spv::OpFSub, mod_pow2(x, hi), mod_pow2(x, lo)) : mod_pow2(x, hi);
        sum = sum ? fop(spv::OpFAdd, sum, term) : term;
    }
    return sum ? sum : kf(0);
}

V Translator::op_and(const V& a, const V& b) {
    for (int k = 0; k < 2; k++) {
        const V& c = k ? a : b;
        const V& x = k ? b : a;
        if (!is_const(c)) continue;
        const uint32_t K = c->bits;
        if (K == 0xFFFFFFFFu) return x;
        if (K == 0) return bits(0);
        if (x->is_bool) return select_node(truth(x, true), c, bits(0));
        if (is_const(x)) return bits(x->bits & K);
        if (K == 0x7FFFFFFFu && x->src == Node::Float) return fval(g1(spv::GlslFAbs, F(x)));  // abs
        V r = ival(mask_bits(I(x, "AND_INT"), K));
        r->width = (K >> 31) ? x->width : (uint8_t)(32 - __builtin_clz(K));
        if (r->width > x->width) r->width = x->width;
        r->lowzero = (uint8_t)__builtin_ctz(K);
        if (x->lowzero > r->lowzero) r->lowzero = x->lowzero;
        return r;
    }
    if (a->is_bool && b->is_bool) return bool_val(land(truth(a, true), truth(b, true)));
    if (a->is_bool) return select_node(truth(a, true), b, bits(0));
    if (b->is_bool) return select_node(truth(b, true), a, bits(0));
    for (int k = 0; k < 2; k++) {
        // x & (1 << n): bit n of x, floor(x / 2^n) mod 2 (a floor division is an arithmetic shift, so a negative x's
        // two's-complement bits come out too), back in its place
        const V& c = k ? a : b;
        const V& x = k ? b : a;
        if (!c->pow2) continue;
        const uint32_t q = floor_(fop(spv::OpFMul, I(x, "AND_INT"), g1(spv::GlslExp2, m_.op(spv::OpFNegate, tf(), {c->pow2}))));
        const uint32_t bit = fop(spv::OpFSub, q, mul(floor_(mul(q, 0.5f)), 2.0f));
        V r = ival(fop(spv::OpFMul, bit, I(c, "AND_INT")));
        r->width = x->width;
        return r;
    }
    // x & y, both computed (a mask test of a texture's or a vertex's bits by a draw's mask): bit by bit over the
    // narrower one's known width, else the 24 bits a float holds exactly. Bit k of x is step(0.5, fract(x / 2^(k+1)))
    // (the scale is a power of two, so exact), four bits to a vec4, and the result is the dot of the two bit vectors'
    // product with the bits' values.
    int w = a->width < b->width ? a->width : b->width;
    if (w > 24) w = 24;
    const uint32_t xa = I(a, "AND_INT"), xb = I(b, "AND_INT");
    const uint32_t va = m_.op(spv::OpCompositeConstruct, tv4(), {xa, xa, xa, xa});
    const uint32_t vb = m_.op(spv::OpCompositeConstruct, tv4(), {xb, xb, xb, xb});
    const uint32_t half = m_.c_vec4(0.5f, 0.5f, 0.5f, 0.5f);
    uint32_t sum = 0;
    for (int k = 0; k < w; k += 4) {
        float scale[4], value[4];
        for (int j = 0; j < 4; j++) {
            scale[j] = ldexpf(1.0f, -(k + j + 1));
            value[j] = k + j < w ? ldexpf(1.0f, k + j) : 0.0f;
        }
        const uint32_t sc = m_.c_vec4(scale[0], scale[1], scale[2], scale[3]);
        auto bitv = [&](uint32_t v) {
            const uint32_t f = m_.glsl(tv4(), spv::GlslFract, {m_.op(spv::OpFMul, tv4(), {v, sc})});
            return m_.glsl(tv4(), spv::GlslStep, {half, f});
        };
        const uint32_t both = m_.op(spv::OpFMul, tv4(), {bitv(va), bitv(vb)});
        const uint32_t part = m_.op(spv::OpDot, tf(), {both, m_.c_vec4(value[0], value[1], value[2], value[3])});
        sum = sum ? fop(spv::OpFAdd, sum, part) : part;
    }
    V r = ival(sum ? sum : kf(0));
    r->width = (uint8_t)w;
    return r;
}

V Translator::op_or(const V& a, const V& b) {
    if (a->is_bool && b->is_bool) return bool_val(lor(truth(a, true), truth(b, true)));
    for (int k = 0; k < 2; k++) {
        const V& c = k ? a : b;
        const V& x = k ? b : a;
        if (!is_const(c)) continue;
        const uint32_t K = c->bits;
        if (K == 0) return x;
        if (K == 0xFFFFFFFFu) return bits(0xFFFFFFFFu);
        if (is_const(x)) return bits(x->bits | K);
        if (x->is_bool) return select_node(truth(x, true), bits(0xFFFFFFFFu), c);
    }
    // fields that can't overlap add
    const bool disjoint = a->lowzero >= b->width || b->lowzero >= a->width;
    if (!disjoint) r_.or_as_add++;
    V r = ival(fop(spv::OpFAdd, I(a, "OR_INT"), I(b, "OR_INT")));
    r->width = a->width > b->width ? a->width : b->width;
    r->lowzero = a->lowzero < b->lowzero ? a->lowzero : b->lowzero;
    return r;
}

V Translator::op_xor(const V& a, const V& b) {
    if (a->is_bool && b->is_bool) {
        const uint32_t ta = truth(a, true), tb_ = truth(b, true);
        return bool_val(lor(land(ta, lnot(tb_)), land(lnot(ta), tb_)));
    }
    for (int k = 0; k < 2; k++) {
        const V& c = k ? a : b;
        const V& x = k ? b : a;
        if (!is_const(c)) continue;
        const uint32_t K = c->bits;
        if (K == 0) return x;
        if (is_const(x)) return bits(x->bits ^ K);
        if (K == 0xFFFFFFFFu) {
            if (x->is_bool) {
                V r = bool_val(lnot(truth(x, true)));
                return r;
            }
            return ival(fop(spv::OpFSub, kf(-1), I(x, "NOT_INT")));
        }
        if (K == 0x80000000u && x->src == Node::Float) return fval(m_.op(spv::OpFNegate, tf(), {F(x)}));  // negate
        if (x->is_bool) return select_node(truth(x, true), bits(~K), c);
    }
    fail("XOR_INT of computed values");
}

V Translator::op_shift(uint16_t op, const V& a, const V& n) {
    if (is_const(a) && is_const(n)) {
        const uint32_t s = n->bits & 31;
        if (op == LSHL_INT) return bits(a->bits << s);
        if (op == LSHR_INT) return bits(a->bits >> s);
        return bits((uint32_t)((int32_t)a->bits >> s));
    }
    const uint32_t x = I(a, op2_name(op));
    if (is_const(n)) {
        const int s = (int)(n->bits & 31);
        if (op == LSHL_INT) {
            V r = ival(mul(x, ldexpf(1.0f, s)));
            r->lowzero = (uint8_t)(a->lowzero + s > 32 ? 32 : a->lowzero + s);
            r->width = (uint8_t)(a->width + s > 32 ? 32 : a->width + s);
            return r;
        }
        uint32_t base = x;
        if (op == LSHR_INT && a->width >= 32) base = to_unsigned(x);
        V r = ival(floor_(mul(base, ldexpf(1.0f, -s))));
        r->width = (uint8_t)(a->width > s ? a->width - s : 0);
        if (op == ASHR_INT && a->width >= 32) r->width = 32;
        return r;
    }
    const uint32_t sh = I(n, op2_name(op));
    if (op == LSHL_INT && is_const(a) && a->bits && !(a->bits & (a->bits - 1)) && a->bits < 0x80000000u) {
        // a single bit at a run-time place, as tests of one bit of a mask make it: its exponent kept for AND_INT
        const int j = __builtin_ctz(a->bits);
        const uint32_t e = j ? fop(spv::OpFAdd, sh, kf((float)j)) : sh;
        V r = ival(g1(spv::GlslExp2, e));
        r->pow2 = e;
        return r;
    }
    if (op == LSHL_INT) return ival(fop(spv::OpFMul, x, g1(spv::GlslExp2, sh)));
    uint32_t base = x;
    if (op == LSHR_INT && a->width >= 32) base = to_unsigned(x);
    const uint32_t f = g1(spv::GlslExp2, m_.op(spv::OpFNegate, tf(), {sh}));
    V r = ival(floor_(fop(spv::OpFMul, base, f)));
    r->width = a->width;
    return r;
}

V Translator::op_bfe(const V& xv, const V& off, const V& w, bool sign) {
    const uint32_t x = I(xv, sign ? "BFE_INT" : "BFE_UINT");
    if (is_const(off) && is_const(w)) {
        const int o = (int)(off->bits & 31), n = (int)(w->bits & 31);
        if (n == 0) return bits(0);
        uint32_t v = o ? floor_(mul(x, ldexpf(1.0f, -o))) : x;
        if (o + n < 32 || !sign) v = mod_pow2(v, n);
        if (sign && o + n < 32) {
            const uint32_t big = cmp(spv::OpFOrdGreaterThanEqual, v, kf(ldexpf(1.0f, n - 1)));
            v = sel(big, fop(spv::OpFSub, v, kf(ldexpf(1.0f, n))), v);
        }
        return ival(v, (uint8_t)(sign ? 32 : n));
    }
    if (sign) fail("BFE_INT at run-time offsets");
    const uint32_t o = I(off, "BFE_UINT"), n = I(w, "BFE_UINT");
    uint32_t v = floor_(fop(spv::OpFMul, x, g1(spv::GlslExp2, m_.op(spv::OpFNegate, tf(), {o}))));
    const uint32_t m = g1(spv::GlslExp2, n);
    v = fop(spv::OpFSub, v, fop(spv::OpFMul, m, floor_(fop(spv::OpFDiv, v, m))));
    return ival(v);
}

// ---- ALU -------------------------------------------------------------------------------------------------------

// DOT4, DOT4_IEEE, MAX4 and CUBE: the four vector units together
V Translator::group_op(const Cf& cf, const Alu& a, const Group& g) {
    const Alu* u[4] = {};
    for (const Alu& x : g.alu)
        if (x.unit < 4 && !x.op3 && x.op == a.op) u[x.unit] = &x;
    for (int k = 0; k < 4; k++)
        if (!u[k]) fail(std::string(op2_name(a.op)) + " without all four vector units");
    if (group_shared_.empty()) {
        if (a.op == DOT4 || a.op == DOT4_IEEE) {
            uint32_t sum = 0;
            for (int k = 0; k < 4; k++) {
                const uint32_t p = fop(spv::OpFMul, srcf(cf, *u[k], 0), srcf(cf, *u[k], 1));
                sum = sum ? fop(spv::OpFAdd, sum, p) : p;
            }
            V r = fval(sum);
            group_shared_.assign(4, r);
        } else if (a.op == MAX4) {
            uint32_t m = srcf(cf, *u[0], 0);
            for (int k = 1; k < 4; k++) m = g2(spv::GlslFMax, m, srcf(cf, *u[k], 0));
            V r = fval(m);
            group_shared_.assign(4, r);
        } else {
            // CUBE: the compiler feeds src0 = v.zzxy, src1 = v.yxzz; results T, S, 2 * major axis, face
            const uint32_t x = srcf(cf, *u[2], 0), y = srcf(cf, *u[3], 0), z = srcf(cf, *u[0], 0);
            const uint32_t ax = g1(spv::GlslFAbs, x), ay = g1(spv::GlslFAbs, y), az = g1(spv::GlslFAbs, z);
            const uint32_t zmajor = land(cmp(spv::OpFOrdGreaterThanEqual, az, ax),
                                         cmp(spv::OpFOrdGreaterThanEqual, az, ay));
            const uint32_t ymajor = land(lnot(zmajor), cmp(spv::OpFOrdGreaterThanEqual, ay, ax));
            const uint32_t xpos = cmp(spv::OpFOrdGreaterThanEqual, x, kf(0));
            const uint32_t ypos = cmp(spv::OpFOrdGreaterThanEqual, y, kf(0));
            const uint32_t zpos = cmp(spv::OpFOrdGreaterThanEqual, z, kf(0));
            const uint32_t nx = m_.op(spv::OpFNegate, tf(), {x}), ny = m_.op(spv::OpFNegate, tf(), {y}),
                           nz = m_.op(spv::OpFNegate, tf(), {z});
            // x major: face 0/1, sc -z/z, tc -y; y major: face 2/3, sc x, tc z/-z; z major: face 4/5, sc x/-x, tc -y
            const uint32_t sc = sel(zmajor, sel(zpos, x, nx), sel(ymajor, x, sel(xpos, nz, z)));
            const uint32_t tc = sel(zmajor, ny, sel(ymajor, sel(ypos, z, nz), ny));
            const uint32_t ma = sel(zmajor, z, sel(ymajor, y, x));
            const uint32_t face = sel(zmajor, sel(zpos, kf(4), kf(5)),
                                      sel(ymajor, sel(ypos, kf(2), kf(3)), sel(xpos, kf(0), kf(1))));
            group_shared_ = {fval(tc), fval(sc), fval(mul(ma, 2.0f)), fval(face)};
        }
    }
    return group_shared_[a.unit];
}

V Translator::alu_op(const Cf& cf, const Alu& a, const Group& g, uint32_t& pred_out, uint32_t& exec_out, V& ar_out) {
    auto f0 = [&] { return srcf(cf, a, 0); };
    auto f1 = [&] { return srcf(cf, a, 1); };
    auto f2 = [&] { return srcf(cf, a, 2); };
    auto i0 = [&] { return srci(cf, a, 0); };
    auto i1 = [&] { return srci(cf, a, 1); };
    if (a.op3) {
        switch (a.op) {
            case MULADD: case MULADD_IEEE: case FMA:
                return fval(fop(spv::OpFAdd, fop(spv::OpFMul, f0(), f1()), f2()));
            case MULADD_M2: case MULADD_IEEE_M2:
                return fval(mul(fop(spv::OpFAdd, fop(spv::OpFMul, f0(), f1()), f2()), 2.0f));
            case MULADD_M4: case MULADD_IEEE_M4:
                return fval(mul(fop(spv::OpFAdd, fop(spv::OpFMul, f0(), f1()), f2()), 4.0f));
            case MULADD_D2: case MULADD_IEEE_D2:
                return fval(mul(fop(spv::OpFAdd, fop(spv::OpFMul, f0(), f1()), f2()), 0.5f));
            case CNDE: case CNDGT: case CNDGE: {
                const V s0 = read_src(cf, a, 0);
                uint32_t c;
                if (a.op == CNDE && s0->truth && !a.src[0].abs && !a.src[0].neg) c = lnot(s0->truth);
                else c = cmp(a.op == CNDE ? spv::OpFOrdEqual : a.op == CNDGT ? spv::OpFOrdGreaterThan
                                                                           : spv::OpFOrdGreaterThanEqual,
                             f0(), kf(0));
                return select_node(c, src_mod(cf, a, 1), src_mod(cf, a, 2));
            }
            case CNDE_INT: case CNDGT_INT: case CNDGE_INT: {
                const V s0 = read_src(cf, a, 0);
                uint32_t c;
                if (a.op == CNDE_INT) c = lnot(nonzero(s0));
                else c = icmp_v(a.op == CNDE_INT ? spv::OpFOrdEqual : a.op == CNDGT_INT ? spv::OpFOrdGreaterThan
                                                                                       : spv::OpFOrdGreaterThanEqual,
                                s0, bits(0), false, op_name(a));
                return select_node(c, read_src(cf, a, 1), read_src(cf, a, 2));
            }
            case BFE_UINT: return op_bfe(read_src(cf, a, 0), read_src(cf, a, 1), read_src(cf, a, 2), false);
            case BFE_INT: return op_bfe(read_src(cf, a, 0), read_src(cf, a, 1), read_src(cf, a, 2), true);
            case BFI_INT: {
                const V m = read_src(cf, a, 0);
                if (!is_const(m)) fail("BFI_INT under a computed mask");
                return op_or(op_and(read_src(cf, a, 1), m), op_and(read_src(cf, a, 2), bits(~m->bits)));
            }
            default: fail(std::string("ALU op ") + op3_name((uint8_t)a.op));
        }
    }
    auto fcmp = [&](uint16_t spv_op) { return cmp(spv_op, f0(), f1()); };
    auto icmp = [&](uint16_t spv_op, bool uns) {
        return icmp_v(spv_op, read_src(cf, a, 0), read_src(cf, a, 1), uns, op_name(a));
    };
    switch (a.op) {
        case ADD: return fval(fop(spv::OpFAdd, f0(), f1()));
        case MUL: case MUL_IEEE: return fval(fop(spv::OpFMul, f0(), f1()));
        case MAX: case MAX_DX10: return fval(g2(spv::GlslFMax, f0(), f1()));
        case MIN: case MIN_DX10: return fval(g2(spv::GlslFMin, f0(), f1()));
        case SETE: return fbool_val(fcmp(spv::OpFOrdEqual), 1, 0);
        case SETGT: return fbool_val(fcmp(spv::OpFOrdGreaterThan), 1, 0);
        case SETGE: return fbool_val(fcmp(spv::OpFOrdGreaterThanEqual), 1, 0);
        case SETNE: return fbool_val(fcmp(spv::OpFOrdNotEqual), 1, 0);
        case SETE_DX10: return bool_val(fcmp(spv::OpFOrdEqual));
        case SETGT_DX10: return bool_val(fcmp(spv::OpFOrdGreaterThan));
        case SETGE_DX10: return bool_val(fcmp(spv::OpFOrdGreaterThanEqual));
        case SETNE_DX10: return bool_val(fcmp(spv::OpFOrdNotEqual));
        case FRACT: return fval(g1(spv::GlslFract, f0()));
        case TRUNC: return fval(g1(spv::GlslTrunc, f0()));
        case CEIL: return fval(g1(spv::GlslCeil, f0()));
        case RNDNE: return fval(g1(spv::GlslRoundEven, f0()));
        case FLOOR: return fval(floor_(f0()));
        case MOVA_FLOOR: case MOVA: {
            uint32_t v = floor_(a.op == MOVA ? fop(spv::OpFAdd, f0(), kf(0.5f)) : f0());
            v = g2(spv::GlslFMax, g2(spv::GlslFMin, v, kf(255)), kf(-256));
            ar_out = ival(v);
            return fval(v);
        }
        case MOVA_INT: {
            ar_out = read_src(cf, a, 0);
            return ar_out;
        }
        case MOV: return src_mod(cf, a, 0);
        case NOP: return nullptr;
        case PRED_SETE: case PRED_SETGT: case PRED_SETGE: case PRED_SETNE: {
            const uint16_t o = a.op == PRED_SETE ? spv::OpFOrdEqual : a.op == PRED_SETGT ? spv::OpFOrdGreaterThan
                               : a.op == PRED_SETGE ? spv::OpFOrdGreaterThanEqual : spv::OpFOrdNotEqual;
            const uint32_t c = fcmp(o);
            pred_out = c;
            exec_out = c;
            return fbool_val(c, 0, 1);
        }
        case PRED_SETE_INT: case PRED_SETGT_INT: case PRED_SETGE_INT: case PRED_SETNE_INT: case PRED_SETGT_UINT:
        case PRED_SETGE_UINT: {
            const bool uns = a.op == PRED_SETGT_UINT || a.op == PRED_SETGE_UINT;
            const uint16_t o = a.op == PRED_SETE_INT ? spv::OpFOrdEqual
                               : (a.op == PRED_SETGT_INT || a.op == PRED_SETGT_UINT) ? spv::OpFOrdGreaterThan
                               : (a.op == PRED_SETGE_INT || a.op == PRED_SETGE_UINT) ? spv::OpFOrdGreaterThanEqual
                                                                                       : spv::OpFOrdNotEqual;
            uint32_t c;
            const V s0 = read_src(cf, a, 0), s1 = read_src(cf, a, 1);
            if ((a.op == PRED_SETNE_INT || a.op == PRED_SETE_INT) && is_const(s1) && s1->bits == 0)
                c = a.op == PRED_SETNE_INT ? nonzero(s0) : lnot(nonzero(s0));
            else
                c = icmp(o, uns);
            pred_out = c;
            exec_out = c;
            V r = ival(sel(c, kf(0), kf(1)));
            return r;
        }
        case KILLE: case KILLGT: case KILLGE: case KILLNE: case KILLE_INT: case KILLGT_INT: case KILLGE_INT:
        case KILLNE_INT: case KILLGT_UINT: case KILLGE_UINT: {
            uint32_t c;
            switch (a.op) {
                case KILLE: c = fcmp(spv::OpFOrdEqual); break;
                case KILLGT: c = fcmp(spv::OpFOrdGreaterThan); break;
                case KILLGE: c = fcmp(spv::OpFOrdGreaterThanEqual); break;
                case KILLNE: c = fcmp(spv::OpFOrdNotEqual); break;
                case KILLE_INT: c = icmp(spv::OpFOrdEqual, false); break;
                case KILLGT_INT: c = icmp(spv::OpFOrdGreaterThan, false); break;
                case KILLGE_INT: c = icmp(spv::OpFOrdGreaterThanEqual, false); break;
                case KILLNE_INT: c = icmp(spv::OpFOrdNotEqual, false); break;
                case KILLGT_UINT: c = icmp(spv::OpFOrdGreaterThan, true); break;
                default: c = icmp(spv::OpFOrdGreaterThanEqual, true); break;
            }
            if (if_.kind != Stage::Pixel) fail("KILL outside a pixel shader");
            uint32_t k = land(act_, c);
            if (a.pred_sel == 2) k = land(k, lnot(pred_));
            if (a.pred_sel == 3) k = land(k, pred_);
            killed_ = killed_ ? lor(killed_, k) : k;
            r_.kills = true;
            return fbool_val(c, 1, 0);
        }
        case AND_INT: return op_and(read_src(cf, a, 0), read_src(cf, a, 1));
        case OR_INT: return op_or(read_src(cf, a, 0), read_src(cf, a, 1));
        case XOR_INT: return op_xor(read_src(cf, a, 0), read_src(cf, a, 1));
        case NOT_INT: return op_xor(read_src(cf, a, 0), bits(0xFFFFFFFFu));
        case ADD_INT: {
            const V x = read_src(cf, a, 0), y = read_src(cf, a, 1);
            if (is_const(x) && is_const(y)) return bits(x->bits + y->bits);
            return ival(fop(spv::OpFAdd, i0(), i1()));
        }
        case SUB_INT: {
            const V x = read_src(cf, a, 0), y = read_src(cf, a, 1);
            if (is_const(x) && is_const(y)) return bits(x->bits - y->bits);
            return ival(fop(spv::OpFSub, i0(), i1()));
        }
        case MAX_INT: return ival(g2(spv::GlslFMax, i0(), i1()));
        case MIN_INT: return ival(g2(spv::GlslFMin, i0(), i1()));
        case MAX_UINT: return ival(g2(spv::GlslFMax, to_unsigned(i0()), to_unsigned(i1())));
        case MIN_UINT: return ival(g2(spv::GlslFMin, to_unsigned(i0()), to_unsigned(i1())));
        case SETE_INT: {
            const V s0 = read_src(cf, a, 0), s1 = read_src(cf, a, 1);
            if (is_const(s1) && s1->bits == 0) return bool_val(lnot(nonzero(s0)));
            return bool_val(icmp(spv::OpFOrdEqual, false));
        }
        case SETGT_INT: return bool_val(icmp(spv::OpFOrdGreaterThan, false));
        case SETGE_INT: return bool_val(icmp(spv::OpFOrdGreaterThanEqual, false));
        case SETNE_INT: {
            const V s0 = read_src(cf, a, 0), s1 = read_src(cf, a, 1);
            if (is_const(s1) && s1->bits == 0) return bool_val(nonzero(s0));
            if (is_const(s0) && s0->bits == 0) return bool_val(nonzero(s1));
            return bool_val(icmp(spv::OpFOrdNotEqual, false));
        }
        case SETGT_UINT: return bool_val(icmp(spv::OpFOrdGreaterThan, true));
        case SETGE_UINT: return bool_val(icmp(spv::OpFOrdGreaterThanEqual, true));
        case DOT4: case DOT4_IEEE: case MAX4: case CUBE: return group_op(cf, a, g);
        case EXP_IEEE: return fval(g1(spv::GlslExp2, f0()));
        case LOG_CLAMPED: return fval(g2(spv::GlslFMax, g1(spv::GlslLog2, f0()), kf(-FLT_MAX)));
        // Latte's MUL, MULADD and DOT4 take 0 * INF as 0 (the old D3D rule); SPIR-V's multiply, and Xenos's, make it
        // NaN. Shaders lean on the old rule (a vector of length 0 normalised, a luminance of 0 divided by), and one
        // NaN in a lit pixel spreads through the bloom to the whole picture. So the infinities these make are kept
        // finite: the IEEE forms clamp to +-FLT_MAX as the CLAMPED ones do, and 0 * FLT_MAX is 0.
        case LOG_IEEE: return fval(g2(spv::GlslFMax, g1(spv::GlslLog2, f0()), kf(-FLT_MAX)));
        case RECIP_CLAMPED: case RECIP_IEEE:
            return fval(m_.glsl(tf(), spv::GlslFClamp, {fop(spv::OpFDiv, kf(1), f0()), kf(-FLT_MAX), kf(FLT_MAX)}));
        case RECIP_FF: {  // an infinite result flushed to 0
            const uint32_t x = f0();
            return fval(sel(cmp(spv::OpFOrdEqual, x, kf(0)), kf(0), fop(spv::OpFDiv, kf(1), x)));
        }
        case RECIPSQRT_CLAMPED: case RECIPSQRT_IEEE:
            return fval(g2(spv::GlslFMin, g1(spv::GlslInverseSqrt, f0()), kf(FLT_MAX)));
        case RECIPSQRT_FF: {
            const uint32_t x = f0();
            return fval(sel(cmp(spv::OpFOrdEqual, x, kf(0)), kf(0), g1(spv::GlslInverseSqrt, x)));
        }
        case SQRT_IEEE: return fval(g1(spv::GlslSqrt, f0()));
        case SIN: return fval(g1(spv::GlslSin, mul(f0(), 6.28318530718f)));
        case COS: return fval(g1(spv::GlslCos, mul(f0(), 6.28318530718f)));
        case FLT_TO_INT: return ival(g1(spv::GlslTrunc, f0()));
        case FLT_TO_UINT: return ival(g1(spv::GlslTrunc, g2(spv::GlslFMax, f0(), kf(0))));
        case INT_TO_FLT: {
            const V x = read_src(cf, a, 0);
            if (is_const(x)) return bits([&] { float f = (float)(int32_t)x->bits; uint32_t b; memcpy(&b, &f, 4); return b; }());
            return fval(I(x, "INT_TO_FLT"));
        }
        case UINT_TO_FLT: {
            const V x = read_src(cf, a, 0);
            if (x->width < 32) return fval(I(x, "UINT_TO_FLT"));
            return fval(to_unsigned(I(x, "UINT_TO_FLT")));
        }
        case ASHR_INT: case LSHR_INT: case LSHL_INT: return op_shift(a.op, read_src(cf, a, 0), read_src(cf, a, 1));
        case MULLO_INT: case MULLO_UINT: {
            const V x = read_src(cf, a, 0), y = read_src(cf, a, 1);
            if (is_const(x) && is_const(y)) return bits(x->bits * y->bits);
            return ival(fop(spv::OpFMul, i0(), i1()));
        }
        case MULHI_INT: case MULHI_UINT:
            return ival(floor_(mul(fop(spv::OpFMul, i0(), i1()), 1.0f / 4294967296.0f)));
        default: fail(std::string("ALU op ") + op2_name(a.op));
    }
}

void Translator::alu_clause(const Cf& cf) {
    switch (cf.inst) {
        case CF_ALU: case CF_ALU_POP_AFTER: case CF_ALU_POP2_AFTER: case CF_ALU_ELSE_AFTER: break;
        case CF_ALU_PUSH_BEFORE: push(); break;
        default: fail(std::string("CF ") + cf_name(cf));
    }
    uint32_t exec = 0;
    for (const Group& g : cf.groups) {
        cur_group_++;
        struct Write {
            int gpr, chan;
            V v;
            uint32_t cond;
        };
        std::vector<Write> writes;
        V pv[4] = {pv_[0], pv_[1], pv_[2], pv_[3]}, ps = ps_;
        V ar[4];
        uint32_t pred = 0;
        group_shared_.clear();
        for (const Alu& a : g.alu) {
            uint32_t pred_out = 0, exec_out = 0;
            V ar_out;
            if (a.dst_rel && a.write) fail("a register written at a run-time index");
            V r = alu_op(cf, a, g, pred_out, exec_out, ar_out);
            if (r && (a.clamp || a.omod) && !(a.op3 ? false : (a.op >= AND_INT && a.op <= PRED_SETLE_PUSH_INT))) {
                uint32_t f = F(r);
                if (a.omod == 1) f = mul(f, 2.0f);
                else if (a.omod == 2) f = mul(f, 4.0f);
                else if (a.omod == 3) f = mul(f, 0.5f);
                if (a.clamp) f = m_.glsl(tf(), spv::GlslFClamp, {f, kf(0), kf(1)});
                r = fval(f);
            }
            if (!r) r = bits(0);
            if (a.unit < 4) pv[a.unit] = r;
            else ps = r;
            if (ar_out) ar[a.dst_chan] = ar_out;
            if (a.update_pred && pred_out) pred = pred_out;
            if (a.update_exec && exec_out) exec = exec_out;
            if (a.write && !(a.op3 == false && a.op == NOP)) {
                uint32_t c = act_;
                if (a.pred_sel == 2) c = land(c, lnot(pred_));
                else if (a.pred_sel == 3) c = land(c, pred_);
                writes.push_back({a.dst_gpr, a.dst_chan, r, c});
            }
        }
        for (const Write& w : writes) write_gpr(w.gpr, w.chan, w.v, w.cond);
        for (int k = 0; k < 4; k++) {
            pv_[k] = pv[k];
            if (ar[k]) ar_[k] = ar[k];
        }
        ps_ = ps;
        if (pred) pred_ = pred;
    }
    if (exec) act_ = land(act_, exec);
    pack_written();
    switch (cf.inst) {
        case CF_ALU_POP_AFTER: pop(1); break;
        case CF_ALU_POP2_AFTER: pop(2); break;
        case CF_ALU_ELSE_AFTER: do_else(); break;
        default: break;
    }
}

// ---- fetches -------------------------------------------------------------------------------------------------------

void Translator::write_fetch(const Fetch& f, const V* comp) {
    if (f.dst_rel) fail("a fetch into a register at a run-time index");
    V w[4];
    for (int c = 0; c < 4; c++) {
        const uint8_t s = f.dst_sel[c];
        if (s < 4) w[c] = comp[s];
        else if (s == 4) w[c] = bits(0);
        else if (s == 5) w[c] = bits(0x3F800000u);
    }
    for (int c = 0; c < 4; c++)
        if (w[c]) write_gpr(f.dst_gpr, c, w[c], act_);
}

uint32_t Translator::texture_var(uint8_t slot, bool shadow) {
    if (slot >= 32) fail("a texture slot past 31");
    uint32_t& var = shadow ? tex_shadow_[slot] : tex_vars_[slot];
    if (var) return var;
    if ((shadow ? tex_vars_ : tex_shadow_)[slot]) fail("a texture slot sampled both with and without a compare");
    const TexDim d = if_.tex_dim[slot];
    const uint32_t dim = d == TexDim::Tex3D ? 2 : d == TexDim::TexCube ? 3 : 1;
    const uint32_t img = m_.t_image(dim, shadow);
    var = m_.var(spv::UniformConstant, m_.t_sampled(img));
    bind(var, BindingUse::Texture, slot, shadow);
    r_.textures |= 1u << slot;
    return var;
}

uint32_t Translator::tex_size(uint8_t slot) {
    slot &= 31;
    if (measuring_) use_.tex_slots.insert(slot);
    if (!tex_info_var_) {
        if (!measuring_) r_.tex_info_slots.assign(use_.tex_slots.begin(), use_.tex_slots.end());
        const uint32_t n = measuring_ || use_.tex_slots.empty() ? 32 : (uint32_t)use_.tex_slots.size();
        const uint32_t st = m_.t_block(m_.t_array(tv4(), n, 16));
        tex_info_var_ = m_.var(spv::Uniform, st);
        bind(tex_info_var_, BindingUse::TexInfo, 0);
        r_.tex_info = true;
    }
    const auto key = std::make_tuple((uint8_t)200, false, (uint16_t)slot, 0u);
    auto it = loaded_.find(key);
    if (it != loaded_.end()) return it->second;
    const int32_t row = measuring_ ? slot : (int32_t)std::distance(use_.tex_slots.begin(), use_.tex_slots.find(slot));
    const uint32_t ptr = m_.op(spv::OpAccessChain, m_.t_ptr(spv::Uniform, tv4()),
                               {tex_info_var_, m_.c_int(0), m_.c_int(row)});
    const uint32_t v = m_.op(spv::OpLoad, tv4(), {ptr});
    loaded_[key] = v;
    return v;
}

void Translator::buffer_fetch(const Fetch& f) {
    if (f.op != VTX_FETCH) fail(std::string("a uniform buffer read by ") + fetch_name(f.op));
    if (f.offset_bytes % 16) fail("a uniform buffer read off a vec4");
    if (f.src_rel) fail("a fetch index in a register at a run-time index");
    const uint8_t bank = (uint8_t)(f.resource - 128);
    V idx = f.src_sel[0] < 4 ? active_view(gpr_[f.src_gpr][f.src_sel[0]]) : bits(0);
    V comp[4];
    for (int c = 0; c < 4; c++) {
        V v = std::make_shared<Node>();
        v->src = Node::Uniform;
        v->bank = bank;
        v->index = (uint16_t)(f.offset_bytes / 16);
        v->chan = (uint8_t)c;
        v->dyn = idx;
        comp[c] = v;
    }
    write_fetch(f, comp);
}

void Translator::texture_fetch(const Fetch& f) {
    const uint8_t slot = f.resource;
    switch (f.op) {
        case TEX_SET_CUBEMAP_INDEX: return;
        case TEX_SET_GRADIENTS_H: case TEX_SET_GRADIENTS_V: {
            const uint32_t v = m_.op(spv::OpCompositeConstruct, tv4(),
                                     {fetch_src(f, 0), fetch_src(f, 1), fetch_src(f, 2), fetch_src(f, 3)});
            (f.op == TEX_SET_GRADIENTS_H ? grad_h_ : grad_v_) = v;
            return;
        }
        case TEX_GET_GRADIENTS_H: case TEX_GET_GRADIENTS_V: {
            if (if_.kind != Stage::Pixel) fail("gradients outside a pixel shader");
            V comp[4];
            for (int c = 0; c < 4; c++)
                comp[c] = fval(m_.op(f.op == TEX_GET_GRADIENTS_H ? spv::OpDPdx : spv::OpDPdy, tf(), {fetch_src(f, c)}));
            write_fetch(f, comp);
            return;
        }
        case TEX_GET_TEXTURE_RESINFO: {
            const uint32_t sz = tex_size(slot);
            const V lod = f.src_sel[0] < 4 ? active_view(gpr_[f.src_gpr][f.src_sel[0]]) : bits(0);
            V comp[4];
            for (int c = 0; c < 4; c++) {
                uint32_t v = m_.op(spv::OpCompositeExtract, tf(), {sz, (uint32_t)c});
                if (c < 3 && !(is_const(lod) && lod->bits == 0)) {
                    const uint32_t l = I(lod, "a size query's level");
                    v = g2(spv::GlslFMax, floor_(fop(spv::OpFMul, v, g1(spv::GlslExp2, m_.op(spv::OpFNegate, tf(), {l})))),
                           kf(1));
                }
                comp[c] = ival(v);
            }
            write_fetch(f, comp);
            return;
        }
        case TEX_LD: case TEX_SAMPLE: case TEX_SAMPLE_L: case TEX_SAMPLE_LB: case TEX_SAMPLE_LZ: case TEX_SAMPLE_G:
        case TEX_SAMPLE_C: case TEX_SAMPLE_C_LZ: case TEX_SAMPLE_C_L: case TEX_FETCH4: case TEX_GET_LOD:
            break;
        default: fail(std::string("texture op ") + fetch_name(f.op));
    }
    const bool shadow = f.op == TEX_SAMPLE_C || f.op == TEX_SAMPLE_C_LZ || f.op == TEX_SAMPLE_C_L;
    const TexDim d = if_.tex_dim[slot < 32 ? slot : 0];
    const uint32_t si = m_.op(spv::OpLoad, m_.t_sampled(m_.t_image(d == TexDim::Tex3D ? 2 : d == TexDim::TexCube ? 3 : 1,
                                                                   shadow)),
                              {texture_var(slot, shadow)});
    uint32_t x = fetch_src(f, 0), y = fetch_src(f, 1), z = fetch_src(f, 2);
    const uint32_t w = fetch_src(f, 3);
    uint32_t coord;
    bool unnorm = false;
    if (f.op == TEX_LD) {
        const uint32_t sz = tex_size(slot);
        x = I(active_view(gpr_[f.src_gpr][f.src_sel[0] < 4 ? f.src_sel[0] : 0]), "a texel fetch coordinate");
        y = I(active_view(gpr_[f.src_gpr][f.src_sel[1] < 4 ? f.src_sel[1] : 0]), "a texel fetch coordinate");
        x = fop(spv::OpFDiv, fop(spv::OpFAdd, x, kf(0.5f)), m_.op(spv::OpCompositeExtract, tf(), {sz, 0}));
        y = fop(spv::OpFDiv, fop(spv::OpFAdd, y, kf(0.5f)), m_.op(spv::OpCompositeExtract, tf(), {sz, 1}));
    } else {
        unnorm = (f.coord_normalized & 3) != 3 && d != TexDim::TexCube;
    }
    if (unnorm || f.offset[0] || f.offset[1]) {
        const uint32_t sz = tex_size(slot);
        const uint32_t sw = m_.op(spv::OpCompositeExtract, tf(), {sz, 0});
        const uint32_t sh = m_.op(spv::OpCompositeExtract, tf(), {sz, 1});
        if (unnorm && !(f.coord_normalized & 1)) x = fop(spv::OpFDiv, x, sw);
        if (unnorm && !(f.coord_normalized & 2)) y = fop(spv::OpFDiv, y, sh);
        // offsets are in half texels
        if (f.offset[0]) x = fop(spv::OpFAdd, x, fop(spv::OpFDiv, kf(f.offset[0] * 0.5f), sw));
        if (f.offset[1]) y = fop(spv::OpFAdd, y, fop(spv::OpFDiv, kf(f.offset[1] * 0.5f), sh));
    }
    switch (d) {
        case TexDim::Tex3D: coord = m_.op(spv::OpCompositeConstruct, tv3(), {x, y, z}); break;
        case TexDim::TexCube: {
            // s and t from 1 to 2 on face z (CUBE's results, scaled by the compiler), back to a direction
            const uint32_t s = mul(fop(spv::OpFSub, x, kf(1.5f)), 2.0f), t = mul(fop(spv::OpFSub, y, kf(1.5f)), 2.0f);
            const uint32_t ns = m_.op(spv::OpFNegate, tf(), {s}), nt = m_.op(spv::OpFNegate, tf(), {t});
            const uint32_t face = g1(spv::GlslRoundEven, z);
            auto is = [&](float k) { return cmp(spv::OpFOrdEqual, face, kf(k)); };
            const uint32_t f0_ = is(0), f1_ = is(1), f2_ = is(2), f3_ = is(3), f4_ = is(4);
            const uint32_t dx = sel(f0_, kf(1), sel(f1_, kf(-1), sel(f2_, s, sel(f3_, s, sel(f4_, s, ns)))));
            const uint32_t dy = sel(f0_, nt, sel(f1_, nt, sel(f2_, kf(1), sel(f3_, kf(-1), nt))));
            const uint32_t dz = sel(f0_, ns, sel(f1_, s, sel(f2_, t, sel(f3_, nt, sel(f4_, kf(1), kf(-1))))));
            coord = m_.op(spv::OpCompositeConstruct, tv3(), {dx, dy, dz});
            break;
        }
        case TexDim::Tex2DArray:
            r_.array_as_2d++;
            coord = m_.op(spv::OpCompositeConstruct, tv2(), {x, y});
            break;
        case TexDim::Tex1D:
            coord = m_.op(spv::OpCompositeConstruct, tv2(), {x, kf(0.5f)});
            break;
        default: coord = m_.op(spv::OpCompositeConstruct, tv2(), {x, y}); break;
    }
    const bool pixel = if_.kind == Stage::Pixel;
    if (f.op == TEX_GET_LOD) {
        // GET_COMP_TEX_LOD: x and z the LOD the hardware computes, y and w the mip level it takes, rounded and clamped
        // (Cemu's LatteDecompilerEmitGLSL.cpp, _emitTEXGetCompTexLodCode). Xenos has no LOD query: the LOD is the log
        // of the larger screen-space footprint in texels, from the coordinates' gradients. A cube's s and t (CUBE's
        // results from 1 to 2) span one face, the width's texels, as a 2D image's do.
        if (!pixel) fail("GET_LOD outside a pixel shader");
        const uint32_t sz = tex_size(slot);
        const uint32_t n = d == TexDim::Tex3D ? 3 : d == TexDim::Tex1D ? 1 : 2;
        const uint32_t c[3] = {x, y, z};
        uint32_t lx = 0, ly = 0;
        for (uint32_t k = 0; k < n; k++) {
            const uint32_t s = m_.op(spv::OpCompositeExtract, tf(), {sz, k});
            const uint32_t gx = fop(spv::OpFMul, m_.op(spv::OpDPdx, tf(), {c[k]}), s);
            const uint32_t gy = fop(spv::OpFMul, m_.op(spv::OpDPdy, tf(), {c[k]}), s);
            const uint32_t qx = fop(spv::OpFMul, gx, gx), qy = fop(spv::OpFMul, gy, gy);
            lx = lx ? fop(spv::OpFAdd, lx, qx) : qx;
            ly = ly ? fop(spv::OpFAdd, ly, qy) : qy;
        }
        const uint32_t lod = mul(g1(spv::GlslLog2, g2(spv::GlslFMax, lx, ly)), 0.5f);
        const uint32_t top = fop(spv::OpFSub, m_.op(spv::OpCompositeExtract, tf(), {sz, 3}), kf(1));
        const uint32_t level = g2(spv::GlslFMax, g2(spv::GlslFMin, floor_(fop(spv::OpFAdd, lod, kf(0.5f))), top), kf(0));
        V comp[4];
        for (int k = 0; k < 4; k++) comp[k] = fval(k & 1 ? level : lod);
        write_fetch(f, comp);
        return;
    }
    if (f.op == TEX_FETCH4) {
        // FETCH4 (gather): the 2x2 texels a bilinear sample at the coordinate would blend, red channel, of the base
        // level. Xenos has no gather; a bilinear sample exactly at a texel's centre returns that texel, so four
        // samples at the centres give the same values. Lanes as Cemu orders them against GLSL's textureGather
        // (LatteDecompilerEmitGLSL.cpp, "fetch4 yzxw"): x (i1,j0), y (i0,j1), z (i1,j1), w (i0,j0).
        if (d != TexDim::Tex2D && d != TexDim::Tex2DArray) fail("FETCH4 on a texture other than 2D");
        const uint32_t sz = tex_size(slot);
        const uint32_t sw = m_.op(spv::OpCompositeExtract, tf(), {sz, 0});
        const uint32_t sh = m_.op(spv::OpCompositeExtract, tf(), {sz, 1});
        const uint32_t i0 = floor_(fop(spv::OpFSub, fop(spv::OpFMul, x, sw), kf(0.5f)));
        const uint32_t j0 = floor_(fop(spv::OpFSub, fop(spv::OpFMul, y, sh), kf(0.5f)));
        const uint32_t u0 = fop(spv::OpFDiv, fop(spv::OpFAdd, i0, kf(0.5f)), sw);
        const uint32_t u1 = fop(spv::OpFDiv, fop(spv::OpFAdd, i0, kf(1.5f)), sw);
        const uint32_t v0 = fop(spv::OpFDiv, fop(spv::OpFAdd, j0, kf(0.5f)), sh);
        const uint32_t v1 = fop(spv::OpFDiv, fop(spv::OpFAdd, j0, kf(1.5f)), sh);
        auto texel = [&](uint32_t u, uint32_t v) {
            const uint32_t at = m_.op(spv::OpCompositeConstruct, tv2(), {u, v});
            const uint32_t r = m_.op(spv::OpImageSampleExplicitLod, tv4(), {si, at, 0x2, kf(0)});
            return fval(m_.op(spv::OpCompositeExtract, tf(), {r, 0u}));
        };
        V comp[4] = {texel(u1, v0), texel(u0, v1), texel(u1, v1), texel(u0, v0)};
        write_fetch(f, comp);
        return;
    }
    const float bias = f.lod_bias / 16.0f;
    V comp[4];
    if (shadow) {
        uint32_t r;
        if (f.op == TEX_SAMPLE_C && pixel)
            r = m_.op(spv::OpImageSampleDrefImplicitLod, tf(), {si, coord, w});
        else
            r = m_.op(spv::OpImageSampleDrefExplicitLod, tf(), {si, coord, w, 0x2, kf(0)});
        for (int c = 0; c < 4; c++) comp[c] = fval(r);
        write_fetch(f, comp);
        return;
    }
    uint32_t r;
    switch (f.op) {
        case TEX_SAMPLE:
            if (!pixel) r = m_.op(spv::OpImageSampleExplicitLod, tv4(), {si, coord, 0x2, kf(bias)});
            else if (bias != 0.0f) r = m_.op(spv::OpImageSampleImplicitLod, tv4(), {si, coord, 0x1, kf(bias)});
            else r = m_.op(spv::OpImageSampleImplicitLod, tv4(), {si, coord});
            break;
        case TEX_SAMPLE_LB:
            if (!pixel) fail("SAMPLE_LB outside a pixel shader");
            r = m_.op(spv::OpImageSampleImplicitLod, tv4(),
                      {si, coord, 0x1, bias != 0.0f ? fop(spv::OpFAdd, w, kf(bias)) : w});
            break;
        case TEX_SAMPLE_L:
            r = m_.op(spv::OpImageSampleExplicitLod, tv4(),
                      {si, coord, 0x2, bias != 0.0f ? fop(spv::OpFAdd, w, kf(bias)) : w});
            break;
        case TEX_SAMPLE_LZ: case TEX_LD:
            r = m_.op(spv::OpImageSampleExplicitLod, tv4(), {si, coord, 0x2, f.op == TEX_LD ? I(active_view(gpr_[f.src_gpr][3]), "LD's level") : kf(0)});
            break;
        default: {  // SAMPLE_G
            if (!grad_h_ || !grad_v_) fail("SAMPLE_G before its gradients");
            const uint32_t gt = d == TexDim::Tex3D || d == TexDim::TexCube ? tv3() : tv2();
            const uint32_t n = gt == tv3() ? 3 : 2;
            std::vector<uint32_t> hx = {grad_h_, grad_h_}, vx = {grad_v_, grad_v_};
            for (uint32_t k = 0; k < n; k++) {
                hx.push_back(k);
                vx.push_back(k);
            }
            const uint32_t dh = m_.op(spv::OpVectorShuffle, gt, hx), dv = m_.op(spv::OpVectorShuffle, gt, vx);
            r = m_.op(spv::OpImageSampleExplicitLod, tv4(), {si, coord, 0x4, dh, dv});
            break;
        }
    }
    for (int c = 0; c < 4; c++) comp[c] = fval(m_.op(spv::OpCompositeExtract, tf(), {r, (uint32_t)c}));
    write_fetch(f, comp);
}

void Translator::fetch_clause(const Cf& cf) {
    for (const Fetch& f : cf.fetches) {
        if (f.vtx) {
            if (f.resource >= 128 && f.resource < 128 + 16) buffer_fetch(f);
            else fail("a vertex fetch outside the fetch shader");
        } else {
            texture_fetch(f);
        }
    }
    pack_written();
}

// ---- inputs and exports --------------------------------------------------------------------------------------

void Translator::inputs() {
    for (int r = 0; r < 128; r++)
        for (int c = 0; c < 4; c++) gpr_[r][c] = bits(0);
    if (if_.kind == Stage::Vertex) {
        V vid = std::make_shared<Node>();
        vid->src = Node::VertexId;
        V iid = std::make_shared<Node>();
        iid->src = Node::InstanceId;
        gpr_[0][0] = vid;
        gpr_[0][3] = iid;
        return;
    }
    for (int k = 0; k < if_.num_inputs && k < 32; k++) {
        const uint32_t var = m_.var(spv::Input, tv4());
        m_.decorate(var, spv::Location, {if_.input_location[k]});
        if (if_.input_flat[k]) m_.decorate(var, spv::Flat);
        m_.interface_var(var);
        const uint32_t v = m_.op(spv::OpLoad, tv4(), {var});
        for (uint32_t c = 0; c < 4; c++) gpr_[k][c] = fval(m_.op(spv::OpCompositeExtract, tf(), {v, c}));
    }
    if (if_.position_gpr >= 0) {
        const uint32_t var = m_.var(spv::Input, tv4());
        m_.decorate(var, spv::BuiltIn, {spv::FragCoord});
        m_.interface_var(var);
        const uint32_t v = m_.op(spv::OpLoad, tv4(), {var});
        gpr_[if_.position_gpr][0] = fval(m_.op(spv::OpCompositeExtract, tf(), {v, 0}));
        gpr_[if_.position_gpr][1] = fval(m_.op(spv::OpCompositeExtract, tf(), {v, 1}));
        gpr_[if_.position_gpr][2] = bits(0);
        gpr_[if_.position_gpr][3] = bits(0x3F800000u);
    }
    if (if_.face_gpr >= 0) {
        const uint32_t var = m_.var(spv::Input, tb());
        m_.decorate(var, spv::BuiltIn, {spv::FrontFacing});
        m_.interface_var(var);
        const uint32_t ff = m_.op(spv::OpLoad, tb(), {var});
        gpr_[if_.face_gpr][if_.face_chan & 3] = if_.face_all_bits ? bool_val(ff) : fbool_val(ff, 1, -1);
    }
}

void Translator::call_fs() {
    if (if_.kind != Stage::Vertex) fail("CALL_FS outside a vertex shader");
    for (const Interface::Attrib& a : if_.attribs) {
        const uint32_t var = m_.var(spv::Input, tv4());
        m_.decorate(var, spv::Location, {a.location});
        m_.interface_var(var);
        const uint32_t v = m_.op(spv::OpLoad, tv4(), {var});
        for (uint32_t c = 0; c < 4; c++) {
            const uint8_t s = a.swz[c];
            const uint32_t e = s < 4 ? m_.op(spv::OpCompositeExtract, tf(), {v, (uint32_t)s}) : kf(s == 5 ? 1.0f : 0.0f);
            V v = a.kind == Interface::Attrib::Int ? ival(e) : fval(e);
            if (a.kind == Interface::Attrib::Unknown) v->i = e;
            gpr_[a.gpr & 127][c] = v;
        }
    }
}

void Translator::export_(const Cf& cf) {
    if (cf.inst == CF_MEM_STREAM0 || cf.inst == CF_MEM_STREAM1 || cf.inst == CF_MEM_STREAM2 ||
        cf.inst == CF_MEM_STREAM3) {
        r_.dropped_stream++;
        return;
    }
    if (cf.rw_rel) fail("an export from a register at a run-time index");
    if (cf.inst != CF_EXPORT && cf.inst != CF_EXPORT_DONE) fail(std::string("CF ") + cf_name(cf));
    for (int b = 0; b < cf.burst; b++) {
        const int gpr = (cf.rw_gpr + b) & 127;
        const uint32_t base = cf.array_base + b;
        uint32_t key;
        if (if_.kind == Stage::Vertex) {
            if (cf.exp_type == 1) {
                if (base != 60) continue;  // 61 point size and flags, 62-63 clip distances: not yet
                key = 60;
            } else if (cf.exp_type == 2) {
                if (base >= 32) fail("a parameter export past 31");
                key = base;
            } else {
                fail("a pixel export from a vertex shader");
            }
        } else {
            if (cf.exp_type != 0) fail("a pixel shader's export of type " + std::to_string(cf.exp_type));
            if (base == 61) key = 61;
            else if (base < 4) key = base;
            else if (base < 8) {
                // Xenos draws to four colour targets; the R700's other four are left out (a second pass could
                // draw them)
                r_.dropped_mrt++;
                continue;
            } else fail("a colour export past target 7");
        }
        for (int c = 0; c < 4; c++) {
            const uint8_t s = cf.sel[c];
            uint32_t v;
            if (s < 4) v = F(gpr_[gpr][s]);
            else if (s == 5) v = kf(1);
            else if (s == 7) continue;
            else v = kf(0);
            auto it = out_[c].find(key);
            if (act_ != kTrue && it != out_[c].end()) v = sel(act_, v, it->second);
            else if (act_ != kTrue && key != 60) v = sel(act_, v, kf(0));
            out_[c][key] = v;
        }
        if (if_.kind == Stage::Pixel && key < 4) r_.outputs |= (uint8_t)(1u << key);
        // stored where it's exported, so what it reads needn't stay in registers to the end; one exported again, or
        // under a branch, waits for the end
        if (act_ == kTrue && !exported_.count(key)) {
            exported_[key] = true;
            store_output(key);
        } else {
            exported_[key] = false;
        }
    }
}

uint32_t Translator::out_var(uint32_t key, uint32_t type, uint32_t location, int builtin) {
    auto it = out_vars_.find(key);
    if (it != out_vars_.end()) return it->second;
    const uint32_t var = m_.var(spv::Output, type);
    if (builtin >= 0) m_.decorate(var, spv::BuiltIn, {(uint32_t)builtin});
    else m_.decorate(var, spv::Location, {location});
    m_.interface_var(var);
    out_vars_[key] = var;
    return var;
}

void Translator::outputs() {
    std::map<uint32_t, bool> keys;
    for (int c = 0; c < 4; c++)
        for (auto& e : out_[c]) keys[e.first] = true;
    for (auto& k : keys) {
        auto e = exported_.find(k.first);
        if (e != exported_.end() && e->second && stored_.count(k.first)) continue;
        store_output(k.first);
    }
    if (if_.kind == Stage::Pixel) {
        // a pixel shader that writes depth alone (a depth-only pass's): xost takes no pixel shader without a colour
        // output, so it gets one, written 0; with no colour target bound it goes nowhere
        bool colour = false;
        for (const auto& s : stored_)
            if (s.first < 32) colour = true;
        if (!colour) m_.op_void(spv::OpStore, {out_var(0, tv4(), 0, -1), m_.c_vec4(0.0f, 0.0f, 0.0f, 0.0f)});
    }
    if (if_.kind == Stage::Vertex) {
        // inputs the pixel shader reads that no export fills: their defaults
        for (int k = 0; k < 32; k++) {
            if (if_.default_input[k] < 0) continue;
            const int dv = if_.default_input[k];
            const uint32_t xyz = kf(dv >= 2 ? 1.0f : 0.0f), w = kf(dv & 1 ? 1.0f : 0.0f);
            const uint32_t var = out_var(200 + (uint32_t)k, tv4(), (uint32_t)k, -1);
            m_.op_void(spv::OpStore, {var, m_.op(spv::OpCompositeConstruct, tv4(), {xyz, xyz, xyz, w})});
        }
    }
    if (if_.kind == Stage::Pixel && if_.alpha_func != 7) {
        // the alpha test: target 0's alpha (0 where nothing is exported there) against the reference
        auto it = out_[3].find(0);
        const uint32_t a = it != out_[3].end() ? it->second : kf(0), r = kf(if_.alpha_ref);
        uint32_t pass;
        switch (if_.alpha_func) {
            case 0: pass = m_.c_bool(false); break;
            case 1: pass = cmp(spv::OpFOrdLessThan, a, r); break;
            case 2: pass = cmp(spv::OpFOrdEqual, a, r); break;
            case 3: pass = cmp(spv::OpFOrdLessThanEqual, a, r); break;
            case 4: pass = cmp(spv::OpFOrdGreaterThan, a, r); break;
            case 5: pass = cmp(spv::OpFOrdNotEqual, a, r); break;
            default: pass = cmp(spv::OpFOrdGreaterThanEqual, a, r); break;
        }
        const uint32_t fail = m_.op(spv::OpLogicalNot, tb(), {pass});
        killed_ = killed_ ? lor(killed_, fail) : fail;
    }
    if (killed_) {
        const uint32_t kill = m_.id(), merge = m_.id();
        m_.op_void(spv::OpSelectionMerge, {merge, 0});
        m_.op_void(spv::OpBranchConditional, {killed_ == kTrue ? m_.c_bool(true) : killed_, kill, merge});
        m_.label_at(kill);
        m_.op_void(spv::OpKill, {});
        m_.label_at(merge);
    }
}

void Translator::store_output(uint32_t key) {
    {
        stored_[key] = true;
        uint32_t comp[4];
        for (int c = 0; c < 4; c++) {
            auto it = out_[c].find(key);
            comp[c] = it != out_[c].end() ? it->second : kf(c == 3 && key == 60 ? 1.0f : 0.0f);
        }
        if (if_.kind == Stage::Vertex && key == 60 && if_.clip_z_half)
            comp[2] = mul(fop(spv::OpFAdd, comp[2], comp[3]), 0.5f);
        if (if_.kind == Stage::Vertex && key == 60 && if_.flip_y) comp[1] = mul(comp[1], -1.0f);
        if (key == 61) {
            if (!depth_mode_) m_.execution_mode(12);  // DepthReplacing
            depth_mode_ = true;
            const uint32_t var = out_var(key, tf(), 0, 22);  // FragDepth
            m_.op_void(spv::OpStore, {var, comp[0]});
            return;
        }
        uint32_t location = key;
        if (if_.kind == Stage::Vertex && key < 32) {
            location = if_.param_location[key];
            if (location == 0xFF) return;
        }
        const uint32_t var = out_var(key, tv4(), location, key == 60 ? (int)spv::Position : -1);
        const uint32_t v = m_.op(spv::OpCompositeConstruct, tv4(), {comp[0], comp[1], comp[2], comp[3]});
        m_.op_void(spv::OpStore, {var, v});
    }
}

void Translator::run() {
    m_.label();
    inputs();
    for (const Cf& cf : p_.cf) {
        cur_cf_++;
        cur_group_ = -1;
        if (cf.alu) {
            alu_clause(cf);
            continue;
        }
        if (cf.cond != 0 && cf.inst != CF_TEX && cf.inst != CF_VTX && cf.inst != CF_VTX_TC &&
            cf.inst != CF_EXPORT && cf.inst != CF_EXPORT_DONE && cf.inst != CF_NOP && cf.inst != CF_CALL_FS &&
            (cf.inst < CF_MEM_STREAM0 || cf.inst > CF_MEM_STREAM3))
            fail(std::string(cf_name(cf)) + " on a boolean constant");
        switch (cf.inst) {
            case CF_NOP: case CF_WAIT_ACK: case CF_TC_ACK: case CF_VC_ACK: case CF_JUMP: break;
            case CF_TEX: case CF_VTX: case CF_VTX_TC: fetch_clause(cf); break;
            case CF_PUSH: push(); break;
            case CF_PUSH_ELSE: push(); do_else(); break;
            case CF_ELSE: do_else(); break;  // its POP_COUNT applies when it jumps, as a JUMP's does
            case CF_POP: case CF_POP_JUMP: pop(cf.pop_count); break;
            case CF_POP_PUSH: pop(cf.pop_count); push(); break;
            case CF_POP_PUSH_ELSE: pop(cf.pop_count); push(); do_else(); break;
            case CF_CALL_FS: call_fs(); break;
            case CF_EXPORT: case CF_EXPORT_DONE: export_(cf); break;
            case CF_MEM_STREAM0: case CF_MEM_STREAM1: case CF_MEM_STREAM2: case CF_MEM_STREAM3: export_(cf); break;
            case CF_LOOP_START: case CF_LOOP_END: case CF_LOOP_START_DX10: case CF_LOOP_START_NO_AL:
            case CF_LOOP_CONTINUE: case CF_LOOP_BREAK:
                fail("a loop");
            default: fail(std::string("CF ") + cf_name(cf));
        }
    }
    outputs();
    r_.spirv = m_.finish();
}

}  // namespace

bool interface_from_gx2_header(Interface& iface, const uint8_t* h, size_t bytes) {
    auto reg = [&](size_t off) { return off + 4 <= bytes ? rd_be32(h + off) : 0u; };
    if (iface.kind == Stage::Vertex) {
        if (bytes < 0xDC) return false;
        iface.uniform_blocks = reg(0xD8) == 1;
        const uint32_t n = reg(0x40);
        iface.attribs.clear();
        uint8_t loc = 0;
        for (uint32_t i = 0; i < n && i < 32; i++) {
            const uint32_t sem = reg(0x44 + 4 * i) & 0xFF;
            if (sem == 0xFF) continue;
            iface.attribs.push_back({(uint8_t)(i + 1), loc++, Interface::Attrib::Unknown});
        }
        return true;
    }
    if (iface.kind == Stage::Pixel) {
        if (bytes < 0xB0) return false;
        iface.uniform_blocks = reg(0xAC) == 1;
        const uint32_t c0 = reg(2 * 4), c1 = reg(3 * 4);
        iface.num_inputs = (uint8_t)(c0 & 0x3F);
        if (c0 >> 8 & 1) iface.position_gpr = (int8_t)(c0 >> 10 & 0x1F);
        if (c1 >> 8 & 1) {
            iface.face_gpr = (int8_t)(c1 >> 12 & 0x1F);
            iface.face_chan = (uint8_t)(c1 >> 9 & 3);
            iface.face_all_bits = c1 >> 11 & 1;
        }
        for (int i = 0; i < 32; i++) {
            const uint32_t cntl = reg((5 + i) * 4);
            iface.input_flat[i] = cntl >> 10 & 1;
        }
        return true;
    }
    return false;
}

// ---- interfaces from the register file ----
// (register addresses: Cemu's RegDefines.h / LatteReg.h)
namespace {
constexpr uint32_t kSqVtxSemantic0 = 0xA0E0, kSpiVsOutId0 = 0xA185, kSpiVsOutConfig = 0xA1B1,
                   kSpiPsInputCntl0 = 0xA191, kSpiPsInControl0 = 0xA1B3, kSpiPsInControl1 = 0xA1B4;
}

PsInputs ps_inputs_from_regs(const uint32_t* regs) {
    PsInputs in;
    in.n = (uint8_t)(regs[kSpiPsInControl0] & 0x3F);
    if (in.n > 32) in.n = 32;
    for (int i = 0; i < in.n; i++) {
        const uint32_t cntl = regs[kSpiPsInputCntl0 + i];
        in.semantic[i] = (uint8_t)(cntl & 0xFF);
        in.default_val[i] = (uint8_t)(cntl >> 8 & 3);
    }
    return in;
}

void ps_interface_from_regs(Interface& iface, const uint32_t* regs) {
    iface.kind = Stage::Pixel;
    const uint32_t c0 = regs[kSpiPsInControl0], c1 = regs[kSpiPsInControl1];
    iface.num_inputs = (uint8_t)(c0 & 0x3F);
    if (iface.num_inputs > 32) iface.num_inputs = 32;
    iface.position_gpr = c0 >> 8 & 1 ? (int8_t)(c0 >> 10 & 0x1F) : (int8_t)-1;
    iface.face_gpr = -1;
    if (c1 >> 8 & 1) {
        iface.face_gpr = (int8_t)(c1 >> 12 & 0x1F);
        iface.face_chan = (uint8_t)(c1 >> 9 & 3);
        iface.face_all_bits = c1 >> 11 & 1;
    }
    for (int i = 0; i < 32; i++) {
        iface.input_location[i] = (uint8_t)i;
        iface.input_flat[i] = i < iface.num_inputs && (regs[kSpiPsInputCntl0 + i] >> 10 & 1);
    }
}

void vs_interface_from_regs(Interface& iface, const uint32_t* regs, const PsInputs& ps) {
    iface.kind = Stage::Vertex;
    iface.attribs.clear();
    for (uint32_t i = 0; i < 32; i++) {
        const uint32_t sem = regs[kSqVtxSemantic0 + i] & 0xFF;
        if (sem == 0xFF) continue;
        // an integer format reaches the shader as its value (a scaled format), which both views take
        iface.attribs.push_back({(uint8_t)(i + 1), (uint8_t)i, Interface::Attrib::Unknown});
    }
    const uint32_t nparams = (regs[kSpiVsOutConfig] >> 1 & 0x1F) + 1;
    bool filled[32] = {};
    for (uint32_t p = 0; p < 32; p++) {
        iface.param_location[p] = 0xFF;
        if (p >= nparams) continue;
        const uint8_t sem = (uint8_t)(regs[kSpiVsOutId0 + p / 4] >> (8 * (p % 4)) & 0xFF);
        for (int k = 0; k < ps.n; k++) {
            if (ps.semantic[k] == sem && !filled[k]) {
                iface.param_location[p] = (uint8_t)k;
                filled[k] = true;
                break;
            }
        }
    }
    for (int k = 0; k < 32; k++) iface.default_input[k] = k < ps.n && !filled[k] ? (int8_t)ps.default_val[k] : (int8_t)-1;
}

void tex_dims_from_regs(Interface& iface, const uint32_t* regs, uint32_t resource_base) {
    for (int s = 0; s < 32; s++) {
        switch (regs[resource_base + 7 * s] & 7) {  // SQ_TEX_RESOURCE_WORD0 DIM
            case 0: iface.tex_dim[s] = TexDim::Tex1D; break;
            case 2: iface.tex_dim[s] = TexDim::Tex3D; break;
            case 3: iface.tex_dim[s] = TexDim::TexCube; break;
            case 5: case 7: iface.tex_dim[s] = TexDim::Tex2DArray; break;
            default: iface.tex_dim[s] = TexDim::Tex2D; break;  // 2D, 2D MSAA, 1D array (rare) and the rest
        }
    }
}

bool translate(const r700::Program& program, const Interface& iface, Result& out) {
    out = Result();
    Usage usage;
    cur_cf_ = cur_group_ = -1;
    try {
        {
            Result scratch;
            Translator t(program, iface, scratch, usage, true);
            t.run();
        }
        cur_cf_ = cur_group_ = -1;
        Translator t(program, iface, out, usage, false);
        t.run();
    } catch (const Fail& f) {
        out.error = f.why;
        out.where = "cf " + std::to_string(cur_cf_) + " group " + std::to_string(cur_group_);
        out.spirv.clear();
        return false;
    }
    return true;
}
}  // namespace latte::shader
