// The Vulkan side of the renderer: one device, the frames in flight, an upload ring per frame, images.
//
// The same code drives vulkan4xenon on the console and any Vulkan driver on the test host (lavapipe in WSL, no
// window): the renderer keeps to what vulkan4xenon has (docs/SUPPORT.md there), so what the host draws is what the
// console should. On the host the TV image is saved as a PNG every so often instead of shown.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <vector>

#include <vulkan/vulkan.h>

namespace latte::render {

constexpr int kFrames = 2;  // frames in flight

struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;  // all of it, identity swizzle (attachments, copies)
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0, depth = 1, layers = 1, levels = 1;
    bool is_depth = false, cube = false, is_3d = false;
    VkDeviceSize bytes = 0;
};

// A host-visible buffer written once per frame from its start: vertices, indices, uniforms and texture uploads.
struct Ring {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint8_t* map = nullptr;
    VkDeviceSize size = 0, used = 0;
    // room for n bytes at an offset aligned to align; nullptr when the ring is full
    uint8_t* alloc(VkDeviceSize n, VkDeviceSize align, VkDeviceSize& offset);
};

struct Frame {
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    Ring ring;
    bool recording = false, submitted = false;
    std::vector<Image> dead_images;  // freed once this frame's commands have run
    std::vector<VkFramebuffer> dead_framebuffers;
    std::vector<VkImageView> dead_views;
};

struct Ctx {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice pdev = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties mem{};
    VkPhysicalDeviceProperties props{};
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    Frame frames[kFrames];
    int cur = 0;
    // console: the display's swapchain
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    std::vector<VkImage> sc_images;
    uint32_t sc_width = 0, sc_height = 0;
    VkDeviceSize image_bytes = 0;  // live images' memory
    VkDeviceSize image_bytes_dying = 0;  // of those, the ones let go and freed when their frame's commands have run
    uint32_t image_count = 0;
    uint32_t memory_failures = 0;  // images whose memory the device didn't have

    Frame& frame() { return frames[cur]; }
    VkCommandBuffer cb() { return frames[cur].cb; }
};

extern Ctx g_vk;

bool vk_open(bool display, VkDeviceSize ring_bytes);
bool vk_ok(const char* what, VkResult r);
// begins the current frame's command buffer if it isn't recording (waiting for its last submission first)
void vk_begin_frame();
// submits the current frame (no wait) and moves to the next
void vk_submit_frame();
// mid-frame, when the ring or the descriptor pool runs out: submits what is recorded, waits for it to run, and goes on
// recording in the same frame with its ring and descriptor pool empty
void vk_flush_wait();
void vk_wait_idle();

bool image_create(Image& img, VkFormat format, uint32_t w, uint32_t h, uint32_t levels, uint32_t layers,
                  VkImageUsageFlags usage, bool cube = false, bool is_3d = false, uint32_t depth = 1);
void image_free_later(Image& img);  // after the current frame's commands
void view_free_later(VkImageView view);
VkImageView view_create(const Image& img, VkImageViewType type, VkFormat format, VkComponentMapping swz,
                        uint32_t base_level, uint32_t levels, uint32_t base_layer, uint32_t layers,
                        VkImageAspectFlags aspect);

// a full barrier: everything before against everything after (images stay in VK_IMAGE_LAYOUT_GENERAL)
void barrier_all(VkCommandBuffer cb);
// an image's first use: UNDEFINED to GENERAL
void image_init_layout(VkCommandBuffer cb, const Image& img);

// test host: writes the image (R8G8B8A8, w x h) to path as a PNG once the frame's commands have run
void png_dump_later(const Image& img, const char* path);
// (trace) a single-channel 32-bit image's min, max and mean (R32F, or a depth aspect), logged once the frame has run
void stats_later(const Image& img, VkImageAspectFlags aspect, const char* label);
void png_dumps_finish();  // writes those done
}  // namespace latte::render
