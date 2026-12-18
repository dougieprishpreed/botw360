// Textures and render targets: see textures.h.
//
// Untiling follows Cemu's LatteTextureLoader_begin / LatteTextureLoader_GetInput (MPL-2.0, via BotW-Native), and the
// resource word decoding LatteTexture_updateTexturesForStage. Texture data in guest memory is the GPU's own byte
// order, each element little-endian (Cemu's decoders read it as it is on a little-endian host): the test host copies
// it, the console swaps 16- and 32-bit elements.
#include "textures.h"

#include <algorithm>
#include <stdlib.h>
#include <string.h>

#include <map>
#include <unordered_map>
#include <vector>

#include "../../log.h"
#include "../../mem.h"
#include "../../platform.h"
#include "../../switches.h"
#include "../addrlib/LatteAddrLib.h"

namespace latte::render {
TexStats g_tex_stats;
void (*g_before_transfer)(VkDeviceSize ring_bytes) = nullptr;
void (*g_on_view_gone)(VkImageView view) = nullptr;

namespace {
using Latte::E_GX2SURFFMT;
using Latte::E_HWFMT;

enum Conv : uint8_t { CONV_COPY, CONV_1555_TO_A1R5G5B5, CONV_4444_TO_R4G4B4A4, CONV_R11G11B10F_TO_RGBA16F, CONV_NONE };

struct TexFormat {
    VkFormat vk = VK_FORMAT_UNDEFINED;
    uint8_t bpe = 0;      // bytes per element (a pixel, or a 4x4 block)
    uint8_t swap = 0;     // element bytes to swap on a big-endian host: 0, 2 or 4
    bool block = false;
    Conv conv = CONV_COPY;
};

// whether the device samples images of this format (vulkan4xenon lists what Xenos fetches: no 11:11:10 float)
bool sampled_format(VkFormat vk) {
    static std::map<VkFormat, bool> known;
    auto it = known.find(vk);
    if (it != known.end()) return it->second;
    VkFormatProperties p{};
    vkGetPhysicalDeviceFormatProperties(g_vk.pdev, vk, &p);
    const bool ok = (p.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
    if (!ok) LOG("[render] the device doesn't sample format %d: converted at upload where a wider one holds it", (int)vk);
    known[vk] = ok;
    return ok;
}

bool texture_format(uint32_t gx2, TexFormat& f) {
    const uint32_t hw = gx2 & 0x3F;
    const bool sgn = gx2 & 0x200, srgb = gx2 & 0x400, intf = gx2 & 0x100;
    (void)intf;
    f = TexFormat();
    switch ((E_HWFMT)hw) {
        case E_HWFMT::HWFMT_8: f = {sgn ? VK_FORMAT_R8_SNORM : VK_FORMAT_R8_UNORM, 1, 0}; break;
        case E_HWFMT::HWFMT_8_8: f = {sgn ? VK_FORMAT_R8G8_SNORM : VK_FORMAT_R8G8_UNORM, 2, 0}; break;
        case E_HWFMT::HWFMT_16: f = {sgn ? VK_FORMAT_R16_SNORM : VK_FORMAT_R16_UNORM, 2, 2}; break;
        case E_HWFMT::HWFMT_16_FLOAT: f = {VK_FORMAT_R16_SFLOAT, 2, 2}; break;
        case E_HWFMT::HWFMT_5_6_5: f = {VK_FORMAT_B5G6R5_UNORM_PACK16, 2, 2}; break;  // red in the low bits both
        case E_HWFMT::HWFMT_1_5_5_5: f = {VK_FORMAT_A1R5G5B5_UNORM_PACK16, 2, 2, false, CONV_1555_TO_A1R5G5B5}; break;
        case E_HWFMT::HWFMT_4_4_4_4: f = {VK_FORMAT_R4G4B4A4_UNORM_PACK16, 2, 2, false, CONV_4444_TO_R4G4B4A4}; break;
        case E_HWFMT::HWFMT_32_FLOAT: f = {VK_FORMAT_R32_SFLOAT, 4, 4}; break;
        case E_HWFMT::HWFMT_32: f = {VK_FORMAT_R32_SFLOAT, 4, 4}; break;  // integer bits as a float: rare
        case E_HWFMT::HWFMT_16_16: f = {sgn ? VK_FORMAT_R16G16_SNORM : VK_FORMAT_R16G16_UNORM, 4, 2}; break;
        case E_HWFMT::HWFMT_16_16_FLOAT: f = {VK_FORMAT_R16G16_SFLOAT, 4, 2}; break;
        case E_HWFMT::HWFMT_10_11_11_FLOAT:
        case E_HWFMT::HWFMT_11_11_10_FLOAT: f = {VK_FORMAT_B10G11R11_UFLOAT_PACK32, 4, 4}; break;
        case E_HWFMT::HWFMT_2_10_10_10: f = {VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4, 4}; break;
        case E_HWFMT::HWFMT_8_8_8_8:
            f = {sgn ? VK_FORMAT_R8G8B8A8_SNORM : srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM, 4, 0};
            break;
        case E_HWFMT::HWFMT_32_32_FLOAT: f = {VK_FORMAT_R32G32_SFLOAT, 8, 4}; break;
        case E_HWFMT::HWFMT_16_16_16_16:
            f = {sgn ? VK_FORMAT_R16G16B16A16_SNORM : VK_FORMAT_R16G16B16A16_UNORM, 8, 2};
            break;
        case E_HWFMT::HWFMT_16_16_16_16_FLOAT: f = {VK_FORMAT_R16G16B16A16_SFLOAT, 8, 2}; break;
        case E_HWFMT::HWFMT_32_32_32_32_FLOAT: f = {VK_FORMAT_R32G32B32A32_SFLOAT, 16, 4}; break;
        case E_HWFMT::HWFMT_BC1: f = {srgb ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK : VK_FORMAT_BC1_RGBA_UNORM_BLOCK, 8, 0, true}; break;
        case E_HWFMT::HWFMT_BC2: f = {srgb ? VK_FORMAT_BC2_SRGB_BLOCK : VK_FORMAT_BC2_UNORM_BLOCK, 16, 0, true}; break;
        case E_HWFMT::HWFMT_BC3: f = {srgb ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK, 16, 0, true}; break;
        case E_HWFMT::HWFMT_BC4: f = {sgn ? VK_FORMAT_BC4_SNORM_BLOCK : VK_FORMAT_BC4_UNORM_BLOCK, 8, 0, true}; break;
        case E_HWFMT::HWFMT_BC5: f = {sgn ? VK_FORMAT_BC5_SNORM_BLOCK : VK_FORMAT_BC5_UNORM_BLOCK, 16, 0, true}; break;
        default: return false;
    }
    // 11:11:10 floats as halves where the device has no such texture (exact: the same exponents)
    if (f.vk == VK_FORMAT_B10G11R11_UFLOAT_PACK32 && !sampled_format(f.vk)) {
        f.vk = VK_FORMAT_R16G16B16A16_SFLOAT;
        f.conv = CONV_R11G11B10F_TO_RGBA16F;
    }
    return true;
}

bool host_big_endian() {
    const uint16_t v = 1;
    return *(const uint8_t*)&v == 0;
}

// ---- untiling ----
struct Level {
    uint32_t ex = 0, ey = 0;  // elements across and down
    std::vector<uint8_t> data;
};

void untile(const TexDesc& t, const TexFormat& tf, uint32_t level, uint32_t slice, Level& out) {
    const E_GX2SURFFMT fmt = (E_GX2SURFFMT)t.format;
    const uint32_t bpp = Latte::GetFormatBits(fmt);
    const uint32_t step = tf.block ? 4 : 1;
    uint32_t pipe = (t.swizzle >> 8) & 1, bank = (t.swizzle >> 9) & 3;
    uint32_t mip_ptr = t.mip_addr;
    const uint32_t depth = t.depth;
    if (level > 0 && Latte::TM_IsMacroTiled(t.tile)) {
        LatteAddrLib::AddrSurfaceInfo_OUT si;
        LatteAddrLib::GX2CalculateSurfaceInfo(fmt, t.width, t.height, depth, t.dim, Latte::MakeGX2TileMode(t.tile), 0, 1,
                                              &si);
        if (Latte::TM_IsMacroTiled(si.hwTileMode)) {
            const uint32_t s = mip_ptr & 0x700;
            mip_ptr &= ~0x700u;
            pipe = (s >> 8) & 1;
            bank = (s >> 9) & 3;
        }
    }
    LatteAddrLib::AddrSurfaceInfo_OUT si;
    LatteAddrLib::GX2CalculateSurfaceInfo(fmt, t.width, t.height, depth, t.dim, Latte::MakeGX2TileMode(t.tile), 0, level,
                                          &si);
    const uint32_t level_offset =
        LatteAddrLib::CalculateMipOffset(fmt, t.width, t.height, depth, t.dim, t.tile, t.swizzle, 0, level);
    const Latte::E_HWTILEMODE tm = si.hwTileMode;
    const uint32_t pitch = si.pitch;
    const uint32_t w = t.width >> level ? t.width >> level : 1, h = t.height >> level ? t.height >> level : 1;
    out.ex = (w + step - 1) / step;
    out.ey = (h + step - 1) / step;
    const uint32_t base = level == 0 ? t.addr : mip_ptr + level_offset;
    const uint32_t bpe = bpp / 8;
    out.data.assign((size_t)out.ex * out.ey * tf.bpe, 0);
    if (!base || bpe != tf.bpe) return;
    const uint8_t* src = mem::host(base);
    LatteAddrLib::CachedSurfaceAddrInfo ci;
    const bool macro = Latte::TM_IsMacroTiled(tm);
    if (macro)
        LatteAddrLib::SetupCachedSurfaceAddrInfo(&ci, slice, 0, bpp, pitch, si.height, depth, 1, tm, false, pipe, bank);
    const bool linear = tm == Latte::E_HWTILEMODE::TM_LINEAR_GENERAL || tm == Latte::E_HWTILEMODE::TM_LINEAR_ALIGNED;
    uint8_t* dst = out.data.data();
    for (uint32_t y = 0; y < out.ey; y++) {
        for (uint32_t x = 0; x < out.ex; x++) {
            uint32_t off;
            if (linear)
                off = LatteAddrLib::ComputeSurfaceAddrFromCoordLinear(x, y, slice, 0, bpp, pitch, si.height, si.depth);
            else if (!macro)
                off = LatteAddrLib::ComputeSurfaceAddrFromCoordMicroTiled(x, y, slice, bpp, pitch, si.height, tm, false);
            else
                off = LatteAddrLib::ComputeSurfaceAddrFromCoordMacroTiledCached(x, y, &ci);
            memcpy(dst, src + off, bpe);
            dst += bpe;
        }
    }
    // element order: the host's for packed and multi-byte formats
    if (host_big_endian() && tf.swap) {
        uint8_t* p = out.data.data();
        const size_t n = out.data.size();
        if (tf.swap == 2)
            for (size_t i = 0; i + 1 < n; i += 2) std::swap(p[i], p[i + 1]);
        else
            for (size_t i = 0; i + 3 < n; i += 4) {
                std::swap(p[i], p[i + 3]);
                std::swap(p[i + 1], p[i + 2]);
            }
    }
    if (tf.conv == CONV_R11G11B10F_TO_RGBA16F) {
        // R in bits 0-10 and G in 11-21 (5-bit exponent, 6-bit mantissa), B in 22-31 (5 and 5): shifted, each is the
        // half with the same exponent and mantissa; alpha 1
        std::vector<uint8_t> wide(out.data.size() * 2);
        const uint32_t* s = (const uint32_t*)out.data.data();
        uint16_t* h = (uint16_t*)wide.data();
        for (size_t i = 0, n = out.data.size() / 4; i < n; i++) {
            const uint32_t v = s[i];
            h[4 * i] = (uint16_t)((v & 0x7FF) << 4);
            h[4 * i + 1] = (uint16_t)((v >> 11 & 0x7FF) << 4);
            h[4 * i + 2] = (uint16_t)((v >> 22 & 0x3FF) << 5);
            h[4 * i + 3] = 0x3C00;
        }
        out.data.swap(wide);
    }
    if (tf.conv == CONV_1555_TO_A1R5G5B5 || tf.conv == CONV_4444_TO_R4G4B4A4) {
        uint16_t* p = (uint16_t*)out.data.data();
        const size_t n = out.data.size() / 2;
        for (size_t i = 0; i < n; i++) {
            const uint16_t v = p[i];
            if (tf.conv == CONV_1555_TO_A1R5G5B5)  // red low to red high
                p[i] = (uint16_t)((v & 0x8000) | (v & 0x1F) << 10 | (v & 0x3E0) | (v >> 10 & 0x1F));
            else  // R G B A from the low nibble to R G B A from the high
                p[i] = (uint16_t)((v & 0xF) << 12 | (v >> 4 & 0xF) << 8 | (v >> 8 & 0xF) << 4 | (v >> 12 & 0xF));
        }
    }
}

uint64_t fnv(const uint8_t* p, size_t n, uint64_t h = 1469598103934665603ull) {
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

// a cheap fingerprint of a texture's level 0: all of it when small, 64 spread runs of 64 bytes otherwise
uint64_t fingerprint(const TexDesc& t) {
    LatteAddrLib::AddrSurfaceInfo_OUT si;
    LatteAddrLib::GX2CalculateSurfaceInfo((E_GX2SURFFMT)t.format, t.width, t.height, t.depth, t.dim,
                                          Latte::MakeGX2TileMode(t.tile), 0, 0, &si);
    const uint32_t size = (uint32_t)si.surfSize;
    if (!t.addr || !size) return 0;
    const uint8_t* p = mem::host(t.addr);
    if (size <= 65536) return fnv(p, size);
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < 64; i++) {
        const uint32_t at = (uint32_t)((uint64_t)(size - 64) * i / 63) & ~63u;
        h = fnv(p + at, 64, h);
    }
    return h;
}

struct Texture {
    Image img;
    TexFormat tf;
    uint64_t hash = 0, checked_frame = 0, last_used = 0;
    uint64_t starved_frame = ~0ull;  // the frame the device last had no memory for its image: no retry until the next
    std::map<uint64_t, VkImageView> views;
    bool refused = false;  // the device can't make its image (vulkan4xenon: 2D arrays): a stand-in, not a retry a frame
    const Surface* surface = nullptr;  // a holder of views of this surface (texture_view), with no image of its own
};
uint64_t g_frame = 0;  // the frame being recorded (images_trim)
std::unordered_map<uint64_t, Texture> g_textures;
std::unordered_map<uint64_t, Surface> g_surfaces;
// address -> keys of the surfaces there: one a format and size, as games reuse memory for other formats (BotW tone
// maps its R11G11B10 float scene into R10G10B10A2 at the same address, each pixel reading its own)
std::unordered_map<uint32_t, std::vector<uint64_t>> g_surface_at;
std::unordered_map<uint64_t, VkSampler> g_samplers;
std::map<uint32_t, uint64_t> g_unsupported;
Image g_dummy[4];  // 2D, cube, 3D, 2D array

uint64_t desc_key(const TexDesc& t) {
    uint64_t h = fnv((const uint8_t*)&t.addr, 4);
    const uint32_t v[] = {t.mip_addr, t.swizzle,   t.format,   (uint32_t)t.dim, (uint32_t)t.tile,
                          t.width,    t.height,    t.depth,    t.pitch};
    return fnv((const uint8_t*)v, sizeof v, h);
}

VkComponentSwizzle sel_swz(uint8_t s) {
    switch (s) {
        case 0: return VK_COMPONENT_SWIZZLE_R;
        case 1: return VK_COMPONENT_SWIZZLE_G;
        case 2: return VK_COMPONENT_SWIZZLE_B;
        case 3: return VK_COMPONENT_SWIZZLE_A;
        case 4: return VK_COMPONENT_SWIZZLE_ZERO;
        default: return VK_COMPONENT_SWIZZLE_ONE;
    }
}

VkImageViewType view_type(const TexDesc& t) {
    switch (t.dim) {
        case Latte::E_DIM::DIM_3D: return VK_IMAGE_VIEW_TYPE_3D;
        case Latte::E_DIM::DIM_CUBEMAP: return VK_IMAGE_VIEW_TYPE_CUBE;
        case Latte::E_DIM::DIM_2D_ARRAY:
        case Latte::E_DIM::DIM_2D_ARRAY_MSAA:
        case Latte::E_DIM::DIM_1D_ARRAY: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        default: return VK_IMAGE_VIEW_TYPE_2D;
    }
}

bool upload(Texture& tx, const TexDesc& t) {
    const bool cube = t.dim == Latte::E_DIM::DIM_CUBEMAP, is3d = t.dim == Latte::E_DIM::DIM_3D;
    const uint32_t levels = t.first_mip + t.num_mips;
    const uint32_t layers = is3d ? 1 : t.depth;
    // every level and slice untiled first, so the ring is asked for room once
    struct Part {
        Level lv;
        uint32_t level, slice;
    };
    std::vector<Part> parts;
    VkDeviceSize total = 0;
    for (uint32_t level = 0; level < levels; level++) {
        const uint32_t slices = is3d ? (t.depth >> level ? t.depth >> level : 1) : layers;
        for (uint32_t s = 0; s < slices; s++) {
            parts.push_back({Level(), level, s});
            untile(t, tx.tf, level, s, parts.back().lv);
            total += (parts.back().lv.data.size() + 15) & ~(VkDeviceSize)15;
        }
    }
    if (g_before_transfer) g_before_transfer(total);
    if (!tx.img.image) {
        if (!image_create(tx.img, tx.tf.vk, t.width, t.height, levels, layers,
                          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, cube && layers >= 6, is3d,
                          is3d ? t.depth : 1))
            return false;
        image_init_layout(g_vk.cb(), tx.img);
    }
    VkCommandBuffer cb = g_vk.cb();
    Ring& ring = g_vk.frame().ring;
    for (const Part& p : parts) {
        VkDeviceSize off;
        uint8_t* dst = ring.alloc(p.lv.data.size(), 16, off);
        if (!dst && g_before_transfer) {
            // a texture larger than what is left of the ring goes in parts: what is recorded so far runs first
            g_before_transfer(p.lv.data.size());
            dst = ring.alloc(p.lv.data.size(), 16, off);
        }
        if (!dst) {
            LOG("[render] upload ring full: texture %08x left partly loaded", t.addr);
            break;
        }
        memcpy(dst, p.lv.data.data(), p.lv.data.size());
        VkBufferImageCopy r{};
        r.bufferOffset = off;
        r.bufferRowLength = p.lv.ex * (tx.tf.block ? 4 : 1);
        r.bufferImageHeight = p.lv.ey * (tx.tf.block ? 4 : 1);
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, p.level, is3d ? 0 : p.slice, 1};
        r.imageOffset = {0, 0, is3d ? (int32_t)p.slice : 0};
        const uint32_t w = t.width >> p.level ? t.width >> p.level : 1,
                       h = t.height >> p.level ? t.height >> p.level : 1;
        r.imageExtent = {w, h, 1};
        vkCmdCopyBufferToImage(cb, ring.buffer, tx.img.image, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
        g_tex_stats.upload_bytes += p.lv.data.size();
    }
    barrier_all(cb);
    g_tex_stats.uploads++;
    return true;
}
}  // namespace

bool tex_desc_from_regs(const uint32_t* regs, uint32_t base, TexDesc& t) {
    const uint32_t w0 = regs[base], w1 = regs[base + 1], w2 = regs[base + 2], w3 = regs[base + 3],
                   w4 = regs[base + 4], w5 = regs[base + 5];
    t = TexDesc();
    t.addr = w2 << 8;
    if (!t.addr) return false;
    t.mip_addr = w3 << 8;
    t.dim = (Latte::E_DIM)(w0 & 7);
    t.tile = (Latte::E_HWTILEMODE)(w0 >> 3 & 0xF);
    t.pitch = ((w0 >> 8 & 0x7FF) + 1) << 3;
    t.width = (w0 >> 19 & 0x1FFF) + 1;
    t.height = (w1 & 0x1FFF) + 1;
    uint32_t depth = w1 >> 13 & 0x1FFF;
    const uint32_t hw = w1 >> 26 & 0x3F;
    switch (t.dim) {
        case Latte::E_DIM::DIM_2D_ARRAY:
        case Latte::E_DIM::DIM_3D:
        case Latte::E_DIM::DIM_2D_ARRAY_MSAA:
        case Latte::E_DIM::DIM_1D_ARRAY: depth += 1; break;
        case Latte::E_DIM::DIM_CUBEMAP: depth = 6 * (depth + 1); break;
        default:
            if (!depth) depth = 1;
            break;
    }
    t.depth = depth;
    if (t.dim == Latte::E_DIM::DIM_1D || t.dim == Latte::E_DIM::DIM_1D_ARRAY) t.height = 1;
    if (Latte::IsCompressedFormat((E_HWFMT)hw)) t.pitch /= 4;
    t.first_slice = w5 >> 4 & 0x1FFF;
    t.num_slices = (w5 >> 17 & 0x1FFF) + 1 - t.first_slice;
    t.first_mip = w4 >> 28 & 0xF;
    const uint32_t last = w5 & 0xF;
    t.num_mips = last >= t.first_mip ? last + 1 - t.first_mip : 1;
    if (t.dim == Latte::E_DIM::DIM_2D_MSAA) {
        t.first_mip = 0;
        t.num_mips = 1;
    }
    // the GX2 format (LatteTexture_ReconstructGX2Format)
    uint32_t fmt = hw;
    const uint32_t nfa = w4 >> 8 & 3;
    if (nfa == 2) fmt |= 0x800;
    else if (nfa == 1) fmt |= 0x100;
    if (w4 >> 11 & 1) fmt |= 0x400;
    if ((w4 & 3) == 1) fmt |= 0x200;
    t.format = fmt;
    for (int c = 0; c < 4; c++) t.dst_sel[c] = (uint8_t)(w4 >> (16 + 3 * c) & 7);
    if (Latte::TM_IsMacroTiled(t.tile)) {
        t.swizzle = t.addr & 0x700;
        t.addr &= ~0x700u;
    }
    return true;
}

VkFormat depth_target_format() {
    static VkFormat f = VK_FORMAT_UNDEFINED;
    if (f == VK_FORMAT_UNDEFINED) {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.pdev, VK_FORMAT_D24_UNORM_S8_UINT, &p);
        f = (p.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ? VK_FORMAT_D24_UNORM_S8_UINT
                                                                                        : VK_FORMAT_D32_SFLOAT_S8_UINT;
    }
    return f;
}

// vulkan4xenon's colour attachments: R8G8B8A8, B8G8R8A8, A2B10G10R10, R16G16 and R16G16B16A16 float, R32 float
VkFormat color_target_format(uint32_t gx2) {
    switch ((E_HWFMT)(gx2 & 0x3F)) {
        case E_HWFMT::HWFMT_2_10_10_10: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        case E_HWFMT::HWFMT_16_16_16_16_FLOAT:
        case E_HWFMT::HWFMT_16_16_16_16:
        case E_HWFMT::HWFMT_10_11_11_FLOAT:
        case E_HWFMT::HWFMT_11_11_10_FLOAT:
        case E_HWFMT::HWFMT_32_32_FLOAT:
        case E_HWFMT::HWFMT_32_32_32_32_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
        case E_HWFMT::HWFMT_16_16_FLOAT:
        case E_HWFMT::HWFMT_16_16: return VK_FORMAT_R16G16_SFLOAT;
        case E_HWFMT::HWFMT_32_FLOAT:
        case E_HWFMT::HWFMT_16_FLOAT:
        case E_HWFMT::HWFMT_16:
        case E_HWFMT::HWFMT_32: return VK_FORMAT_R32_SFLOAT;
        default: return VK_FORMAT_R8G8B8A8_UNORM;
    }
}

Surface* surface_find(uint32_t addr, uint32_t format) {
    auto it = g_surface_at.find(addr);
    if (it == g_surface_at.end()) return nullptr;
    Surface *last = nullptr, *same = nullptr;
    for (uint64_t k : it->second) {
        auto s = g_surfaces.find(k);
        if (s == g_surfaces.end()) continue;
        Surface* c = &s->second;
        if (!last || c->last_drawn > last->last_drawn) last = c;
        if (format != ~0u && (c->format & 0x3F) == (format & 0x3F) && (!same || c->last_drawn > same->last_drawn))
            same = c;
    }
    return same ? same : last;
}

void surfaces_visit(void (*fn)(Surface&, void*), void* ctx) {
    for (auto& s : g_surfaces) fn(s.second, ctx);
}

Surface* surface_get(uint32_t addr, uint32_t format, uint32_t pitch, uint32_t height, uint32_t slice, bool depth) {
    const VkFormat vk = depth ? depth_target_format() : color_target_format(format);
    uint64_t key = fnv((const uint8_t*)&addr, 4);
    const uint32_t v[] = {(uint32_t)vk, pitch, height, slice, depth};
    key = fnv((const uint8_t*)v, sizeof v, key);
    auto it = g_surfaces.find(key);
    if (it == g_surfaces.end()) {
        Surface s;
        s.addr = addr;
        s.format = format;
        s.pitch = pitch;
        s.height = height;
        s.slice = slice;
        s.depth = depth;
        const VkImageUsageFlags usage =
            (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (g_before_transfer) g_before_transfer(0);
        if (!image_create(s.img, vk, pitch, height, 1, 1, usage)) return nullptr;
        image_init_layout(g_vk.cb(), s.img);
        // a new surface starts from what the guest memory held: black for now
        if (!depth) {
            VkClearColorValue c{};
            VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(g_vk.cb(), s.img.image, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &r);
        } else {
            VkClearDepthStencilValue c{1.0f, 0};
            VkImageSubresourceRange r{VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
            vkCmdClearDepthStencilImage(g_vk.cb(), s.img.image, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &r);
        }
        barrier_all(g_vk.cb());
        it = g_surfaces.emplace(key, std::move(s)).first;
    }
    it->second.last_used = g_frame;
    std::vector<uint64_t>& at = g_surface_at[addr];
    if (std::find(at.begin(), at.end(), key) == at.end()) at.push_back(key);
    return &it->second;
}

VkSampler sampler_get(const uint32_t* w, bool shadow) {
    uint64_t key = fnv((const uint8_t*)w, 12);
    key = fnv((const uint8_t*)&shadow, 1, key);
    auto it = g_samplers.find(key);
    if (it != g_samplers.end()) return it->second;
    auto clamp = [](uint32_t c) {
        switch (c) {
            case 0: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
            case 1: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            case 3: case 5: case 7: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
            case 6: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
            default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        }
    };
    VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    const uint32_t w0 = w[0], w1 = w[1];
    ci.addressModeU = clamp(w0 & 7);
    ci.addressModeV = clamp(w0 >> 3 & 7);
    ci.addressModeW = clamp(w0 >> 6 & 7);
    const uint32_t mag = w0 >> 9 & 7, min = w0 >> 12 & 7, mip = w0 >> 17 & 3;
    ci.magFilter = mag == 0 || mag == 4 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    ci.minFilter = min == 0 || min == 4 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    ci.mipmapMode = mip == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.minLod = (float)(w1 & 0x3FF) / 64.0f;
    ci.maxLod = mip == 0 ? ci.minLod + 0.25f : (float)(w1 >> 10 & 0x3FF) / 64.0f;
    int32_t bias = (int32_t)(w1 >> 20);
    if (bias & 0x800) bias -= 0x1000;
    ci.mipLodBias = (float)bias / 64.0f;
    const uint32_t aniso = w0 >> 19 & 7;
    if (aniso && (min >= 4 || mag >= 4)) {
        ci.anisotropyEnable = VK_TRUE;
        ci.maxAnisotropy = (float)(1u << aniso);
        if (ci.maxAnisotropy > 16) ci.maxAnisotropy = 16;
    }
    const uint32_t border = w0 >> 22 & 3;
    ci.borderColor = border == 1 ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK
                     : border == 2 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                                   : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    if (shadow) {
        ci.compareEnable = VK_TRUE;
        ci.compareOp = (VkCompareOp)(w0 >> 26 & 7);  // NEVER..ALWAYS in Vulkan's order
    }
    // vulkan4xenon's limits, given up one at a time: comparisons of nearest samples only (Xenos filters no
    // comparisons), and borders of transparent black or opaque white (black's colour with alpha 0 is nearest)
    VkSampler s = VK_NULL_HANDLE;
    while (vkCreateSampler(g_vk.dev, &ci, nullptr, &s) != VK_SUCCESS) {
        s = VK_NULL_HANDLE;
        static bool told_filter, told_border;
        if (shadow && (ci.magFilter != VK_FILTER_NEAREST || ci.minFilter != VK_FILTER_NEAREST)) {
            if (!told_filter) LOG("[render] linear comparison samplers refused: nearest ones instead");
            told_filter = true;
            ci.magFilter = ci.minFilter = VK_FILTER_NEAREST;
            ci.anisotropyEnable = VK_FALSE;
        } else if (ci.borderColor == VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK) {
            if (!told_border) LOG("[render] opaque black borders refused: transparent black instead (alpha 0 there)");
            told_border = true;
            ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        } else {
            LOG("[render] vkCreateSampler refused sampler words %08x %08x %08x", w[0], w[1], w[2]);
            break;
        }
    }
    g_samplers[key] = s;
    return s;
}

VkImageView dummy_view(bool cube, bool is_3d, bool array) {
    const int k = cube ? 1 : is_3d ? 2 : array ? 3 : 0;
    Image& d = g_dummy[k];
    if (!d.image) {
        if (g_before_transfer) g_before_transfer(0);
        image_create(d, VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, cube ? 6 : 1,
                     VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, cube, is_3d, 1);
        if (array && !cube) {
            vkDestroyImageView(g_vk.dev, d.view, nullptr);
            d.view = view_create(d, VK_IMAGE_VIEW_TYPE_2D_ARRAY, d.format, {}, 0, 1, 0, 1, VK_IMAGE_ASPECT_COLOR_BIT);
        }
        image_init_layout(g_vk.cb(), d);
        VkClearColorValue c{};
        c.float32[3] = 1.0f;
        VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, cube ? 6u : 1u};
        vkCmdClearColorImage(g_vk.cb(), d.image, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &r);
        barrier_all(g_vk.cb());
    }
    return d.view;
}

VkImageView texture_view(const TexDesc& t, bool shadow, uint64_t frame, uint64_t draw_seq, Surface** from_surface) {
    *from_surface = nullptr;
    const VkComponentMapping swz{sel_swz(t.dst_sel[0]), sel_swz(t.dst_sel[1]), sel_swz(t.dst_sel[2]),
                                 sel_swz(t.dst_sel[3])};
    // a surface drawn at this address
    if (Surface* s = surface_find(t.addr, t.format)) {
        if (s->last_drawn && s->pitch >= t.width && s->height >= t.height && t.dim != Latte::E_DIM::DIM_3D &&
            t.dim != Latte::E_DIM::DIM_CUBEMAP) {
            *from_surface = s;
            g_tex_stats.from_surfaces++;
            const VkImageAspectFlags aspect = s->depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            // views of surfaces are cached in the surface's own map key space via the texture table
            uint64_t key = fnv((const uint8_t*)&s, sizeof s);
            key = fnv((const uint8_t*)t.dst_sel, 4, key);
            key = fnv((const uint8_t*)&t.dim, 4, key);
            Texture& holder = g_textures[key ^ 0x5355524641434521ull];
            holder.surface = s;
            s->last_used = frame;
            auto v = holder.views.find(0);
            if (v == holder.views.end()) {
                const VkImageViewType vt = view_type(t) == VK_IMAGE_VIEW_TYPE_2D_ARRAY ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                                                                                       : VK_IMAGE_VIEW_TYPE_2D;
                VkImageView view = view_create(s->img, vt, s->img.format, s->depth ? VkComponentMapping{} : swz, 0, 1,
                                               0, 1, aspect);
                v = holder.views.emplace(0, view).first;
            }
            holder.last_used = frame;
            return v->second;
        }
    }
    TexFormat tf;
    if (!texture_format(t.format, tf)) {
        if (g_unsupported[t.format]++ == 0) LOG("[render] texture format %03x not handled", t.format);
        g_tex_stats.unsupported++;
        return dummy_view(t.dim == Latte::E_DIM::DIM_CUBEMAP, t.dim == Latte::E_DIM::DIM_3D,
                          view_type(t) == VK_IMAGE_VIEW_TYPE_2D_ARRAY);
    }
    const uint64_t key = desc_key(t);
    Texture& tx = g_textures[key];
    tx.last_used = frame;
    const bool cube = t.dim == Latte::E_DIM::DIM_CUBEMAP, is3d = t.dim == Latte::E_DIM::DIM_3D,
               array = view_type(t) == VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    if (tx.refused || tx.starved_frame == frame) return dummy_view(cube, is3d, array);
    if (!tx.img.image || tx.checked_frame != frame) {
        const uint64_t h = fingerprint(t);
        if (!tx.img.image || h != tx.hash) {
            if (tx.img.image) g_tex_stats.reloads++;
            tx.tf = tf;
            tx.hash = h;
            const uint32_t failures = g_vk.memory_failures;
            if (!upload(tx, t)) {
                // no memory for it now: a stand-in this time, and another try at its next use
                if (g_vk.memory_failures != failures) {
                    tx.hash = 0;
                    tx.starved_frame = frame;
                    return dummy_view(cube, is3d, array);
                }
                if (!tx.img.image) {
                    tx.refused = true;
                    g_tex_stats.unsupported++;
                    LOG("[render] texture %08x %ux%ux%u dim %u format %03x: no image for it; drawn with a stand-in",
                        t.addr, t.width, t.height, t.depth, (unsigned)t.dim, t.format);
                }
                return dummy_view(cube, is3d, array);
            }
        }
        tx.checked_frame = frame;
    }
    uint64_t vkey = (uint64_t)t.first_mip | (uint64_t)t.num_mips << 8 | (uint64_t)t.first_slice << 16 |
                    (uint64_t)(t.num_slices & 0xFFFF) << 32 | (uint64_t)(t.dst_sel[0] | t.dst_sel[1] << 3 |
                                                                         t.dst_sel[2] << 6 | t.dst_sel[3] << 9)
                                                                    << 48;
    auto v = tx.views.find(vkey);
    if (v == tx.views.end()) {
        const VkImageViewType vt = view_type(t);
        uint32_t layers = is3d ? 1 : t.num_slices, first = is3d ? 0 : t.first_slice;
        if (vt == VK_IMAGE_VIEW_TYPE_CUBE) {
            first = 0;
            layers = 6;
        }
        if (first + layers > tx.img.layers) {
            first = 0;
            layers = tx.img.layers;
        }
        uint32_t levels = t.num_mips;
        if (t.first_mip + levels > tx.img.levels) levels = tx.img.levels - t.first_mip;
        VkImageView view = view_create(tx.img, vt == VK_IMAGE_VIEW_TYPE_2D && layers > 1 ? VK_IMAGE_VIEW_TYPE_2D : vt,
                                       tx.img.format, swz, t.first_mip, levels ? levels : 1, first,
                                       vt == VK_IMAGE_VIEW_TYPE_2D ? 1 : layers, VK_IMAGE_ASPECT_COLOR_BIT);
        v = tx.views.emplace(vkey, view).first;
    }
    (void)shadow;
    (void)draw_seq;
    return v->second;
}

namespace {
// what is let go is freed once the frame's commands have run, and only what the frame in flight doesn't use goes:
// last_used + 2 <= frame (vk_ctx: the dead lists of the slot about to be recorded wait for that slot's last frame)
void texture_drop(std::unordered_map<uint64_t, Texture>::iterator it) {
    for (auto& v : it->second.views) {
        if (g_on_view_gone) g_on_view_gone(v.second);
        view_free_later(v.second);
    }
    image_free_later(it->second.img);
    g_textures.erase(it);
}

// with the views made to sample it and the framebuffers drawn into it
void surface_drop(std::unordered_map<uint64_t, Surface>::iterator it) {
    const Surface* s = &it->second;
    for (auto t = g_textures.begin(); t != g_textures.end();) {
        auto next = std::next(t);
        if (t->second.surface == s) texture_drop(t);
        t = next;
    }
    if (g_on_view_gone) g_on_view_gone(it->second.img.view);
    auto at = g_surface_at.find(s->addr);
    if (at != g_surface_at.end()) {
        at->second.erase(std::remove(at->second.begin(), at->second.end(), it->first), at->second.end());
        if (at->second.empty()) g_surface_at.erase(at);
    }
    image_free_later(it->second.img);
    g_surfaces.erase(it);
}

uint64_t image_budget() {
    static int64_t budget = -1;
    if (budget < 0) {
        budget = 0;
        uint32_t used = 0, pool = 0, out = 0;
        if (const char* v = switches::get("BOTW360_IMAGE_MB"))
            budget = (int64_t)atoi(v) << 20;
        else if (plat::gpu_memory(&used, &pool, &out) && pool > 64)
            // the pool less the renderer's own buffers: the upload rings, the swapchain, xsdk's command stream,
            // vulkan4xenon's tile space and index copies (about 32 MB at 8 MB rings), and a margin
            budget = (int64_t)(pool - 40) << 20;
        if (budget) LOG("[render] images kept to %lld MB", (long long)(budget >> 20));
    }
    return (uint64_t)budget;
}

struct TrimStats {
    uint64_t textures = 0, surfaces = 0, bytes = 0, logged = 0;
} g_trim;
}  // namespace

void images_trim(uint64_t frame) {
    g_frame = frame;
    if (frame % 64 == 0) {
        for (auto it = g_textures.begin(); it != g_textures.end();) {
            auto next = std::next(it);
            if (frame - it->second.last_used > 600 && !it->second.refused) texture_drop(it);
            it = next;
        }
    }
    if (frame % 64 == 32) {
        for (auto it = g_surfaces.begin(); it != g_surfaces.end();) {
            auto next = std::next(it);
            if (frame - it->second.last_used > 1800) surface_drop(it);
            it = next;
        }
    }
    const uint64_t budget = image_budget();
    const uint64_t live = g_vk.image_bytes - g_vk.image_bytes_dying;
    if (!budget || live <= budget) return;
    // down to 7/8 of the budget, the longest unused first: textures, then surfaces
    struct Cand {
        uint64_t order, key;
        bool surface;
    };
    std::vector<Cand> c;
    for (auto& t : g_textures)
        if (t.second.img.image && t.second.last_used + 2 <= frame) c.push_back({t.second.last_used, t.first, false});
    for (auto& s : g_surfaces)
        if (s.second.img.image && s.second.last_used + 60 <= frame)
            c.push_back({(1ull << 62) + s.second.last_used, s.first, true});
    std::sort(c.begin(), c.end(), [](const Cand& a, const Cand& b) { return a.order < b.order; });
    const uint64_t target = budget - budget / 8;
    for (const Cand& k : c) {
        if (g_vk.image_bytes - g_vk.image_bytes_dying <= target) break;
        const uint64_t before = g_vk.image_bytes_dying;
        if (k.surface) {
            auto it = g_surfaces.find(k.key);
            if (it == g_surfaces.end()) continue;
            surface_drop(it);
            g_trim.surfaces++;
        } else {
            auto it = g_textures.find(k.key);
            if (it == g_textures.end()) continue;
            texture_drop(it);
            g_trim.textures++;
        }
        g_trim.bytes += g_vk.image_bytes_dying - before;
    }
    if (frame - g_trim.logged >= 600 || !g_trim.logged) {
        g_trim.logged = frame;
        LOG("[render] over the image budget (%llu MB of %llu): %llu textures and %llu surfaces let go so far (%llu MB)",
            (unsigned long long)(live >> 20), (unsigned long long)(budget >> 20), (unsigned long long)g_trim.textures,
            (unsigned long long)g_trim.surfaces, (unsigned long long)(g_trim.bytes >> 20));
    }
}

void textures_report() {
    LOG("[render] textures: %zu cached, %llu uploads (%llu MB), %llu reloads, %llu reads of surfaces, %llu unsupported; "
        "surfaces %zu; images %u (%llu MB); over budget: %llu textures and %llu surfaces let go (%llu MB), "
        "%u images without memory",
        g_textures.size(), (unsigned long long)g_tex_stats.uploads,
        (unsigned long long)(g_tex_stats.upload_bytes >> 20), (unsigned long long)g_tex_stats.reloads,
        (unsigned long long)g_tex_stats.from_surfaces, (unsigned long long)g_tex_stats.unsupported, g_surfaces.size(),
        g_vk.image_count, (unsigned long long)(g_vk.image_bytes >> 20), (unsigned long long)g_trim.textures,
        (unsigned long long)g_trim.surfaces, (unsigned long long)(g_trim.bytes >> 20), g_vk.memory_failures);
}
}  // namespace latte::render
