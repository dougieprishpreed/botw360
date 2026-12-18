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

// BOTW360_FRAME_TIMES=<n>: every n-th swap logs where the GPU thread's time went since the swap before
enum FrameTime {
    FT_IDLE,     // waiting for the CPU's command buffers
    FT_REG_MEM,  // WAIT_REG_MEM on memory the CPU or GPU writes
    FT_SEM,      // MEM_SEMAPHORE waits
    FT_FLIP,     // WAIT_FOR_FLIP
    FT_PRESENT,  // the TV image to the display (the console waits there for a free front buffer)
    FT_SUBMIT,   // vkQueueSubmit of the frame
    FT_FENCE,    // the frame slot's fence from kFrames ago, at frame begin
    FT_FLUSH,    // mid-frame flushes that wait for the GPU (readbacks)
    FT_COUNT
};
bool frame_times_on();
void frame_time_add(FrameTime kind, uint64_t us);
uint64_t frame_time_now_us();
}  // namespace latte::render
