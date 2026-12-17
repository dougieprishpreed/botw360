// The draw census: see census.h.
#include "census.h"

#include <stdio.h>
#include <string.h>

#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "../../log.h"
#include "../../mem.h"
#include "../../switches.h"
#include "../shader/r700.h"
#include "../shader/translate.h"

namespace latte::render {
namespace {
using namespace latte::shader;

// register addresses (Cemu's RegDefines.h / LatteReg.h)
constexpr uint32_t kPgmStartPs = 0xA210, kPgmStartVs = 0xA216, kPgmStartFs = 0xA225, kPgmStartEs = 0xA220;
constexpr uint32_t kVgtPrimitiveType = 0x2256, kVgtDmaIndexType = 0xA29F, kVgtGsMode = 0xA290;
constexpr uint32_t kCbColor0Info = 0xA028, kCbColor0Size = 0xA018, kCbTargetMask = 0xA08E;
constexpr uint32_t kDbDepthInfo = 0xA004;
constexpr uint32_t kTexResourcePs = 0xE000, kTexResourceVs = 0xE000 + 7 * 160;

struct Translated {
    bool ok = false;
    std::string error;
    uint32_t dropped = 0;
};

struct State {
    std::mutex mu;
    uint64_t draws = 0;
    uint64_t draws_ok = 0;  // both shaders translated
    std::map<std::string, uint64_t> events;
    std::unordered_map<uint64_t, Translated> vs, ps;
    std::unordered_map<uint64_t, std::vector<uint8_t>> fs;  // attribute formats
    std::map<std::string, uint64_t> vs_errors, ps_errors;   // by reason, counted per distinct shader
    std::map<std::string, std::string> examples;
    std::map<uint32_t, uint64_t> rt_formats, tex_formats, depth_formats, prims, index_types, attrib_formats;
    uint64_t gs_draws = 0;
};
State& st() {
    static State s;
    return s;
}

uint64_t fnv(const void* p, size_t n, uint64_t h = 1469598103934665603ull) {
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}
uint64_t fnv32(uint32_t v, uint64_t h) { return fnv(&v, 4, h); }

// a stage's program: SQ_PGM_START_* holds the address >> 8, the next register the size >> 3
bool program(const uint32_t* regs, uint32_t start, const uint8_t*& code, uint32_t& bytes) {
    const uint32_t addr = regs[start] << 8;
    bytes = regs[start + 1] << 3;
    if (!addr || !bytes || bytes > (1u << 20)) return false;
    code = mem::host(addr);
    return true;
}

void tally_error(std::map<std::string, uint64_t>& m, const std::string& why, const char* kind, uint64_t key) {
    std::string k;
    for (char c : why) {
        if (c >= '0' && c <= '9') {
            if (k.empty() || k.back() != '#') k += '#';
        } else {
            k += c;
        }
    }
    m[k]++;
    auto& ex = st().examples[std::string(kind) + k];
    if (ex.empty()) {
        char b[24];
        snprintf(b, sizeof b, "%016llx", (unsigned long long)key);
        ex = b;
    }
}

const Translated& translate_stage(std::unordered_map<uint64_t, Translated>& cache, uint64_t key, const uint8_t* code,
                                  uint32_t bytes, const Interface& iface, const char* kind,
                                  std::map<std::string, uint64_t>& errors) {
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    Translated t;
    r700::Program prog;
    if (!r700::decode(code, bytes, prog)) {
        t.error = "decode: " + prog.error;
    } else {
        Result r;
        if (translate(prog, iface, r)) {
            t.ok = true;
            t.dropped = r.dropped_mrt + r.dropped_stream;
        } else {
            t.error = r.error;
        }
    }
    if (!t.ok) tally_error(errors, t.error, kind, key);
    return cache.emplace(key, std::move(t)).first->second;
}

void tally_fetch(const uint32_t* regs) {
    const uint8_t* code;
    uint32_t bytes;
    if (!program(regs, kPgmStartFs, code, bytes)) return;
    const uint64_t key = fnv(code, bytes);
    State& s = st();
    auto it = s.fs.find(key);
    if (it == s.fs.end()) {
        std::vector<uint8_t> formats;
        r700::Program prog;
        if (r700::decode(code, bytes, prog)) {
            for (const r700::Cf& cf : prog.cf)
                for (const r700::Fetch& f : cf.fetches)
                    if (f.vtx) formats.push_back(f.data_format);
        }
        it = s.fs.emplace(key, std::move(formats)).first;
    }
    for (uint8_t f : it->second) s.attrib_formats[f]++;
}
}  // namespace

bool census_on() {
    static const bool on = switches::on("BOTW360_DRAW_CENSUS");
    return on;
}

void census_event(const char* what) {
    if (!census_on()) return;
    std::lock_guard<std::mutex> l(st().mu);
    st().events[what]++;
}

void census_draw(const uint32_t* regs, uint32_t packet) {
    if (!census_on()) return;
    State& s = st();
    std::lock_guard<std::mutex> l(s.mu);
    s.draws++;
    s.prims[regs[kVgtPrimitiveType] & 0x3F]++;
    if (packet != 0x2D) s.index_types[regs[kVgtDmaIndexType] & 3]++;  // not DRAW_INDEX_AUTO
    if ((regs[kVgtGsMode] & 3) != 0) {
        s.gs_draws++;
        return;  // the vertex shader runs as ES with a geometry shader: not handled yet
    }
    tally_fetch(regs);
    // pixel shader first: the vertex shader's exports follow its inputs
    const PsInputs ps_in = ps_inputs_from_regs(regs);
    bool ok = true;
    const uint8_t* code;
    uint32_t bytes;
    uint32_t ps_textures = 0;
    if (program(regs, kPgmStartPs, code, bytes)) {
        Interface iface;
        ps_interface_from_regs(iface, regs);
        tex_dims_from_regs(iface, regs, kTexResourcePs);
        uint64_t key = fnv(code, bytes);
        key = fnv(&iface.num_inputs, 1, key);
        key = fnv(iface.input_flat, sizeof iface.input_flat, key);
        key = fnv(&iface.position_gpr, 1, key);
        key = fnv(&iface.face_gpr, 1, key);
        key = fnv(iface.tex_dim, sizeof iface.tex_dim, key);
        ok &= translate_stage(s.ps, key, code, bytes, iface, "ps", s.ps_errors).ok;
        ps_textures = 0xFFFF;
    }
    if (program(regs, kPgmStartVs, code, bytes)) {
        Interface iface;
        vs_interface_from_regs(iface, regs, ps_in);
        tex_dims_from_regs(iface, regs, kTexResourceVs);
        uint64_t key = fnv(code, bytes);
        for (const auto& a : iface.attribs) key = fnv(&a, sizeof a, key);
        key = fnv(iface.param_location, sizeof iface.param_location, key);
        key = fnv(iface.default_input, sizeof iface.default_input, key);
        key = fnv(iface.tex_dim, sizeof iface.tex_dim, key);
        ok &= translate_stage(s.vs, key, code, bytes, iface, "vs", s.vs_errors).ok;
    } else {
        ok = false;
    }
    if (ok) s.draws_ok++;
    const uint32_t mask = regs[kCbTargetMask];
    for (int t = 0; t < 8; t++) {
        if (!(mask >> (4 * t) & 0xF)) continue;
        const uint32_t info = regs[kCbColor0Info + t];
        if (!regs[kCbColor0Size + t]) continue;
        s.rt_formats[(info >> 2 & 0x3F) | (info >> 12 & 7) << 8]++;  // FORMAT | NUMBER_TYPE << 8
    }
    s.depth_formats[regs[kDbDepthInfo] & 7]++;
    for (int t = 0; t < 16 && ps_textures; t++) {
        const uint32_t w1 = regs[kTexResourcePs + 7 * t + 1];
        const uint32_t w0 = regs[kTexResourcePs + 7 * t];
        if (!w0 && !w1) continue;
        s.tex_formats[(w1 >> 26) | (w0 >> 3 & 0xF) << 8]++;  // DATA_FORMAT | TILE_MODE << 8
    }
}

void census_report() {
    if (!census_on()) return;
    State& s = st();
    std::lock_guard<std::mutex> l(s.mu);
    auto count_ok = [](const std::unordered_map<uint64_t, Translated>& m) {
        size_t n = 0;
        for (auto& e : m) n += e.second.ok;
        return n;
    };
    LOG("[draws] %llu draws, %llu with both shaders translated; %llu with a geometry shader (left out)",
        (unsigned long long)s.draws, (unsigned long long)s.draws_ok, (unsigned long long)s.gs_draws);
    LOG("[draws] vertex shaders %zu (%zu translated), pixel shaders %zu (%zu translated), fetch shaders %zu",
        s.vs.size(), count_ok(s.vs), s.ps.size(), count_ok(s.ps), s.fs.size());
    for (auto* m : {&s.vs_errors, &s.ps_errors}) {
        const char* kind = m == &s.vs_errors ? "vs" : "ps";
        for (auto& e : *m)
            LOG("[draws] %s refused x%llu: %s (%s)", kind, (unsigned long long)e.second, e.first.c_str(),
                s.examples[kind + e.first].c_str());
    }
    auto line = [](const char* what, const std::map<uint32_t, uint64_t>& m) {
        std::string t;
        char b[40];
        for (auto& e : m) {
            snprintf(b, sizeof b, " %x:%llu", e.first, (unsigned long long)e.second);
            t += b;
            if (t.size() > 400) break;
        }
        LOG("[draws] %s%s", what, t.c_str());
    };
    line("primitive types", s.prims);
    line("index types", s.index_types);
    line("colour targets (format|number<<8)", s.rt_formats);
    line("depth formats", s.depth_formats);
    line("textures (format|tile<<8)", s.tex_formats);
    line("attribute formats", s.attrib_formats);
    std::string ev;
    for (auto& e : s.events) ev += " " + e.first + ":" + std::to_string(e.second);
    LOG("[draws] other packets%s", ev.c_str());
}
}  // namespace latte::render
