// The renderer: Latte draws, clears, copies and scan-out on Vulkan (vulkan4xenon on the console).
//
// The command processor (latte_cp.cpp) calls in on its own thread with the register file as the packets leave it.
// BOTW360_RENDER=1 turns it on on the test host, which draws one guest frame in BOTW360_RENDER_EVERY (default 300)
// with lavapipe and saves the TV image as a PNG in <user>/frames every BOTW360_RENDER_DUMP drawn frames (default 1).
#pragma once

#include <stdint.h>

namespace latte::render {
bool renderer_on();
// packet: the PM4 opcode; p: its first argument word's guest address; n: argument words
void on_draw(const uint32_t* regs, uint32_t packet, uint32_t p, uint32_t n);
void on_clear(uint32_t p, uint32_t n);
void on_copy_surface(uint32_t p, uint32_t n);
void on_surface_sync(uint32_t p, uint32_t n);  // GX2Invalidate's cache actions on a range of memory
void on_scanout(uint32_t p, uint32_t n);
void on_swap();
void renderer_report();
}  // namespace latte::render
