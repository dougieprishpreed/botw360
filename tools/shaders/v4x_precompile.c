// v4x_precompile: the console's shader cache, compiled on the PC.
//
//   v4x_precompile <dir of .spv> <cache dir> [--threads n] [--force]
//
// vulkan4xenon compiles each SPIR-V module with xost when the title makes it, and keeps what it compiled in the folder
// v4x_set_shader_cache names, under xsc-<xost's version> (vulkan4xenon:src/shader.c). Compiling there costs from
// milliseconds to minutes a shader on the Xenon; this writes the same files on the PC, from the modules the test host
// saved with BOTW360_SPIRV_DUMP (<user>/spirv/<hash>-<bytes>[-i].spv), with xost built from the same sources as the
// console's (tools/xsdk/fetch_deps.sh builds both), so the console reads them instead.
//
// Each file is vulkan4xenon's CacheHeader, then the shader's container, literals, resources and clip planes as its
// allocation holds them, in the console's byte order; shader_from and layer_takes there are mirrored here. As on the
// console (tools/xsdk/v4x-patches/0001), a program over the registers optimised is compiled as written.
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <dirent.h>
#include <time.h>

#include "vulkan4xenon.h"
#include "xsdk/xsc.h"

enum {
    CACHE_MAGIC = 0x56345853,  // "V4XS"
    CACHE_LAYOUT = 4,
    MAX_RESOURCE_INDEX = 0xFF,
    MAX_RESOURCE_REGISTER = 0xFFFF,
    LOOP_CONSTANTS = 32,        // xsdk:include/xsdk/gpu.h, XSDK_LOOP_CONSTANTS
    MAX_LOOP_PASSES = 255,      // vulkan4xenon:src/objects.h, V4X_MAX_LOOP_PASSES
};

// The console's layouts, which the host's match for these types.
_Static_assert(sizeof(V4xShaderLiteral) == 20, "V4xShaderLiteral");
_Static_assert(sizeof(V4xShaderResource) == 16, "V4xShaderResource");
_Static_assert(sizeof(V4xShaderClipPlane) == 4, "V4xShaderClipPlane");

typedef struct {
    uint8_t* bytes;
    size_t size, capacity;
} Out;

static void put(Out* o, const void* p, size_t n) {
    if (o->size + n > o->capacity) {
        o->capacity = (o->size + n) * 2;
        o->bytes = realloc(o->bytes, o->capacity);
    }
    memcpy(o->bytes + o->size, p, n);
    o->size += n;
}
static void u8(Out* o, uint8_t v) { put(o, &v, 1); }
static void u16(Out* o, uint16_t v) {
    const uint8_t b[2] = {(uint8_t)(v >> 8), (uint8_t)v};
    put(o, b, 2);
}
static void u32(Out* o, uint32_t v) {
    const uint8_t b[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
    put(o, b, 4);
}
static void u64(Out* o, uint64_t v) {
    u32(o, (uint32_t)(v >> 32));
    u32(o, (uint32_t)v);
}
static void f32(Out* o, float f) {
    uint32_t v;
    memcpy(&v, &f, 4);
    u32(o, v);
}

static uint64_t spirv_hash(const uint32_t* code, uint32_t size_bytes) {
    uint64_t hash = 0xCBF29CE484222325ull;
    for (uint32_t i = 0; i < size_bytes / 4; i++)
        for (uint32_t shift = 0; shift < 32; shift += 8) {
            hash ^= code[i] >> shift & 0xFF;
            hash *= 0x100000001B3ull;
        }
    return hash;
}

static uint8_t resource_kind(XsdkXscResourceKind kind) {
    switch (kind) {
        case XSDK_XSC_PUSH_CONSTANTS: return V4X_RESOURCE_PUSH_CONSTANTS;
        case XSDK_XSC_UNIFORM_BUFFER: return V4X_RESOURCE_UNIFORM_BUFFER;
        case XSDK_XSC_COMPARISON: return V4X_RESOURCE_COMPARISON;
        case XSDK_XSC_INSTANCE: return V4X_RESOURCE_INSTANCE;
        case XSDK_XSC_VERTEX_BASE: return V4X_RESOURCE_VERTEX_BASE;
        default: return V4X_RESOURCE_SAMPLER;
    }
}

// vulkan4xenon:src/shader.c, layer_takes
static bool layer_takes(const XsdkXscShader* c) {
    for (size_t i = 0; i < c->need_count; i++) {
        const XsdkXscNeed* n = &c->needs[i];
        const bool loop = n->kind == XSDK_XSC_BLOCK_LOOP && n->block != XSDK_XSC_SAMPLER && n->set <= MAX_RESOURCE_INDEX &&
                          n->binding <= MAX_RESOURCE_INDEX && n->offset_bytes <= MAX_RESOURCE_REGISTER &&
                          n->reg < LOOP_CONSTANTS;
        const bool fixed = n->kind == XSDK_XSC_FIXED_LOOP && n->regs <= MAX_LOOP_PASSES && n->reg < LOOP_CONSTANTS;
        const bool plane = n->kind == XSDK_XSC_CLIP_PLANE && n->reg <= MAX_RESOURCE_REGISTER;
        if (n->kind != XSDK_XSC_LITERAL && !loop && !fixed && !plane) return false;
    }
    for (size_t i = 0; i < c->resource_count; i++) {
        const XsdkXscResource* r = &c->resources[i];
        if (r->set > MAX_RESOURCE_INDEX || r->binding > MAX_RESOURCE_INDEX || r->reg > MAX_RESOURCE_REGISTER ||
            r->regs > MAX_RESOURCE_REGISTER)
            return false;
    }
    return true;
}

static uint32_t needs_of(const XsdkXscShader* c, XsdkXscNeedKind kind) {
    uint32_t n = 0;
    for (size_t i = 0; i < c->need_count; i++) n += c->needs[i].kind == kind;
    return n;
}

static void resource(Out* o, uint8_t kind, uint8_t set, uint8_t binding, uint16_t first, uint16_t count, int32_t start,
                     int32_t step) {
    u8(o, kind);
    u8(o, set);
    u8(o, binding);
    u8(o, 0);
    u16(o, first);
    u16(o, count);
    u32(o, (uint32_t)start);
    u32(o, (uint32_t)step);
}

// vulkan4xenon:src/shader.c, shader_from then keep_on_disk
static void cache_file(Out* o, const XsdkXscShader* c, uint64_t hash, uint32_t size_bytes, bool instanced) {
    const uint32_t literals = needs_of(c, XSDK_XSC_LITERAL);
    const uint32_t resources =
        (uint32_t)c->resource_count + needs_of(c, XSDK_XSC_BLOCK_LOOP) + needs_of(c, XSDK_XSC_FIXED_LOOP);
    const uint32_t planes = needs_of(c, XSDK_XSC_CLIP_PLANE);
    u32(o, CACHE_MAGIC);
    u32(o, CACHE_LAYOUT);
    u64(o, hash);
    u32(o, size_bytes);
    u32(o, (uint32_t)c->container_bytes);
    u32(o, literals);
    u32(o, resources);
    u32(o, planes);
    u32(o, instanced);
    put(o, c->container, c->container_bytes);  // xost writes it in the console's order already
    for (size_t pad = c->container_bytes; pad % 4; pad++) u8(o, 0);
    for (size_t i = 0; i < c->need_count; i++) {
        const XsdkXscNeed* n = &c->needs[i];
        if (n->kind == XSDK_XSC_BLOCK_LOOP || n->kind == XSDK_XSC_FIXED_LOOP || n->kind == XSDK_XSC_CLIP_PLANE) continue;
        u32(o, n->reg);
        for (int k = 0; k < 4; k++) f32(o, (float)n->value[k]);
    }
    for (size_t i = 0; i < c->resource_count; i++) {
        const XsdkXscResource* r = &c->resources[i];
        resource(o, resource_kind(r->kind), (uint8_t)r->set, (uint8_t)r->binding, (uint16_t)r->reg, (uint16_t)r->regs,
                 0, 0);
    }
    for (size_t i = 0; i < c->need_count; i++) {
        const XsdkXscNeed* n = &c->needs[i];
        if (n->kind == XSDK_XSC_BLOCK_LOOP)
            resource(o, n->block == XSDK_XSC_PUSH_CONSTANTS ? V4X_RESOURCE_PUSH_LOOP : V4X_RESOURCE_UNIFORM_LOOP,
                     (uint8_t)n->set, (uint8_t)n->binding, (uint16_t)n->offset_bytes, (uint16_t)n->reg, n->start,
                     n->step);
        else if (n->kind == XSDK_XSC_FIXED_LOOP)
            resource(o, V4X_RESOURCE_FIXED_LOOP, 0, 0, (uint16_t)n->regs, (uint16_t)n->reg, 0, 0);
    }
    for (size_t i = 0; i < c->need_count; i++) {
        const XsdkXscNeed* n = &c->needs[i];
        if (n->kind != XSDK_XSC_CLIP_PLANE) continue;
        u16(o, (uint16_t)n->reg);
        u8(o, (uint8_t)n->regs);
        u8(o, 0);
    }
}

static char** g_names;
static size_t g_count;
static atomic_size_t g_next;
static const char *g_in, *g_folder;
static bool g_force;
static atomic_int g_done, g_cached, g_plain, g_failed, g_refused;
static pthread_mutex_t g_print = PTHREAD_MUTEX_INITIALIZER;
static double g_slowest_ms;
static char g_slowest[64];
static FILE* g_refused_list;  // <folder>/refused.txt: the console's renderer prepares none of these
static char** g_known_refused;  // listed there by an earlier run, sorted
static size_t g_known_refused_count;

static int by_name(const void* a, const void* b);

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static uint32_t* read_file(const char* path, uint32_t* bytes) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint32_t* p = n > 0 && n % 4 == 0 ? malloc((size_t)n) : NULL;
    if (p && fread(p, 1, (size_t)n, f) != (size_t)n) {
        free(p);
        p = NULL;
    }
    fclose(f);
    *bytes = (uint32_t)n;
    return p;
}

static void one(const char* name) {
    unsigned long long hash_named = 0;
    unsigned size_named = 0;
    char tail[8] = "";
    if (sscanf(name, "%16llX-%u%7[^.]", &hash_named, &size_named, tail) < 2) return;
    const bool instanced = !strcmp(tail, "-i");
    char path[1024], out[1024], written[1040];
    snprintf(path, sizeof path, "%s/%s", g_in, name);
    snprintf(out, sizeof out, "%s/%016llX-%u%s.v4xs", g_folder, hash_named, size_named, instanced ? "-i" : "");
    struct stat st;
    char key[64];
    snprintf(key, sizeof key, "%016llX-%u%s", hash_named, size_named, instanced ? "-i" : "");
    const char* k = key;
    if (!g_force && (stat(out, &st) == 0 ||
                     bsearch(&k, g_known_refused, g_known_refused_count, sizeof *g_known_refused, by_name))) {
        atomic_fetch_add(&g_cached, 1);
        return;
    }
    uint32_t bytes = 0;
    uint32_t* code = read_file(path, &bytes);
    if (!code) return;
    const uint64_t hash = spirv_hash(code, bytes);
    if (hash != hash_named || bytes != size_named) {
        fprintf(stderr, "%s: its SPIR-V hashes to %016llX-%u\n", name, (unsigned long long)hash, bytes);
        free(code);
        return;
    }
    XsdkXscOptions options;
    xsdk_xsc_default_options(&options);
    options.optimize = true;
    options.instanced = instanced;
    XsdkXscShader c;
    memset(&c, 0, sizeof c);
    const double t0 = now_ms();
    XsdkXscStatus s = xsdk_xsc_compile(code, bytes / 4, &options, &c);
    if (s == XSDK_XSC_REGISTERS) {
        options.optimize = false;
        s = xsdk_xsc_compile(code, bytes / 4, &options, &c);
        if (s == XSDK_XSC_OK) atomic_fetch_add(&g_plain, 1);
    }
    const double ms = now_ms() - t0;
    free(code);
    pthread_mutex_lock(&g_print);
    if (ms > g_slowest_ms) {
        g_slowest_ms = ms;
        snprintf(g_slowest, sizeof g_slowest, "%s", name);
    }
    if (s != XSDK_XSC_OK) {
        printf("refused %s: %s\n", name, c.message);
        fprintf(g_refused_list, "%016llX-%u%s\n", hash_named, size_named, instanced ? "-i" : "");
    }
    pthread_mutex_unlock(&g_print);
    if (s != XSDK_XSC_OK) {
        atomic_fetch_add(&g_refused, 1);
        return;
    }
    if (!layer_takes(&c)) {
        pthread_mutex_lock(&g_print);
        printf("%s: wants a bare uniform's loop constants or a resource past %u\n", name, MAX_RESOURCE_REGISTER);
        fprintf(g_refused_list, "%016llX-%u%s\n", hash_named, size_named, instanced ? "-i" : "");
        pthread_mutex_unlock(&g_print);
        atomic_fetch_add(&g_refused, 1);
        xsdk_xsc_free(&c);
        return;
    }
    Out o = {0};
    cache_file(&o, &c, hash, bytes, instanced);
    xsdk_xsc_free(&c);
    snprintf(written, sizeof written, "%s.new", out);
    FILE* f = fopen(written, "wb");
    const bool ok = f && fwrite(o.bytes, 1, o.size, f) == o.size && fclose(f) == 0 && rename(written, out) == 0;
    if (!ok) {
        fprintf(stderr, "cannot write %s\n", out);
        atomic_fetch_add(&g_failed, 1);
    } else {
        atomic_fetch_add(&g_done, 1);
    }
    free(o.bytes);
}

static void* worker(void* unused) {
    (void)unused;
    for (;;) {
        const size_t i = atomic_fetch_add(&g_next, 1);
        if (i >= g_count) return NULL;
        one(g_names[i]);
    }
}

static int by_name(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "v4x_precompile <dir of .spv> <cache dir> [--threads n] [--force]\n");
        return 2;
    }
    g_in = argv[1];
    int threads = 8;
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--threads") && i + 1 < argc) threads = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--force")) g_force = true;
    }
    if (threads < 1) threads = 1;
    static char folder[1024];
    snprintf(folder, sizeof folder, "%s/xsc-%s", argv[2], xsdk_xsc_version());
    mkdir(argv[2], 0755);
    if (mkdir(folder, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "cannot make %s\n", folder);
        return 1;
    }
    g_folder = folder;
    char refused[1100];
    snprintf(refused, sizeof refused, "%s/refused.txt", folder);
    if (!g_force) {
        FILE* f = fopen(refused, "r");
        if (f) {
            char line[64];
            size_t cap = 0;
            while (fgets(line, sizeof line, f)) {
                line[strcspn(line, "\r\n")] = 0;
                if (!line[0]) continue;
                if (g_known_refused_count == cap)
                    g_known_refused = realloc(g_known_refused, (cap = cap ? cap * 2 : 64) * sizeof *g_known_refused);
                g_known_refused[g_known_refused_count++] = strdup(line);
            }
            fclose(f);
            qsort(g_known_refused, g_known_refused_count, sizeof *g_known_refused, by_name);
        }
    }
    g_refused_list = fopen(refused, g_force ? "w" : "a");
    if (!g_refused_list) {
        fprintf(stderr, "cannot write %s\n", refused);
        return 1;
    }
    DIR* d = opendir(g_in);
    if (!d) {
        fprintf(stderr, "cannot open %s\n", g_in);
        return 1;
    }
    size_t cap = 0;
    for (struct dirent* e; (e = readdir(d));) {
        const size_t n = strlen(e->d_name);
        if (n < 5 || strcmp(e->d_name + n - 4, ".spv") || !strncmp(e->d_name, "refused-", 8)) continue;
        if (g_count == cap) g_names = realloc(g_names, (cap = cap ? cap * 2 : 256) * sizeof *g_names);
        g_names[g_count++] = strdup(e->d_name);
    }
    closedir(d);
    qsort(g_names, g_count, sizeof *g_names, by_name);
    const double t0 = now_ms();
    pthread_t* th = calloc((size_t)threads, sizeof *th);
    for (int i = 0; i < threads; i++) pthread_create(&th[i], NULL, worker, NULL);
    for (int i = 0; i < threads; i++) pthread_join(th[i], NULL);
    printf("%zu modules: %d compiled (%d as written, over the registers optimised), %d kept from before, %d refused, "
           "%d not written; %.1f s; slowest %.0f ms (%s)\n",
           g_count, g_done, g_plain, g_cached, g_refused, g_failed, (now_ms() - t0) / 1e3, g_slowest_ms, g_slowest);
    fclose(g_refused_list);
    printf("cache: %s\n", g_folder);
    return g_failed ? 1 : 0;
}
