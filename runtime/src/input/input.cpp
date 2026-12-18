#include "input.h"

#include <stdlib.h>
#include <string.h>

#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "../log.h"
#include "../platform.h"
#include "../switches.h"
#include "../latte/latte.h"
#include "ppc.h"

namespace input {
namespace {
std::mutex g_lock;
PadState g_pad;

// BOTW360_PAD_SCRIPT (test runs): "12:A;12.3:;20:PLUS;20.3:;30:LY=1;34:" holds each state from its time (seconds since
// start) until the next. Buttons by name joined with '+', sticks as LX/LY/RX/RY=value; an empty state releases all.
// Each state lasts at least kStepFrames swaps, so a short press still reaches a game that polls the pad once a slow
// frame (a later step then starts that much late).
struct Step {
    double t;
    PadState s;
};
std::vector<Step> g_script;
std::once_flag g_script_once;
constexpr uint64_t kStepFrames = 2;
size_t g_step = 0;               // the steps before it have been shown; g_script[g_step - 1] is the state
uint64_t g_step_frame = 0;       // the swap count when it began

uint32_t button(const std::string& n) {
    static const struct { const char* n; uint32_t b; } names[] = {
        {"A", BTN_A}, {"B", BTN_B}, {"X", BTN_X}, {"Y", BTN_Y}, {"L", BTN_L}, {"R", BTN_R}, {"ZL", BTN_ZL},
        {"ZR", BTN_ZR}, {"PLUS", BTN_PLUS}, {"MINUS", BTN_MINUS}, {"UP", BTN_UP}, {"DOWN", BTN_DOWN},
        {"LEFT", BTN_LEFT}, {"RIGHT", BTN_RIGHT}, {"LS", BTN_STICK_L}, {"RS", BTN_STICK_R}, {"HOME", BTN_HOME},
    };
    for (const auto& e : names)
        if (n == e.n) return e.b;
    LOG("pad script: unknown button %s", n.c_str());
    return 0;
}
void parse_script() {
    const char* spec = switches::get("BOTW360_PAD_SCRIPT");
    if (!spec || !*spec) return;
    std::string all = spec;
    size_t at = 0;
    while (at < all.size()) {
        size_t end = all.find(';', at);
        if (end == std::string::npos) end = all.size();
        std::string item = all.substr(at, end - at);
        at = end + 1;
        size_t colon = item.find(':');
        if (colon == std::string::npos) continue;
        Step st{atof(item.substr(0, colon).c_str()), {}};
        std::string rest = item.substr(colon + 1);
        size_t p = 0;
        while (p < rest.size()) {
            size_t q = rest.find('+', p);
            if (q == std::string::npos) q = rest.size();
            std::string tok = rest.substr(p, q - p);
            p = q + 1;
            if (tok.empty()) continue;
            size_t eq = tok.find('=');
            if (eq != std::string::npos) {
                float v = (float)atof(tok.substr(eq + 1).c_str());
                std::string k = tok.substr(0, eq);
                if (k == "LX") st.s.lx = v;
                else if (k == "LY") st.s.ly = v;
                else if (k == "RX") st.s.rx = v;
                else if (k == "RY") st.s.ry = v;
            } else {
                st.s.buttons |= button(tok);
            }
        }
        g_script.push_back(st);
    }
    LOG("pad script: %u steps", (unsigned)g_script.size());
}
double seconds() { return (double)rt_timebase() / 62156250.0; }

// rumble: input::rumble_step's 60 Hz steps, taken as the game polls the pad
uint64_t g_rumble_ticks;
void step_rumble() {
    const uint64_t now = rt_timebase(), step = 62156250 / 60;
    if (now - g_rumble_ticks < step) return;
    g_rumble_ticks = now;
    plat::pad_rumble(rumble_step());
}
}  // namespace

PadState gamepad() {
    std::call_once(g_script_once, parse_script);
    if (!g_script.empty()) {
        const double t = seconds();
        const uint64_t frame = latte::frames();
        std::lock_guard<std::mutex> l(g_lock);
        while (g_step < g_script.size() && g_script[g_step].t <= t &&
               (g_step == 0 || frame - g_step_frame >= kStepFrames)) {
            g_step++;
            g_step_frame = frame;
        }
        return g_step ? g_script[g_step - 1].s : PadState();
    }
    PadState s;
    if (plat::pad_read(&s.buttons, &s.lx, &s.ly, &s.rx, &s.ry)) {
        step_rumble();
        return s;
    }
    std::lock_guard<std::mutex> l(g_lock);
    return g_pad;
}
void set_gamepad(const PadState& s) {
    std::lock_guard<std::mutex> l(g_lock);
    g_pad = s;
}

namespace {
std::mutex g_rumble_lock;
std::deque<bool> g_rumble;  // 60 Hz steps
}  // namespace
bool push_rumble(const uint8_t* pattern, int bits) {
    std::lock_guard<std::mutex> l(g_rumble_lock);
    if (g_rumble.size() >= 5 * 60) return false;  // Cemu queues at most 5 one-second patterns
    for (int i = 0; i < bits; i += 2)  // two 120 Hz bits per step
        g_rumble.push_back((pattern[i / 8] >> (i % 8)) & 3);
    return true;
}
void clear_rumble() {
    std::lock_guard<std::mutex> l(g_rumble_lock);
    g_rumble.clear();
}
bool rumble_step() {
    std::lock_guard<std::mutex> l(g_rumble_lock);
    if (g_rumble.empty()) return false;
    bool on = g_rumble.front();
    g_rumble.pop_front();
    return on;
}
}  // namespace input
