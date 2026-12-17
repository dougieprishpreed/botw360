// Host test driver for the Latte shader translator (runtime/src/latte/shader).
//
//   latte2spv <dir of captured shaders> [--out <dir>] [--only <name>] [--every <n>] [--dis] [--xsc] [--show <reason>]
//   --every n takes every n-th shader by name, a sample for a quick census.
//
// Captures come from the test host (BOTW360_DUMP_SHADERS=1, runtime/src/gx2/GX2_Shader.cpp): <v|p|g>_<hash>.bin =
// big-endian header size and program size, the GX2 shader header, the program. Built in WSL by
// tools/shaders/build_latte2spv.sh.
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <map>
#include <string>
#include <vector>

#ifdef LATTE2SPV_XSC
#include <xsdk/xsc.h>
#endif

#include "../../runtime/src/latte/shader/r700.h"
#include "../../runtime/src/latte/shader/translate.h"

using namespace latte;

namespace {
bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    out.resize((size_t)n);
    bool ok = fread(out.data(), 1, (size_t)n, f) == (size_t)n;
    fclose(f);
    return ok;
}
uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

void dis(const r700::Program& p) {
    static const char* chan = "xyzw";
    for (size_t i = 0; i < p.cf.size(); i++) {
        const r700::Cf& c = p.cf[i];
        printf("%02zu %s", i, r700::cf_name(c));
        if (c.alu || c.inst == r700::CF_TEX || c.inst == r700::CF_VTX) printf(" @%u x%u", c.addr, c.count);
        else if (c.inst == r700::CF_EXPORT || c.inst == r700::CF_EXPORT_DONE)
            printf(" type %u base %u R%u burst %u", c.exp_type, c.array_base, c.rw_gpr, c.burst);
        else printf(" @%u pop %u const %u", c.addr, c.pop_count, c.cf_const);
        printf("%s\n", c.end ? " END" : "");
        for (const r700::Group& g : c.groups) {
            for (const r700::Alu& a : g.alu) {
                printf("    %c: %s R%u.%c%s", "xyzwt"[a.unit], a.op3 ? r700::op3_name((uint8_t)a.op) : r700::op2_name(a.op),
                       a.dst_gpr, chan[a.dst_chan], a.write ? "" : " (no write)");
                for (int s = 0; s < a.nsrc; s++) printf(", %s%u.%c", a.src[s].neg ? "-" : "", a.src[s].sel, chan[a.src[s].chan]);
                printf("\n");
            }
            printf("\n");
        }
        for (const r700::Fetch& f : c.fetches)
            printf("    %s R%u <- R%u t%u s%u\n", r700::fetch_name(f.op), f.dst_gpr, f.src_gpr, f.resource, f.sampler);
    }
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "latte2spv <dir> [--out <dir>] [--only <name>] [--dis]\n");
        return 2;
    }
    std::string dir = argv[1], out, only;
    bool want_dis = false, want_xsc = false;
    int every = 1;
    std::string show;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
        else if (!strcmp(argv[i], "--every") && i + 1 < argc) every = atoi(argv[++i]) > 0 ? atoi(argv[i]) : 1;
        else if (!strcmp(argv[i], "--dis")) want_dis = true;
        else if (!strcmp(argv[i], "--xsc")) want_xsc = true;
        else if (!strcmp(argv[i], "--show") && i + 1 < argc) show = argv[++i];
    }
    DIR* d = opendir(dir.c_str());
    if (!d) {
        fprintf(stderr, "cannot open %s\n", dir.c_str());
        return 1;
    }
    std::vector<std::string> names;
    while (dirent* e = readdir(d)) {
        std::string n = e->d_name;
        if (n.size() > 4 && n.substr(n.size() - 4) == ".bin" && (only.empty() || n.find(only) != std::string::npos))
            names.push_back(n);
    }
    closedir(d);
    std::sort(names.begin(), names.end());
    if (every > 1) {
        std::vector<std::string> kept;
        for (size_t i = 0; i < names.size(); i += (size_t)every) kept.push_back(names[i]);
        names.swap(kept);
    }
    std::map<std::string, int> decode_errors, translate_errors, xsc_errors;
    std::map<std::string, std::string> example;
    int total = 0, decoded = 0, translated = 0, compiled = 0;
    uint64_t approx_int = 0, approx_or = 0, kills = 0, dropped_mrt = 0, dropped_stream = 0;
    std::vector<int> consts;
    std::vector<double> xsc_ms;
    double slowest_ms = 0;
    int fallbacks = 0;
    std::string slowest;
    for (const std::string& n : names) {
        std::vector<uint8_t> b;
        if (!read_file(dir + "/" + n, b) || b.size() < 8) continue;
        const uint32_t hsize = be32(b.data()), psize = be32(b.data() + 4);
        if (8 + (size_t)hsize + psize > b.size()) continue;
        total++;
        r700::Program p;
        if (!r700::decode(b.data() + 8 + hsize, psize, p)) {
            decode_errors[p.error]++;
            continue;
        }
        decoded++;
        if (want_dis) dis(p);
        shader::Interface iface;
        iface.kind = n[0] == 'v' ? shader::Stage::Vertex : n[0] == 'p' ? shader::Stage::Pixel : shader::Stage::Geometry;
        if (!shader::interface_from_gx2_header(iface, b.data() + 8, hsize)) {
            translate_errors["the GX2 header"]++;
            continue;
        }
        shader::Result r;
        if (!shader::translate(p, iface, r)) {
            translate_errors[r.error]++;
            if (!example.count(r.error)) example[r.error] = n;
            if (!show.empty() && r.error.find(show) != std::string::npos) {
                printf("== %s: %s at %s\n", n.c_str(), r.error.c_str(), r.where.c_str());
                dis(p);
            }
            continue;
        }
        translated++;
        approx_int += r.int_read_as_float;
        approx_or += r.or_as_add;
        kills += r.kills;
        dropped_mrt += r.dropped_mrt ? 1 : 0;
        dropped_stream += r.dropped_stream ? 1 : 0;
        int nconst = 0;
        for (int b = 0; b < 16; b++) nconst += r.block_vec4s[b] + r.int_block_vec4s[b];
        consts.push_back(nconst);
#ifdef LATTE2SPV_XSC
        if (want_xsc) {
            XsdkXscOptions o;
            xsdk_xsc_default_options(&o);
            o.pixel_registers = 64;
            o.vertex_registers = 64;
            if (getenv("XSC_REGS")) o.pixel_registers = o.vertex_registers = (uint32_t)atoi(getenv("XSC_REGS"));
            if (getenv("XSC_NOGROUP")) o.group_fetches = false;
            o.optimize = !getenv("XSC_NOOPT");  // off by default; on, values pack into register components
            XsdkXscShader xs;
            memset(&xs, 0, sizeof xs);
            timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            XsdkXscStatus st = xsdk_xsc_compile(r.spirv.data(), r.spirv.size(), &o, &xs);
            // over the registers with the optimiser on: its rewrites can stretch live ranges, so try without
            if (st == XSDK_XSC_REGISTERS && o.optimize && !getenv("XSC_NOFALLBACK")) {
                xsdk_xsc_free(&xs);
                memset(&xs, 0, sizeof xs);
                o.optimize = false;
                st = xsdk_xsc_compile(r.spirv.data(), r.spirv.size(), &o, &xs);
                if (st == XSDK_XSC_OK) fallbacks++;
            }
            clock_gettime(CLOCK_MONOTONIC, &t1);
            const double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
            xsc_ms.push_back(ms);
            if (ms > slowest_ms) {
                slowest_ms = ms;
                slowest = n;
            }
            if (st == XSDK_XSC_OK) {
                compiled++;
                if (!out.empty()) {
                    std::string path = out + "/" + n.substr(0, n.size() - 4) + ".xsc";
                    if (FILE* f = fopen(path.c_str(), "wb")) {
                        fwrite(xs.container, 1, xs.container_bytes, f);
                        fclose(f);
                    }
                }
            } else {
                std::string m = xs.message;
                // fold numbers so reasons group
                std::string k;
                for (size_t q = 0; q < m.size(); q++) {
                    if (isdigit((unsigned char)m[q])) {
                        if (k.empty() || k.back() != '#') k += '#';
                    } else {
                        k += m[q];
                    }
                }
                k = std::to_string((int)st) + ": " + k;
                if (st == XSDK_XSC_REGISTERS && getenv("REGS"))
                    printf("regs %s: R700 %u GPRs, %s\n", n.c_str(), be32(b.data() + 8) & 0xFF, xs.message);
                xsc_errors[k]++;
                if (!example.count(k)) example[k] = n;
                if (!show.empty() && k.find(show) != std::string::npos) {
                    printf("== %s: %s\n", n.c_str(), xs.message);
                    dis(p);
                }
            }
            xsdk_xsc_free(&xs);
        }
#else
        (void)want_xsc;
#endif
        if (!out.empty()) {
            std::string path = out + "/" + n.substr(0, n.size() - 4) + ".spv";
            if (FILE* f = fopen(path.c_str(), "wb")) {
                fwrite(r.spirv.data(), 4, r.spirv.size(), f);
                fclose(f);
            }
        }
    }
    printf("%d shaders: %d decoded, %d translated, %d compiled by xsc (%d without its optimiser)\n", total, decoded,
           translated, compiled, fallbacks);
    if (!xsc_ms.empty()) {
        std::sort(xsc_ms.begin(), xsc_ms.end());
        double sum = 0;
        for (double v : xsc_ms) sum += v;
        printf("xsc time: total %.1f s, median %.1f ms, 90%% %.1f ms, slowest %.0f ms (%s)\n", sum / 1e3,
               xsc_ms[xsc_ms.size() / 2], xsc_ms[xsc_ms.size() * 9 / 10], slowest_ms, slowest.c_str());
    }
    printf("approximations: %llu integer reads as floats, %llu ORs as adds; %llu shaders kill\n",
           (unsigned long long)approx_int, (unsigned long long)approx_or, (unsigned long long)kills);
    printf("left out: %llu shaders' colour targets 4-7, %llu shaders' stream-out\n", (unsigned long long)dropped_mrt,
           (unsigned long long)dropped_stream);
    if (!consts.empty()) {
        std::sort(consts.begin(), consts.end());
        printf("uniform vec4s declared: median %d, 90%% %d, max %d\n", consts[consts.size() / 2],
               consts[consts.size() * 9 / 10], consts.back());
    }
    if (!decode_errors.empty()) printf("decode errors:\n");
    for (auto& e : decode_errors) printf("  %5d  %s\n", e.second, e.first.c_str());
    std::vector<std::pair<int, std::string>> te;
    for (auto& e : translate_errors) te.push_back({e.second, e.first});
    std::sort(te.rbegin(), te.rend());
    if (!te.empty()) printf("translation refused:\n");
    for (size_t i = 0; i < te.size() && i < 40; i++)
        printf("  %5d  %s  (%s)\n", te[i].first, te[i].second.c_str(), example[te[i].second].c_str());
    std::vector<std::pair<int, std::string>> xe;
    for (auto& e : xsc_errors) xe.push_back({e.second, e.first});
    std::sort(xe.rbegin(), xe.rend());
    if (!xe.empty()) printf("xsc refused:\n");
    for (size_t i = 0; i < xe.size() && i < 40; i++)
        printf("  %5d  %s  (%s)\n", xe[i].first, xe[i].second.c_str(), example[xe[i].second].c_str());
    return 0;
}
