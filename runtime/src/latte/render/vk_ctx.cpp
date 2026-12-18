// The Vulkan side of the renderer: see vk_ctx.h.
#include "vk_ctx.h"

#include <cmath>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <zlib.h>

#include "../../log.h"
#include "renderer.h"

namespace latte::render {
Ctx g_vk;

bool vk_ok(const char* what, VkResult r) {
    if (r != VK_SUCCESS) LOG("[render] %s returned %d", what, (int)r);
    return r == VK_SUCCESS;
}

namespace {
uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < g_vk.mem.memoryTypeCount; i++)
        if ((bits >> i & 1) && (g_vk.mem.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

bool ring_create(Ring& r, VkDeviceSize size) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
               VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (!vk_ok("vkCreateBuffer (ring)", vkCreateBuffer(g_vk.dev, &bi, nullptr, &r.buffer))) return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_vk.dev, r.buffer, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex =
        memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX) return false;
    if (!vk_ok("vkAllocateMemory (ring)", vkAllocateMemory(g_vk.dev, &ai, nullptr, &r.memory))) return false;
    vkBindBufferMemory(g_vk.dev, r.buffer, r.memory, 0);
    void* p = nullptr;
    if (!vk_ok("vkMapMemory (ring)", vkMapMemory(g_vk.dev, r.memory, 0, VK_WHOLE_SIZE, 0, &p))) return false;
    r.map = (uint8_t*)p;
    r.size = size;
    return true;
}

// ---- display (console) ----
bool display_open() {
    uint32_t count = 1;
    VkDisplayPropertiesKHR display;
    if (!vk_ok("vkGetPhysicalDeviceDisplayPropertiesKHR",
               vkGetPhysicalDeviceDisplayPropertiesKHR(g_vk.pdev, &count, &display)) || !count)
        return false;
    count = 1;
    VkDisplayModePropertiesKHR mode;
    if (!vk_ok("vkGetDisplayModePropertiesKHR", vkGetDisplayModePropertiesKHR(g_vk.pdev, display.display, &count, &mode)))
        return false;
    VkDisplaySurfaceCreateInfoKHR si{VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR};
    si.displayMode = mode.displayMode;
    si.planeIndex = 0;
    si.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    si.alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
    si.imageExtent = mode.parameters.visibleRegion;
    if (!vk_ok("vkCreateDisplayPlaneSurfaceKHR", vkCreateDisplayPlaneSurfaceKHR(g_vk.instance, &si, nullptr, &g_vk.surface)))
        return false;
    g_vk.sc_width = si.imageExtent.width;
    g_vk.sc_height = si.imageExtent.height;
    VkSwapchainCreateInfoKHR sc{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    sc.surface = g_vk.surface;
    sc.minImageCount = 2;
    sc.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    sc.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    sc.imageExtent = si.imageExtent;
    sc.imageArrayLayers = 1;
    sc.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sc.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    sc.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sc.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    sc.clipped = VK_TRUE;
    if (!vk_ok("vkCreateSwapchainKHR", vkCreateSwapchainKHR(g_vk.dev, &sc, nullptr, &g_vk.swapchain))) return false;
    uint32_t n = 0;
    vkGetSwapchainImagesKHR(g_vk.dev, g_vk.swapchain, &n, nullptr);
    g_vk.sc_images.resize(n);
    vkGetSwapchainImagesKHR(g_vk.dev, g_vk.swapchain, &n, g_vk.sc_images.data());
    LOG("[render] display %ux%u, %u buffers", g_vk.sc_width, g_vk.sc_height, n);
    return true;
}

// ---- PNG dumps (test host) ----
struct Dump {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;
    std::string path;
    int frame = 0;
    int stats = 0;  // 1: R32F, 2: D24 (low 24 bits), 3: D32F
};
std::vector<Dump> g_dumps;

void put32(std::string& s, uint32_t v) {
    s.push_back((char)(v >> 24));
    s.push_back((char)(v >> 16));
    s.push_back((char)(v >> 8));
    s.push_back((char)v);
}
void chunk(FILE* f, const char* type, const std::string& data) {
    std::string c;
    put32(c, (uint32_t)data.size());
    c += type;
    c += data;
    uint32_t crc = crc32(0, (const Bytef*)c.data() + 4, (uInt)(c.size() - 4));
    put32(c, crc);
    fwrite(c.data(), 1, c.size(), f);
}

void png_write(const char* path, const uint8_t* rgba, uint32_t w, uint32_t h) {
    std::string raw;
    raw.reserve((size_t)(w * 3 + 1) * h);
    for (uint32_t y = 0; y < h; y++) {
        raw.push_back(0);
        const uint8_t* row = rgba + (size_t)y * w * 4;
        for (uint32_t x = 0; x < w; x++) raw.append((const char*)row + x * 4, 3);
    }
    z_stream z{};
    deflateInit(&z, 6);
    std::string out(deflateBound(&z, (uLong)raw.size()), '\0');
    z.next_in = (Bytef*)raw.data();
    z.avail_in = (uInt)raw.size();
    z.next_out = (Bytef*)out.data();
    z.avail_out = (uInt)out.size();
    deflate(&z, Z_FINISH);
    out.resize(z.total_out);
    deflateEnd(&z);
    FILE* f = fopen(path, "wb");
    if (!f) {
        LOG("[render] could not write %s", path);
        return;
    }
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    std::string ihdr;
    put32(ihdr, w);
    put32(ihdr, h);
    ihdr += std::string("\x08\x02\x00\x00\x00", 5);  // 8-bit RGB
    chunk(f, "IHDR", ihdr);
    chunk(f, "IDAT", out);
    chunk(f, "IEND", "");
    fclose(f);
}
}  // namespace

uint8_t* Ring::alloc(VkDeviceSize n, VkDeviceSize align, VkDeviceSize& offset) {
    const VkDeviceSize at = (used + align - 1) & ~(align - 1);
    if (at + n > size) return nullptr;
    offset = at;
    used = at + n;
    return map + at;
}

namespace {
bool vk_open_parts(bool display, VkDeviceSize ring_bytes) {
    const char* inst_ext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME};
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "botw360";
    app.apiVersion = VK_API_VERSION_1_0;
    VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ii.pApplicationInfo = &app;
    ii.enabledExtensionCount = display ? 2 : 0;
    ii.ppEnabledExtensionNames = inst_ext;
    if (!vk_ok("vkCreateInstance", vkCreateInstance(&ii, nullptr, &g_vk.instance))) return false;
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(g_vk.instance, &n, nullptr);
    if (!n) {
        LOG("[render] no Vulkan device");
        return false;
    }
    std::vector<VkPhysicalDevice> devs(n);
    vkEnumeratePhysicalDevices(g_vk.instance, &n, devs.data());
    g_vk.pdev = devs[0];
    vkGetPhysicalDeviceProperties(g_vk.pdev, &g_vk.props);
    vkGetPhysicalDeviceMemoryProperties(g_vk.pdev, &g_vk.mem);
    LOG("[render] device: %s", g_vk.props.deviceName);

    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = 0;
    qi.queueCount = 1;
    qi.pQueuePriorities = &prio;
    VkPhysicalDeviceFeatures feat{};
    feat.independentBlend = VK_TRUE;
    feat.samplerAnisotropy = VK_TRUE;
    const char* dev_ext[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME};
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = display ? 2 : 1;
    di.ppEnabledExtensionNames = display ? dev_ext : dev_ext + 1;
    di.pEnabledFeatures = &feat;
    if (!vk_ok("vkCreateDevice", vkCreateDevice(g_vk.pdev, &di, nullptr, &g_vk.dev))) return false;
    vkGetDeviceQueue(g_vk.dev, 0, 0, &g_vk.queue);

    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    if (!vk_ok("vkCreateCommandPool", vkCreateCommandPool(g_vk.dev, &pi, nullptr, &g_vk.cmd_pool))) return false;
    for (Frame& f : g_vk.frames) {
        VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ca.commandPool = g_vk.cmd_pool;
        ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ca.commandBufferCount = 1;
        if (!vk_ok("vkAllocateCommandBuffers", vkAllocateCommandBuffers(g_vk.dev, &ca, &f.cb))) return false;
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (!vk_ok("vkCreateFence", vkCreateFence(g_vk.dev, &fi, nullptr, &f.fence))) return false;
        const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32768},
                                              {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32768}};
        VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dp.maxSets = 16384;
        dp.poolSizeCount = 2;
        dp.pPoolSizes = sizes;
        if (!vk_ok("vkCreateDescriptorPool", vkCreateDescriptorPool(g_vk.dev, &dp, nullptr, &f.pool))) return false;
        if (!ring_create(f.ring, ring_bytes)) return false;
    }
    if (display && !display_open()) return false;
    return true;
}

// A start that failed part way: what it made goes, the device last. On the console vkDestroyDevice closes xsdk's GPU,
// so the status screen can open it again (a second xsdk_gpu_open while vulkan4xenon held it ended the fifth console
// candidate with an assertion).
void vk_abandon() {
    if (g_vk.dev) {
        vkDeviceWaitIdle(g_vk.dev);
        if (g_vk.swapchain) vkDestroySwapchainKHR(g_vk.dev, g_vk.swapchain, nullptr);
        for (Frame& f : g_vk.frames) {
            if (f.ring.map) vkUnmapMemory(g_vk.dev, f.ring.memory);
            if (f.ring.buffer) vkDestroyBuffer(g_vk.dev, f.ring.buffer, nullptr);
            if (f.ring.memory) vkFreeMemory(g_vk.dev, f.ring.memory, nullptr);
            if (f.pool) vkDestroyDescriptorPool(g_vk.dev, f.pool, nullptr);
            if (f.fence) vkDestroyFence(g_vk.dev, f.fence, nullptr);
        }
        if (g_vk.cmd_pool) vkDestroyCommandPool(g_vk.dev, g_vk.cmd_pool, nullptr);
        vkDestroyDevice(g_vk.dev, nullptr);
    }
    if (g_vk.instance) {
        if (g_vk.surface) vkDestroySurfaceKHR(g_vk.instance, g_vk.surface, nullptr);
        vkDestroyInstance(g_vk.instance, nullptr);
    }
    g_vk = Ctx();
}
}  // namespace

bool vk_open(bool display, VkDeviceSize ring_bytes) {
    if (vk_open_parts(display, ring_bytes)) return true;
    vk_abandon();
    return false;
}

namespace {
// once the frame's commands have run
void frame_done(Frame& f) {
    png_dumps_finish();
    for (Image& img : f.dead_images) {
        if (img.view) vkDestroyImageView(g_vk.dev, img.view, nullptr);
        vkDestroyImage(g_vk.dev, img.image, nullptr);
        vkFreeMemory(g_vk.dev, img.memory, nullptr);
        g_vk.image_bytes -= img.bytes;
        g_vk.image_bytes_dying -= img.bytes;
        g_vk.image_count--;
    }
    f.dead_images.clear();
    for (VkFramebuffer fb : f.dead_framebuffers) vkDestroyFramebuffer(g_vk.dev, fb, nullptr);
    f.dead_framebuffers.clear();
    for (VkImageView v : f.dead_views) vkDestroyImageView(g_vk.dev, v, nullptr);
    f.dead_views.clear();
}
}  // namespace

void vk_begin_frame() {
    Frame& f = g_vk.frame();
    if (f.recording) return;
    if (f.submitted) {
        const uint64_t t0 = frame_times_on() ? frame_time_now_us() : 0;
        vkWaitForFences(g_vk.dev, 1, &f.fence, VK_TRUE, UINT64_MAX);
        if (t0) frame_time_add(FT_FENCE, frame_time_now_us() - t0);
        vkResetFences(g_vk.dev, 1, &f.fence);
        f.submitted = false;
        frame_done(f);
    }
    vkResetDescriptorPool(g_vk.dev, f.pool, 0);
    f.ring.used = 0;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(f.cb, &bi);
    f.recording = true;
}

void vk_submit_frame() {
    Frame& f = g_vk.frame();
    if (!f.recording) return;
    vkEndCommandBuffer(f.cb);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &f.cb;
    vk_ok("vkQueueSubmit", vkQueueSubmit(g_vk.queue, 1, &si, f.fence));
    f.recording = false;
    f.submitted = true;
    g_vk.cur = (g_vk.cur + 1) % kFrames;
}

void vk_flush_wait() {
    Frame& f = g_vk.frame();
    if (!f.recording) return;
    vkEndCommandBuffer(f.cb);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &f.cb;
    const uint64_t t0 = frame_times_on() ? frame_time_now_us() : 0;
    vk_ok("vkQueueSubmit", vkQueueSubmit(g_vk.queue, 1, &si, f.fence));
    vkWaitForFences(g_vk.dev, 1, &f.fence, VK_TRUE, UINT64_MAX);
    if (t0) frame_time_add(FT_FLUSH, frame_time_now_us() - t0);
    vkResetFences(g_vk.dev, 1, &f.fence);
    frame_done(f);
    vkResetDescriptorPool(g_vk.dev, f.pool, 0);
    f.ring.used = 0;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(f.cb, &bi);
}

void vk_wait_idle() {
    vkDeviceWaitIdle(g_vk.dev);
    png_dumps_finish();
}

bool image_create(Image& img, VkFormat format, uint32_t w, uint32_t h, uint32_t levels, uint32_t layers,
                  VkImageUsageFlags usage, bool cube, bool is_3d, uint32_t depth) {
    img = Image();
    img.format = format;
    img.width = w;
    img.height = h;
    img.depth = is_3d ? depth : 1;
    img.levels = levels;
    img.layers = layers;
    img.cube = cube;
    img.is_3d = is_3d;
    img.is_depth = format == VK_FORMAT_D24_UNORM_S8_UINT || format == VK_FORMAT_D32_SFLOAT ||
                   format == VK_FORMAT_D16_UNORM || format == VK_FORMAT_D32_SFLOAT_S8_UINT;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = is_3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent = {w, h, img.depth};
    ci.mipLevels = levels;
    ci.arrayLayers = layers;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!vk_ok("vkCreateImage", vkCreateImage(g_vk.dev, &ci, nullptr, &img.image))) {
        LOG("[render] image %ux%u x%u levels %u format %d usage %x", w, h, layers, levels, (int)format, usage);
        return false;
    }
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(g_vk.dev, img.image, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX) ai.memoryTypeIndex = memory_type(req.memoryTypeBits, 0);
    if (vkAllocateMemory(g_vk.dev, &ai, nullptr, &img.memory) != VK_SUCCESS) {
        // the image budget (textures.cpp) keeps this rare; the console's log takes one line in 64
        if (g_vk.memory_failures++ % 64 == 0)
            LOG("[render] no memory for a %ux%u image (%llu KB): %u such so far, %llu MB in images", w, h,
                (unsigned long long)(req.size >> 10), g_vk.memory_failures,
                (unsigned long long)(g_vk.image_bytes >> 20));
        vkDestroyImage(g_vk.dev, img.image, nullptr);
        img.image = VK_NULL_HANDLE;
        return false;
    }
    vkBindImageMemory(g_vk.dev, img.image, img.memory, 0);
    img.bytes = req.size;
    g_vk.image_bytes += req.size;
    g_vk.image_count++;
    const VkImageAspectFlags aspect = img.is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT |
                                                         (format == VK_FORMAT_D24_UNORM_S8_UINT ||
                                                                  format == VK_FORMAT_D32_SFLOAT_S8_UINT
                                                              ? VK_IMAGE_ASPECT_STENCIL_BIT
                                                              : 0)
                                                   : VK_IMAGE_ASPECT_COLOR_BIT;
    const VkImageViewType type = is_3d ? VK_IMAGE_VIEW_TYPE_3D
                                 : cube ? VK_IMAGE_VIEW_TYPE_CUBE
                                 : layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                                              : VK_IMAGE_VIEW_TYPE_2D;
    img.view = view_create(img, type, format, {}, 0, levels, 0, layers, aspect);
    return img.view != VK_NULL_HANDLE;
}

void image_free_later(Image& img) {
    if (img.image) {
        g_vk.frame().dead_images.push_back(img);
        g_vk.image_bytes_dying += img.bytes;
    }
    img = Image();
}

void view_free_later(VkImageView view) {
    if (view) g_vk.frame().dead_views.push_back(view);
}

VkImageView view_create(const Image& img, VkImageViewType type, VkFormat format, VkComponentMapping swz,
                        uint32_t base_level, uint32_t levels, uint32_t base_layer, uint32_t layers,
                        VkImageAspectFlags aspect) {
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img.image;
    vi.viewType = type;
    vi.format = format;
    vi.components = swz;
    vi.subresourceRange = {aspect, base_level, levels, base_layer, layers};
    VkImageView v = VK_NULL_HANDLE;
    vk_ok("vkCreateImageView", vkCreateImageView(g_vk.dev, &vi, nullptr, &v));
    return v;
}

void barrier_all(VkCommandBuffer cb) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                         nullptr, 0, nullptr);
}

void image_init_layout(VkCommandBuffer cb, const Image& img) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img.image;
    b.subresourceRange = {img.is_depth ? (VkImageAspectFlags)(VK_IMAGE_ASPECT_DEPTH_BIT |
                                                               (img.format == VK_FORMAT_D24_UNORM_S8_UINT
                                                                    ? VK_IMAGE_ASPECT_STENCIL_BIT
                                                                    : 0))
                                        : (VkImageAspectFlags)VK_IMAGE_ASPECT_COLOR_BIT,
                          0, img.levels, 0, img.layers};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
}

void png_dump_later(const Image& img, const char* path) {
    Dump d;
    d.w = img.width;
    d.h = img.height;
    d.path = path;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = (VkDeviceSize)d.w * d.h * 4;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (!vk_ok("vkCreateBuffer (dump)", vkCreateBuffer(g_vk.dev, &bi, nullptr, &d.buffer))) return;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_vk.dev, d.buffer, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex =
        memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (!vk_ok("vkAllocateMemory (dump)", vkAllocateMemory(g_vk.dev, &ai, nullptr, &d.memory))) return;
    vkBindBufferMemory(g_vk.dev, d.buffer, d.memory, 0);
    VkCommandBuffer cb = g_vk.cb();
    barrier_all(cb);
    VkBufferImageCopy r{};
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {d.w, d.h, 1};
    vkCmdCopyImageToBuffer(cb, img.image, VK_IMAGE_LAYOUT_GENERAL, d.buffer, 1, &r);
    barrier_all(cb);
    g_dumps.push_back(d);
}

void stats_later(const Image& img, VkImageAspectFlags aspect, const char* label) {
    Dump d;
    d.w = img.width;
    d.h = img.height;
    d.path = label;
    d.stats = aspect == VK_IMAGE_ASPECT_DEPTH_BIT ? (img.format == VK_FORMAT_D24_UNORM_S8_UINT ? 2 : 3) : 1;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = (VkDeviceSize)d.w * d.h * 4;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (!vk_ok("vkCreateBuffer (stats)", vkCreateBuffer(g_vk.dev, &bi, nullptr, &d.buffer))) return;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_vk.dev, d.buffer, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex =
        memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (!vk_ok("vkAllocateMemory (stats)", vkAllocateMemory(g_vk.dev, &ai, nullptr, &d.memory))) return;
    vkBindBufferMemory(g_vk.dev, d.buffer, d.memory, 0);
    VkCommandBuffer cb = g_vk.cb();
    barrier_all(cb);
    VkBufferImageCopy r{};
    r.imageSubresource = {aspect, 0, 0, 1};
    r.imageExtent = {d.w, d.h, 1};
    vkCmdCopyImageToBuffer(cb, img.image, VK_IMAGE_LAYOUT_GENERAL, d.buffer, 1, &r);
    barrier_all(cb);
    g_dumps.push_back(d);
}

static void stats_write(const Dump& d, const uint8_t* p) {
    double sum = 0;
    float lo = INFINITY, hi = -INFINITY;
    uint32_t nans = 0, zeros = 0;
    const size_t n = (size_t)d.w * d.h;
    for (size_t i = 0; i < n; i++) {
        uint32_t u;
        memcpy(&u, p + 4 * i, 4);
        float v;
        if (d.stats == 2) v = (float)(u & 0xFFFFFF) / 16777215.0f;
        else memcpy(&v, &u, 4);
        if (v != v) { nans++; continue; }
        if (v == 0) zeros++;
        lo = v < lo ? v : lo;
        hi = v > hi ? v : hi;
        sum += v;
    }
    LOG("[render] stats %s: min %g max %g mean %g, zeros %u, NaNs %u, centre %g", d.path.c_str(), lo, hi,
        n > nans ? sum / (double)(n - nans) : 0.0, zeros, nans, [&] {
            uint32_t u;
            memcpy(&u, p + 4 * ((size_t)(d.h / 2) * d.w + d.w / 2), 4);
            float v;
            if (d.stats == 2) v = (float)(u & 0xFFFFFF) / 16777215.0f;
            else memcpy(&v, &u, 4);
            return v;
        }());
}

void png_dumps_finish() {
    for (size_t i = 0; i < g_dumps.size();) {
        Dump& d = g_dumps[i];
        // written once no frame in flight still holds it: the caller waits for the frame first
        bool idle = true;
        for (Frame& f : g_vk.frames)
            if (f.submitted && vkGetFenceStatus(g_vk.dev, f.fence) != VK_SUCCESS) idle = false;
        if (!idle) {
            i++;
            continue;
        }
        void* p = nullptr;
        if (vkMapMemory(g_vk.dev, d.memory, 0, VK_WHOLE_SIZE, 0, &p) == VK_SUCCESS) {
            if (d.stats) stats_write(d, (const uint8_t*)p);
            else png_write(d.path.c_str(), (const uint8_t*)p, d.w, d.h);
            vkUnmapMemory(g_vk.dev, d.memory);
            if (!d.stats) LOG("[render] wrote %s", d.path.c_str());
        }
        vkDestroyBuffer(g_vk.dev, d.buffer, nullptr);
        vkFreeMemory(g_vk.dev, d.memory, nullptr);
        g_dumps.erase(g_dumps.begin() + (long)i);
    }
}
}  // namespace latte::render
