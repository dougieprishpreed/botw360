// Textures and render targets: Latte surfaces in guest memory as Vulkan images.
//
// A surface the GPU draws into (a colour or depth buffer) lives only on the Vulkan side; a texture read from guest
// memory is untiled (the address library, from Cemu via BotW-Native) and uploaded, and uploaded again when the bytes
// it was made from change. A texture whose address is a surface drawn lately samples that surface's image.
#pragma once

#include <stdint.h>

#include "../isa/LatteReg.h"
#include "vk_ctx.h"

namespace latte::render {

struct TexDesc {
    uint32_t addr = 0, mip_addr = 0, swizzle = 0;
    uint32_t format = 0;  // E_GX2SURFFMT
    Latte::E_DIM dim = Latte::E_DIM::DIM_2D;
    Latte::E_HWTILEMODE tile = Latte::E_HWTILEMODE::TM_LINEAR_GENERAL;
    uint32_t width = 1, height = 1, depth = 1, pitch = 0;
    uint32_t first_mip = 0, num_mips = 1, first_slice = 0, num_slices = 1;
    uint8_t dst_sel[4] = {0, 1, 2, 3};
};
// slot's resource words (base: 0xE000 + 7 * resource index)
bool tex_desc_from_regs(const uint32_t* regs, uint32_t base, TexDesc& t);

struct Surface {
    Image img;
    uint32_t addr = 0, format = 0, pitch = 0, height = 0, slice = 0;
    bool depth = false;
    uint64_t last_drawn = 0;  // the draw sequence it was last an attachment at
    uint64_t last_used = 0;   // frame
};

// the colour buffer or depth buffer at addr: made on first use
Surface* surface_get(uint32_t addr, uint32_t format, uint32_t pitch, uint32_t height, uint32_t slice, bool depth);
// the surface at addr to read: of format's hardware format (its low 6 bits; ~0u for any) the one drawn last, else the
// one drawn last
Surface* surface_find(uint32_t addr, uint32_t format);
void surfaces_visit(void (*fn)(Surface&, void*), void* ctx);  // every surface (BOTW360_RENDER_TRACE)

// a view of the texture for a draw's descriptor; null when it can't be made (logged once per kind)
VkImageView texture_view(const TexDesc& t, bool shadow, uint64_t frame, uint64_t draw_seq, Surface** from_surface);
VkSampler sampler_get(const uint32_t* words, bool shadow);
VkImageView dummy_view(bool cube, bool is_3d, bool array);

// Set by the renderer, called before the textures record anything: a copy or clear can't go inside a render pass, so
// it ends the open one, and it makes room for ring_bytes in the frame's upload ring, sending and waiting for what is
// recorded if it must (nothing a draw has half set up is in the ring then: the renderer resolves textures first).
extern void (*g_before_transfer)(VkDeviceSize ring_bytes);

VkFormat color_target_format(uint32_t gx2fmt);
VkFormat depth_target_format();

struct TexStats {
    uint64_t uploads = 0, upload_bytes = 0, reloads = 0, from_surfaces = 0, unsupported = 0;
};
extern TexStats g_tex_stats;
void textures_report();
// At each frame's end (frame: the one about to be recorded). Textures unused for 10 s go, and surfaces unused for 30 s.
// Past the image budget, the images unused longest go as well: textures first, then surfaces unused for a second.
// BOTW360_IMAGE_MB sets the budget; the console's default leaves room in its GPU pool for the renderer's own buffers.
void images_trim(uint64_t frame);
// Set by the renderer: a view that is going away, so that what was made with it (framebuffers) goes too.
extern void (*g_on_view_gone)(VkImageView view);
}  // namespace latte::render
