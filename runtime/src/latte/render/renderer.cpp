// The renderer: see renderer.h.
//
// Register meanings and packet layouts follow Cemu (MPL-2.0, via BotW-Native): LatteCommandProcessor.cpp,
// LatteRenderTarget.cpp, LatteBufferData.cpp, FetchShader.cpp and VulkanPipelineCompiler.cpp.
//
// Byte order: vertex data is what the CPU wrote, read through each fetch's endian swap; uniform blocks and textures
// are the GPU's little-endian words (GX2 titles swap them on the CPU); index buffers say which in VGT_DMA_INDEX_TYPE.
// Everything the renderer makes is in the host's own order.
//
// Version 1 converts every vertex attribute to four floats on the CPU, which is simple and right for every format and
// destination swizzle, and costs memory; the console will want straight copies where the formats allow.
#include "renderer.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "../../log.h"
#include "../../mem.h"
#include "../../os.h"
#include "../../platform.h"
#include "../../switches.h"
#include "../latte.h"
#include "../shader/r700.h"
#include "../shader/translate.h"
#include "present_spv.h"
#include "textures.h"
#include "vk_ctx.h"
#ifdef __XSDK__
#include <vulkan4xenon.h>
#include <xsdk/xsc.h>
#endif

namespace latte::render {
namespace {
using namespace latte::shader;

// ---- registers (RegDefines.h / LatteReg.h) ----
constexpr uint32_t kPgmStartPs = 0xA210, kPgmStartVs = 0xA216, kPgmStartFs = 0xA225;
constexpr uint32_t kPrimType = 0x2256, kIndexType = 0xA29F, kNumInstances = 0xA2A2, kResetEn = 0xA2A5,
                   kResetIndx = 0xA103, kIndxOffset = 0xA102, kStepRate0 = 0xA2A8, kGsMode = 0xA290;
constexpr uint32_t kCbColor0Base = 0xA010, kCbColor0Size = 0xA018, kCbColor0View = 0xA020, kCbColor0Info = 0xA028;
constexpr uint32_t kCbTargetMask = 0xA08E, kCbColorControl = 0xA202, kCbBlend0 = 0xA1E0, kCbBlendRed = 0xA105;
constexpr uint32_t kDbDepthSize = 0xA000, kDbDepthView = 0xA001, kDbDepthInfo = 0xA004, kDbHtileBase = 0xA005;
constexpr uint32_t kDbDepthControl = 0xA200, kDbStencilRefMask = 0xA10C, kDbStencilRefMaskBf = 0xA10D;
constexpr uint32_t kVportXScale = 0xA10F, kScissorTl = 0xA090, kScissorBr = 0xA091;
constexpr uint32_t kSxAlphaTestControl = 0xA104, kSxAlphaRef = 0xA10E;
constexpr uint32_t kClipCntl = 0xA204, kModeCntl = 0xA205, kSqConfig = 0x2300;
constexpr uint32_t kSqVtxSemantic0 = 0xA0E0, kVtxBuffers = 0xE000 + 0x8C0, kVsBlocks = 0xE000 + 0x7E0,
                   kPsBlocks = 0xE000 + 0x250, kTexPs = 0xE000, kTexVs = 0xE000 + 7 * 160, kSamplerPs = 0xF000,
                   kSamplerVs = 0xF000 + 3 * 18, kAluConst = 0xC000;
constexpr uint32_t IT_DRAW_INDEX_AUTO = 0x2D, IT_DRAW_INDEX_IMMD = 0x2E;

float fbits(uint32_t v) {
    float f;
    memcpy(&f, &v, 4);
    return f;
}
uint64_t fnv(const void* p, size_t n, uint64_t h = 1469598103934665603ull) {
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}
template <class T>
uint64_t fnv_v(const T& v, uint64_t h) {
    return fnv(&v, sizeof v, h);
}
uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }

float half_to_float(uint16_t h) {
    const uint32_t s = (uint32_t)(h >> 15) << 31, e = h >> 10 & 0x1F, m = h & 0x3FF;
    uint32_t v;
    if (e == 0) {
        if (!m) {
            v = s;
        } else {
            float f = (float)m / 1024.0f / 16384.0f;
            return s ? -f : f;
        }
    } else if (e == 31) {
        v = s | 0x7F800000 | m << 13;
    } else {
        v = s | (e + 112) << 23 | m << 13;
    }
    return fbits(v);
}
float small_float(uint32_t bits, int mbits) {  // 11- and 10-bit unsigned floats: 5-bit exponent
    const uint32_t e = bits >> mbits & 0x1F, m = bits & ((1u << mbits) - 1);
    if (!e) return (float)m / (float)(1u << mbits) / 16384.0f;
    if (e == 31) return 65504.0f;
    return ldexpf(1.0f + (float)m / (float)(1u << mbits), (int)e - 15);
}

// ---- configuration and state ----
struct Config {
    bool on = false, console = false;
    uint32_t every = 300, dump_every = 1;
    std::string dump_dir;
} g_cfg;

bool g_ready = false, g_failed = false, g_recording = false;
// BOTW360_SPIRV_DUMP (test host): between the frames drawn, every draw still has its shaders made, and each SPIR-V
// module is saved in <user>/spirv under vulkan4xenon's name for it, for tools/shaders/v4x_precompile
bool g_spirv_dump = false, g_shaders_only = false;
// BOTW360_RENDER_TRACE (test host): the scanouts' arguments, and each colour target a dumped frame drew, as a PNG
bool g_trace = false;
bool g_dump_frame = false;  // the frame being drawn is saved as a PNG (test host) and traced
inline bool tracing() { return g_trace && g_recording && g_dump_frame; }
uint64_t g_frame_seq0 = 0;  // g_draw_seq when the frame began
std::atomic<bool> g_report_wanted{false};  // renderer_report, from another thread: the GPU thread logs at its next swap
uint64_t g_swaps = 0, g_drawn_frames = 0, g_draw_seq = 0, g_frame_id = 1;
Image g_tv;  // 1280x720 R8G8B8A8: what the TV shows
VkDeviceSize g_ubo_align = 256;

struct Stats {
    uint64_t draws = 0, drawn = 0, passes = 0, pipelines = 0, clears = 0, copies = 0, flushes = 0, scanouts = 0;
    uint64_t vertex_bytes = 0, direct_attrs = 0, converted_attrs = 0;
    uint64_t waiting = 0;  // draws left out while their shaders are prepared
} st;
std::map<std::string, uint64_t> g_skips;
std::map<std::string, uint64_t> g_cpu_why;  // why vertex attributes were converted on the CPU (the test host)
std::string g_last_skip;  // the trace's: why the draw it follows was left out
void skip(const std::string& why) {
    if (g_skips[why]++ == 0) LOG("[render] draws skipped: %s", why.c_str());
    g_last_skip = why;
}
// BOTW360_RENDER_TRACE: what each draw into the TV's address (or, at 2, every draw) read and did, one frame in the dumps
uint32_t g_tv_addr = 0;
std::string g_trace_tex, g_trace_rt;

// ---- shaders ----
// One module a distinct SPIR-V (keys differing only in what a program doesn't read share it). On the console
// vulkan4xenon reads it from <user>/shaders (tools/shaders/v4x_precompile writes that on the PC) or compiles it with
// xost, milliseconds to seconds on the Xenon: a thread of its own prepares it there (v4x_prepare_shader,
// tools/xsdk/v4x-patches/0001) and draws that use it are left out until it's ready, as Cemu's async compiling does.
// BOTW360_ASYNC_SHADERS=<ms> takes the same path on the test host, each prepare taking that long.
enum : uint8_t { kPrepNone, kPrepQueued, kPrepDone, kPrepRefused };
struct Module {
    std::vector<uint32_t> spirv;
    uint64_t hash = 0;  // vulkan4xenon's
    VkShaderModule module = VK_NULL_HANDLE;
    bool failed = false;
    std::atomic<uint8_t> prep{kPrepNone}, prep_instanced{kPrepNone};
};
std::unordered_map<uint64_t, std::unique_ptr<Module>> g_modules;  // by vulkan4xenon's hash of the SPIR-V

struct Shader {
    bool ok = false;  // translated, its descriptor set layout made
    std::string why;  // when not: what the translation refused
    Result r;         // its SPIR-V moved to m
    Module* m = nullptr;
    VkShaderModule module = VK_NULL_HANDLE;  // m->module, once made
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
};
std::unordered_map<uint64_t, Shader> g_shaders;

bool g_async = false;
uint32_t g_async_delay_ms = 0;
struct Job {
    Module* m;
    bool instanced;
};
std::mutex g_job_lock;
std::condition_variable g_job_cv;
std::deque<Job> g_jobs;
std::atomic<uint32_t> g_prepared{0}, g_refused{0};
// what tools/shaders/v4x_precompile found xost refuses (refused.txt in the cache's folder): never compiled here, as
// some take minutes on the PC to fail
std::set<std::string> g_known_refused;

void load_known_refused(const std::string& folder) {
    FILE* f = fopen((folder + "/refused.txt").c_str(), "rb");
    if (!f) return;
    char line[64];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (line[0]) g_known_refused.insert(line);
    }
    fclose(f);
    LOG("[render] %zu shaders xost refuses, from %s", g_known_refused.size(), folder.c_str());
}

bool known_refused(const Module& m, bool instanced) {
    if (g_known_refused.empty()) return false;
    char k[64];
    snprintf(k, sizeof k, "%08X%08X-%u%s", (unsigned)(m.hash >> 32), (unsigned)m.hash, (unsigned)(m.spirv.size() * 4),
             instanced ? "-i" : "");
    return g_known_refused.count(k) != 0;
}

bool prepare(const Module& m, bool instanced) {
#ifdef __XSDK__
    return v4x_prepare_shader(g_vk.dev, m.spirv.data(), (uint32_t)(m.spirv.size() * 4), instanced);
#else
    (void)m;
    (void)instanced;
    if (g_async_delay_ms) usleep(g_async_delay_ms * 1000);
    return true;
#endif
}

void* shader_worker(void*) {
    for (;;) {
        Job j;
        {
            std::unique_lock<std::mutex> l(g_job_lock);
            g_job_cv.wait(l, [] { return !g_jobs.empty(); });
            j = g_jobs.front();
            g_jobs.pop_front();
        }
        const bool ok = prepare(*j.m, j.instanced);
        (ok ? g_prepared : g_refused)++;
        (j.instanced ? j.m->prep_instanced : j.m->prep).store(ok ? kPrepDone : kPrepRefused, std::memory_order_release);
    }
    return nullptr;
}

void start_shader_worker() {
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 1 << 20);  // xost's passes recurse
    pthread_t th;
    if (pthread_create(&th, &a, shader_worker, nullptr) == 0) {
        pthread_detach(th);
    } else {
        g_async = false;
        LOG("[render] no shader thread: shaders compile as draws want them");
    }
    pthread_attr_destroy(&a);
}

// Whether the module, and with instanced the variant an instanced pipeline takes, can be used without a read or compile;
// queued for the worker when not. Refused ones are marked failed.
bool prepared(Module& m, bool instanced) {
    if (!g_async) return true;
    std::atomic<uint8_t>& p = instanced ? m.prep_instanced : m.prep;
    uint8_t v = p.load(std::memory_order_acquire);
    if (v == kPrepNone && known_refused(m, instanced)) {
        p.store(kPrepRefused, std::memory_order_relaxed);
        m.failed = true;
        return false;
    }
    if (v == kPrepNone) {
#ifdef __XSDK__
        if (v4x_shader_prepared(g_vk.dev, m.spirv.data(), (uint32_t)(m.spirv.size() * 4), instanced)) {
            p.store(kPrepDone, std::memory_order_relaxed);
            return true;
        }
#endif
        p.store(kPrepQueued, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> l(g_job_lock);
            g_jobs.push_back({&m, instanced});
        }
        g_job_cv.notify_one();
        return false;
    }
    if (v == kPrepRefused) m.failed = true;
    return v == kPrepDone;
}

// vulkan4xenon's name for SPIR-V (src/shader.c, spirv_hash): FNV-1a over each word's bytes, low first
uint64_t v4x_spirv_hash(const uint32_t* code, size_t bytes) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < bytes / 4; i++)
        for (uint32_t shift = 0; shift < 32; shift += 8) {
            h ^= code[i] >> shift & 0xFF;
            h *= 0x100000001B3ull;
        }
    return h;
}

// saved as <hash>-<bytes>.spv, and a vertex shader that a pipeline with a binding at the instance's rate takes as
// <hash>-<bytes>-i.spv as well (vulkan4xenon compiles an instanced variant of it)
void dump_spirv(const uint32_t* code, size_t bytes, bool instanced) {
    static std::set<std::pair<uint64_t, bool>> done;
    const uint64_t h = v4x_spirv_hash(code, bytes);
    if (!done.insert({h, instanced}).second) return;
    const std::string dir = g_user_root + "/spirv";
    mkdir(dir.c_str(), 0755);
    char name[64];
    snprintf(name, sizeof name, "/%08X%08X-%u%s.spv", (unsigned)(h >> 32), (unsigned)h, (unsigned)bytes,
             instanced ? "-i" : "");
    if (FILE* f = fopen((dir + name).c_str(), "wb")) {
        fwrite(code, 1, bytes, f);
        fclose(f);
    }
}

Shader& shader_get(uint64_t key, uint32_t start_reg, const uint32_t* regs, const Interface& iface) {
    auto found = g_shaders.find(key);
    if (found != g_shaders.end()) return found->second;
    Shader& s = g_shaders[key];
    const uint32_t addr = regs[start_reg] << 8, bytes = regs[start_reg + 1] << 3;
    r700::Program prog;
    if (addr && bytes && bytes < (1u << 20) && r700::decode(mem::host(addr), bytes, prog) && translate(prog, iface, s.r)) {
        const uint64_t h = v4x_spirv_hash(s.r.spirv.data(), s.r.spirv.size() * 4) ^ (uint64_t)s.r.spirv.size() << 40;
        std::unique_ptr<Module>& m = g_modules[h];
        if (!m) {
            m.reset(new Module);
            m->spirv = std::move(s.r.spirv);
            m->hash = v4x_spirv_hash(m->spirv.data(), m->spirv.size() * 4);
            if (g_spirv_dump) dump_spirv(m->spirv.data(), m->spirv.size() * 4, false);
        }
        s.r.spirv.clear();
        s.r.spirv.shrink_to_fit();
        s.m = m.get();
        std::vector<VkDescriptorSetLayoutBinding> b(s.r.bindings.size());
        const VkShaderStageFlags stage =
            iface.kind == Stage::Pixel ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
        for (size_t i = 0; i < b.size(); i++) {
            b[i] = {};
            b[i].binding = (uint32_t)i;
            b[i].descriptorCount = 1;
            b[i].stageFlags = stage;
            b[i].descriptorType = s.r.bindings[i].kind == BindingUse::Texture ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                                             : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        }
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = (uint32_t)b.size();
        li.pBindings = b.data();
        s.ok = vk_ok("vkCreateDescriptorSetLayout", vkCreateDescriptorSetLayout(g_vk.dev, &li, nullptr, &s.dsl));
    } else {
        std::string why = prog.error.empty() ? s.r.error : "decode: " + prog.error;
        std::string k;
        for (char c : why) {
            if (c >= '0' && c <= '9') {
                if (k.empty() || k.back() != '#') k += '#';
            } else {
                k += c;
            }
        }
        s.why = std::string(iface.kind == Stage::Pixel ? "pixel" : "vertex") + " shader: " + k;
    }
    return s;
}

// Whether a draw can use the shader now: its module made, once prepared. A draw waiting on one is counted.
bool shader_usable(Shader& s) {
    if (!s.ok || !s.m || s.m->failed) {
        skip(!s.why.empty() ? s.why : s.m && s.m->failed ? "shader refused by xost" : "shader not made");
        return false;
    }
    if (s.module) return true;
    Module& m = *s.m;
    if (!m.module) {
        if (!prepared(m, false)) {
            if (m.failed)
                skip("shader refused by xost");
            else
                st.waiting++;
            return false;
        }
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        ci.codeSize = m.spirv.size() * 4;
        ci.pCode = m.spirv.data();
        if (!vk_ok("vkCreateShaderModule", vkCreateShaderModule(g_vk.dev, &ci, nullptr, &m.module))) {
            m.failed = true;
            return false;
        }
    }
    s.module = m.module;
    return true;
}

// ---- fetch shaders: the vertex attributes ----
struct Attr {
    uint8_t location = 0, buffer = 0, fmt = 0, nfa = 0, endian = 0, fetch_type = 0, src_sel_x = 0;
    bool sgn = false;
    uint32_t offset = 0;
    uint8_t dst_sel[4] = {0, 1, 2, 3};
};
std::unordered_map<uint64_t, std::vector<Attr>> g_fetch;

const std::vector<Attr>* fetch_layout(const uint32_t* regs) {
    const uint32_t addr = regs[kPgmStartFs] << 8, bytes = regs[kPgmStartFs + 1] << 3;
    if (!addr || !bytes || bytes > (1u << 16)) return nullptr;
    uint64_t key = fnv(mem::host(addr), bytes);
    key = fnv(&regs[kSqVtxSemantic0], 32 * 4, key);
    auto it = g_fetch.find(key);
    if (it != g_fetch.end()) return &it->second;
    std::vector<Attr> attrs;
    r700::Program prog;
    if (r700::decode(mem::host(addr), bytes, prog)) {
        for (const r700::Cf& cf : prog.cf) {
            for (const r700::Fetch& f : cf.fetches) {
                if (!f.vtx) continue;
                int location = -1;
                if (f.op == 1) {  // VTX_SEMANTIC: the semantic table entry with this id
                    const uint32_t sem = f.dst_gpr | (f.dst_rel ? 0x80 : 0);
                    for (int i = 0; i < 32; i++)
                        if ((regs[kSqVtxSemantic0 + i] & 0xFF) == sem) {
                            location = i;
                            break;
                        }
                } else if (f.dst_gpr >= 1 && f.dst_gpr <= 32) {
                    location = f.dst_gpr - 1;
                }
                if (location < 0) continue;
                Attr a;
                a.location = (uint8_t)location;
                a.buffer = (uint8_t)(f.resource - 0xA0);
                a.fmt = f.data_format;
                a.nfa = f.num_format;
                a.sgn = f.format_signed;
                a.endian = f.endian;
                a.fetch_type = f.fetch_type;
                a.src_sel_x = f.src_sel[0];
                a.offset = f.offset_bytes;
                memcpy(a.dst_sel, f.dst_sel, 4);
                if (a.buffer < 16) attrs.push_back(a);
            }
        }
    }
    return &g_fetch.emplace(key, std::move(attrs)).first->second;
}

uint32_t element_bytes(uint8_t fmt) {
    switch (fmt) {
        case 0x01: return 1;
        case 0x05: case 0x06: case 0x07: case 0x08: case 0x0A: case 0x0B: return 2;
        case 0x2C: return 3;
        case 0x2D: case 0x2E: return 6;
        case 0x1D: case 0x1E: case 0x1F: case 0x20: return 8;
        case 0x2F: case 0x30: return 12;
        case 0x22: case 0x23: return 16;
        default: return 4;
    }
}

// one attribute of one vertex: the guest's bytes through the fetch's endian swap to four floats, destination swizzle
// applied
void fetch_attr(const Attr& a, const uint8_t* src, float out[4]) {
    uint8_t b[16] = {};
    const uint32_t n = element_bytes(a.fmt);
    memcpy(b, src, n);
    if (a.endian == 1) {
        for (uint32_t i = 0; i + 1 < n; i += 2) std::swap(b[i], b[i + 1]);
    } else if (a.endian == 2) {
        for (uint32_t i = 0; i + 3 < n; i += 4) {
            std::swap(b[i], b[i + 3]);
            std::swap(b[i + 1], b[i + 2]);
        }
    }
    float c[4] = {0, 0, 0, 1};
    auto unorm = [&](uint32_t v, int bits) {
        if (a.nfa != 0) return (float)v;
        return (float)v / (float)((1ull << bits) - 1);
    };
    auto snorm = [&](uint32_t v, int bits) {
        int32_t s = (int32_t)(v << (32 - bits)) >> (32 - bits);
        if (a.nfa != 0) return (float)s;
        float f = (float)s / (float)((1 << (bits - 1)) - 1);
        return f < -1.0f ? -1.0f : f;
    };
    auto comp = [&](uint32_t v, int bits) { return a.sgn ? snorm(v, bits) : unorm(v, bits); };
    switch (a.fmt) {
        case 0x0E: case 0x1E: case 0x30: case 0x23:  // 32-bit floats
            for (uint32_t i = 0; i < n / 4; i++) c[i] = fbits(le32(b + 4 * i));
            break;
        case 0x0D: case 0x1D: case 0x2F: case 0x22:  // 32-bit integers
            for (uint32_t i = 0; i < n / 4; i++) {
                const uint32_t v = le32(b + 4 * i);
                c[i] = a.nfa == 0 ? (a.sgn ? (float)(int32_t)v / 2147483647.0f : (float)v / 4294967295.0f)
                                  : (a.sgn ? (float)(int32_t)v : (float)v);
            }
            break;
        case 0x06: case 0x10: case 0x20: case 0x2E:  // halves
            for (uint32_t i = 0; i < n / 2; i++) c[i] = half_to_float(le16(b + 2 * i));
            break;
        case 0x05: case 0x0F: case 0x1F: case 0x2D:
            for (uint32_t i = 0; i < n / 2; i++) c[i] = comp(le16(b + 2 * i), 16);
            break;
        case 0x01: case 0x07: case 0x1A: case 0x2C:
            for (uint32_t i = 0; i < n; i++) c[i] = comp(b[i], 8);
            break;
        case 0x19: {  // 2_10_10_10: x in the low bits
            const uint32_t v = le32(b);
            for (int i = 0; i < 3; i++) c[i] = comp(v >> (10 * i) & 0x3FF, 10);
            c[3] = comp(v >> 30, 2);
            break;
        }
        case 0x1B: {  // 10_10_10_2
            const uint32_t v = le32(b);
            c[3] = comp(v & 3, 2);
            for (int i = 0; i < 3; i++) c[2 - i] = comp(v >> (2 + 10 * i) & 0x3FF, 10);
            break;
        }
        case 0x16: case 0x15: {  // 10_11_11: x 11 bits low, y 11, z 10
            const uint32_t v = le32(b);
            if (a.fmt == 0x16) {
                c[0] = small_float(v & 0x7FF, 6);
                c[1] = small_float(v >> 11 & 0x7FF, 6);
                c[2] = small_float(v >> 22, 5);
            } else {
                c[0] = comp(v & 0x7FF, 11);
                c[1] = comp(v >> 11 & 0x7FF, 11);
                c[2] = comp(v >> 22, 10);
            }
            break;
        }
        case 0x08: {
            const uint32_t v = le16(b);
            c[0] = comp(v & 0x1F, 5);
            c[1] = comp(v >> 5 & 0x3F, 6);
            c[2] = comp(v >> 11, 5);
            break;
        }
        default: break;
    }
    for (int i = 0; i < 4; i++) {
        const uint8_t s = a.dst_sel[i];
        out[i] = s < 4 ? c[s] : s == 4 ? 0.0f : s == 5 ? 1.0f : (i == 3 ? 1.0f : 0.0f);
    }
}

// ---- render passes ----
// Every byte is a member: the map compares keys with memcmp and pipeline keys hash them (padding was left unset).
struct PassKey {
    VkFormat color[4] = {};
    uint32_t n_color = 0;
    VkFormat depth = VK_FORMAT_UNDEFINED;
    uint8_t clear = 0;
    uint8_t scratch = 0;  // colour attachments that are stand-ins: neither loaded nor stored
    uint8_t pad[2] = {};
    bool operator<(const PassKey& o) const { return memcmp(this, &o, sizeof *this) < 0; }
};
static_assert(sizeof(PassKey) == 28, "PassKey has padding");

// stand-in colour targets live at fake addresses from here (write mask 0: nothing the game sees)
constexpr uint32_t kStandInBase = 0xFFF00000u;
bool stand_in(const Surface* s) { return s->addr >= kStandInBase; }
std::map<PassKey, VkRenderPass> g_passes;

VkRenderPass render_pass(const PassKey& k) {
    auto it = g_passes.find(k);
    if (it != g_passes.end()) return it->second;
    VkAttachmentDescription at[5]{};
    VkAttachmentReference cref[4]{}, dref{};
    uint32_t n = 0;
    for (uint32_t i = 0; i < k.n_color; i++, n++) {
        at[n].format = k.color[i];
        at[n].samples = VK_SAMPLE_COUNT_1_BIT;
        if (k.scratch >> i & 1) {
            // vulkan4xenon then neither fills its eDRAM tile from memory nor copies it out at the pass's end
            at[n].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            at[n].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        } else {
            at[n].loadOp = k.clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            at[n].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        }
        at[n].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        at[n].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        at[n].initialLayout = at[n].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
        cref[i] = {n, VK_IMAGE_LAYOUT_GENERAL};
    }
    if (k.depth) {
        at[n].format = k.depth;
        at[n].samples = VK_SAMPLE_COUNT_1_BIT;
        at[n].loadOp = at[n].stencilLoadOp = k.clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        at[n].storeOp = at[n].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
        at[n].initialLayout = at[n].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
        dref = {n, VK_IMAGE_LAYOUT_GENERAL};
        n++;
    }
    VkSubpassDescription sp{};
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = k.n_color;
    sp.pColorAttachments = cref;
    sp.pDepthStencilAttachment = k.depth ? &dref : nullptr;
    VkRenderPassCreateInfo ci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    ci.attachmentCount = n;
    ci.pAttachments = at;
    ci.subpassCount = 1;
    ci.pSubpasses = &sp;
    VkRenderPass rp = VK_NULL_HANDLE;
    vk_ok("vkCreateRenderPass", vkCreateRenderPass(g_vk.dev, &ci, nullptr, &rp));
    g_passes[k] = rp;
    return rp;
}

struct FbKey {
    VkRenderPass rp;
    VkImageView views[5];
    uint32_t n, w, h;
    bool operator<(const FbKey& o) const { return memcmp(this, &o, sizeof *this) < 0; }
};
std::map<FbKey, VkFramebuffer> g_fbs;

VkFramebuffer framebuffer(const FbKey& k) {
    auto it = g_fbs.find(k);
    if (it != g_fbs.end()) return it->second;
    VkFramebufferCreateInfo ci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    ci.renderPass = k.rp;
    ci.attachmentCount = k.n;
    ci.pAttachments = k.views;
    ci.width = k.w;
    ci.height = k.h;
    ci.layers = 1;
    VkFramebuffer fb = VK_NULL_HANDLE;
    vk_ok("vkCreateFramebuffer", vkCreateFramebuffer(g_vk.dev, &ci, nullptr, &fb));
    g_fbs[k] = fb;
    return fb;
}

// an image view going away (textures.cpp images_trim): the framebuffers made with it go after the frame's commands
void forget_view(VkImageView v) {
    for (auto it = g_fbs.begin(); it != g_fbs.end();) {
        if (std::find(it->first.views, it->first.views + it->first.n, v) != it->first.views + it->first.n) {
            g_vk.frame().dead_framebuffers.push_back(it->second);
            it = g_fbs.erase(it);
        } else {
            ++it;
        }
    }
}

// the open pass
struct Open {
    bool open = false;
    Surface* color[4] = {};
    uint32_t n_color = 0;
    Surface* depth = nullptr;
    PassKey key;
    VkRenderPass rp = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;
} g_pass;

void end_pass() {
    if (!g_pass.open) return;
    vkCmdEndRenderPass(g_vk.cb());
    barrier_all(g_vk.cb());
    g_pass.open = false;
}

bool in_pass(const Surface* s) {
    if (!g_pass.open || !s) return false;
    for (uint32_t i = 0; i < g_pass.n_color; i++)
        if (g_pass.color[i] == s) return true;
    return g_pass.depth == s;
}

// false when the device refused the pass or its framebuffer (logged where it was made): the draw is left out
bool begin_pass(Surface* const* color, uint32_t n_color, Surface* depth) {
    if (g_pass.open && g_pass.n_color == n_color && g_pass.depth == depth &&
        std::equal(color, color + n_color, g_pass.color))
        return true;
    end_pass();
    PassKey k;
    FbKey fk{};
    uint32_t w = UINT32_MAX, h = UINT32_MAX;
    for (uint32_t i = 0; i < n_color; i++) {
        k.color[i] = color[i]->img.format;
        if (stand_in(color[i])) k.scratch |= 1u << i;
        fk.views[fk.n++] = color[i]->img.view;
        w = std::min(w, color[i]->img.width);
        h = std::min(h, color[i]->img.height);
    }
    k.n_color = n_color;
    if (depth) {
        k.depth = depth->img.format;
        fk.views[fk.n++] = depth->img.view;
        w = std::min(w, depth->img.width);
        h = std::min(h, depth->img.height);
    }
    fk.rp = render_pass(k);
    fk.w = w;
    fk.h = h;
    VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    bi.renderPass = fk.rp;
    bi.framebuffer = fk.rp ? framebuffer(fk) : VK_NULL_HANDLE;
    if (!bi.framebuffer) return false;
    bi.renderArea = {{0, 0}, {w, h}};
    vkCmdBeginRenderPass(g_vk.cb(), &bi, VK_SUBPASS_CONTENTS_INLINE);
    g_pass.open = true;
    std::copy(color, color + n_color, g_pass.color);
    g_pass.n_color = n_color;
    g_pass.depth = depth;
    g_pass.key = k;
    g_pass.rp = fk.rp;
    g_pass.w = w;
    g_pass.h = h;
    st.passes++;
    return true;
}

// ---- pipelines ----
std::unordered_map<uint64_t, VkPipeline> g_pipelines;
std::map<std::pair<VkDescriptorSetLayout, VkDescriptorSetLayout>, VkPipelineLayout> g_layouts;

VkPipelineLayout pipeline_layout(VkDescriptorSetLayout vs, VkDescriptorSetLayout ps) {
    auto it = g_layouts.find({vs, ps});
    if (it != g_layouts.end()) return it->second;
    VkDescriptorSetLayout sets[2] = {vs, ps};
    VkPipelineLayoutCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    ci.setLayoutCount = 2;
    ci.pSetLayouts = sets;
    VkPipelineLayout l = VK_NULL_HANDLE;
    vk_ok("vkCreatePipelineLayout", vkCreatePipelineLayout(g_vk.dev, &ci, nullptr, &l));
    g_layouts[{vs, ps}] = l;
    return l;
}

VkBlendFactor blend_factor(uint32_t f) {
    switch (f) {
        case 0x00: return VK_BLEND_FACTOR_ZERO;
        case 0x01: return VK_BLEND_FACTOR_ONE;
        case 0x02: return VK_BLEND_FACTOR_SRC_COLOR;
        case 0x03: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 0x04: return VK_BLEND_FACTOR_SRC_ALPHA;
        case 0x05: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 0x06: return VK_BLEND_FACTOR_DST_ALPHA;
        case 0x07: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 0x08: return VK_BLEND_FACTOR_DST_COLOR;
        case 0x09: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 0x0A: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case 0x0D: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case 0x0E: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case 0x13: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
        case 0x14: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        default: return VK_BLEND_FACTOR_ONE;  // dual source: not on Xenos
    }
}
VkBlendOp blend_op(uint32_t f) {
    switch (f) {
        case 1: return VK_BLEND_OP_SUBTRACT;
        case 2: return VK_BLEND_OP_MIN;
        case 3: return VK_BLEND_OP_MAX;
        case 4: return VK_BLEND_OP_REVERSE_SUBTRACT;
        default: return VK_BLEND_OP_ADD;
    }
}
VkStencilOp stencil_op(uint32_t v) {
    static const VkStencilOp m[] = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_ZERO, VK_STENCIL_OP_REPLACE,
                                    VK_STENCIL_OP_INCREMENT_AND_CLAMP, VK_STENCIL_OP_DECREMENT_AND_CLAMP,
                                    VK_STENCIL_OP_INVERT, VK_STENCIL_OP_INCREMENT_AND_WRAP,
                                    VK_STENCIL_OP_DECREMENT_AND_WRAP};
    return m[v & 7];
}

// the vertex bindings and attributes a pipeline takes (zeroed past those used: it is hashed whole)
struct VertexLayout {
    uint8_t n_bindings, n_attrs;
    struct B {
        uint16_t stride;
        uint8_t instance, pad;
    } b[16];
    struct A {
        uint8_t location, binding;
        uint16_t offset;
        VkFormat format;
    } a[16];
};

struct DrawState {
    uint64_t vs_key, ps_key;
    const Shader *vs, *ps;
    VkPrimitiveTopology topology;
    VertexLayout vl;
    uint32_t blend[4], write_mask[4];
    bool blend_on[4];
    uint32_t depth_control, stencil_masks, cull_mode;
    bool front_cw, has_depth;
};

VkPipeline pipeline(const DrawState& d) {
    uint64_t key = fnv_v(d.vs_key, 0x9E3779B97F4A7C15ull);
    key = fnv_v(d.ps_key, key);
    key = fnv_v(g_pass.key, key);
    key = fnv_v(d.topology, key);
    key = fnv(&d.vl, sizeof d.vl, key);
    key = fnv(d.blend, sizeof d.blend, key);
    key = fnv(d.write_mask, sizeof d.write_mask, key);
    key = fnv(d.blend_on, sizeof d.blend_on, key);
    key = fnv_v(d.depth_control, key);
    key = fnv_v(d.stencil_masks, key);
    key = fnv_v(d.cull_mode, key);
    key = fnv_v(d.front_cw, key);
    auto it = g_pipelines.find(key);
    if (it != g_pipelines.end()) return it->second;

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = d.vs->module;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = d.ps->module;
    stages[1].pName = "main";

    VkVertexInputBindingDescription vb[16];
    VkVertexInputAttributeDescription va[16];
    for (uint32_t i = 0; i < d.vl.n_bindings; i++)
        vb[i] = {i, d.vl.b[i].stride, d.vl.b[i].instance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
    for (uint32_t i = 0; i < d.vl.n_attrs; i++)
        va[i] = {d.vl.a[i].location, d.vl.a[i].binding, d.vl.a[i].format, d.vl.a[i].offset};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = d.vl.n_bindings;
    vi.pVertexBindingDescriptions = vb;
    vi.vertexAttributeDescriptionCount = d.vl.n_attrs;
    vi.pVertexAttributeDescriptions = va;
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = d.topology;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = d.cull_mode;
    rs.frontFace = d.front_cw ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    const uint32_t dc = d.depth_control;
    if (d.has_depth) {
        ds.depthTestEnable = dc >> 1 & 1;
        ds.depthWriteEnable = dc >> 2 & 1;
        ds.depthCompareOp = (VkCompareOp)(dc >> 4 & 7);
        ds.stencilTestEnable = dc & 1;
        ds.front.compareOp = (VkCompareOp)(dc >> 8 & 7);
        ds.front.failOp = stencil_op(dc >> 11);
        ds.front.passOp = stencil_op(dc >> 14);
        ds.front.depthFailOp = stencil_op(dc >> 17);
        ds.back = ds.front;
        if (dc >> 7 & 1) {
            ds.back.compareOp = (VkCompareOp)(dc >> 20 & 7);
            ds.back.failOp = stencil_op(dc >> 23);
            ds.back.passOp = stencil_op(dc >> 26);
            ds.back.depthFailOp = stencil_op(dc >> 29);
        }
        ds.front.compareMask = d.stencil_masks >> 8 & 0xFF;
        ds.front.writeMask = d.stencil_masks >> 16 & 0xFF;
        ds.back.compareMask = ds.front.compareMask;
        ds.back.writeMask = ds.front.writeMask;
    }
    VkPipelineColorBlendAttachmentState cb[4]{};
    for (uint32_t i = 0; i < g_pass.key.n_color; i++) {
        const uint32_t b = d.blend[i];
        cb[i].colorWriteMask = d.write_mask[i];
        cb[i].blendEnable = d.blend_on[i];
        cb[i].srcColorBlendFactor = blend_factor(b & 0x1F);
        cb[i].colorBlendOp = blend_op(b >> 5 & 7);
        cb[i].dstColorBlendFactor = blend_factor(b >> 8 & 0x1F);
        if (b >> 29 & 1) {
            cb[i].srcAlphaBlendFactor = blend_factor(b >> 16 & 0x1F);
            cb[i].alphaBlendOp = blend_op(b >> 21 & 7);
            cb[i].dstAlphaBlendFactor = blend_factor(b >> 24 & 0x1F);
        } else {
            cb[i].srcAlphaBlendFactor = cb[i].srcColorBlendFactor;
            cb[i].alphaBlendOp = cb[i].colorBlendOp;
            cb[i].dstAlphaBlendFactor = cb[i].dstColorBlendFactor;
        }
    }
    VkPipelineColorBlendStateCreateInfo bs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    bs.attachmentCount = g_pass.key.n_color;
    bs.pAttachments = cb;
    const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                                  VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_BLEND_CONSTANTS};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = 4;
    dy.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    ci.stageCount = 2;
    ci.pStages = stages;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pDepthStencilState = &ds;
    ci.pColorBlendState = &bs;
    ci.pDynamicState = &dy;
    ci.layout = pipeline_layout(d.vs->dsl, d.ps->dsl);
    ci.renderPass = g_pass.rp;
    VkPipeline p = VK_NULL_HANDLE;
    if (!vk_ok("vkCreateGraphicsPipelines", vkCreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &p)))
        p = VK_NULL_HANDLE;
    g_pipelines[key] = p;
    st.pipelines++;
    return p;
}

// ---- per-frame upload space and descriptors ----
// A draw resolves its textures first (which may upload, end passes and flush), then makes room for everything else it
// puts in the ring and the descriptor pool at once, and writes it: nothing it has written can be flushed away under it.
uint32_t g_sets_used = 0, g_ubos_used = 0, g_images_used = 0;
constexpr uint32_t kPoolSets = 16384, kPoolDescriptors = 32768;  // vk_ctx.cpp's pools

uint8_t* ring_alloc(VkDeviceSize n, VkDeviceSize align, VkDeviceSize& off) {
    return g_vk.frame().ring.alloc(n, align, off);
}

void flush_wait() {
    end_pass();
    vk_flush_wait();
    g_sets_used = g_ubos_used = g_images_used = 0;
    st.flushes++;
}

// room for bytes in the ring and for sets with these descriptors in the pool
void make_room(VkDeviceSize bytes, uint32_t sets, uint32_t ubos, uint32_t images) {
    const Ring& r = g_vk.frame().ring;
    if (r.used + bytes + 256 <= r.size && g_sets_used + sets <= kPoolSets && g_ubos_used + ubos <= kPoolDescriptors &&
        g_images_used + images <= kPoolDescriptors)
        return;
    flush_wait();
}

void before_transfer(VkDeviceSize bytes) {
    end_pass();
    make_room(bytes, 0, 0, 0);
}

void frame_begin() {
    vk_begin_frame();
    g_frame_seq0 = g_draw_seq;
    g_sets_used = g_ubos_used = g_images_used = 0;
}

// (trace) a buffer the draw reads from guest memory: where it lies in memory a surface was drawn into, it reads what
// the CPU last wrote there, not the drawing
void trace_memory(const char* tag, unsigned index, uint32_t addr, uint32_t size) {
    struct Hit { uint32_t addr; const Surface* s; } hit{addr, nullptr};
    surfaces_visit([](Surface& s, void* c) {
        Hit& h = *(Hit*)c;
        const uint32_t bytes = s.pitch * s.height * 8;
        if (h.addr >= s.addr && h.addr < s.addr + bytes && (!h.s || s.last_drawn > h.s->last_drawn)) h.s = &s;
    }, &hit);
    char e[96];
    if (hit.s) snprintf(e, sizeof e, " %s%u:%08X/%u in surface %08X/%03X", tag, index, addr, size, hit.s->addr, hit.s->format);
    else snprintf(e, sizeof e, " %s%u:%08X/%u", tag, index, addr, size);
    g_trace_tex += e;
}

// ---- uniform blocks ----
// the vec4 rows a uniform binding holds: the block's rows the shader reads, or the texture slots whose sizes it reads
void uniform_rows(const Result& r, const BindingUse& b, std::vector<uint16_t>& rows) {
    rows.clear();
    if (b.kind == BindingUse::TexInfo) {
        rows.assign(r.tex_info_slots.begin(), r.tex_info_slots.end());
        if (rows.empty()) rows.push_back(0);
        return;
    }
    const bool ints = b.kind == BindingUse::IntBlock;
    const std::vector<uint16_t>& rr = ints ? r.int_block_rows[b.index] : r.block_rows[b.index];
    if (!rr.empty()) {
        rows = rr;
        return;
    }
    const uint16_t n = ints ? r.int_block_vec4s[b.index] : r.block_vec4s[b.index];
    for (uint16_t i = 0; i < (n ? n : 1); i++) rows.push_back(i);
}

// the ring bytes and descriptors a stage's set takes
void stage_needs(const Shader& s, VkDeviceSize& bytes, uint32_t& ubos, uint32_t& images) {
    std::vector<uint16_t> rows;
    for (const BindingUse& b : s.r.bindings) {
        if (b.kind == BindingUse::Texture) {
            images++;
            continue;
        }
        uniform_rows(s.r, b, rows);
        bytes += ((VkDeviceSize)rows.size() * 16 + g_ubo_align - 1) & ~(g_ubo_align - 1);
        ubos++;
    }
}

void fill_uniform(const Result& r, const BindingUse& b, bool vs, const uint32_t* regs, const Interface& iface,
                  VkDescriptorBufferInfo& out) {
    std::vector<uint16_t> rows;
    uniform_rows(r, b, rows);
    VkDeviceSize off = 0;
    float* dst = (float*)ring_alloc(rows.size() * 16, g_ubo_align, off);  // make_room made room
    if (b.kind == BindingUse::TexInfo) {
        for (size_t k = 0; k < rows.size(); k++) {
            TexDesc t;
            const uint32_t base = (vs ? kTexVs : kTexPs) + 7 * rows[k];
            if (tex_desc_from_regs(regs, base, t)) {
                dst[4 * k] = (float)t.width;
                dst[4 * k + 1] = (float)t.height;
                dst[4 * k + 2] = (float)(t.dim == Latte::E_DIM::DIM_CUBEMAP ? t.depth / 6 : t.depth);
                dst[4 * k + 3] = (float)t.num_mips;
            } else {
                dst[4 * k] = dst[4 * k + 1] = dst[4 * k + 2] = dst[4 * k + 3] = 1.0f;
            }
        }
    } else if (!iface.uniform_blocks) {  // the constant file
        const uint32_t base = kAluConst + (vs ? 0x400 : 0);
        for (size_t k = 0; k < rows.size(); k++)
            for (int c = 0; c < 4; c++) {
                const uint32_t v = rows[k] < 256 ? regs[base + rows[k] * 4 + c] : 0;
                dst[4 * k + c] = b.kind == BindingUse::IntBlock ? (float)(int32_t)v : fbits(v);
            }
        static const bool consts = switches::get("BOTW360_RENDER_TRACE") && atoi(switches::get("BOTW360_RENDER_TRACE")) >= 3;
        if (tracing() && consts)
            for (size_t k = 0; k < rows.size() && k < 24; k++) {
                char e[96];
                snprintf(e, sizeof e, " %cc%u=(%g,%g,%g,%g)", vs ? 'v' : 'p', rows[k], dst[4 * k], dst[4 * k + 1],
                         dst[4 * k + 2], dst[4 * k + 3]);
                g_trace_tex += e;
            }
    } else {
        // the block's words are the GPU's, little-endian (Cemu copies them as they are)
        const uint32_t reg = (vs ? kVsBlocks : kPsBlocks) + 7 * b.index;
        const uint32_t addr = regs[reg], size = regs[reg + 1] + 1;
        const uint8_t* src = addr ? mem::host(addr) : nullptr;
        if (tracing() && addr) trace_memory(vs ? "vu" : "pu", b.index, addr, size);
        for (size_t k = 0; k < rows.size(); k++) {
            const uint32_t at = rows[k] * 16u;
            for (int c = 0; c < 4; c++) {
                uint32_t v = 0;
                if (src && at + 16 <= size) v = le32(src + at + 4 * c);
                dst[4 * k + c] = b.kind == BindingUse::IntBlock ? (float)(int32_t)v : fbits(v);
            }
        }
        static const bool consts = switches::get("BOTW360_RENDER_TRACE") && atoi(switches::get("BOTW360_RENDER_TRACE")) >= 3;
        if (tracing() && consts)
            for (size_t k = 0; k < rows.size() && k < 6; k++) {
                char e[96];
                snprintf(e, sizeof e, " %cu%u.%u=(%g,%g,%g,%g)", vs ? 'v' : 'p', b.index, rows[k], dst[4 * k],
                         dst[4 * k + 1], dst[4 * k + 2], dst[4 * k + 3]);
                g_trace_tex += e;
            }
    }
    out.buffer = g_vk.frame().ring.buffer;
    out.offset = off;
    out.range = rows.size() * 16;
}

// a stage's textures, resolved before anything else of the draw goes in the ring
struct TexBind {
    VkImageView view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
};

void resolve_textures(const Shader& s, bool vs, const uint32_t* regs, const Interface& iface,
                      std::vector<TexBind>& out) {
    out.assign(s.r.bindings.size(), TexBind());
    for (size_t i = 0; i < s.r.bindings.size(); i++) {
        const BindingUse& b = s.r.bindings[i];
        if (b.kind != BindingUse::Texture) continue;
        TexDesc t;
        Surface* from = nullptr;
        const bool desc = tex_desc_from_regs(regs, (vs ? kTexVs : kTexPs) + 7 * b.index, t);
        if (desc) out[i].view = texture_view(t, b.shadow, g_frame_id, g_draw_seq, &from);
        if (tracing()) {
            char e[160];
            snprintf(e, sizeof e, " %c%u:%08X/%03X/%ux%u%s", vs ? 'v' : 't', b.index, t.addr, t.format, t.width, t.height,
                     !desc ? "(no desc)" : from ? (" surface " + std::to_string(from->format)).c_str() : "");
            g_trace_tex += e;
            static const bool level3 = switches::get("BOTW360_RENDER_TRACE") && atoi(switches::get("BOTW360_RENDER_TRACE")) >= 3;
            if (level3 && desc) {
                // its channel selects, tiling, pitch and first bytes, and whether it got a view
                const uint8_t* m = t.addr ? mem::host(t.addr) : nullptr;
                snprintf(e, sizeof e, " sel %u%u%u%u tile %u pitch %u mips %u%s [%02X%02X%02X%02X %02X%02X%02X%02X]",
                         t.dst_sel[0], t.dst_sel[1], t.dst_sel[2], t.dst_sel[3], (unsigned)t.tile, t.pitch, t.num_mips,
                         out[i].view ? "" : " NO VIEW", m ? m[0] : 0, m ? m[1] : 0, m ? m[2] : 0, m ? m[3] : 0,
                         m ? m[4] : 0, m ? m[5] : 0, m ? m[6] : 0, m ? m[7] : 0);
                g_trace_tex += e;
            }
        }
        if (!out[i].view) {
            const TexDim d = iface.tex_dim[b.index];
            out[i].view = dummy_view(d == TexDim::TexCube, d == TexDim::Tex3D, d == TexDim::Tex2DArray);
        }
        if (from && in_pass(from)) end_pass();  // sampled after the pass that drew it ends
        out[i].sampler = sampler_get(&regs[(vs ? kSamplerVs : kSamplerPs) + 3 * b.index], b.shadow);
    }
}

bool alloc_set(VkDescriptorSetLayout dsl, VkDescriptorSet& set) {
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = g_vk.frame().pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &dsl;
    return vkAllocateDescriptorSets(g_vk.dev, &ai, &set) == VK_SUCCESS;
}

void write_set(const Shader& s, bool vs, const uint32_t* regs, const Interface& iface, const std::vector<TexBind>& tex,
               VkDescriptorSet set) {
    const size_t n = s.r.bindings.size();
    std::vector<VkWriteDescriptorSet> w(n);
    std::vector<VkDescriptorBufferInfo> bi(n);
    std::vector<VkDescriptorImageInfo> ii(n);
    for (size_t i = 0; i < n; i++) {
        const BindingUse& b = s.r.bindings[i];
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[i].dstSet = set;
        w[i].dstBinding = (uint32_t)i;
        w[i].descriptorCount = 1;
        if (b.kind == BindingUse::Texture) {
            ii[i] = {tex[i].sampler, tex[i].view, VK_IMAGE_LAYOUT_GENERAL};
            w[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w[i].pImageInfo = &ii[i];
            g_images_used++;
        } else {
            fill_uniform(s.r, b, vs, regs, iface, bi[i]);
            w[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            w[i].pBufferInfo = &bi[i];
            g_ubos_used++;
        }
    }
    vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w.data(), 0, nullptr);
}

// ---- vertex streams ----
// An attribute whose format vulkan4xenon reads (docs/SUPPORT.md, Formats) from bytes in the order the fetch's endian
// swap leaves them goes to the GPU as the guest wrote it: each binding a guest vertex buffer, copied as it is on the
// console, and the destination swizzle applied in the vertex shader. Any other attribute (8- and 16-bit single
// components, 10-bit and 32-bit integer formats, other byte orders, odd strides, rectangles) is converted on the CPU to
// four floats.
//
// vulkan4xenon swaps a stream's words 8 in 32 and reads each packed word in the CPU's byte order, so on the console
// the GPU reads 32-bit units (floats, A8B8G8R8 packed words) big-endian, halves (16-bit components) big-endian at their
// addresses and bytes at theirs: what a fetch with an 8in32, 8in16 or no swap reads from the same bytes. The test host
// reads little-endian, so it swaps each unit as it copies.
// whether the driver reads the format from vertex buffers (all of vulkan4xenon's do, with v4x-patches/0002)
bool vertex_format_ok(VkFormat f) {
    static std::map<VkFormat, bool> known;
    auto it = known.find(f);
    if (it != known.end()) return it->second;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(g_vk.pdev, f, &fp);
    return known[f] = (fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0;
}

VkFormat direct_format(const Attr& a, uint32_t& unit) {
    const bool norm = a.nfa == 0, s = a.sgn;
    auto pick = [&](VkFormat un, VkFormat sn, VkFormat us, VkFormat ss) { return norm ? (s ? sn : un) : (s ? ss : us); };
    switch (a.fmt) {
        case 0x0E: unit = 4; return a.endian == 2 ? VK_FORMAT_R32_SFLOAT : VK_FORMAT_UNDEFINED;
        case 0x1E: unit = 4; return a.endian == 2 ? VK_FORMAT_R32G32_SFLOAT : VK_FORMAT_UNDEFINED;
        case 0x30: unit = 4; return a.endian == 2 ? VK_FORMAT_R32G32B32_SFLOAT : VK_FORMAT_UNDEFINED;
        case 0x23: unit = 4; return a.endian == 2 ? VK_FORMAT_R32G32B32A32_SFLOAT : VK_FORMAT_UNDEFINED;
        case 0x1A:
            if (a.endian == 0) {
                unit = 1;
                return pick(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R8G8B8A8_USCALED,
                            VK_FORMAT_R8G8B8A8_SSCALED);
            }
            if (a.endian == 2) {
                unit = 4;
                return pick(VK_FORMAT_A8B8G8R8_UNORM_PACK32, VK_FORMAT_A8B8G8R8_SNORM_PACK32,
                            VK_FORMAT_A8B8G8R8_USCALED_PACK32, VK_FORMAT_A8B8G8R8_SSCALED_PACK32);
            }
            return VK_FORMAT_UNDEFINED;
        case 0x19: {  // 2_10_10_10, x lowest: a packed word, as A2B10G10R10 (vulkan4xenon: v4x-patches/0002)
            unit = 4;
            if (a.endian != 2) return VK_FORMAT_UNDEFINED;
            const VkFormat f = pick(VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2B10G10R10_SNORM_PACK32,
                                    VK_FORMAT_A2B10G10R10_USCALED_PACK32, VK_FORMAT_A2B10G10R10_SSCALED_PACK32);
            return vertex_format_ok(f) ? f : VK_FORMAT_UNDEFINED;
        }
        case 0x0F:
            unit = 2;
            return a.endian == 1 ? pick(VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16_USCALED,
                                        VK_FORMAT_R16G16_SSCALED)
                                 : VK_FORMAT_UNDEFINED;
        case 0x10: unit = 2; return a.endian == 1 ? VK_FORMAT_R16G16_SFLOAT : VK_FORMAT_UNDEFINED;
        case 0x1F:
            unit = 2;
            return a.endian == 1 ? pick(VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_SNORM,
                                        VK_FORMAT_R16G16B16A16_USCALED, VK_FORMAT_R16G16B16A16_SSCALED)
                                 : VK_FORMAT_UNDEFINED;
        case 0x20: unit = 2; return a.endian == 1 ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_UNDEFINED;
        default: return VK_FORMAT_UNDEFINED;
    }
}

// one binding's bytes for the ring
struct Upload {
    const uint8_t* guest = nullptr;  // straight from the guest: bytes of it, stride apart
    uint32_t bytes = 0, stride = 0;
    struct Swap {
        uint16_t offset;
        uint8_t bytes, unit;
    };
    std::vector<Swap> swaps;   // the test host's byte swaps in each vertex
    std::vector<float> floats; // converted on the CPU
    VkDeviceSize size() const { return guest ? bytes : floats.size() * 4; }
};

void write_upload(const Upload& u, uint8_t* dst) {
    if (!u.guest) {
        memcpy(dst, u.floats.data(), u.floats.size() * 4);
        return;
    }
    memcpy(dst, u.guest, u.bytes);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    for (uint32_t v = 0; v < u.bytes; v += u.stride)
        for (const Upload::Swap& s : u.swaps) {
            if (v + s.offset + s.bytes > u.bytes) continue;
            uint8_t* p = dst + v + s.offset;
            for (uint32_t k = 0; k < s.bytes; k += s.unit) std::reverse(p + k, p + k + s.unit);
        }
#endif
}

struct Geometry {
    VertexLayout vl{};
    std::vector<Upload> uploads;   // binding n's bytes
    std::vector<uint32_t> indices; // empty: draw the vertices in order
    uint32_t vertex_count = 0, instance_count = 1;
    VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    uint32_t fetched = 0;          // bit n: location n has an attribute
    uint8_t swizzle[32][4];        // location n's destination swizzle, for the vertex shader
    uint32_t direct = 0, converted = 0;
};

bool read_indices(const uint32_t* regs, uint32_t packet, uint32_t p, uint32_t count, std::vector<uint32_t>& idx) {
    idx.resize(count);
    if (packet == IT_DRAW_INDEX_AUTO) {
        for (uint32_t i = 0; i < count; i++) idx[i] = i;
        return true;
    }
    const uint32_t type = regs[kIndexType];
    const bool i32 = type & 1, big = type & 0xC;
    const uint32_t addr = packet == IT_DRAW_INDEX_IMMD ? p + 8 : mem::r32(p + 4);
    if (!addr) {
        skip("no index buffer");
        return false;
    }
    const uint8_t* s = mem::host(addr);
    for (uint32_t i = 0; i < count; i++)
        idx[i] = i32 ? (big ? be32(s + 4 * i) : le32(s + 4 * i)) : (big ? be16(s + 2 * i) : le16(s + 2 * i));
    return true;
}

bool build_geometry(const uint32_t* regs, const std::vector<Attr>& fetch, uint32_t packet, uint32_t p, uint32_t count,
                    uint32_t prim, Geometry& g) {
    std::vector<uint32_t> idx;
    if (!read_indices(regs, packet, p, count, idx)) return false;
    // primitive restart: strips and fans cut into lists
    const bool restart = (regs[kResetEn] & 1) && packet != IT_DRAW_INDEX_AUTO;
    const uint32_t reset_index = regs[kResetIndx];
    std::vector<uint32_t> out;  // guest indices, or 0x80000000 | rect n for a rectangle's fourth corner
    switch (prim) {
        case 1: g.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; out = idx; break;
        case 2: g.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; out = idx; break;
        case 3: g.topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; out = idx; break;
        case 4: g.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; out = idx; break;
        case 5:
        case 6: {
            if (!restart) {
                g.topology = prim == 5 ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
                out = idx;
                break;
            }
            g.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            size_t start = 0;
            for (size_t i = 0; i <= idx.size(); i++) {
                if (i < idx.size() && idx[i] != reset_index) continue;
                for (size_t k = start; k + 2 < i; k++) {
                    if (prim == 5) {
                        out.insert(out.end(), {idx[start], idx[k + 1], idx[k + 2]});
                    } else if ((k - start) & 1) {
                        out.insert(out.end(), {idx[k + 1], idx[k], idx[k + 2]});
                    } else {
                        out.insert(out.end(), {idx[k], idx[k + 1], idx[k + 2]});
                    }
                }
                start = i + 1;
            }
            break;
        }
        case 0x11:  // rectangles: three corners, the fourth made from them
            g.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            for (size_t i = 0; i + 2 < idx.size(); i += 3)
                out.insert(out.end(), {idx[i], idx[i + 1], idx[i + 2], idx[i + 2], idx[i + 1], 0x80000000u | (uint32_t)i});
            break;
        case 0x13:  // quads
            g.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            for (size_t i = 0; i + 3 < idx.size(); i += 4)
                out.insert(out.end(), {idx[i], idx[i + 1], idx[i + 2], idx[i], idx[i + 2], idx[i + 3]});
            break;
        case 0x14:  // quad strips
            g.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            for (size_t i = 0; i + 3 < idx.size(); i += 2)
                out.insert(out.end(), {idx[i], idx[i + 1], idx[i + 3], idx[i], idx[i + 3], idx[i + 2]});
            break;
        default: skip("primitive type " + std::to_string(prim)); return false;
    }
    if (out.empty()) {
        skip("no whole primitive");
        return false;
    }

    // the attributes, one a location (the fetch shader's first for it)
    std::vector<const Attr*> attrs;
    for (const Attr& a : fetch) {
        if (g.fetched >> a.location & 1) continue;
        g.fetched |= 1u << a.location;
        attrs.push_back(&a);
    }
    if (attrs.size() > 16) {
        skip("more than 16 vertex attributes");
        return false;
    }
    for (int i = 0; i < 32; i++)
        for (int c = 0; c < 4; c++) g.swizzle[i][c] = (uint8_t)c;

    uint32_t lo = UINT32_MAX, hi = 0;
    for (uint32_t v : out)
        if (!(v & 0x80000000u)) {
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
    // vertices one an index (rectangles, and indices spread far apart) or the range the indices span
    const bool expand = prim == 0x11 || hi - lo > out.size() * 4;
    if (!expand && hi - lo > (1u << 22)) {
        skip("vertex range past 4M");
        return false;
    }
    g.instance_count = regs[kNumInstances] ? regs[kNumInstances] : 1;
    const uint32_t indx_offset = regs[kIndxOffset];
    auto buffer = [&](uint8_t b, uint32_t& base, uint32_t& size, uint32_t& stride) {
        const uint32_t r = kVtxBuffers + 7 * b;
        base = regs[r];
        size = regs[r + 1] + 1;
        stride = regs[r + 2] >> 11 & 0xFFFF;
    };
    auto divisor = [&](const Attr& a) {
        return a.src_sel_x == 1 ? regs[kStepRate0] : a.src_sel_x == 2 ? regs[kStepRate0 + 1] : 1u;
    };

    // direct bindings: one for each guest buffer, rate and index offset its direct attributes read
    std::vector<const Attr*> cpu_v, cpu_i;
    struct Group {
        uint8_t buffer, fetch_type;
        uint32_t extent = 0;  // bytes of a vertex its attributes read
        std::vector<std::pair<const Attr*, VkFormat>> attrs;
        std::vector<uint8_t> units;
    };
    std::vector<Group> groups;
    for (const Attr* a : attrs) {
        uint32_t base, size, stride, unit = 0;
        buffer(a->buffer, base, size, stride);
        if (tracing()) trace_memory("vb", a->buffer, base, size);
        const VkFormat f = expand ? VK_FORMAT_UNDEFINED : direct_format(*a, unit);
        const bool inst = a->fetch_type == 1;
        const uint32_t n = inst ? g.instance_count : hi - lo + 1;
        const uint32_t first = inst ? 0 : lo + (a->fetch_type != 2 ? indx_offset : 0);
        const uint32_t end = a->offset + element_bytes(a->fmt);
        const bool ok = f != VK_FORMAT_UNDEFINED && base && stride && stride % 4 == 0 && stride <= 1020 &&
                        a->offset % 4 == 0 && end <= stride && (!inst || divisor(*a) == 1) &&
                        (uint64_t)(first + n - 1) * stride + end <= size;
        if (!ok) {
            (inst ? cpu_i : cpu_v).push_back(a);
            if (!g_cfg.console) {  // why, for the report (the test host)
                char why[48];
                if (expand)
                    snprintf(why, sizeof why, prim == 0x11 ? "rectangle" : "indices far apart");
                else if (f == VK_FORMAT_UNDEFINED)
                    snprintf(why, sizeof why, "format %02X endian %u", a->fmt, a->endian);
                else if (!base || !stride || stride % 4 || stride > 1020)
                    snprintf(why, sizeof why, "stride %u", stride);
                else if (a->offset % 4 || end > stride)
                    snprintf(why, sizeof why, "offset %u", a->offset);
                else if (inst && divisor(*a) != 1)
                    snprintf(why, sizeof why, "instance divisor");
                else
                    snprintf(why, sizeof why, "past the buffer");
                g_cpu_why[why]++;
            }
            continue;
        }
        Group* grp = nullptr;
        for (Group& gr : groups)
            if (gr.buffer == a->buffer && gr.fetch_type == a->fetch_type) grp = &gr;
        if (!grp) {
            groups.push_back(Group());
            grp = &groups.back();
            grp->buffer = a->buffer;
            grp->fetch_type = a->fetch_type;
        }
        grp->extent = std::max(grp->extent, end);
        grp->attrs.push_back({a, f});
        grp->units.push_back((uint8_t)unit);
        for (int c = 0; c < 4; c++) {
            const uint8_t s = a->dst_sel[c];
            g.swizzle[a->location][c] = s < 6 ? s : 4;
        }
    }
    VertexLayout& vl = g.vl;
    for (const Group& gr : groups) {
        uint32_t base, size, stride;
        buffer(gr.buffer, base, size, stride);
        const bool inst = gr.fetch_type == 1;
        const uint32_t n = inst ? g.instance_count : hi - lo + 1;
        const uint32_t first = inst ? 0 : lo + (gr.fetch_type != 2 ? indx_offset : 0);
        Upload u;
        u.guest = mem::host(base + first * stride);
        u.bytes = (n - 1) * stride + gr.extent;
        u.stride = stride;
        for (size_t i = 0; i < gr.attrs.size(); i++) {
            const Attr& a = *gr.attrs[i].first;
            if (gr.units[i] > 1) u.swaps.push_back({(uint16_t)a.offset, (uint8_t)element_bytes(a.fmt), gr.units[i]});
            vl.a[vl.n_attrs++] = {a.location, vl.n_bindings, (uint16_t)a.offset, gr.attrs[i].second};
            g.direct++;
        }
        vl.b[vl.n_bindings++] = {(uint16_t)stride, (uint8_t)inst, 0};
        g.uploads.push_back(std::move(u));
    }

    // converted attributes
    auto fetch_vertex = [&](const std::vector<const Attr*>& list, uint32_t element, float* dst, bool instance) {
        for (size_t i = 0; i < list.size(); i++) {
            const Attr& a = *list[i];
            float* o = dst + 4 * i;
            uint32_t base, size, stride;
            buffer(a.buffer, base, size, stride);
            uint32_t e = element;
            if (instance) {
                const uint32_t div = divisor(a);
                e = div ? element / div : element;
            } else if (a.fetch_type != 2) {
                e += indx_offset;
            }
            const uint64_t at = (uint64_t)e * stride + a.offset;
            if (!base || at + element_bytes(a.fmt) > size) {
                o[0] = o[1] = o[2] = 0.0f;
                o[3] = 1.0f;
                continue;
            }
            fetch_attr(a, mem::host(base + (uint32_t)at), o);
        }
    };
    if (!cpu_v.empty()) {
        Upload u;
        const size_t nv = cpu_v.size();
        if (expand) {
            u.floats.resize(out.size() * nv * 4);
            for (size_t k = 0; k < out.size(); k++) {
                float* dst = &u.floats[k * nv * 4];
                if (out[k] & 0x80000000u) {
                    // a rectangle's fourth corner: the other three's parallelogram (v1 + v2 - v0)
                    const size_t r = k - 5;
                    const float *v0 = &u.floats[r * nv * 4], *v1 = &u.floats[(r + 1) * nv * 4],
                                *v2 = &u.floats[(r + 2) * nv * 4];
                    for (size_t c = 0; c < nv * 4; c++) dst[c] = v1[c] + v2[c] - v0[c];
                } else {
                    fetch_vertex(cpu_v, out[k], dst, false);
                }
            }
        } else {
            const uint32_t n = hi - lo + 1;
            u.floats.resize((size_t)n * nv * 4);
            for (uint32_t v = 0; v < n; v++) fetch_vertex(cpu_v, lo + v, &u.floats[(size_t)v * nv * 4], false);
        }
        for (size_t i = 0; i < nv; i++) vl.a[vl.n_attrs++] = {cpu_v[i]->location, vl.n_bindings, (uint16_t)(16 * i),
                                                               VK_FORMAT_R32G32B32A32_SFLOAT};
        vl.b[vl.n_bindings++] = {(uint16_t)(16 * nv), 0, 0};
        g.uploads.push_back(std::move(u));
        g.converted += (uint32_t)nv;
    }
    if (!cpu_i.empty()) {
        Upload u;
        const size_t ni = cpu_i.size();
        u.floats.resize((size_t)g.instance_count * ni * 4);
        for (uint32_t i = 0; i < g.instance_count; i++) fetch_vertex(cpu_i, i, &u.floats[(size_t)i * ni * 4], true);
        for (size_t i = 0; i < ni; i++) vl.a[vl.n_attrs++] = {cpu_i[i]->location, vl.n_bindings, (uint16_t)(16 * i),
                                                               VK_FORMAT_R32G32B32A32_SFLOAT};
        vl.b[vl.n_bindings++] = {(uint16_t)(16 * ni), 1, 0};
        g.uploads.push_back(std::move(u));
        g.converted += (uint32_t)ni;
    }
    if (expand) {
        g.vertex_count = (uint32_t)out.size();
    } else {
        g.indices.resize(out.size());
        for (size_t k = 0; k < out.size(); k++) g.indices[k] = out[k] - lo;
        g.vertex_count = hi - lo + 1;
    }
    return true;
}

Surface* color_surface(const uint32_t* regs, int t) {
    uint32_t addr = regs[kCbColor0Base + t] & 0xFFFFFF00u;
    if (!addr) return nullptr;
    const uint32_t info = regs[kCbColor0Info + t], size = regs[kCbColor0Size + t], view = regs[kCbColor0View + t];
    static const uint32_t kNumberBits[] = {0, 0x200, 0, 0, 0x100, 0x300, 0x400, 0x800};
    const uint32_t format = (info >> 2 & 0x3F) | kNumberBits[info >> 12 & 7];
    const Latte::E_HWTILEMODE tile = (Latte::E_HWTILEMODE)(info >> 8 & 0xF);
    if (Latte::TM_IsMacroTiled(tile)) addr &= ~0x700u;
    const uint32_t pitch = ((size & 0x3FF) + 1) << 3;
    const uint32_t height = ((((size >> 10) & 0xFFFFF) + 1) << 6) / pitch;
    return surface_get(addr, format, pitch, height, view & 0x7FF, false);
}

Surface* depth_surface(const uint32_t* regs) {
    uint32_t addr = regs[kDbHtileBase] << 8;
    if (!addr) return nullptr;
    const uint32_t info = regs[kDbDepthInfo], size = regs[kDbDepthSize];
    const Latte::E_HWTILEMODE tile = (Latte::E_HWTILEMODE)(info >> 15 & 0xF);
    if (Latte::TM_IsMacroTiled(tile)) addr &= ~0x700u;
    const uint32_t pitch_tiles = (size & 0x3FF) + 1;
    const uint32_t height = (((size >> 10) & 0xFFFFF) + 1) / pitch_tiles * 8;
    return surface_get(addr, info & 7, pitch_tiles * 8, height, regs[kDbDepthView] & 0x7FF, true);
}

void draw(const uint32_t* regs, uint32_t packet, uint32_t p, uint32_t n) {
    if (!g_shaders_only) st.draws++;
    g_draw_seq++;
    if ((regs[kGsMode] & 3) != 0) {
        skip("geometry shader");
        return;
    }
    const uint32_t count = packet == 0x27 ? mem::r32(p + 12) : mem::r32(p);
    if (!count) return;
    (void)n;
    const uint32_t prim = regs[kPrimType] & 0x3F;
    const uint32_t clip = regs[kClipCntl], mode = regs[kModeCntl];
    if ((mode & 3) == 3) {  // both faces culled
        skip("both faces culled");
        return;
    }
    // rasterization off (DX_RASTERIZATION_KILL): stream-out alone, which isn't drawn yet; with the viewport's x offset
    // off it is GX2SetSpecialState's state, drawn all the same (VulkanPipelineCompiler.cpp)
    if ((clip >> 22 & 1) && (regs[0xA206] & 2)) {
        skip("rasterization off (stream-out)");
        return;
    }
    // render targets (not made where only the shaders are)
    const uint32_t target_mask = regs[kCbTargetMask];
    const bool color_off = (regs[kCbColorControl] >> 4 & 7) == 1;
    Surface* color[4] = {};
    uint32_t n_color = 0, write_mask[4] = {};
    if (!color_off && !g_shaders_only) {
        for (int t = 0; t < 4; t++) {
            if (!(target_mask >> (4 * t) & 0xF)) continue;
            Surface* s = color_surface(regs, t);
            if (!s) continue;
            // targets below this one that are off get stand-ins, as attachments can't be left out
            while (n_color < (uint32_t)t) {
                color[n_color] = surface_get(kStandInBase + n_color * 0x10000u, 0x1A, s->pitch, s->height, 0, false);
                write_mask[n_color++] = 0;
            }
            color[n_color] = s;
            write_mask[n_color++] = target_mask >> (4 * t) & 0xF;
        }
    }
    const uint32_t dc = regs[kDbDepthControl];
    Surface* depth = (dc & 7) && !g_shaders_only ? depth_surface(regs) : nullptr;
    if (tracing()) {
        char b[160];
        snprintf(b, sizeof b, "rt %08X/%03X/%ux%u n%u depth %08X/%u/%ux%u dc %08X", n_color ? color[0]->addr : 0,
                 n_color ? color[0]->format : 0, n_color ? color[0]->img.width : 0, n_color ? color[0]->img.height : 0,
                 n_color, depth ? depth->addr : 0, depth ? depth->format : 0, depth ? depth->img.width : 0,
                 depth ? depth->img.height : 0, dc);
        g_trace_rt = b;
    }
    if (!n_color && !depth && !g_shaders_only) return;
    // shaders: the pixel shader first, as its inputs place the vertex shader's exports
    DrawState d{};
    Interface psi;
    ps_interface_from_regs(psi, regs);
    tex_dims_from_regs(psi, regs, kTexPs);
    psi.descriptor_set = 1;
    psi.uniform_blocks = !(regs[kSqConfig] >> 2 & 1);  // DX9_CONSTS: the constant file
    if (!regs[kPgmStartPs]) {
        skip("no pixel shader");
        return;
    }
    uint64_t pk = fnv(mem::host(regs[kPgmStartPs] << 8), regs[kPgmStartPs + 1] << 3);
    pk = fnv_v(psi.num_inputs, pk);
    pk = fnv(psi.input_flat, sizeof psi.input_flat, pk);
    pk = fnv(psi.input_location, sizeof psi.input_location, pk);
    pk = fnv_v(psi.face_chan, pk);
    pk = fnv_v(psi.face_all_bits, pk);
    pk = fnv_v(psi.position_gpr, pk);
    pk = fnv_v(psi.face_gpr, pk);
    pk = fnv(psi.tex_dim, sizeof psi.tex_dim, pk);
    pk = fnv_v(psi.uniform_blocks, pk);
    // the alpha test, part of the pixel shader here (its reference too: games keep to a few)
    if (regs[kSxAlphaTestControl] >> 3 & 1) {
        psi.alpha_func = (uint8_t)(regs[kSxAlphaTestControl] & 7);
        psi.alpha_ref = fbits(regs[kSxAlphaRef]);
        pk = fnv_v(psi.alpha_func, pk);
        pk = fnv_v(regs[kSxAlphaRef], pk);
    }
    Shader& ps = shader_get(pk, kPgmStartPs, regs, psi);
    if (!shader_usable(ps)) return;
    // Targets the pixel shader writes nothing to are left out. The game leaves earlier passes' colour buffers bound
    // in the slots it doesn't use (the target mask still on): a 64x3 one would shrink the framebuffer, whose size is
    // its smallest attachment's, and clip a full-screen pass to 64x3.
    if (n_color) {
        uint32_t keep = 0;
        Surface* ref = nullptr;
        for (uint32_t i = 0; i < n_color; i++)
            if (ps.r.outputs >> i & 1 && write_mask[i]) {
                keep = i + 1;
                if (!ref) ref = color[i];
            }
        for (uint32_t i = 0; i < keep; i++)
            if (!(ps.r.outputs >> i & 1 && write_mask[i]) && ref &&
                (color[i]->img.width != ref->img.width || color[i]->img.height != ref->img.height)) {
                color[i] = surface_get(kStandInBase + i * 0x10000u, 0x1A, ref->pitch, ref->height, 0, false);
                write_mask[i] = 0;
            }
        n_color = keep;
        if (!n_color && !depth) {
            skip("no colour written and no depth");
            return;
        }
    }
    // Depth-only draws (shadow maps, depth pre-passes) get a stand-in colour target the depth's size: vulkan4xenon's
    // subpasses take one to four colour attachments (render_pass.c), and the host takes the same path. Its write mask
    // is 0 and it is neither loaded nor stored, so it costs eDRAM room only.
    if (!n_color && depth) {
        color[0] = surface_get(kStandInBase, 0x1A, depth->pitch, depth->height, 0, false);
        if (!color[0]) {
            skip("no stand-in colour target");
            return;
        }
        write_mask[0] = 0;
        n_color = 1;
    }
    const PsInputs ps_in = ps_inputs_from_regs(regs);
    // the vertices, before the vertex shader: the attributes the GPU reads straight take their swizzles there
    const std::vector<Attr>* fetch = fetch_layout(regs);
    if (!fetch) {
        skip("no fetch shader");
        return;
    }
    Geometry g;
    if (!build_geometry(regs, *fetch, packet, p, count, prim, g)) return;
    d.topology = g.topology;
    Interface vsi;
    vs_interface_from_regs(vsi, regs, ps_in);
    // a location no fetch fills isn't an input (its register keeps its zeros)
    vsi.attribs.erase(std::remove_if(vsi.attribs.begin(), vsi.attribs.end(),
                                     [&](const Interface::Attrib& a) { return !(g.fetched >> a.location & 1); }),
                      vsi.attribs.end());
    for (Interface::Attrib& a : vsi.attribs) memcpy(a.swz, g.swizzle[a.location], 4);
    tex_dims_from_regs(vsi, regs, kTexVs);
    vsi.descriptor_set = 0;
    vsi.uniform_blocks = psi.uniform_blocks;
    vsi.clip_z_half = !(clip >> 19 & 1);
    vsi.flip_y = fbits(regs[kVportXScale + 2]) < 0;
    if (!regs[kPgmStartVs]) {
        skip("no vertex shader");
        return;
    }
    uint64_t vk_ = fnv(mem::host(regs[kPgmStartVs] << 8), regs[kPgmStartVs + 1] << 3);
    for (const auto& a : vsi.attribs) vk_ = fnv(&a, sizeof a, vk_);
    vk_ = fnv(vsi.param_location, sizeof vsi.param_location, vk_);
    vk_ = fnv(vsi.default_input, sizeof vsi.default_input, vk_);
    vk_ = fnv(vsi.tex_dim, sizeof vsi.tex_dim, vk_);
    vk_ = fnv_v(vsi.uniform_blocks, vk_);
    vk_ = fnv_v(vsi.clip_z_half, vk_);
    vk_ = fnv_v(vsi.flip_y, vk_);
    Shader& vs = shader_get(vk_, kPgmStartVs, regs, vsi);
    if (!shader_usable(vs)) return;
    d.vs = &vs;
    d.ps = &ps;
    d.vs_key = vk_;
    d.ps_key = pk;
    d.vl = g.vl;
    bool instanced = false;
    for (uint32_t i = 0; i < g.vl.n_bindings; i++) instanced = instanced || g.vl.b[i].instance;
    if (instanced) {
        if (g_spirv_dump) dump_spirv(vs.m->spirv.data(), vs.m->spirv.size() * 4, true);
        // an instanced pipeline takes the vertex shader's instanced variant, prepared as the plain one was
        if (!prepared(*vs.m, true)) {
            if (vs.m->failed)
                skip("instanced vertex shader refused by xost");
            else
                st.waiting++;
            return;
        }
    }
    if (g_shaders_only) return;

    // 1: the textures, which may upload, end the pass that drew one, or flush
    std::vector<TexBind> vtex, ptex;
    resolve_textures(vs, true, regs, vsi, vtex);
    resolve_textures(ps, false, regs, psi, ptex);
    // a texture binding whose view or sampler the device refused leaves the draw out (one entry a binding: blocks
    // have neither)
    for (const Shader* sh : {&vs, &ps}) {
        const std::vector<TexBind>& list = sh == &vs ? vtex : ptex;
        for (size_t i = 0; i < list.size(); i++) {
            const BindingUse& b = sh->r.bindings[i];
            if (b.kind != BindingUse::Texture || (list[i].view && list[i].sampler)) continue;
            char why[96];
            snprintf(why, sizeof why, "%s the device refused (%s texture, dim %d)", !list[i].view ? "a view" : "a sampler",
                     sh == &vs ? "vertex" : "pixel", (int)(sh == &vs ? vsi : psi).tex_dim[b.index]);
            skip(why);
            return;
        }
    }
    // 2: room for the rest at once
    VkDeviceSize need = 0;
    uint32_t ubos = 0, images = 0;
    stage_needs(vs, need, ubos, images);
    stage_needs(ps, need, ubos, images);
    for (const Upload& u : g.uploads) need += (u.size() + 15) & ~(VkDeviceSize)15;
    need += g.indices.size() * 4 + 16;
    if (need > g_vk.frame().ring.size / 2) {
        skip("a draw past half the upload ring");
        return;
    }
    make_room(need, 2, ubos, images);
    VkDescriptorSet sets[2];
    if (!alloc_set(vs.dsl, sets[0]) || !alloc_set(ps.dsl, sets[1])) {
        flush_wait();  // the pool's descriptors ran out before its sets
        if (!alloc_set(vs.dsl, sets[0]) || !alloc_set(ps.dsl, sets[1])) {
            skip("descriptor sets refused");
            return;
        }
    }
    g_sets_used += 2;
    // 3: write it
    write_set(vs, true, regs, vsi, vtex, sets[0]);
    write_set(ps, false, regs, psi, ptex, sets[1]);
    VkDeviceSize offs[16] = {};
    VkBuffer bufs[16];
    for (size_t i = 0; i < g.uploads.size(); i++) {
        uint8_t* dst = ring_alloc(g.uploads[i].size(), 16, offs[i]);
        write_upload(g.uploads[i], dst);
        bufs[i] = g_vk.frame().ring.buffer;
        st.vertex_bytes += g.uploads[i].size();
    }
    VkDeviceSize ioff = 0;
    if (!g.indices.empty()) memcpy(ring_alloc(g.indices.size() * 4, 4, ioff), g.indices.data(), g.indices.size() * 4);
    st.direct_attrs += g.direct;
    st.converted_attrs += g.converted;

    if (!begin_pass(color, n_color, depth)) {
        skip("render pass refused");
        return;
    }
    for (uint32_t i = 0; i < n_color; i++) color[i]->last_drawn = g_draw_seq;
    if (depth) depth->last_drawn = g_draw_seq;

    // fixed-function state
    const uint32_t cc = regs[kCbColorControl];
    const bool per_mrt = cc >> 7 & 1;
    const uint32_t blend_mask = cc >> 8 & 0xFF;
    for (uint32_t i = 0; i < n_color; i++) {
        d.write_mask[i] = write_mask[i];
        d.blend[i] = regs[kCbBlend0 + (per_mrt ? i : 0)];
        d.blend_on[i] = blend_mask >> i & 1;
        if (d.blend_on[i]) {
            VkFormatProperties fp;
            vkGetPhysicalDeviceFormatProperties(g_vk.pdev, color[i]->img.format, &fp);
            if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)) d.blend_on[i] = false;
        }
    }
    d.has_depth = depth != nullptr;
    d.depth_control = dc;
    d.stencil_masks = regs[kDbStencilRefMask];
    d.cull_mode = (mode & 1 ? VK_CULL_MODE_FRONT_BIT : 0) | (mode & 2 ? VK_CULL_MODE_BACK_BIT : 0);
    if (prim == 0x11) d.cull_mode = 0;  // rectangles: screen-space, their winding the hardware's own
    d.front_cw = mode >> 2 & 1;
    VkPipeline pipe = pipeline(d);
    if (!pipe) {
        skip("pipeline refused");
        return;
    }
    VkCommandBuffer cb = g_vk.cb();
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout(vs.dsl, ps.dsl), 0, 2, sets, 0,
                            nullptr);
    // viewport (LatteRenderTarget_updateViewport), the y flip in the vertex shader keeping the height positive
    const float xs = fbits(regs[kVportXScale]), xo = fbits(regs[kVportXScale + 1]);
    const float ys = fbits(regs[kVportXScale + 2]), yo = fbits(regs[kVportXScale + 3]);
    const float zs = fbits(regs[kVportXScale + 4]), zo = fbits(regs[kVportXScale + 5]);
    VkViewport vp;
    vp.x = xo - xs;
    vp.width = 2 * xs;
    vp.y = ys < 0 ? yo + ys : yo - ys;
    vp.height = ys < 0 ? -2 * ys : 2 * ys;
    if (clip >> 19 & 1) {
        vp.minDepth = zo;
        vp.maxDepth = zo + zs;
    } else {
        vp.minDepth = zo - zs;
        vp.maxDepth = zo + zs;
    }
    vp.minDepth = std::min(std::max(vp.minDepth, 0.0f), 1.0f);
    vp.maxDepth = std::min(std::max(vp.maxDepth, 0.0f), 1.0f);
    if (vp.width <= 0) vp.width = 1;
    if (vp.height <= 0) vp.height = 1;
    vkCmdSetViewport(cb, 0, 1, &vp);
    const uint32_t tl = regs[kScissorTl], br = regs[kScissorBr];
    int32_t sx = tl & 0x7FFF, sy = tl >> 16 & 0x7FFF;
    int32_t ex = std::min<int32_t>(br & 0x7FFF, (int32_t)g_pass.w), ey = std::min<int32_t>(br >> 16 & 0x7FFF, (int32_t)g_pass.h);
    VkRect2D sc{{sx, sy}, {(uint32_t)std::max(0, ex - sx), (uint32_t)std::max(0, ey - sy)}};
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_BIT, regs[kDbStencilRefMask] & 0xFF);
    vkCmdSetStencilReference(cb, VK_STENCIL_FACE_BACK_BIT, regs[kDbStencilRefMaskBf] & 0xFF);
    const float bc[4] = {fbits(regs[kCbBlendRed]), fbits(regs[kCbBlendRed + 1]), fbits(regs[kCbBlendRed + 2]),
                         fbits(regs[kCbBlendRed + 3])};
    vkCmdSetBlendConstants(cb, bc);
    if (!g.uploads.empty()) vkCmdBindVertexBuffers(cb, 0, (uint32_t)g.uploads.size(), bufs, offs);
    if (!g.indices.empty()) {
        vkCmdBindIndexBuffer(cb, g_vk.frame().ring.buffer, ioff, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(cb, (uint32_t)g.indices.size(), g.instance_count, 0, 0, 0);
    } else {
        vkCmdDraw(cb, g.vertex_count, g.instance_count, 0, 0);
    }
    st.drawn++;
}

// ---- clears, copies, scan-out ----
void clear_surface(Surface* s, const float* rgba, float depth, uint32_t stencil, bool color, bool d, bool stc) {
    if (tracing())
        LOG("[render] clear %08X/%u/%ux%u%s depth %.3f stencil %u (%s%s%s), seq %llu", s->addr, s->format, s->img.width,
            s->img.height, s->depth ? " (depth)" : "", depth, stencil, color ? "c" : "", d ? "d" : "", stc ? "s" : "",
            (unsigned long long)g_draw_seq);
    end_pass();
    PassKey k;
    FbKey fk{};
    if (s->depth) {
        // a depth pass takes a stand-in colour attachment (vulkan4xenon's take one to four), neither loaded nor stored
        Surface* stand = surface_get(kStandInBase, 0x1A, s->pitch, s->height, 0, false);
        if (!stand) return;
        k.color[0] = stand->img.format;
        k.n_color = 1;
        k.scratch = 1;
        k.depth = s->img.format;
        fk.views[fk.n++] = stand->img.view;
    } else {
        k.color[0] = s->img.format;
        k.n_color = 1;
    }
    fk.views[fk.n++] = s->img.view;
    k.clear = true;
    fk.rp = render_pass(k);
    fk.w = s->img.width;
    fk.h = s->img.height;
    VkClearValue cvs[2]{};
    VkClearValue& cv = cvs[fk.n - 1];
    if (s->depth) {
        cv.depthStencil = {depth, stencil};
    } else {
        memcpy(cv.color.float32, rgba, 16);
    }
    VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    bi.renderPass = fk.rp;
    bi.framebuffer = fk.rp ? framebuffer(fk) : VK_NULL_HANDLE;
    if (!bi.framebuffer) return;  // refused by the device (logged where it was made)
    bi.renderArea = {{0, 0}, {fk.w, fk.h}};
    bi.clearValueCount = fk.n;
    bi.pClearValues = cvs;
    if (s->depth && !(d && stc)) {
        // part of a depth-stencil surface: clear attachments inside a loading pass
        PassKey lk = k;
        lk.clear = false;
        bi.renderPass = render_pass(lk);
        fk.rp = bi.renderPass;
        bi.framebuffer = fk.rp ? framebuffer(fk) : VK_NULL_HANDLE;
        if (!bi.framebuffer) return;
        bi.clearValueCount = 0;
        vkCmdBeginRenderPass(g_vk.cb(), &bi, VK_SUBPASS_CONTENTS_INLINE);
        VkClearAttachment ca{};
        ca.aspectMask = (d ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (stc ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        ca.clearValue = cv;
        VkClearRect r{{{0, 0}, {fk.w, fk.h}}, 0, 1};
        vkCmdClearAttachments(g_vk.cb(), 1, &ca, 1, &r);
    } else {
        vkCmdBeginRenderPass(g_vk.cb(), &bi, VK_SUBPASS_CONTENTS_INLINE);
    }
    (void)color;
    vkCmdEndRenderPass(g_vk.cb());
    barrier_all(g_vk.cb());
    st.clears++;
}

void ensure_tv() {
    if (g_tv.image) return;
    image_create(g_tv, VK_FORMAT_R8G8B8A8_UNORM, 1280, 720, 1, 1,
                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);  // scan-outs draw into it (draw_copy)
    image_init_layout(g_vk.cb(), g_tv);
    VkClearColorValue c{};
    VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(g_vk.cb(), g_tv.image, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &r);
}

void blit(const Image& src, uint32_t sw, uint32_t sh, const Image& dst, uint32_t dw, uint32_t dh, bool linear) {
    VkImageBlit b{};
    b.srcSubresource = {src.is_depth ? (VkImageAspectFlags)VK_IMAGE_ASPECT_DEPTH_BIT
                                     : (VkImageAspectFlags)VK_IMAGE_ASPECT_COLOR_BIT,
                        0, 0, 1};
    b.srcOffsets[1] = {(int32_t)sw, (int32_t)sh, 1};
    b.dstSubresource = {dst.is_depth ? (VkImageAspectFlags)VK_IMAGE_ASPECT_DEPTH_BIT
                                     : (VkImageAspectFlags)VK_IMAGE_ASPECT_COLOR_BIT,
                        0, 0, 1};
    b.dstOffsets[1] = {(int32_t)dw, (int32_t)dh, 1};
    vkCmdBlitImage(g_vk.cb(), src.image, VK_IMAGE_LAYOUT_GENERAL, dst.image, VK_IMAGE_LAYOUT_GENERAL, 1, &b,
                   linear && !src.is_depth ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
}

// ---- the console's present: the TV image drawn over the swapchain's (vulkan4xenon's take draws alone) ----
struct Present {
    VkRenderPass rp = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    std::vector<VkImageView> views;
    std::vector<VkFramebuffer> fbs;
    bool tried = false;
} g_present;

VkShaderModule module_from(const uint32_t* words, size_t bytes) {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = bytes;
    ci.pCode = words;
    VkShaderModule m = VK_NULL_HANDLE;
    vk_ok("vkCreateShaderModule", vkCreateShaderModule(g_vk.dev, &ci, nullptr, &m));
    return m;
}

// BOTW360_PRESENT_TEST, a display check (off by default): 1 clears each swapchain image to magenta in the present pass
// and draws nothing (the render pass, its resolve and the swap); 2 fills the TV image green before the usual draw of it
// (sampling and the drawn triangle too). A black screen with 1 = the frames never reach the display at all.
int present_test() {
    static const int mode = [] {
        const char* e = switches::get("BOTW360_PRESENT_TEST");
        return e ? atoi(e) : 0;
    }();
    return mode;
}

bool present_setup() {
    if (g_present.pipe) return true;
    if (g_present.tried || !g_vk.swapchain) return false;
    g_present.tried = true;
    VkAttachmentDescription at{};
    at.format = VK_FORMAT_B8G8R8A8_UNORM;
    at.samples = VK_SAMPLE_COUNT_1_BIT;
    at.loadOp = present_test() == 1 ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    at.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    at.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    at.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp{};
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = 1;
    sp.pColorAttachments = &ref;
    VkRenderPassCreateInfo rci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rci.attachmentCount = 1;
    rci.pAttachments = &at;
    rci.subpassCount = 1;
    rci.pSubpasses = &sp;
    if (!vk_ok("vkCreateRenderPass", vkCreateRenderPass(g_vk.dev, &rci, nullptr, &g_present.rp))) return false;
    for (VkImage img : g_vk.sc_images) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = img;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = VK_FORMAT_B8G8R8A8_UNORM;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView v = VK_NULL_HANDLE;
        if (!vk_ok("vkCreateImageView", vkCreateImageView(g_vk.dev, &vi, nullptr, &v))) return false;
        g_present.views.push_back(v);
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass = g_present.rp;
        fi.attachmentCount = 1;
        fi.pAttachments = &v;
        fi.width = g_vk.sc_width;
        fi.height = g_vk.sc_height;
        fi.layers = 1;
        VkFramebuffer fb = VK_NULL_HANDLE;
        if (!vk_ok("vkCreateFramebuffer", vkCreateFramebuffer(g_vk.dev, &fi, nullptr, &fb))) return false;
        g_present.fbs.push_back(fb);
    }
    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 1;
    li.pBindings = &b;
    if (!vk_ok("vkCreateDescriptorSetLayout", vkCreateDescriptorSetLayout(g_vk.dev, &li, nullptr, &g_present.dsl)))
        return false;
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &g_present.dsl;
    if (!vk_ok("vkCreatePipelineLayout", vkCreatePipelineLayout(g_vk.dev, &pli, nullptr, &g_present.layout)))
        return false;
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 0.25f;
    if (!vk_ok("vkCreateSampler", vkCreateSampler(g_vk.dev, &si, nullptr, &g_present.sampler))) return false;
    const VkShaderModule vs = module_from(kPresent_vert, sizeof kPresent_vert),
                         fs = module_from(kPresent_frag, sizeof kPresent_frag);
    if (!vs || !fs) return false;
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs;
    stages[1].pName = "main";
    VkVertexInputBindingDescription vb{0, 32, VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription va[2] = {{0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0},
                                               {2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 16}};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &vb;
    vi.vertexAttributeDescriptionCount = 2;
    vi.pVertexAttributeDescriptions = va;
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkViewport vp{0, 0, (float)g_vk.sc_width, (float)g_vk.sc_height, 0, 1};
    VkRect2D sc{{0, 0}, {g_vk.sc_width, g_vk.sc_height}};
    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vps.viewportCount = 1;
    vps.pViewports = &vp;
    vps.scissorCount = 1;
    vps.pScissors = &sc;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cb{};
    cb.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo bs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    bs.attachmentCount = 1;
    bs.pAttachments = &cb;
    VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    ci.stageCount = 2;
    ci.pStages = stages;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vps;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pDepthStencilState = &ds;
    ci.pColorBlendState = &bs;
    ci.layout = g_present.layout;
    ci.renderPass = g_present.rp;
    if (!vk_ok("vkCreateGraphicsPipelines",
               vkCreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &g_present.pipe))) {
        g_present.pipe = VK_NULL_HANDLE;
        return false;
    }
    LOG("[render] presenting to %zu swapchain images%s", g_present.views.size(),
        present_test() == 1   ? " (test: magenta clears, no draw)"
        : present_test() == 2 ? " (test: the TV filled green)"
                              : "");
    return true;
}

// draws the TV image to the next swapchain image, submits the frame and presents it
bool present_tv() {
    if (!present_setup()) return false;
    end_pass();
    ensure_tv();
    uint32_t index = 0;
    if (!vk_ok("vkAcquireNextImageKHR", vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, UINT64_MAX, VK_NULL_HANDLE,
                                                               VK_NULL_HANDLE, &index)))
        return false;
    static const float kTri[24] = {-1, -1, 0, 1, 0, 0, 0, 0, 3, -1, 0, 1, 2, 0, 0, 0, -1, 3, 0, 1, 0, 2, 0, 0};
    make_room(sizeof kTri + 16, 1, 0, 1);
    g_sets_used++;
    g_images_used++;
    VkDeviceSize off;
    uint8_t* v = ring_alloc(sizeof kTri, 16, off);
    if (!v) return false;
    memcpy(v, kTri, sizeof kTri);
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = g_vk.frame().pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &g_present.dsl;
    VkDescriptorSet set;
    if (!vk_ok("vkAllocateDescriptorSets", vkAllocateDescriptorSets(g_vk.dev, &ai, &set))) return false;
    VkDescriptorImageInfo ii{g_present.sampler, g_tv.view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &ii;
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, nullptr);
    VkCommandBuffer cb = g_vk.cb();
    if (present_test() == 2) {
        const VkClearColorValue green{{0.0f, 1.0f, 0.0f, 1.0f}};
        const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, g_tv.image, VK_IMAGE_LAYOUT_GENERAL, &green, 1, &all);
    }
    VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    bi.renderPass = g_present.rp;
    bi.framebuffer = g_present.fbs[index];
    bi.renderArea = {{0, 0}, {g_vk.sc_width, g_vk.sc_height}};
    VkClearValue magenta{};
    magenta.color = VkClearColorValue{{1.0f, 0.0f, 1.0f, 1.0f}};
    bi.clearValueCount = present_test() == 1 ? 1 : 0;
    bi.pClearValues = &magenta;
    vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
    if (present_test() != 1) {
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_present.pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_present.layout, 0, 1, &set, 0, nullptr);
        VkBuffer buf = g_vk.frame().ring.buffer;
        vkCmdBindVertexBuffers(cb, 0, 1, &buf, &off);
        vkCmdDraw(cb, 3, 1, 0, 0);
    }
    vkCmdEndRenderPass(cb);
    vk_submit_frame();
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.swapchainCount = 1;
    pi.pSwapchains = &g_vk.swapchain;
    pi.pImageIndices = &index;
    return vk_ok("vkQueuePresentKHR", vkQueuePresentKHR(g_vk.queue, &pi));
}

// ---- drawn copies: a source image drawn over a whole colour target, scaled and between formats. vulkan4xenon blits
// only one format to the same at the same size into 8_8_8_8 (command_buffer.c, drawn_blit); the TV scan-out and the
// game's surface copies are scaled or convert, so they draw (on the test host too, which takes the same path).
struct CopyPipe {
    VkRenderPass rp = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
};
struct CopyShared {
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkSampler linear = VK_NULL_HANDLE, nearest = VK_NULL_HANDLE;
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    bool tried = false, ok = false;
    std::map<VkFormat, CopyPipe> pipes;
} g_copy;

bool copy_setup() {
    if (g_copy.tried) return g_copy.ok;
    g_copy.tried = true;
    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 1;
    li.pBindings = &b;
    if (!vk_ok("vkCreateDescriptorSetLayout", vkCreateDescriptorSetLayout(g_vk.dev, &li, nullptr, &g_copy.dsl)))
        return false;
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &g_copy.dsl;
    if (!vk_ok("vkCreatePipelineLayout", vkCreatePipelineLayout(g_vk.dev, &pli, nullptr, &g_copy.layout)))
        return false;
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 0.25f;
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    if (!vk_ok("vkCreateSampler", vkCreateSampler(g_vk.dev, &si, nullptr, &g_copy.linear))) return false;
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    if (!vk_ok("vkCreateSampler", vkCreateSampler(g_vk.dev, &si, nullptr, &g_copy.nearest))) return false;
    g_copy.vs = module_from(kPresent_vert, sizeof kPresent_vert);
    g_copy.fs = module_from(kPresent_frag, sizeof kPresent_frag);
    g_copy.ok = g_copy.vs && g_copy.fs;
    return g_copy.ok;
}

// the render pass and pipeline drawing into a target of this format (a refusal is kept: logged once)
const CopyPipe* copy_pipe(VkFormat format) {
    auto it = g_copy.pipes.find(format);
    if (it != g_copy.pipes.end()) return it->second.pipe ? &it->second : nullptr;
    CopyPipe& p = g_copy.pipes[format];
    VkAttachmentDescription at{};
    at.format = format;
    at.samples = VK_SAMPLE_COUNT_1_BIT;
    at.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;  // all of it is drawn
    at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    at.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    at.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at.initialLayout = at.finalLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_GENERAL};
    VkSubpassDescription sp{};
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = 1;
    sp.pColorAttachments = &ref;
    VkRenderPassCreateInfo rci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rci.attachmentCount = 1;
    rci.pAttachments = &at;
    rci.subpassCount = 1;
    rci.pSubpasses = &sp;
    if (!vk_ok("vkCreateRenderPass (copy)", vkCreateRenderPass(g_vk.dev, &rci, nullptr, &p.rp))) {
        p.rp = VK_NULL_HANDLE;
        return nullptr;
    }
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = g_copy.vs;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = g_copy.fs;
    stages[1].pName = "main";
    VkVertexInputBindingDescription vb{0, 32, VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription va[2] = {{0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0},
                                               {2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 16}};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &vb;
    vi.vertexAttributeDescriptionCount = 2;
    vi.pVertexAttributeDescriptions = va;
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vps.viewportCount = 1;
    vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cb{};
    cb.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo bs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    bs.attachmentCount = 1;
    bs.pAttachments = &cb;
    const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = 2;
    dy.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    ci.stageCount = 2;
    ci.pStages = stages;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vps;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pDepthStencilState = &ds;
    ci.pColorBlendState = &bs;
    ci.pDynamicState = &dy;
    ci.layout = g_copy.layout;
    ci.renderPass = p.rp;
    if (!vk_ok("vkCreateGraphicsPipelines (copy)",
               vkCreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &p.pipe))) {
        p.pipe = VK_NULL_HANDLE;
        return nullptr;
    }
    LOG("[render] drawn copies into format %d ready", (int)format);
    return &p;
}

// draws the top-left sw x sh of src over the whole of dst, a colour target; false where the device can't (depth)
bool draw_copy(const Image& src, uint32_t sw, uint32_t sh, const Image& dst, bool linear) {
    if (src.is_depth || dst.is_depth || !src.width || !src.height || !copy_setup()) return false;
    const CopyPipe* cp = copy_pipe(dst.format);
    if (!cp) return false;
    FbKey fk{};
    fk.rp = cp->rp;
    fk.views[0] = dst.view;
    fk.n = 1;
    fk.w = dst.width;
    fk.h = dst.height;
    end_pass();
    const VkFramebuffer fb = framebuffer(fk);
    if (!fb) return false;
    const float u = 2.0f * (float)sw / (float)src.width, v = 2.0f * (float)sh / (float)src.height;
    const float tri[24] = {-1, -1, 0, 1, 0, 0, 0, 0, 3, -1, 0, 1, u, 0, 0, 0, -1, 3, 0, 1, 0, v, 0, 0};
    make_room(sizeof tri + 16, 1, 0, 1);
    g_sets_used++;
    g_images_used++;
    VkDeviceSize off;
    uint8_t* vtx = ring_alloc(sizeof tri, 16, off);
    if (!vtx) return false;
    memcpy(vtx, tri, sizeof tri);
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = g_vk.frame().pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &g_copy.dsl;
    VkDescriptorSet set;
    if (!vk_ok("vkAllocateDescriptorSets", vkAllocateDescriptorSets(g_vk.dev, &ai, &set))) return false;
    VkDescriptorImageInfo ii{linear ? g_copy.linear : g_copy.nearest, src.view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &ii;
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, nullptr);
    VkCommandBuffer cb = g_vk.cb();
    VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    bi.renderPass = cp->rp;
    bi.framebuffer = fb;
    bi.renderArea = {{0, 0}, {dst.width, dst.height}};
    vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, cp->pipe);
    const VkViewport vp{0, 0, (float)dst.width, (float)dst.height, 0, 1};
    const VkRect2D sc{{0, 0}, {dst.width, dst.height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_copy.layout, 0, 1, &set, 0, nullptr);
    VkBuffer buf = g_vk.frame().ring.buffer;
    vkCmdBindVertexBuffers(cb, 0, 1, &buf, &off);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(cb);
    return true;
}

bool init() {
    if (g_ready || g_failed) return g_ready;
#ifdef __XSDK__
    g_cfg.console = true;
    // vulkan4xenon opens the GPU and the display itself: the status screen lets them go first
    plat::display_release();
    v4x_set_shader_cache((g_user_root + "/shaders").c_str());
    load_known_refused(g_user_root + "/shaders/xsc-" + xsdk_xsc_version());
#endif
    // the per-frame upload ring, one for each frame in flight: GPU memory on the console, where 24 MB each was half the
    // memory left when the fifth candidate's renderer started. A texture larger than what is left goes in parts
    // (textures.cpp); BOTW360_RING_MB sets it.
    const char* ring_mb = switches::get("BOTW360_RING_MB");
    const VkDeviceSize ring_bytes = (VkDeviceSize)(ring_mb ? std::max(2, atoi(ring_mb)) : g_cfg.console ? 8 : 192) << 20;
    if (!vk_open(g_cfg.console, ring_bytes)) {
        g_failed = true;
        LOG("[render] no renderer: Vulkan did not start");
        plat::display_reclaim();
        return false;
    }
    g_ubo_align = std::max<VkDeviceSize>(16, g_vk.props.limits.minUniformBufferOffsetAlignment);
    g_before_transfer = before_transfer;
    g_on_view_gone = forget_view;
    if (g_spirv_dump) {  // the console's present pass, which the test host doesn't draw
        dump_spirv(kPresent_vert, sizeof kPresent_vert, false);
        dump_spirv(kPresent_frag, sizeof kPresent_frag, false);
    }
    if (g_async) start_shader_worker();
    g_ready = true;
    LOG("[render] on: drawing one frame in %u, uniform alignment %llu, shaders %s", g_cfg.every,
        (unsigned long long)g_ubo_align, g_async ? "prepared on a thread of their own" : "made as draws want them");
    return true;
}
}  // namespace

bool renderer_on() {
    static int on = -1;
    if (on < 0) {
#ifdef __XSDK__
        on = !switches::on("BOTW360_NO_RENDER");
        // test runs: BOTW360_RENDER_EVERY=<n> draws one frame in n, as on the test host (in Xenia, whose GPU
        // emulation of the frames' memory traffic takes far longer than the console's GPU, the game then reaches
        // its later scenes in minutes); the console draws every frame
        const char* e = switches::get("BOTW360_RENDER_EVERY");
        g_cfg.every = e ? (uint32_t)atoi(e) : 1;
        g_async = !switches::on("BOTW360_SYNC_SHADERS");
#else
        on = switches::on("BOTW360_RENDER");
        const char* e = switches::get("BOTW360_RENDER_EVERY");
        g_cfg.every = e ? (uint32_t)atoi(e) : 300;
        if (const char* a = switches::get("BOTW360_ASYNC_SHADERS")) {
            g_async = true;
            g_async_delay_ms = (uint32_t)atoi(a);
        }
#endif
        if (!g_cfg.every) g_cfg.every = 1;
        // the console saves frames only when asked (a readback is ~0.35 s of write-combined reads a 720p frame)
        const char* dd = switches::get("BOTW360_RENDER_DUMP");
#ifdef __XSDK__
        g_cfg.dump_every = dd ? (uint32_t)atoi(dd) : 0;
#else
        g_cfg.dump_every = dd ? (uint32_t)atoi(dd) : 1;
#endif
        g_cfg.dump_dir = g_user_root + "/frames";
        g_spirv_dump = on && switches::on("BOTW360_SPIRV_DUMP");
        g_trace = on && switches::on("BOTW360_RENDER_TRACE");
        g_cfg.on = on;
    }
    return on;
}

static void dump_surface(Surface& s, const char* path);

void on_draw(const uint32_t* regs, uint32_t packet, uint32_t p, uint32_t n) {
    if (!(g_recording || g_spirv_dump) || !init()) return;
    g_shaders_only = !g_recording;
    const uint64_t drawn = st.drawn;
    if (g_trace) {
        g_last_skip.clear();
        g_trace_tex.clear();
        g_trace_rt.clear();
    }
    draw(regs, packet, p, n);
    g_shaders_only = false;
    if (tracing()) {
        const uint32_t c0 = regs[kCbColor0Base] & 0xFFFFFF00u;  // the address itself (render_targets)
        static const bool all = switches::get("BOTW360_RENDER_TRACE") && atoi(switches::get("BOTW360_RENDER_TRACE")) >= 2;
        static const bool level3 = switches::get("BOTW360_RENDER_TRACE") && atoi(switches::get("BOTW360_RENDER_TRACE")) >= 3;
        if (level3) {
            // the programs' first bytes, to find their captures (BOTW360_DUMP_SHADERS)
            char e[96];
            const uint8_t* q = regs[kPgmStartPs] ? mem::host(regs[kPgmStartPs] << 8) : nullptr;
            const uint8_t* v = regs[kPgmStartVs] ? mem::host(regs[kPgmStartVs] << 8) : nullptr;
            // the names their captures have (GX2_Shader.cpp capture_shader: FNV-1a 64 of the program, kind in the top byte)
            auto cap = [&](const uint8_t* prog, uint32_t bytes, char kind) {
                uint64_t h = 0xcbf29ce484222325ull;
                for (uint32_t i = 0; prog && i < bytes; i++) h = (h ^ prog[i]) * 0x100000001b3ull;
                return h ^ (uint64_t)kind << 56;
            };
            snprintf(e, sizeof e, " ps p_%016llx vs v_%016llx",
                     (unsigned long long)cap(q, regs[kPgmStartPs + 1] << 3, 'p'),
                     (unsigned long long)cap(v, regs[kPgmStartVs + 1] << 3, 'v'));
            g_trace_tex += e;
        }
        const bool tv = g_tv_addr && (c0 & ~0x7FFu) == (g_tv_addr & ~0x7FFu);
        if (all || tv)
            LOG("[render] draw %llu: %s info %08X mask %X blend %08X cc %08X at %X/%g, ps %08X vs %08X, %s%s",
                (unsigned long long)g_draw_seq, g_trace_rt.c_str(), regs[kCbColor0Info], regs[kCbTargetMask],
                regs[kCbBlend0], regs[kCbColorControl], regs[kSxAlphaTestControl], fbits(regs[kSxAlphaRef]),
                regs[kPgmStartPs] << 8, regs[kPgmStartVs] << 8,
                st.drawn != drawn ? "drawn" : ("left out: " + (g_last_skip.empty() ? std::string("?") : g_last_skip)).c_str(),
                g_trace_tex.c_str());
        // BOTW360_RENDER_TRACE=4: the TV's target after each of its draws
        static const bool steps = switches::get("BOTW360_RENDER_TRACE") && atoi(switches::get("BOTW360_RENDER_TRACE")) >= 4;
        if (steps && tv && st.drawn != drawn && g_pass.n_color) {
            Surface* s = g_pass.color[0];
            end_pass();
            char path[512];
            snprintf(path, sizeof path, "%s/step_%06llu_%llu_%08X_%03X.png", g_cfg.dump_dir.c_str(),
                     (unsigned long long)g_swaps, (unsigned long long)g_draw_seq, s->addr, s->format);
            dump_surface(*s, path);
        }
    }
}

void on_clear(uint32_t p, uint32_t n) {
    if (!g_recording || !init() || n < 23) return;
    auto rd = [&](uint32_t i) { return mem::r32(p + 4 * i); };
    const uint32_t mask = rd(0);
    if (mask & 1) {
        uint32_t addr = rd(1);
        const uint32_t format = rd(2), tile = rd(3), pitch = rd(6), height = rd(5);
        if (Latte::TM_IsMacroTiled((Latte::E_HWTILEMODE)tile)) addr &= ~0x700u;
        if (addr && pitch && height) {
            Surface* s = surface_get(addr, format, pitch, height, rd(7), false);
            const float c[4] = {(float)rd(17) / 255.0f, (float)rd(18) / 255.0f, (float)rd(19) / 255.0f,
                                (float)rd(20) / 255.0f};
            if (s) clear_surface(s, c, 0, 0, true, false, false);
        }
    }
    if (mask & 6) {
        uint32_t addr = rd(9);
        const uint32_t tile = rd(11), height = rd(13), pitch = rd(14);
        if (Latte::TM_IsMacroTiled((Latte::E_HWTILEMODE)tile)) addr &= ~0x700u;
        if (addr && pitch && height) {
            Surface* s = surface_get(addr, 0, pitch, height, rd(15), true);
            if (s) clear_surface(s, nullptr, fbits(rd(21)), rd(22) & 0xFF, false, mask & 2, mask & 4);
        }
    }
}

void on_surface_sync(uint32_t p, uint32_t n) {
    if (!tracing() || n < 3) return;
    // (trace) a colour or depth buffer action on a range: the game making what the GPU drew there visible to the CPU
    const uint32_t cntl = mem::r32(p), units = mem::r32(p + 4), base = mem::r32(p + 8) << 8;
    const uint32_t cb = (uint32_t)Latte::E_COHER_CNTL::CB_ACTION_ENA, db = (uint32_t)Latte::E_COHER_CNTL::DB_ACTION_ENA;
    if (!(cntl & (cb | db)) || units >= 0x00FFFFFFu) return;
    LOG("[render] sync %08X..%08X cntl %08X, draw %llu", base, base + units * 256, cntl, (unsigned long long)g_draw_seq);
}

void on_copy_surface(uint32_t p, uint32_t n) {
    if (!g_recording || !init() || n < 22) return;
    auto rd = [&](uint32_t i) { return mem::r32(p + 4 * i); };
    // src at 4.., dst at 13..: address, swizzle, format, pitch, height, slice, dim, tile mode, aa
    uint32_t saddr = rd(4), daddr = rd(13);
    if (Latte::TM_IsMacroTiled((Latte::E_HWTILEMODE)rd(11))) saddr &= ~0x700u;
    if (Latte::TM_IsMacroTiled((Latte::E_HWTILEMODE)rd(20))) daddr &= ~0x700u;
    Surface* src = surface_find(saddr, rd(6));
    if (!src || !daddr) return;  // copies of textures from memory: not yet
    const uint32_t dfmt = rd(15), dpitch = rd(16), dheight = rd(17);
    const bool depth = src->depth;
    Surface* dst = surface_get(daddr, depth ? src->format : dfmt, dpitch, dheight, rd(18), depth);
    if (!dst || dst == src) return;
    end_pass();
    if (!draw_copy(src->img, src->img.width, src->img.height, dst->img, true))
        blit(src->img, src->img.width, src->img.height, dst->img, dst->img.width, dst->img.height, true);
    barrier_all(g_vk.cb());
    dst->last_drawn = ++g_draw_seq;
    st.copies++;
}

void on_scanout(uint32_t p, uint32_t n) {
    if (!g_recording || !init() || n < 9) return;
    uint32_t addr = mem::r32(p);
    const uint32_t tile = mem::r32(p + 16), target = mem::r32(p + 32);
    if (Latte::TM_IsMacroTiled((Latte::E_HWTILEMODE)tile)) addr &= ~0x700u;
    Surface* s = target == 1 ? surface_find(addr, mem::r32(p + 28)) : nullptr;
    if (g_trace) {
        static int traced = 0;
        if (traced++ < 16)
            LOG("[render] scanout %08X %ux%u pitch %u tile %u swizzle %08X slice %u format %03X target %u: %s",
                mem::r32(p), mem::r32(p + 4), mem::r32(p + 8), mem::r32(p + 12), tile, mem::r32(p + 20),
                mem::r32(p + 24), mem::r32(p + 28), target,
                s ? ("surface " + std::to_string(s->img.width) + "x" + std::to_string(s->img.height) + " format " +
                     std::to_string(s->format) + (s->last_drawn > g_frame_seq0 ? ", drawn this frame" : ", not drawn"))
                        .c_str()
                  : "no surface");
    }
    if (target != 1) return;  // the TV alone (GX2_SCAN_TARGET_TV)
    g_tv_addr = addr;
    if (!s) {
        skip("scanout: no colour buffer drawn at its address");
        return;
    }
    if (!s) return;
    end_pass();
    ensure_tv();
    const uint32_t w = mem::r32(p + 4), h = mem::r32(p + 8);
    if (!draw_copy(s->img, std::min(w, s->img.width), std::min(h, s->img.height), g_tv, true))
        blit(s->img, std::min(w, s->img.width), std::min(h, s->img.height), g_tv, 1280, 720, true);
    barrier_all(g_vk.cb());
    st.scanouts++;
}

// each colour target drawn this frame, through an RGBA8 copy, as frames/surf_<swap>_<addr>_<format>.png
// (trace) a colour surface as an 8-bit PNG, once this frame's commands have run
static void dump_surface(Surface& s, const char* path) {
    Image tmp;
    if (!image_create(tmp, VK_FORMAT_R8G8B8A8_UNORM, s.img.width, s.img.height, 1, 1,
                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        return;
    image_init_layout(g_vk.cb(), tmp);
    barrier_all(g_vk.cb());
    blit(s.img, s.img.width, s.img.height, tmp, tmp.width, tmp.height, false);
    png_dump_later(tmp, path);
    image_free_later(tmp);
}

static void trace_surfaces() {
    surfaces_visit(
        [](Surface& s, void*) {
            if (s.last_drawn <= g_frame_seq0 || !s.img.image || s.addr >= 0xFFF00000u) return;
            // single-channel floats and depth: their values (a PNG clips them to 0..1)
            if (s.depth || s.img.format == VK_FORMAT_R32_SFLOAT) {
                char label[96];
                snprintf(label, sizeof label, "%08X/%03X/%ux%u%s", s.addr, s.format, s.img.width, s.img.height,
                         s.depth ? " depth" : "");
                stats_later(s.img, s.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, label);
                if (s.depth) return;
            }
            char path[512];
            snprintf(path, sizeof path, "%s/surf_%06llu_%08X_%03X_%ux%u.png", g_cfg.dump_dir.c_str(),
                     (unsigned long long)g_swaps, s.addr, s.format, s.img.width, s.img.height);
            dump_surface(s, path);
        },
        nullptr);
}

static void report_now() {
    for (auto& s : g_skips) LOG("[render] skipped x%llu: %s", (unsigned long long)s.second, s.first.c_str());
    for (auto& s : g_cpu_why)
        LOG("[render] attributes converted on the CPU x%llu: %s", (unsigned long long)s.second, s.first.c_str());
    LOG("[render] %zu shaders (%zu modules), %zu pipelines, %zu render passes, %zu framebuffers, %llu frames drawn",
        g_shaders.size(), g_modules.size(), g_pipelines.size(), g_passes.size(), g_fbs.size(),
        (unsigned long long)g_drawn_frames);
    if (g_async) {
        size_t queued;
        {
            std::lock_guard<std::mutex> l(g_job_lock);
            queued = g_jobs.size();
        }
        LOG("[render] shaders prepared %u, refused %u, queued %zu", g_prepared.load(), g_refused.load(), queued);
#ifdef __XSDK__
        const V4xShaderCounts c = v4x_shader_counts();
        LOG("[render] vulkan4xenon: %u shaders compiled here, %u read from the cache", c.compiled, c.read);
#endif
    }
    textures_report();
}

namespace {
std::atomic<uint64_t> g_ft[FT_COUNT];
uint64_t g_ft_last_swap = 0;
uint64_t g_ft_frames = 0;
}  // namespace

bool frame_times_on() {
    static const uint32_t every =
        switches::get("BOTW360_FRAME_TIMES") ? (uint32_t)atoi(switches::get("BOTW360_FRAME_TIMES")) : 0;
    return every != 0;
}

uint64_t frame_time_now_us() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void frame_time_add(FrameTime kind, uint64_t us) { g_ft[kind] += us; }

// the swap's line: the time since the swap before, split into the waits counted above and the rest (the GPU
// thread's own work: the command stream, the renderer, shader and texture preparation done in line)
static void frame_times_log(uint64_t present_us, uint64_t submit_us, uint64_t draws, uint64_t waiting) {
    static const uint32_t every = (uint32_t)atoi(switches::get("BOTW360_FRAME_TIMES"));
    const uint64_t now = frame_time_now_us();
    g_ft[FT_PRESENT] += present_us;
    g_ft[FT_SUBMIT] += submit_us;
    g_ft_frames++;
    if (g_ft_frames % every) return;
    uint64_t v[FT_COUNT], waits = 0;
    for (int i = 0; i < FT_COUNT; i++) waits += v[i] = g_ft[i].exchange(0);
    const uint64_t span = g_ft_last_swap ? now - g_ft_last_swap : 0;
    g_ft_last_swap = now;
    const auto ms = [](uint64_t us) { return (double)us / 1000.0; };
    LOG("[frames] %llu swaps to %llu: %.1f ms a swap; a swap's waits: commands %.1f, reg_mem %.1f, semaphore %.1f, "
        "flip %.1f, present %.1f, submit %.1f, fence %.1f, flushes %.1f; the rest %.1f; last frame %llu draws, %llu "
        "waiting on shaders",
        (unsigned long long)every, (unsigned long long)g_swaps, ms(span) / every, ms(v[FT_IDLE]) / every,
        ms(v[FT_REG_MEM]) / every, ms(v[FT_SEM]) / every, ms(v[FT_FLIP]) / every, ms(v[FT_PRESENT]) / every,
        ms(v[FT_SUBMIT]) / every, ms(v[FT_FENCE]) / every, ms(v[FT_FLUSH]) / every,
        span > waits ? ms(span - waits) / every : 0.0, (unsigned long long)draws, (unsigned long long)waiting);
}

void on_swap() {
    g_swaps++;
    if (!renderer_on()) return;
    if (g_ready && g_report_wanted.exchange(false)) report_now();
    if (g_recording && g_ready) {
        end_pass();
        g_drawn_frames++;
        const uint64_t tp = frame_times_on() ? frame_time_now_us() : 0;
        if (g_cfg.console) present_tv();
        const uint64_t present_us = tp ? frame_time_now_us() - tp : 0;
        bool dumped = false;
        if (g_tv.image && g_dump_frame) {
            dumped = true;
            mkdir(g_cfg.dump_dir.c_str(), 0755);
            char path[512];
            snprintf(path, sizeof path, "%s/frame_%06llu.png", g_cfg.dump_dir.c_str(), (unsigned long long)g_swaps);
            png_dump_later(g_tv, path);
            if (g_trace) trace_surfaces();
        }
        const uint64_t ts = tp ? frame_time_now_us() : 0;
        vk_submit_frame();
        if (tp) frame_times_log(present_us, frame_time_now_us() - ts, st.draws, st.waiting);
        if (dumped) vk_wait_idle();  // the test host: written now, not when this frame's slot comes round again
        g_frame_id++;
        images_trim(g_frame_id);
        // the console logs one frame in 600 (log writes share the USB with the game's reads)
        if (!g_cfg.console || g_drawn_frames % 600 == 1) {
        LOG("[render] frame %llu drawn: %llu of %llu draws, %llu passes, %llu pipelines, %llu clears, %llu copies, "
            "%llu flushes, %llu MB of vertices (%llu attributes read straight, %llu converted), %llu waiting on shaders",
            (unsigned long long)g_swaps, (unsigned long long)st.drawn, (unsigned long long)st.draws,
            (unsigned long long)st.passes, (unsigned long long)st.pipelines, (unsigned long long)st.clears,
            (unsigned long long)st.copies, (unsigned long long)st.flushes,
            (unsigned long long)(st.vertex_bytes >> 20), (unsigned long long)st.direct_attrs,
            (unsigned long long)st.converted_attrs, (unsigned long long)st.waiting);
        textures_report();
        }
        st = Stats();
    }
    // the test host draws one frame in every, or with BOTW360_RENDER_RUN=k the k frames up to it (results the game
    // reads back from the GPU reach the frames after)
    static const uint32_t run = switches::get("BOTW360_RENDER_RUN") ? (uint32_t)atoi(switches::get("BOTW360_RENDER_RUN")) : 1;
    const uint32_t m = (uint32_t)(g_swaps % g_cfg.every);
    g_recording = g_cfg.on && (m == 0 || (run > 1 && m + run > g_cfg.every));
    // saved (and traced): with a run its last frame, else one drawn frame in dump_every
    g_dump_frame = g_recording && (run > 1 ? m == 0 && g_swaps : g_cfg.dump_every && (g_drawn_frames + 1) % g_cfg.dump_every == 0);
    if (g_recording && init()) frame_begin();
}

void renderer_report() { g_report_wanted = true; }
}  // namespace latte::render
