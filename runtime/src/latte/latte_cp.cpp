// botw360's Latte command processor (no drawing yet).
//
// GX2 (runtime/src/gx2, from Cemu via BotW-Native) builds PM4 command buffers in guest memory and
// hands them to latte::submit. This file stands in for the GPU front end: one host thread walks the
// submitted buffers in order, keeps the register file, and carries out everything the CPU can
// observe -- end-of-pipe timestamps, memory writes and waits, semaphores, timer samples, query
// results, flips and the 59.94 Hz vertical blank. Draw, clear and copy packets are skipped until the
// vulkan4xenon renderer exists.
//
// Packet semantics follow Cemu's LatteCommandProcessor.cpp / LatteTiming.cpp / LatteQuery.cpp
// (MPL-2.0), which is also what BotW-Native runs. GPU addresses are guest virtual addresses
// (memory_virtualToPhysical is the identity in this runtime).
#include "latte.h"

#include <stdint.h>
#include <string.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "../log.h"
#include "../mem.h"
#include "../platform.h"
#include "../pager.h"
#include "render/census.h"
#include "render/renderer.h"

extern "C" uint64_t rt_timebase(void);

namespace latte {
uint32_t g_regs[kRegCount];

namespace {
constexpr uint32_t kBaseConfig = 0x2000, kBaseContext = 0xA000, kBaseAluConst = 0xC000, kBaseResource = 0xE000,
                   kBaseSampler = 0xF000, kBaseLoopConst = 0xF880, kBaseCtlConst = 0xF3FC;

struct Submission {
    uint32_t addr, ndw;
    uint64_t ts;
};

std::mutex g_q_lock;
std::condition_variable g_q_cv;
std::deque<Submission> g_q;

std::atomic<uint64_t> g_last_submitted{0}, g_retired{0};
std::mutex g_retire_lock;
std::condition_variable g_retire_cv;

std::function<void(Event)> g_sink;

// flips and vsync (all under g_sync_lock)
std::mutex g_sync_lock;
std::condition_variable g_flip_cv, g_vsync_cv;
uint64_t g_vsync_count = 0;
uint64_t g_flip_counter = 0;  // LatteGPUState.flipCounter: vblanks that flipped
std::atomic<uint32_t> g_flip_requests{0}, g_flips_executed{0};
std::atomic<uint32_t> g_swap_interval{1};
std::atomic<uint64_t> g_last_flip_time{0}, g_last_vsync_time{0};
std::atomic<bool> g_gx2_init{false};

std::atomic<uint64_t> g_frames{0};  // IT_HLE_TRIGGER_SCANBUFFER_SWAP count (frames the game finished)
std::atomic<uint64_t> g_packets{0}, g_skipped_draws{0};

inline uint32_t rd(uint32_t a) { return mem::r32(a); }

void notify(Event e) {
    if (g_sink) g_sink(e);
}

void retire(uint64_t ts) {
    {
        std::lock_guard<std::mutex> l(g_retire_lock);
        if (ts > g_retired) g_retired = ts;
    }
    g_retire_cv.notify_all();
}

// The vertical blank (LatteTiming_signalVsync, including Cemu's BotW flip workaround: the flip count
// advances on every interval unless GX2SwapScanBuffers is more than four flips behind).
void vsync_thread() {
    pager::thread_attach();
    using clock = std::chrono::steady_clock;
    const auto period = std::chrono::nanoseconds(16683350);  // 59.94 Hz
    auto next = clock::now() + period;
    uint32_t interval_counter = 0;
    for (;;) {
        std::this_thread::sleep_until(next);
        auto now = clock::now();
        next += period;
        if (now - next > period * 10) next = now + period;  // the host stalled: do not burst
        if (!g_gx2_init) continue;
        uint64_t t = rt_timebase();
        if (++interval_counter >= g_swap_interval.load()) {
            interval_counter = 0;
            uint32_t req = g_flip_requests, exe = g_flips_executed;
            if (req >= exe || exe - req < 4) g_flips_executed.fetch_add(1);
            g_last_flip_time = t;
            {
                std::lock_guard<std::mutex> l(g_sync_lock);
                g_flip_counter++;
            }
            g_flip_cv.notify_all();
            notify(Event::FLIP);
        }
        g_last_vsync_time = t;
        {
            std::lock_guard<std::mutex> l(g_sync_lock);
            g_vsync_count++;
        }
        g_vsync_cv.notify_all();
        notify(Event::VSYNC);
    }
}

void set_regs(uint32_t base, uint32_t p, uint32_t n) {
    if (n < 1) return;
    uint32_t idx = base + rd(p);
    for (uint32_t i = 1; i < n; i++, idx++)
        if (idx < kRegCount) g_regs[idx] = rd(p + i * 4);
}

bool compare(uint32_t op, uint32_t v, uint32_t ref) {
    switch (op) {
        case 0: return true;
        case 1: return v < ref;
        case 2: return v <= ref;
        case 3: return v == ref;
        case 4: return v != ref;
        case 5: return v >= ref;
        case 6: return v > ref;
        default: return false;
    }
}

void wait_reg_mem(uint32_t p) {
    uint32_t w0 = rd(p), w1 = rd(p + 4), ref = rd(p + 12), mask = rd(p + 16);
    if (!(w0 & 0x10)) return;  // register wait: nothing to wait for without a GPU pipeline
    uint32_t addr = w1 & ~3u, op = w0 & 7;
    auto start = std::chrono::steady_clock::now();
    const uint64_t t0 = render::frame_times_on() ? render::frame_time_now_us() : 0;
    struct Account {
        uint64_t t0;
        ~Account() {
            if (t0) render::frame_time_add(render::FT_REG_MEM, render::frame_time_now_us() - t0);
        }
    } account{t0};
    int warned = 0;
    for (uint32_t spins = 0;; spins++) {
        if (compare(op, rd(addr) & mask, ref)) return;
        if (spins < 64) continue;
        plat::sleep_us(spins < 1000 ? 0 : 100);
        auto s = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count();
        if (s >= 2 && warned < s / 2 && warned < 5) {
            warned = (int)(s / 2);
            log_write("gpu: WAIT_REG_MEM at %08x (op %u, value %08x, mask %08x, now %08x) for %llds", addr, op, ref, mask,
                      rd(addr), (long long)s);
        }
    }
}

// little-endian u64 in guest memory, as the GPU writes it
void w64le(uint32_t a, uint64_t v) {
    mem::w32(a, __builtin_bswap32((uint32_t)v));
    mem::w32(a + 4, __builtin_bswap32((uint32_t)(v >> 32)));
}
uint64_t r64le(uint32_t a) {
    return (uint64_t)__builtin_bswap32(mem::r32(a)) | ((uint64_t)__builtin_bswap32(mem::r32(a + 4)) << 32);
}

void mem_semaphore(uint32_t p) {
    uint32_t addr = rd(p), ctl = rd(p + 4);
    uint32_t sig = (ctl >> 29) & 7;
    static std::mutex sem_lock;  // the CPU never touches these semaphores: a lock is enough
    if (sig == 6) {
        std::lock_guard<std::mutex> l(sem_lock);
        w64le(addr, r64le(addr) + 1);
    } else if (sig == 7) {
        const uint64_t t0 = render::frame_times_on() ? render::frame_time_now_us() : 0;
        struct Account {
            uint64_t t0;
            ~Account() {
                if (t0) render::frame_time_add(render::FT_SEM, render::frame_time_now_us() - t0);
            }
        } account{t0};
        for (uint32_t spins = 0;; spins++) {
            {
                std::lock_guard<std::mutex> l(sem_lock);
                uint64_t v = r64le(addr);
                if (v) {
                    w64le(addr, v - 1);
                    return;
                }
            }
            plat::sleep_us(spins < 1000 ? 0 : 100);
        }
    }
}

// The occlusion result GX2QueryGetOcclusionResult reads (LatteQuery_finishGX2Query). Nothing is drawn,
// so report the query as finished with samples passing: the game keeps treating tested objects as
// visible rather than culling them.
void finish_query(uint32_t q) {
    if (!q) return;
    w64le(q + 0x00, 0);
    w64le(q + 0x08, 1000);
    w64le(q + 0x10, 0);
    w64le(q + 0x18, 0);
    w64le(q + 0x20, 0);
}

void run(uint32_t addr, uint32_t ndw, int depth);

void packet3(uint32_t it, uint32_t p, uint32_t n, int depth) {
    switch (it) {
        case IT_SET_CONTEXT_REG: set_regs(kBaseContext, p, n); break;
        case IT_SET_CONFIG_REG: set_regs(kBaseConfig, p, n); break;
        case IT_SET_ALU_CONST: set_regs(kBaseAluConst, p, n); break;
        case IT_SET_RESOURCE: set_regs(kBaseResource, p, n); break;
        case IT_SET_SAMPLER: set_regs(kBaseSampler, p, n); break;
        case IT_SET_LOOP_CONST: set_regs(kBaseLoopConst, p, n); break;
        case IT_SET_CTL_CONST: set_regs(kBaseCtlConst, p, n); break;
        case IT_INDIRECT_BUFFER_PRIV:
            if (n >= 3 && depth < 8) run(rd(p), rd(p + 8), depth + 1);
            break;
        case IT_WAIT_REG_MEM:
            if (n >= 6) wait_reg_mem(p);
            break;
        case IT_MEM_WRITE: {
            if (n < 4) break;
            uint32_t a = rd(p) & ~3u, kind = rd(p + 4), lo = rd(p + 8), hi = rd(p + 12);
            if (!a) break;
            if (kind == 0x40000)
                mem::w32(a, lo);
            else if (kind == 0x00000)
                mem::w64(a, ((uint64_t)lo << 32) | hi);
            else if (kind == 0x20000)
                w64le(a, ((uint64_t)hi << 32) | lo);
            break;
        }
        case IT_MEM_SEMAPHORE:
            if (n >= 2) mem_semaphore(p);
            break;
        case IT_EVENT_WRITE_EOP: {
            if (n < 5) break;
            uint32_t w0 = rd(p), a = rd(p + 4), w2 = rd(p + 8);
            uint64_t v = ((uint64_t)rd(p + 16) << 32) | rd(p + 12);
            if (w0 == 0x504 && (w2 & 0x40000000)) mem::w64(a, v);
            break;
        }
        case IT_HLE_SAMPLE_TIMER:
            if (n >= 1) mem::w64(rd(p), rt_timebase());
            break;
        case IT_HLE_BOTTOM_OF_PIPE_CB: {
            if (n < 3) break;
            uint32_t a = rd(p);
            mem::w32(a, rd(p + 4));
            mem::w32(a + 4, rd(p + 8));
            notify(Event::TIMESTAMP_BOTTOM);
            break;
        }
        case IT_HLE_END_OCCLUSION_QUERY:
            if (n >= 1) finish_query(rd(p));
            break;
        case IT_HLE_TRIGGER_SCANBUFFER_SWAP: {
            render::on_swap();
            uint64_t f = ++g_frames;
            if (f % 300 == 0) log_write("gpu: frame %llu", (unsigned long long)f);
            break;
        }
        case IT_HLE_WAIT_FOR_FLIP: {
            const uint64_t t0 = render::frame_times_on() ? render::frame_time_now_us() : 0;
            {
                std::unique_lock<std::mutex> l(g_sync_lock);
                uint64_t c = g_flip_counter;
                g_flip_cv.wait_for(l, std::chrono::milliseconds(200), [&] { return g_flip_counter != c; });
            }
            if (t0) render::frame_time_add(render::FT_FLIP, render::frame_time_now_us() - t0);
            break;
        }
        case IT_INDEX_TYPE:  // LatteCP_itIndexType
            if (n >= 1) g_regs[0xA29F] = rd(p);
            break;
        case IT_NUM_INSTANCES:  // LatteCP_itNumInstances
            if (n >= 1) g_regs[0xA2A2] = rd(p) ? rd(p) : 1;
            break;
        case IT_DRAW_INDEX_2:
        case IT_DRAW_INDEX_AUTO:
        case IT_DRAW_INDEX_IMMD:
            render::census_draw(g_regs, it);
            if (render::renderer_on()) render::on_draw(g_regs, it, p, n);
            else g_skipped_draws++;
            break;
        case IT_SURFACE_SYNC:
            if (n >= 3 && render::renderer_on()) render::on_surface_sync(p, n);
            break;
        case IT_HLE_CLEAR_COLOR_DEPTH_STENCIL:
            render::census_event("clear");
            if (render::renderer_on()) render::on_clear(p, n);
            break;
        case IT_HLE_COPY_SURFACE_NEW:
            render::census_event("copy_surface");
            if (render::renderer_on()) render::on_copy_surface(p, n);
            break;
        case IT_HLE_COPY_COLORBUFFER_TO_SCANBUFFER:
            render::census_event("to_scanbuffer");
            if (render::renderer_on()) render::on_scanout(p, n);
            break;
        default: break;  // state loads, predication, streamout, HLE bookkeeping
    }
}

void run(uint32_t addr, uint32_t ndw, int depth) {
    uint32_t p = addr, end = addr + ndw * 4;
    while (p < end) {
        uint32_t h = rd(p);
        p += 4;
        uint32_t type = h >> 30;
        if (type == 3) {
            uint32_t n = ((h >> 16) & 0x3FFF) + 1, it = (h >> 8) & 0xFF;
            if (p + n * 4 > end) {
                log_write("gpu: packet %02x (%u words) runs past its buffer at %08x", it, n, p - 4);
                return;
            }
            packet3(it, p, n, depth);
            p += n * 4;
        } else if (type == 0) {
            uint32_t base = h & 0xFFFF, n = ((h >> 16) & 0x3FFF) + 1;
            if (base == 0x304A) notify(Event::TIMESTAMP_TOP);
            p += n * 4;
        } else if (type == 2) {
            // filler
        } else {
            log_write("gpu: bad packet header %08x at %08x", h, p - 4);
            return;
        }
        g_packets++;
    }
}

void gpu_thread() {
    pager::thread_attach();
    plat::set_hardware_thread(5);
    for (;;) {
        Submission s;
        {
            std::unique_lock<std::mutex> l(g_q_lock);
            if (g_q.empty() && render::frame_times_on()) {
                const uint64_t t0 = render::frame_time_now_us();
                g_q_cv.wait(l, [] { return !g_q.empty(); });
                render::frame_time_add(render::FT_IDLE, render::frame_time_now_us() - t0);
            }
            g_q_cv.wait(l, [] { return !g_q.empty(); });
            s = g_q.front();
            g_q.pop_front();
        }
        if (s.ndw) run(s.addr, s.ndw, 0);
        retire(s.ts);
    }
}
}  // namespace

// The vulkan4xenon renderer will plug in here; until then these only record settings.
void select_backend(const char*) {}
bool using_vulkan() { return false; }
void set_host_surface(HostSurface, void*, void*) {}
void create_renderer(void*, int, int) {}
void resize_window(int, int) {}
bool present_empty_frame() { return false; }
void set_scanout_srgb(bool, bool) {}
void set_display_mode(int) {}
void set_output_filter(int) {}
void set_gamepad_view(bool) {}
void set_capture(int, const char*) {}

void init() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::thread(gpu_thread).detach();
        std::thread(vsync_thread).detach();
        g_gx2_init = true;
        log_write("gpu: command processor up (no drawing)");
    });
}

uint64_t submit(uint32_t addr, uint32_t ndw) {
    uint64_t ts;
    {
        std::lock_guard<std::mutex> l(g_q_lock);
        ts = ++g_last_submitted;
        g_q.push_back({addr, ndw, ts});
    }
    g_q_cv.notify_one();
    return ts;
}
uint64_t last_submitted() { return g_last_submitted; }
uint64_t retired() { return g_retired; }
void wait_retired(uint64_t ts) {
    std::unique_lock<std::mutex> l(g_retire_lock);
    g_retire_cv.wait(l, [&] { return g_retired >= ts; });
}

uint32_t flip_requests() { return g_flip_requests; }
uint32_t flips_executed() { return g_flips_executed; }
void add_flip_request() { g_flip_requests.fetch_add(1); }
void wait_for_flip() {
    std::unique_lock<std::mutex> l(g_sync_lock);
    if (flip_requests() == flips_executed()) return;
    g_flip_cv.wait_for(l, std::chrono::milliseconds(100));
}
void wait_for_vsync() {
    std::unique_lock<std::mutex> l(g_sync_lock);
    uint64_t v = g_vsync_count;
    g_vsync_cv.wait_for(l, std::chrono::milliseconds(100), [&] { return g_vsync_count != v; });
}
uint64_t vsync_count() {
    std::lock_guard<std::mutex> l(g_sync_lock);
    return g_vsync_count;
}
void wait_vsync_count(uint64_t target) {
    std::unique_lock<std::mutex> l(g_sync_lock);
    g_vsync_cv.wait_for(l, std::chrono::milliseconds(200), [&] { return g_vsync_count >= target; });
}
uint64_t last_flip_time() { return g_last_flip_time; }
uint64_t last_vsync_time() { return g_last_vsync_time; }
uint32_t swap_interval() { return g_swap_interval; }
void set_swap_interval(uint32_t v) { g_swap_interval = v ? v : 1; }
void set_event_sink(std::function<void(Event)> sink) { g_sink = std::move(sink); }

uint64_t frames() { return g_frames; }
uint64_t skipped_draws() { return g_skipped_draws; }
}  // namespace latte
