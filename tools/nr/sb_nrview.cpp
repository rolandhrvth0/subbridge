// SubBridge experiment: GPU-only Game View with DLSS 5 neural rendering (DLSSNR-AMD runtime, AMD RDNA4, X11).
//   sb-nrview <root with dlssnr-amd/> <width> <height> <shm file> [neural 0/1]
// shm: two slots of NV12 (w*h*3/2 bytes each). stdin: "f <slot>\n" show that slot, "n 0|1\n" neural off/on,
// "s 0-3\n" sharpening level, "l 0|1\n" latency mode (even / fast), "h 0|1\n" HUD, "q\n" quit.
// stdout: "ready <build ms>", "win <xid>", then "done <slot> <ms>" per frame, "state n=.. s=.. l=.. h=.." whenever
// a switch changes (also from the window's own keys: F1 HUD, D DLSS 5, S sharpening, L latency), "closed" when the
// window is closed. The picture never comes back to the CPU: upload NV12 -> GPU convert -> NR -> blit -> present.
// Frame generation (lsfg-vk) attaches to this program's swapchain as a Vulkan layer.
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <ctime>
#include <cstring>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <sys/select.h>
#include <unistd.h>
#include <vector>
#include <xcb/xcb.h>
#define VK_USE_PLATFORM_XCB_KHR
#include <vulkan/vulkan.h>
#include "nrvk.hpp"
#include "nr_runtime.hpp"
#include "nv12_rgba.h"
#include "fg/fg.hpp"
#include "fg/nv12_rgba32f.h"
#include "post.h"
#include "present.h"
#include "hud.hpp"
#include <atomic>
#include <mutex>
#include <thread>

#define CK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) throw std::runtime_error(std::string(#x) + " = " + std::to_string(r_)); } while (0)

static xcb_atom_t atom(xcb_connection_t* c, const char* name) {
    auto r = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, std::strlen(name), name), nullptr);
    xcb_atom_t a = r ? r->atom : 0; free(r); return a;
}

// Direct capture (SB_V4L2=/dev/videoN): the worker reads the card itself, so nothing in SubBridge's Python process
// (OCR, translation, GUI) can delay a frame. NV12, mmap buffers, newest frame wins. Every SB_SHARE_MS the frame
// is also copied (tightly packed) to shm slot 0 and "o 0" is printed: SubBridge reads its subtitles from that.
struct Card {
    int fd = -1; uint32_t w{}, h{}, bpl{}, fps{};
    struct B { void* p; size_t n; }; std::vector<B> bufs;
    std::string path;
    std::chrono::steady_clock::time_point last_frame, opened;
    static int xioctl(int fd, unsigned long r, void* a) { int e; do e = ioctl(fd, r, a); while (e < 0 && errno == EINTR); return e; }
    bool open_dev() {
        close_dev();
        fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK);
        if (fd < 0) return false;
        v4l2_format f{}; f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        f.fmt.pix.width = w; f.fmt.pix.height = h; f.fmt.pix.pixelformat = V4L2_PIX_FMT_NV12; f.fmt.pix.field = V4L2_FIELD_NONE;
        if (xioctl(fd, VIDIOC_S_FMT, &f) < 0 || f.fmt.pix.pixelformat != V4L2_PIX_FMT_NV12 || f.fmt.pix.width != w ||
            f.fmt.pix.height != h) { close_dev(); return false; }
        bpl = f.fmt.pix.bytesperline ? f.fmt.pix.bytesperline : w;
        v4l2_streamparm sp{}; sp.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        sp.parm.capture.timeperframe.numerator = 1; sp.parm.capture.timeperframe.denominator = fps;
        xioctl(fd, VIDIOC_S_PARM, &sp);
        v4l2_requestbuffers rb{}; rb.count = 4; rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; rb.memory = V4L2_MEMORY_MMAP;
        if (xioctl(fd, VIDIOC_REQBUFS, &rb) < 0 || rb.count < 2) { close_dev(); return false; }
        for (uint32_t i = 0; i < rb.count; ++i) {
            v4l2_buffer b{}; b.type = rb.type; b.memory = V4L2_MEMORY_MMAP; b.index = i;
            if (xioctl(fd, VIDIOC_QUERYBUF, &b) < 0) { close_dev(); return false; }
            void* p = mmap(nullptr, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
            if (p == MAP_FAILED) { close_dev(); return false; }
            bufs.push_back({p, b.length});
            xioctl(fd, VIDIOC_QBUF, &b);
        }
        v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (xioctl(fd, VIDIOC_STREAMON, &t) < 0) { close_dev(); return false; }
        opened = last_frame = std::chrono::steady_clock::now();
        return true;
    }
    void close_dev() {
        if (fd >= 0) { v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE; xioctl(fd, VIDIOC_STREAMOFF, &t); }
        for (auto& b : bufs) munmap(b.p, b.n);
        bufs.clear();
        if (fd >= 0) ::close(fd);
        fd = -1;
    }
    // newest complete frame copied (tight NV12) into dst; returns false if none was waiting
    unsigned dropped = 0, grabbed = 0;      // pictures skipped because a newer one was waiting / taken
    double last_ts = 0;                     // when the card captured the last picture (CLOCK_MONOTONIC, ms)
    uint32_t last_seq = 0;                  // the card's own picture counter (counts the ones we skipped too)
    uint8_t sig[16384];                     // luma samples of the last picture (repeat detection), from the card's buffer
    // dst2 (optional): a second copy, made from the card's own buffer (ordinary cached memory). Never copy back out
    // of a Vulkan staging buffer: that memory is write-combined and reading 5.5 MB from it stalls ~15 ms.
    bool grab(uint8_t* dst, uint8_t* dst2 = nullptr) {
        v4l2_buffer b{}, got{}; bool have = false;
        for (;;) {
            b = {}; b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; b.memory = V4L2_MEMORY_MMAP;
            if (xioctl(fd, VIDIOC_DQBUF, &b) < 0) break;
            if (have) { xioctl(fd, VIDIOC_QBUF, &got); ++dropped; }   // an older one: give it straight back
            got = b; have = true;
        }
        if (!have) return false;
        const uint8_t* src = static_cast<const uint8_t*>(bufs[got.index].p);
        const bool ok = !(got.flags & V4L2_BUF_FLAG_ERROR) && got.bytesused >= size_t(bpl) * h * 3 / 2;
        if (ok) {
            for (int i = 0; i < 16384; ++i)
                sig[i] = src[size_t((i * 7919u) % (h * 9 / 10) + h / 20) * bpl + (size_t(i) * 104729u) % w];
            for (uint8_t* d : {dst, dst2}) {
                if (!d) continue;
                if (bpl == w) std::memcpy(d, src, size_t(w) * h * 3 / 2);
                else for (uint32_t y = 0; y < h * 3 / 2; ++y) std::memcpy(d + size_t(y) * w, src + size_t(y) * bpl, w);
            }
            last_frame = std::chrono::steady_clock::now();
            last_ts = got.timestamp.tv_sec * 1000.0 + got.timestamp.tv_usec / 1000.0;
            last_seq = got.sequence;
        }
        xioctl(fd, VIDIOC_QBUF, &got);
        if (ok) ++grabbed;
        return ok;
    }
};

struct App {
    // window
    xcb_connection_t* xc{}; xcb_window_t win{}; xcb_atom_t wm_delete{}, wm_state{}, wm_full{};
    bool fullscreen = false;
    // vulkan
    VkInstance inst{}; VkPhysicalDevice phys{}; VkDevice dev{}; VkQueue queue{}; uint32_t family{};
    bool fg = false;                 // SubBridge frame generation: the network/convert on an async compute queue
    VkQueue cqueue{}; uint32_t cfamily{};
    int latency_mode = 0;            // 0 even (FIFO, paced on the card's clock), 1 fast (MAILBOX, shown on arrival)
    bool lsfg = false;               // lsfg-vk sits on our swapchain: it needs FIFO and does not pass present ids on
    bool present_wait = false;       // VK_KHR_present_wait: the real card -> screen latency can be measured
    bool mailbox_ok = false;
    VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
    PFN_vkWaitForPresentKHR wait_present{};   // not exported by the loader: from vkGetDeviceProcAddr
    std::recursive_mutex swap_mx;    // vkWaitForPresentKHR (latency thread) vs acquire / present / recreate
    VkSurfaceKHR surface{}; VkSwapchainKHR swap{}; VkFormat swap_fmt{}; VkExtent2D swap_ext{};
    std::vector<VkImage> swap_imgs;
    nrvk::Context ctx;
    uint32_t w{}, h{}; size_t slot_bytes{};
    uint8_t* shm{};

    void create_window() {
        xc = xcb_connect(nullptr, nullptr);
        if (xcb_connection_has_error(xc)) throw std::runtime_error("cannot open X display");
        xcb_screen_t* s = xcb_setup_roots_iterator(xcb_get_setup(xc)).data;
        win = xcb_generate_id(xc);
        uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK;
        uint32_t vals[] = {s->black_pixel, XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_STRUCTURE_NOTIFY |
                                           XCB_EVENT_MASK_BUTTON_PRESS};
        xcb_create_window(xc, XCB_COPY_FROM_PARENT, win, s->root, 0, 0, 1280, 720, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, s->root_visual, mask, vals);
        const char* title = "SubBridge – Játéknézet";
        xcb_change_property(xc, XCB_PROP_MODE_REPLACE, win, atom(xc, "_NET_WM_NAME"), atom(xc, "UTF8_STRING"), 8,
                            std::strlen(title), title);
        const char cls[] = "sb-nrview\0SubBridge";
        xcb_change_property(xc, XCB_PROP_MODE_REPLACE, win, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8, sizeof cls, cls);
        wm_delete = atom(xc, "WM_DELETE_WINDOW");
        xcb_change_property(xc, XCB_PROP_MODE_REPLACE, win, atom(xc, "WM_PROTOCOLS"), XCB_ATOM_ATOM, 32, 1, &wm_delete);
        wm_state = atom(xc, "_NET_WM_STATE"); wm_full = atom(xc, "_NET_WM_STATE_FULLSCREEN");
        xcb_map_window(xc, win);
        xcb_flush(xc);
    }

    void set_fullscreen(bool on) {
        fullscreen = on;
        xcb_screen_t* s = xcb_setup_roots_iterator(xcb_get_setup(xc)).data;
        xcb_client_message_event_t ev{};
        ev.response_type = XCB_CLIENT_MESSAGE; ev.format = 32; ev.window = win; ev.type = wm_state;
        ev.data.data32[0] = on ? 1 : 0; ev.data.data32[1] = wm_full; ev.data.data32[3] = 1;
        xcb_send_event(xc, 0, s->root, XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                       reinterpret_cast<const char*>(&ev));
        xcb_flush(xc);
    }

    // The device: what nrvk::Context::create enables for the network, plus surface/swapchain for presenting.
    void create_device() {
        const char* iexts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_XCB_SURFACE_EXTENSION_NAME};
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "sb-nrview"; app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ii.pApplicationInfo = &app; ii.enabledExtensionCount = 2; ii.ppEnabledExtensionNames = iexts;
        CK(vkCreateInstance(&ii, nullptr, &inst));
        VkXcbSurfaceCreateInfoKHR si{VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR};
        si.connection = xc; si.window = win;
        CK(vkCreateXcbSurfaceKHR(inst, &si, nullptr, &surface));
        uint32_t n = 0; vkEnumeratePhysicalDevices(inst, &n, nullptr);
        std::vector<VkPhysicalDevice> devs(n); vkEnumeratePhysicalDevices(inst, &n, devs.data());
        for (auto d : devs) {
            VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(d, &p);
            if (p.vendorID == 0x1002 && p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) { phys = d; break; }
        }
        if (!phys) throw std::runtime_error("no AMD discrete GPU");
        uint32_t qn = 0; vkGetPhysicalDeviceQueueFamilyProperties(phys, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn); vkGetPhysicalDeviceQueueFamilyProperties(phys, &qn, qs.data());
        family = qn;
        for (uint32_t i = 0; i < qn; ++i) {
            VkBool32 present = VK_FALSE; vkGetPhysicalDeviceSurfaceSupportKHR(phys, i, surface, &present);
            if ((qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && (qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) {
                family = i; break;
            }
        }
        if (family == qn) throw std::runtime_error("no queue that computes and presents");

        VkPhysicalDeviceCooperativeMatrixFeaturesKHR coop{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
        coop.cooperativeMatrix = VK_TRUE;
        VkPhysicalDeviceShaderFloat8FeaturesEXT fp8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
        fp8.shaderFloat8 = VK_TRUE; fp8.shaderFloat8CooperativeMatrix = VK_TRUE;
        VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
        f11.storageBuffer16BitAccess = VK_TRUE;
        VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        f12.storageBuffer8BitAccess = VK_TRUE; f12.shaderFloat16 = VK_TRUE; f12.shaderInt8 = VK_TRUE;
        f12.vulkanMemoryModel = VK_TRUE;
        VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        f13.subgroupSizeControl = VK_TRUE; f13.synchronization2 = VK_TRUE;
        VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR wml{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_FEATURES_KHR};
        {   VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2}; q.pNext = &wml;
            vkGetPhysicalDeviceFeatures2(phys, &q); }
        const bool have_wml = wml.workgroupMemoryExplicitLayout && wml.workgroupMemoryExplicitLayout8BitAccess &&
                              wml.workgroupMemoryExplicitLayout16BitAccess;
        wml.pNext = nullptr; wml.workgroupMemoryExplicitLayoutScalarBlockLayout = VK_FALSE;
        VkPhysicalDevicePipelineRobustnessFeaturesEXT prf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT};
        prf.pipelineRobustness = VK_TRUE;
        coop.pNext = &fp8; fp8.pNext = &f11; f11.pNext = &f12; f12.pNext = &f13;
        f13.pNext = have_wml ? static_cast<void*>(&wml) : static_cast<void*>(&prf);
        if (have_wml) wml.pNext = &prf;
        std::vector<const char*> dexts = {VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME,
                                          VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME, VK_KHR_SWAPCHAIN_EXTENSION_NAME};
        if (have_wml) dexts.push_back(VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME);
        // present id + wait: when a picture really reached the screen (the HUD's latency). Not under lsfg-vk (its
        // own presents carry no ids) and not with our frame generation.
        VkPhysicalDevicePresentIdFeaturesKHR pid{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR};
        VkPhysicalDevicePresentWaitFeaturesKHR pwf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR};
        if (!fg && !lsfg) {
            uint32_t ne = 0; vkEnumerateDeviceExtensionProperties(phys, nullptr, &ne, nullptr);
            std::vector<VkExtensionProperties> ex(ne); vkEnumerateDeviceExtensionProperties(phys, nullptr, &ne, ex.data());
            bool h1 = false, h2 = false;
            for (auto& e : ex) {
                h1 = h1 || !std::strcmp(e.extensionName, VK_KHR_PRESENT_ID_EXTENSION_NAME);
                h2 = h2 || !std::strcmp(e.extensionName, VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
            }
            if (h1 && h2) {
                pid.pNext = &pwf;
                VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2}; q.pNext = &pid;
                vkGetPhysicalDeviceFeatures2(phys, &q);
                pwf.pNext = nullptr;
                if (pid.presentId && pwf.presentWait) {
                    present_wait = true;
                    dexts.push_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
                    dexts.push_back(VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
                    prf.pNext = &pid;
                }
            }
        }
        float prio = 1.0f;
        VkDeviceQueueCreateInfo qis[2] = {{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}, {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}};
        qis[0].queueFamilyIndex = family; qis[0].queueCount = 1; qis[0].pQueuePriorities = &prio;
        uint32_t nq = 1;
        cfamily = family;
        if (fg) {
            dexts.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
            f12.timelineSemaphore = VK_TRUE;
            for (uint32_t i = 0; i < qn; ++i)           // a compute queue without graphics: runs beside presenting
                if ((qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) { cfamily = i; break; }
            if (cfamily != family) {
                qis[1].queueFamilyIndex = cfamily; qis[1].queueCount = 1; qis[1].pQueuePriorities = &prio; nq = 2;
            }
        }
        VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        di.pNext = &coop; di.queueCreateInfoCount = nq; di.pQueueCreateInfos = qis;
        di.enabledExtensionCount = uint32_t(dexts.size()); di.ppEnabledExtensionNames = dexts.data();
        CK(vkCreateDevice(phys, &di, nullptr, &dev));
        vkGetDeviceQueue(dev, family, 0, &queue);
        if (present_wait) {
            wait_present = reinterpret_cast<PFN_vkWaitForPresentKHR>(vkGetDeviceProcAddr(dev, "vkWaitForPresentKHR"));
            present_wait = wait_present != nullptr;
        }
        cqueue = queue;
        if (cfamily != family) vkGetDeviceQueue(dev, cfamily, 0, &cqueue);
        std::string why;
        if (!ctx.adopt(inst, phys, dev, cqueue, cfamily, &why)) throw std::runtime_error("adopt: " + why);
    }

    void create_swapchain() {
        std::lock_guard<std::recursive_mutex> lk(swap_mx);
        {   uint32_t pm = 0; vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &pm, nullptr);
            std::vector<VkPresentModeKHR> pms(pm); vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &pm, pms.data());
            mailbox_ok = std::find(pms.begin(), pms.end(), VK_PRESENT_MODE_MAILBOX_KHR) != pms.end(); }
        // fast mode: MAILBOX - a new picture replaces a queued one instead of waiting behind it (up to one refresh
        // less). lsfg-vk paces its own frames and needs FIFO.
        present_mode = latency_mode == 1 && !lsfg && mailbox_ok ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR;
        VkSurfaceCapabilitiesKHR caps; CK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps));
        uint32_t n = 0; vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &n, nullptr);
        std::vector<VkSurfaceFormatKHR> fmts(n); vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &n, fmts.data());
        VkSurfaceFormatKHR f = fmts[0];
        for (auto& x : fmts) if (x.format == VK_FORMAT_B8G8R8A8_UNORM) { f = x; break; }
        swap_fmt = f.format;
        swap_ext = caps.currentExtent.width != 0xFFFFFFFFu ? caps.currentExtent : VkExtent2D{1280, 720};
        if (!swap_ext.width || !swap_ext.height) return;            // minimised
        VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        ci.surface = surface;   // shortest queue: least latency (MAILBOX needs a third image to replace into)
        ci.minImageCount = std::max(caps.minImageCount, present_mode == VK_PRESENT_MODE_MAILBOX_KHR ? 3u : 2u);
        if (caps.maxImageCount) ci.minImageCount = std::min(ci.minImageCount, caps.maxImageCount);
        ci.imageFormat = f.format; ci.imageColorSpace = f.colorSpace; ci.imageExtent = swap_ext;
        ci.imageArrayLayers = 1; ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ci.preTransform = caps.currentTransform; ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        ci.presentMode = present_mode;
        ci.clipped = VK_TRUE; ci.oldSwapchain = swap;
        VkSwapchainKHR ns; CK(vkCreateSwapchainKHR(dev, &ci, nullptr, &ns));
        if (swap) vkDestroySwapchainKHR(dev, swap, nullptr);
        swap = ns;
        vkGetSwapchainImagesKHR(dev, swap, &n, nullptr); swap_imgs.resize(n);
        vkGetSwapchainImagesKHR(dev, swap, &n, swap_imgs.data());
    }
};

static void image_barrier(VkCommandBuffer cmd, VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &b);
}

// sb-nrview --probe: can this PC run the network? Prints "ok <gpu> | <driver>" or "no <reason>" and exits.
static int probe() {
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "sb-nrview-probe"; app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ii.pApplicationInfo = &app;
    VkInstance inst;
    if (vkCreateInstance(&ii, nullptr, &inst) != VK_SUCCESS) { std::printf("no Vulkan\n"); return 1; }
    uint32_t n = 0; vkEnumeratePhysicalDevices(inst, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n); vkEnumeratePhysicalDevices(inst, &n, devs.data());
    std::string why = "no AMD graphics card";
    for (auto d : devs) {
        VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 pr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2}; pr.pNext = &drv;
        vkGetPhysicalDeviceProperties2(d, &pr);
        if (pr.properties.vendorID != 0x1002 || pr.properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) continue;
        VkPhysicalDeviceCooperativeMatrixFeaturesKHR coop{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
        VkPhysicalDeviceShaderFloat8FeaturesEXT fp8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
        coop.pNext = &fp8;
        VkPhysicalDeviceFeatures2 f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2}; f.pNext = &coop;
        vkGetPhysicalDeviceFeatures2(d, &f);
        if (!coop.cooperativeMatrix || !fp8.shaderFloat8 || !fp8.shaderFloat8CooperativeMatrix) {
            why = std::string(pr.properties.deviceName) + ": no FP8 matrix support (needs an RX 9000 card and Mesa 26.2+)";
            continue;
        }
        std::printf("ok %s | %s %s\n", pr.properties.deviceName, drv.driverName, drv.driverInfo);
        vkDestroyInstance(inst, nullptr);
        return 0;
    }
    std::printf("no %s\n", why.c_str());
    vkDestroyInstance(inst, nullptr);
    return 1;
}

int main(int argc, char** argv) {
    if (argc >= 2 && std::string(argv[1]) == "--probe") return probe();
    if (argc < 5) { std::fprintf(stderr, "usage: sb-nrview root w h shm [neural] | --probe\n"); return 2; }
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    App a;
    a.w = std::atoi(argv[2]); a.h = std::atoi(argv[3]);
    bool neural = argc > 5 ? std::atoi(argv[5]) != 0 : true;
    a.slot_bytes = size_t(a.w) * a.h * 3 / 2;
    const int fd = open(argv[4], O_RDWR);
    if (fd < 0) { std::printf("err cannot open shm\n"); return 1; }
    a.shm = static_cast<uint8_t*>(mmap(nullptr, a.slot_bytes * 2, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    if (a.shm == MAP_FAILED) { std::printf("err mmap\n"); return 1; }
    try {
        a.create_window();
        a.fg = getenv("SB_FG") && getenv("SB_FG")[0] == '1';
        if (!a.fg && getenv("HOME")) {          // a test switch: ~/.config/subbridge/sbfg.on
            const std::string f = std::string(getenv("HOME")) + "/.config/subbridge/sbfg.on";
            a.fg = access(f.c_str(), F_OK) == 0;
        }
        {   const char* L = getenv("VK_INSTANCE_LAYERS");
            a.lsfg = L && std::strstr(L, "LSFGVK") && !getenv("DISABLE_LSFGVK"); }
        a.latency_mode = getenv("SB_LATENCY") && getenv("SB_LATENCY")[0] == '1' ? 1 : 0;
        if (a.fg) {                             // our own frame generation: lsfg-vk must not multiply our presents
            setenv("DISABLE_LSFGVK", "1", 1); unsetenv("VK_INSTANCE_LAYERS");
            std::fprintf(stderr, "sbfg: on\n");
        }
        a.create_device();
        a.create_swapchain();
        nr::HostDevice host;
        host.instance = a.inst; host.physical = a.phys; host.device = a.dev; host.queue = a.cqueue;
        host.queue_family = a.cfamily;
        nr::RuntimeConfig cfg;
        // frame generation: the network on the compute queue, which needs its RGBA32F input (no graphics blit)
        const VkFormat cfmt = a.fg ? VK_FORMAT_R32G32B32A32_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
        cfg.root = argv[1]; cfg.width = a.w; cfg.height = a.h; cfg.colour_format = cfmt;
        cfg.network = 1;
        const auto t0 = std::chrono::steady_clock::now();
        // the history path with the runtime's own motion estimate: frame-to-frame stable (no flicker); a video
        // has no engine motion vectors. SB_TEMPORAL=0 switches back to independent frames.
        const bool temporal = !(getenv("SB_TEMPORAL") && getenv("SB_TEMPORAL")[0] == '0');
        nr::TemporalConfig tc;
        tc.enable = temporal;
        tc.shaders = std::string(argv[1]) + "/dlssnr-amd/shaders/temporal";
        nr::Runtime rt(host, cfg, nr::ControlMaskConfig{}, tc);
        nr::TemporalFrame tf;
        bool first_frame = true;
        const double build = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        auto& ctx = a.ctx;

        // resources
        auto img = ctx.image(a.w, a.h, cfmt, true);
        ctx.transition(img, VK_IMAGE_LAYOUT_GENERAL);
        constexpr int NSTAGE = 4;               // native: a short queue of the card's pictures, shown on their timestamps
        nrvk::Buffer stage[NSTAGE] = {ctx.buffer(a.slot_bytes, true), ctx.buffer(a.slot_bytes, true),
                                      ctx.buffer(a.slot_bytes, true), ctx.buffer(a.slot_bytes, true)};
        nr::ColourFrame cf;
        cf.image = img.handle; cf.format = cfmt; cf.width = a.w; cf.height = a.h;
        cf.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        nr::Controls ctl;

        // NV12 -> RGBA pipeline
        VkDescriptorSetLayoutBinding binds[2] = {
            {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
        VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dl.bindingCount = 2; dl.pBindings = binds;
        VkDescriptorSetLayout dsl; CK(vkCreateDescriptorSetLayout(a.dev, &dl, nullptr, &dsl));
        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1; pl.pSetLayouts = &dsl; pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &pcr;
        VkPipelineLayout layout; CK(vkCreatePipelineLayout(a.dev, &pl, nullptr, &layout));
        VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        sm.codeSize = a.fg ? sizeof nv12_rgba32f_spv : sizeof nv12_rgba_spv;
        sm.pCode = a.fg ? nv12_rgba32f_spv : nv12_rgba_spv;
        VkShaderModule mod; CK(vkCreateShaderModule(a.dev, &sm, nullptr, &mod));
        VkComputePipelineCreateInfo cp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cp.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod,
                    "main", nullptr};
        cp.layout = layout;
        VkPipeline conv; CK(vkCreateComputePipelines(a.dev, VK_NULL_HANDLE, 1, &cp, nullptr, &conv));
        VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NSTAGE}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, NSTAGE}};
        VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dp.maxSets = NSTAGE; dp.poolSizeCount = 2; dp.pPoolSizes = ps;
        VkDescriptorPool pool_d; CK(vkCreateDescriptorPool(a.dev, &dp, nullptr, &pool_d));
        VkDescriptorSet sets[NSTAGE];
        VkDescriptorSetLayout dsls[NSTAGE] = {dsl, dsl, dsl, dsl};
        VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        da.descriptorPool = pool_d; da.descriptorSetCount = NSTAGE; da.pSetLayouts = dsls;
        CK(vkAllocateDescriptorSets(a.dev, &da, sets));
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = img.handle; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = cfmt;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView view; CK(vkCreateImageView(a.dev, &vi, nullptr, &view));
        for (int i = 0; i < NSTAGE; ++i) {
            VkDescriptorBufferInfo bi{stage[i].handle, 0, VK_WHOLE_SIZE};
            VkDescriptorImageInfo ii{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet wr[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
            wr[0].dstSet = sets[i]; wr[0].dstBinding = 0; wr[0].descriptorCount = 1;
            wr[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; wr[0].pBufferInfo = &bi;
            wr[1].dstSet = sets[i]; wr[1].dstBinding = 1; wr[1].descriptorCount = 1;
            wr[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; wr[1].pImageInfo = &ii;
            vkUpdateDescriptorSets(a.dev, 2, wr, 0, nullptr);
        }

        // ---- the last passes: sharpening (CAS, post.comp) img -> outimg at the picture's size, then present.comp
        // outimg -> fin at the window's size (scaling, ultrawide modes, HUD), blitted 1:1 onto the swapchain
        const bool post_ok = !a.fg;
        nrvk::Context::Image outimg{};
        VkPipeline post{}, pres{}; VkPipelineLayout post_layout{}, pres_layout{};
        VkDescriptorSet post_set{}, pres_set{};
        constexpr size_t OV_PX = 2400 * 1600;
        nrvk::Buffer ovbuf = ctx.buffer(OV_PX * 4, true);
        std::memset(ovbuf.mapped, 0, OV_PX * 4);
        VkImageView oview{};
        struct Fin { VkImage img{}; VkDeviceMemory mem{}; VkImageView view{}; uint32_t w = 0, h = 0; bool fresh = true; } fin;
        auto make_pipe = [&](const uint32_t* code, size_t bytes, int nbind, uint32_t push, VkPipelineLayout& pl_out,
                             VkPipeline& p_out, VkDescriptorSet& set_out) {
            VkDescriptorSetLayoutBinding pb[3] = {
                {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
            VkDescriptorSetLayoutCreateInfo pdl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            pdl.bindingCount = uint32_t(nbind); pdl.pBindings = pb;
            VkDescriptorSetLayout pdsl; CK(vkCreateDescriptorSetLayout(a.dev, &pdl, nullptr, &pdsl));
            VkPushConstantRange ppc{VK_SHADER_STAGE_COMPUTE_BIT, 0, push};
            VkPipelineLayoutCreateInfo ppl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            ppl.setLayoutCount = 1; ppl.pSetLayouts = &pdsl; ppl.pushConstantRangeCount = 1; ppl.pPushConstantRanges = &ppc;
            CK(vkCreatePipelineLayout(a.dev, &ppl, nullptr, &pl_out));
            VkShaderModuleCreateInfo psm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            psm.codeSize = bytes; psm.pCode = code;
            VkShaderModule pmod; CK(vkCreateShaderModule(a.dev, &psm, nullptr, &pmod));
            VkComputePipelineCreateInfo pcp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            pcp.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, pmod,
                         "main", nullptr};
            pcp.layout = pl_out;
            CK(vkCreateComputePipelines(a.dev, VK_NULL_HANDLE, 1, &pcp, nullptr, &p_out));
            VkDescriptorPoolSize pps[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
            VkDescriptorPoolCreateInfo pdp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            pdp.maxSets = 1; pdp.poolSizeCount = 2; pdp.pPoolSizes = pps;
            VkDescriptorPool ppool; CK(vkCreateDescriptorPool(a.dev, &pdp, nullptr, &ppool));
            VkDescriptorSetAllocateInfo pda{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            pda.descriptorPool = ppool; pda.descriptorSetCount = 1; pda.pSetLayouts = &pdsl;
            CK(vkAllocateDescriptorSets(a.dev, &pda, &set_out));
        };
        auto bind_img = [&](VkDescriptorSet set, uint32_t binding, VkImageView v) {
            VkDescriptorImageInfo ii{VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = set; w.dstBinding = binding; w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; w.pImageInfo = &ii;
            vkUpdateDescriptorSets(a.dev, 1, &w, 0, nullptr);
        };
        if (post_ok) {
            outimg = ctx.image(a.w, a.h, VK_FORMAT_R8G8B8A8_UNORM, true);
            ctx.transition(outimg, VK_IMAGE_LAYOUT_GENERAL);
            VkImageViewCreateInfo ov{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            ov.image = outimg.handle; ov.viewType = VK_IMAGE_VIEW_TYPE_2D; ov.format = VK_FORMAT_R8G8B8A8_UNORM;
            ov.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            CK(vkCreateImageView(a.dev, &ov, nullptr, &oview));
            make_pipe(post_spv, sizeof post_spv, 2, 16, post_layout, post, post_set);
            bind_img(post_set, 0, view); bind_img(post_set, 1, oview);
            make_pipe(present_spv, sizeof present_spv, 3, 64, pres_layout, pres, pres_set);
            bind_img(pres_set, 0, oview);
            VkDescriptorBufferInfo b2{ovbuf.handle, 0, VK_WHOLE_SIZE};
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = pres_set; w.dstBinding = 2; w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w.pBufferInfo = &b2;
            vkUpdateDescriptorSets(a.dev, 1, &w, 0, nullptr);
        }
        // the window-sized image: made again when the window's size changes (the GPU is idle then)
        auto make_fin = [&](uint32_t W, uint32_t H) {
            if (fin.view) vkDestroyImageView(a.dev, fin.view, nullptr);
            if (fin.img) vkDestroyImage(a.dev, fin.img, nullptr);
            if (fin.mem) vkFreeMemory(a.dev, fin.mem, nullptr);
            fin = {};
            VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ii.imageType = VK_IMAGE_TYPE_2D; ii.format = VK_FORMAT_R8G8B8A8_UNORM; ii.extent = {W, H, 1};
            ii.mipLevels = 1; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
            ii.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            CK(vkCreateImage(a.dev, &ii, nullptr, &fin.img));
            VkMemoryRequirements req; vkGetImageMemoryRequirements(a.dev, fin.img, &req);
            VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(a.phys, &mp);
            uint32_t type = 0;
            for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
                if ((req.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { type = i; break; }
            VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ma.allocationSize = req.size; ma.memoryTypeIndex = type;
            CK(vkAllocateMemory(a.dev, &ma, nullptr, &fin.mem));
            CK(vkBindImageMemory(a.dev, fin.img, fin.mem, 0));
            VkImageViewCreateInfo vi2{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vi2.image = fin.img; vi2.viewType = VK_IMAGE_VIEW_TYPE_2D; vi2.format = VK_FORMAT_R8G8B8A8_UNORM;
            vi2.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            CK(vkCreateImageView(a.dev, &vi2, nullptr, &fin.view));
            fin.w = W; fin.h = H; fin.fresh = true;
            bind_img(pres_set, 1, fin.view);
        };

        // GPU time per shown picture (convert + DLSS 5 + post + blit)
        VkQueryPoolCreateInfo qpi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qpi.queryType = VK_QUERY_TYPE_TIMESTAMP; qpi.queryCount = 2;
        VkQueryPool qpool; CK(vkCreateQueryPool(a.dev, &qpi, nullptr, &qpool));
        float ts_period = 1.0f;
        {   VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(a.phys, &pp); ts_period = pp.limits.timestampPeriod; }

        // ---- switches (the window's keys, stdin, the app's settings) and the HUD
        static const char* SHARP_NAME[4] = {"Ki", "Enyhe", "Közepes", "Erős"};
        static const float SHARP_VAL[4] = {0.0f, 0.25f, 0.5f, 0.8f};
        int sharp = getenv("SB_SHARP") ? std::clamp(std::atoi(getenv("SB_SHARP")), 0, 3) : 2;
        bool hud_on = getenv("SB_HUD") && getenv("SB_HUD")[0] == '1';
        const int lsfg_mult = getenv("SB_LSFG_MULT") ? std::atoi(getenv("SB_LSFG_MULT")) : 0;
        float hs = 1.0f;                                  // HUD scale: the window's height / 1440
        // ultrawide: 0 fit (bars), 1 smart widen, 2 fill (crop), 3 stretch
        static const char* ASPECT_NAME[4] = {"Eredeti (sávokkal)", "Okos szélesítés", "Kitöltés (vágás)", "Nyújtás"};
        int aspect = getenv("SB_ASPECT") ? std::clamp(std::atoi(getenv("SB_ASPECT")), 0, 3) : 0;
        // smart widen: slope a in the middle of s = a u + (1 - a) u^3 (3 - 2a at the edges), r = picture aspect /
        // window aspect: the middle keeps almost its shape, the sides take the widening
        float SMART_CURVE = 1.0f;
        hud::Text text;
        const bool text_ok = post_ok && getenv("SB_FONT") && text.init(getenv("SB_FONT"), int(std::lround(17 * hs)));
        hud::Canvas hud_cv, toast_cv;
        bool ov_dirty = true;
        std::string toast_label, toast_value; hud::Col toast_col = hud::VALUE;
        double toast_t = -1e9;                            // when the toast appeared (CLOCK_MONOTONIC ms)
        auto mono_now = [] { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000.0 + t.tv_nsec / 1e6; };
        // statistics for the HUD, per second
        struct { int card = 0, game = 0, shown = 0; double gpu = 0; int gpu_n = 0; std::vector<double> lat; double t0 = 0; } acc;
        struct { int card = 0, game = 0, shown = 0; double gpu = 0, lat = -1, lat_min = 0, lat_max = 0; bool lat_screen = false; } shown_st;
        uint8_t stat_sig[16384] = {};
        double slot_ts[4] = {};                            // the card's capture time of each staging slot
        bool measure_card = false;
        // the latency thread: waits for each shown picture to reach the screen (present id + wait)
        struct PW { uint64_t id; double card_ts, t_present; };
        std::mutex pw_mx; std::deque<PW> pw_q; std::atomic<bool> pw_run{true};
        uint64_t present_id = 0;
        std::thread pw_thread;
        if (a.present_wait) pw_thread = std::thread([&] {
            while (pw_run) {
                PW it;
                {   std::lock_guard<std::mutex> g(pw_mx);
                    if (pw_q.empty()) it.id = 0; else it = pw_q.front(); }
                if (!it.id) { usleep(1000); continue; }
                VkResult r;
                {   std::lock_guard<std::recursive_mutex> g(a.swap_mx);
                    r = a.wait_present(a.dev, a.swap, it.id, 0); }
                const double t = mono_now();
                if (r == VK_TIMEOUT && t - it.t_present < 500) { usleep(250); continue; }
                std::lock_guard<std::mutex> g(pw_mx);
                if (!pw_q.empty() && pw_q.front().id == it.id) pw_q.pop_front();
                if (r == VK_SUCCESS) acc.lat.push_back(t - it.card_ts);
            }
        });
        auto say_state = [&] {
            std::printf("state n=%d s=%d l=%d h=%d a=%d\n", neural ? 1 : 0, sharp, a.latency_mode, hud_on ? 1 : 0, aspect);
        };
        // where the picture lands in the window, for the app's subtitle overlay: mode, smart curve, window size
        auto say_view = [&] { std::printf("view %d %.4f %u %u\n", aspect, SMART_CURVE, fin.w, fin.h); };
        auto show_toast = [&](const char* label, const std::string& value, hud::Col c) {
            toast_label = label; toast_value = value; toast_col = c; toast_t = mono_now(); ov_dirty = true;
            say_state();
        };
        auto build_overlay = [&] {
            if (!text_ok) return;
            if (hud_on) {
                std::vector<hud::Row> rows;
                char b[96];
                rows.push_back({"DLSS 5", neural ? "Be" : "Ki", neural ? hud::ON : hud::DIM, "D"});
                rows.push_back({"Élesítés", SHARP_NAME[sharp], sharp ? hud::VALUE : hud::DIM, "S"});
                rows.push_back({"Késleltetés mód", a.latency_mode ? "Gyors reakció" : "Egyenletes", hud::VALUE, "L"});
                rows.push_back({"Képarány", ASPECT_NAME[aspect], hud::VALUE, "U"});
                if (lsfg_mult >= 2) std::snprintf(b, sizeof b, "%dx (lsfg)", lsfg_mult); else std::snprintf(b, sizeof b, "Ki");
                rows.push_back({"Frame gen", b, lsfg_mult >= 2 ? hud::ON : hud::DIM, ""});
                hud::Row lat{"Kép késleltetés", "mérés…", hud::DIM, "", true};
                if (shown_st.lat >= 0) {
                    std::snprintf(b, sizeof b, "%.0f ms  (%.0f–%.0f)", shown_st.lat, shown_st.lat_min, shown_st.lat_max);
                    lat.value = b; lat.vcol = shown_st.lat < 50 ? hud::ON : shown_st.lat < 80 ? hud::WARN : hud::WARN;
                } else if (!a.present_wait) { lat.value = lsfg_mult >= 2 ? "frame gen alatt nem mérhető" : "nem mérhető"; }
                rows.push_back(lat);
                if (measure_card) {
                    std::snprintf(b, sizeof b, "%d kép/s", shown_st.game); rows.push_back({"Játék", b, hud::VALUE, ""});
                    std::snprintf(b, sizeof b, "%d kép/s  ·  %u×%u", shown_st.card, a.w, a.h);
                    rows.push_back({"Kártya", b, hud::VALUE, ""});
                }
                std::snprintf(b, sizeof b, "%d kép/s  ·  %s", shown_st.shown,
                              a.present_mode == VK_PRESENT_MODE_MAILBOX_KHR ? "Mailbox" : "FIFO (vsync)");
                rows.push_back({"Kijelző", b, hud::VALUE, ""});
                std::snprintf(b, sizeof b, "%.1f ms/kép", shown_st.gpu); rows.push_back({"GPU", b, hud::VALUE, ""});
                hud::panel(text, hud_cv, "SubBridge Játéknézet", "F1", rows, hs);
            } else hud_cv.reset(0, 0);
            if (!toast_label.empty()) hud::toast(text, toast_cv, toast_label, toast_value, toast_col, hs);
            else toast_cv.reset(0, 0);
            if (size_t(hud_cv.w) * hud_cv.h + size_t(toast_cv.w) * toast_cv.h > OV_PX) { hud_cv.reset(0, 0); toast_cv.reset(0, 0); }
            uint32_t* o = static_cast<uint32_t*>(ovbuf.mapped);
            hud_cv.pack(o);
            toast_cv.pack(o + size_t(hud_cv.w) * hud_cv.h);
        };

        // per-frame objects
        VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; cpi.queueFamilyIndex = a.family;
        VkCommandPool cpool; CK(vkCreateCommandPool(a.dev, &cpi, nullptr, &cpool));
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = cpool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = 1;
        VkCommandBuffer cmd; CK(vkAllocateCommandBuffers(a.dev, &cai, &cmd));
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkFence fence; CK(vkCreateFence(a.dev, &fci, nullptr, &fence));
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VkSemaphore acquired, rendered;
        CK(vkCreateSemaphore(a.dev, &sci, nullptr, &acquired)); CK(vkCreateSemaphore(a.dev, &sci, nullptr, &rendered));

        std::printf("ready %.0f\n", build);
        std::printf("win %u\n", a.win);
        bool running = true, have_frame = false, fresh_look = false;
        int last_slot = 0;
        std::string inbuf;
        bool gpu_pending = false;        // last frame's work still on the GPU: waited for only when the
        auto gpu_wait = [&]() {          // command buffer is needed again (the CPU never stalls on it)
            if (!gpu_pending) return;
            CK(vkWaitForFences(a.dev, 1, &fence, VK_TRUE, 5000000000ull));
            CK(vkResetFences(a.dev, 1, &fence));
            CK(vkResetCommandBuffer(cmd, 0));
            gpu_pending = false;
            uint64_t q[2];
            if (vkGetQueryPoolResults(a.dev, qpool, 0, 2, sizeof q, q, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && q[1] > q[0]) {
                acc.gpu += (q[1] - q[0]) * ts_period / 1e6; ++acc.gpu_n;
            }
        };
        auto draw = [&](int slot, bool fresh) {
            if (!a.swap || a.swap_imgs.empty()) return;
            const auto t = std::chrono::steady_clock::now();
            gpu_wait();
            std::lock_guard<std::recursive_mutex> swap_lock(a.swap_mx);
            uint32_t idx;
            VkResult r = vkAcquireNextImageKHR(a.dev, a.swap, 1000000000ull, acquired, VK_NULL_HANDLE, &idx);
            if (r == VK_ERROR_OUT_OF_DATE_KHR) { vkDeviceWaitIdle(a.dev); a.create_swapchain(); return; }
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            CK(vkBeginCommandBuffer(cmd, &bi));
            vkCmdResetQueryPool(cmd, qpool, 0, 2);
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qpool, 0);
            if (fresh) {
                image_barrier(cmd, img.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, conv);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &sets[slot], 0, nullptr);
                uint32_t pc[4] = {a.w, a.h, 0, 0};
                vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc);
                vkCmdDispatch(cmd, (a.w + 15) / 16, (a.h + 15) / 16, 1);
                image_barrier(cmd, img.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                if (neural && temporal) {
                    tf.reset = first_frame;
                    rt.record_temporal(cmd, cf, ctl, tf);
                    first_frame = false;
                } else if (neural) {
                    rt.record(cmd, cf, ctl);
                } else {
                    first_frame = true;               // NR off: the history restarts when it comes back
                }
                image_barrier(cmd, img.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
            }
            if (post_ok && a.swap_ext.width && (fin.w != a.swap_ext.width || fin.h != a.swap_ext.height)) {
                vkDeviceWaitIdle(a.dev);
                make_fin(a.swap_ext.width, a.swap_ext.height);
                hs = std::clamp(a.swap_ext.height / 1440.0f, 0.6f, 2.0f);
                {   const float r = (float(a.w) / a.h) / (float(fin.w) / fin.h);
                    // undistorted middle would need a = 1 / r (> 1: the middle shows more of the picture per window
                    // pixel than plain stretching); 3/4 of the way there, and a < 1.5 keeps the curve rising
                    SMART_CURVE = r < 1.0f ? std::min(1.45f, 1.0f + 0.75f * (1.0f / r - 1.0f)) : 1.0f; }
                if (text_ok) text.resize(int(std::lround(17 * hs)));
                ov_dirty = true;
                say_view();
            }
            if (ov_dirty) { build_overlay(); ov_dirty = false; }      // the GPU is done with the overlay buffer here
            VkImage dst = a.swap_imgs[idx];
            image_barrier(cmd, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            if (post_ok) {
                // sharpening at the picture's size, then the window-sized picture with the HUD
                const float sv = SHARP_VAL[sharp];
                int32_t pp[4] = {int32_t(a.w), int32_t(a.h), 0, 0}; std::memcpy(&pp[2], &sv, 4);
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, post);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, post_layout, 0, 1, &post_set, 0, nullptr);
                vkCmdPushConstants(cmd, post_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pp);
                vkCmdDispatch(cmd, (a.w + 15) / 16, (a.h + 15) / 16, 1);
                image_barrier(cmd, outimg.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                image_barrier(cmd, fin.img, fin.fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                fin.fresh = false;
                const double tn = mono_now();
                float ta = 0.0f;
                if (!toast_cv.w) ta = 0.0f;
                else if (tn - toast_t < 1300) ta = 1.0f;
                else if (tn - toast_t < 1700) ta = float(1.0 - (tn - toast_t - 1300) / 400.0);
                else if (!toast_label.empty()) { toast_label.clear(); ov_dirty = true; }
                const int m = int(24 * hs);
                int32_t pc2[16] = {int32_t(a.w), int32_t(a.h), int32_t(fin.w), int32_t(fin.h), aspect, 0, 0, 0,
                                   m, m, hud_cv.w, hud_cv.h,
                                   (int32_t(fin.w) - toast_cv.w) / 2, int(40 * hs), toast_cv.w, toast_cv.h};
                std::memcpy(&pc2[5], &SMART_CURVE, 4); std::memcpy(&pc2[6], &ta, 4);
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pres);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pres_layout, 0, 1, &pres_set, 0, nullptr);
                vkCmdPushConstants(cmd, pres_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 64, pc2);
                vkCmdDispatch(cmd, (fin.w + 15) / 16, (fin.h + 15) / 16, 1);
                image_barrier(cmd, fin.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                blit.srcOffsets[1] = {int(fin.w), int(fin.h), 1};
                blit.dstOffsets[1] = {int(fin.w), int(fin.h), 1};
                vkCmdBlitImage(cmd, fin.img, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                               VK_FILTER_NEAREST);
            } else {
                VkClearColorValue black{}; VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vkCmdClearColorImage(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rng);
                // letterbox: keep the picture's aspect, centred
                const float s = std::min(float(a.swap_ext.width) / a.w, float(a.swap_ext.height) / a.h);
                const int dw = int(a.w * s), dh = int(a.h * s);
                const int ox = (int(a.swap_ext.width) - dw) / 2, oy = (int(a.swap_ext.height) - dh) / 2;
                blit.srcOffsets[1] = {int(a.w), int(a.h), 1};
                blit.dstOffsets[0] = {ox, oy, 0}; blit.dstOffsets[1] = {ox + dw, oy + dh, 1};
                vkCmdBlitImage(cmd, img.handle, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                               VK_FILTER_LINEAR);
            }

            image_barrier(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qpool, 1);
            CK(vkEndCommandBuffer(cmd));
            VkPipelineStageFlags wait = VK_PIPELINE_STAGE_TRANSFER_BIT;
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.waitSemaphoreCount = 1; si.pWaitSemaphores = &acquired; si.pWaitDstStageMask = &wait;
            si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
            si.signalSemaphoreCount = 1; si.pSignalSemaphores = &rendered;
            CK(vkQueueSubmit(a.queue, 1, &si, fence));
            VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
            pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &rendered;
            pi.swapchainCount = 1; pi.pSwapchains = &a.swap; pi.pImageIndices = &idx;
            const uint64_t pid = ++present_id;
            VkPresentIdKHR pidi{VK_STRUCTURE_TYPE_PRESENT_ID_KHR};
            pidi.swapchainCount = 1; pidi.pPresentIds = &pid;
            if (a.present_wait) pi.pNext = &pidi;
            r = vkQueuePresentKHR(a.queue, &pi);
            gpu_pending = true;
            if (fresh) ++acc.shown;
            if (a.present_wait && fresh && measure_card && slot >= 0 && slot < 4 && slot_ts[slot] > 0) {
                std::lock_guard<std::mutex> g(pw_mx);
                pw_q.push_back({pid, slot_ts[slot], mono_now()});
                while (pw_q.size() > 16) pw_q.pop_front();
            }
            if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) { gpu_wait(); vkDeviceWaitIdle(a.dev); a.create_swapchain(); }
            if (fresh)
                std::printf("done %d %.2f\n", slot,
                            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count());
        };

        const int xfd = xcb_get_file_descriptor(a.xc);
        Card card;
        const char* dev = getenv("SB_V4L2");
        const bool direct = dev && *dev;
        const int share_ms = getenv("SB_SHARE_MS") ? std::max(20, std::atoi(getenv("SB_SHARE_MS"))) : 66;
        int share_slot = 0, cur = 0, reopen_tries = 0;
        unsigned long long seq = 0;
        uint8_t last_sig[16384] = {}, last_sig_new[16384];
        // SB_FRESH=1: only the game's new pictures (no repeats) also without DLSS – what frame generation needs
        const bool fresh_only = getenv("SB_FRESH") && getenv("SB_FRESH")[0] == '1';
        int repeats = 0;
        int st_gaps[6] = {}, st_n = 0; double st_draw_sum = 0, st_draw_max = 0;
        auto st_last = std::chrono::steady_clock::now(), st_t0 = st_last;
        auto last_share = std::chrono::steady_clock::now(), last_try = last_share;
        bool stalled_said = false;
        if (direct) {
            card.path = dev; card.w = a.w; card.h = a.h;
            card.fps = getenv("SB_V4L2_FPS") ? std::max(1, std::atoi(getenv("SB_V4L2_FPS"))) : 30;
            std::printf(card.open_dev() ? "card %u %u %u\n" : "nocard\n", card.w, card.h, card.fps);
            measure_card = true;
        }
        // ===================================================================== SubBridge frame generation
        // The card's new pictures go through convert (+ DLSS 5) and the motion search on the async compute queue;
        // the graphics queue shows, at every refresh of the monitor, the picture for exactly that moment
        // (interpolated between the last two finished pictures, one picture period + processing behind).
        // Any refresh rate, no multiplier, nothing waits for the network.
        if (a.fg && direct) {
            using clk = std::chrono::steady_clock;
            const auto T0 = clk::now();
            auto now_ms = [&] { return std::chrono::duration<double, std::milli>(clk::now() - T0).count(); };
            std::vector<uint32_t> fams = {a.family};
            if (a.cfamily != a.family) fams.push_back(a.cfamily);
            sbfg::FrameGen fg; fg.init(a.dev, a.phys, a.w, a.h, fams);
            sbfg::Img out = fg.make(a.w, a.h, VK_FORMAT_R8G8B8A8_UNORM);
            VkCommandPoolCreateInfo cpc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            cpc.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; cpc.queueFamilyIndex = a.cfamily;
            VkCommandPool cpool_c; CK(vkCreateCommandPool(a.dev, &cpc, nullptr, &cpool_c));
            constexpr int NF = sbfg::FrameGen::SLOTS;
            VkCommandBuffer ccmd[NF]; VkFence cfence[NF]; bool cbusy[NF] = {};
            VkCommandBufferAllocateInfo cca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cca.commandPool = cpool_c; cca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cca.commandBufferCount = NF;
            CK(vkAllocateCommandBuffers(a.dev, &cca, ccmd));
            for (auto& f : cfence) CK(vkCreateFence(a.dev, &fci, nullptr, &f));
            VkSemaphoreTypeCreateInfo stc{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
            stc.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE; stc.initialValue = 0;
            VkSemaphoreCreateInfo tsc{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO}; tsc.pNext = &stc;
            VkSemaphore tl; CK(vkCreateSemaphore(a.dev, &tsc, nullptr, &tl));
            auto cwait = [&](int k) {
                if (!cbusy[k]) return;
                CK(vkWaitForFences(a.dev, 1, &cfence[k], VK_TRUE, 5000000000ull));
                CK(vkResetFences(a.dev, 1, &cfence[k])); CK(vkResetCommandBuffer(ccmd[k], 0)); cbusy[k] = false;
            };
            {   // every frame generation image to GENERAL once
                VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                CK(vkBeginCommandBuffer(ccmd[0], &bi));
                fg.prepare(ccmd[0]);
                image_barrier(ccmd[0], out.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
                CK(vkEndCommandBuffer(ccmd[0]));
                VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount = 1; si.pCommandBuffers = &ccmd[0];
                CK(vkQueueSubmit(a.cqueue, 1, &si, cfence[0])); cbusy[0] = true; cwait(0);
            }
            struct Fr { int slot; double t; uint64_t id; };
            std::vector<Fr> frames;                 // submitted, in order (last NF)
            uint64_t next_id = 1, done_id = 0;
            double period = 33.3, proc = 20.0;      // ms, running estimates
            double last_arrival = -1;
            int stage_of[NF] = {};                  // which staging buffer frame k read
            int st_new = 0, st_pres = 0, st_hold = 0, st_late = 0; double st_t = now_ms();
            auto submit_new = [&](int sslot, double t_arr) {
                const uint64_t id = next_id++;
                const int k = int(id % NF);
                cwait(k);
                stage_of[k] = sslot;
                VkCommandBuffer c = ccmd[k];
                VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                CK(vkBeginCommandBuffer(c, &bi));
                image_barrier(c, img.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, conv);
                vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &sets[sslot], 0, nullptr);
                uint32_t pc[4] = {a.w, a.h, 0, 0};
                vkCmdPushConstants(c, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc);
                vkCmdDispatch(c, (a.w + 15) / 16, (a.h + 15) / 16, 1);
                image_barrier(c, img.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                if (neural && temporal) { tf.reset = first_frame; rt.record_temporal(c, cf, ctl, tf); first_frame = false; }
                else if (neural) rt.record(c, cf, ctl);
                else first_frame = true;
                image_barrier(c, img.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                fg.pack(c, view, k);
                fg.pyramid(c, k);
                if (!frames.empty()) fg.motion(c, frames.back().slot, k);
                CK(vkEndCommandBuffer(c));
                VkTimelineSemaphoreSubmitInfo ts{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
                ts.signalSemaphoreValueCount = 1; ts.pSignalSemaphoreValues = &id;
                VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.pNext = &ts;
                si.commandBufferCount = 1; si.pCommandBuffers = &c;
                si.signalSemaphoreCount = 1; si.pSignalSemaphores = &tl;
                CK(vkQueueSubmit(a.cqueue, 1, &si, cfence[k])); cbusy[k] = true;
                frames.push_back({k, t_arr, id});
                if (frames.size() > size_t(NF - 1)) frames.erase(frames.begin());
                ++st_new;
            };
            std::vector<double> done_at(1, 0.0);   // id -> when it was seen finished (ms)
            std::vector<double> proc_hist;         // the last ~3 s of processing times
            while (running) {
                // ---- input: card, stdin, window (never blocks: presenting paces the loop)
                fd_set rd; FD_ZERO(&rd); FD_SET(0, &rd); FD_SET(xfd, &rd);
                int maxfd = xfd;
                if (card.fd >= 0) { FD_SET(card.fd, &rd); maxfd = std::max(maxfd, card.fd); }
                timeval tv{0, frames.empty() ? 20000 : 0};
                select(maxfd + 1, &rd, nullptr, nullptr, &tv);
                const auto nowc = clk::now();
                if (card.fd >= 0 && FD_ISSET(card.fd, &rd)) {
                    const int sslot = cur ^ 1;
                    // the staging buffer must not be in use by a frame still on the GPU
                    for (int k = 0; k < NF; ++k) if (cbusy[k] && stage_of[k] == sslot) cwait(k);
                    const bool share_due = std::chrono::duration<double, std::milli>(nowc - last_share).count() >= share_ms;
                    if (card.grab(static_cast<uint8_t*>(stage[sslot].mapped),
                                  share_due ? a.shm + a.slot_bytes * (share_slot ^ 1) : nullptr)) {
                        if (share_due) { share_slot ^= 1; std::printf("o %d\n", share_slot); last_share = nowc; }
                        reopen_tries = 0;
                        if (stalled_said) { std::printf("card ok\n"); stalled_said = false; }
                        bool fresh = true;
                        if (card.fps > 40) {
                            int changed = 0;
                            for (int i = 0; i < 16384; ++i) {
                                const int v = card.sig[i];
                                if (std::abs(v - last_sig[i]) > 3) ++changed;
                                last_sig_new[i] = uint8_t(v);
                            }
                            fresh = changed >= 4 || repeats >= 2;
                            if (fresh) { std::memcpy(last_sig, last_sig_new, sizeof last_sig); repeats = 0; } else ++repeats;
                        }
                        if (fresh) {
                            cur = sslot; have_frame = true;
                            const double t = now_ms();
                            if (last_arrival >= 0) {
                                const double d = t - last_arrival;
                                if (d > 5 && d < 200) period = period * 0.9 + d * 0.1;
                            }
                            last_arrival = t;
                            submit_new(sslot, t);
                        }
                    }
                }
                {   // no picture for 4 s: reopen
                    const double idle = std::chrono::duration<double>(nowc - card.last_frame).count();
                    const double since = std::chrono::duration<double>(nowc - last_try).count();
                    if ((card.fd < 0 || idle > 4.0) && since > (reopen_tries < 3 ? 4.0 : 20.0)) {
                        if (!stalled_said) { std::printf("stall\n"); stalled_said = true; }
                        last_try = nowc; ++reopen_tries;
                        if (card.open_dev()) std::printf("card %u %u %u\n", card.w, card.h, card.fps);
                    }
                }
                while (xcb_generic_event_t* ev = xcb_poll_for_event(a.xc)) {
                    switch (ev->response_type & 0x7f) {
                    case XCB_CLIENT_MESSAGE:
                        if (reinterpret_cast<xcb_client_message_event_t*>(ev)->data.data32[0] == a.wm_delete) running = false;
                        break;
                    case XCB_KEY_PRESS: {
                        auto* k = reinterpret_cast<xcb_key_press_event_t*>(ev);
                        if (k->detail == 95 || k->detail == 41) a.set_fullscreen(!a.fullscreen);
                        else if (k->detail == 9 && a.fullscreen) a.set_fullscreen(false);
                        break; }
                    case XCB_CONFIGURE_NOTIFY: {
                        auto* cn = reinterpret_cast<xcb_configure_notify_event_t*>(ev);
                        if (cn->width != a.swap_ext.width || cn->height != a.swap_ext.height) {
                            gpu_wait(); vkDeviceWaitIdle(a.dev); a.create_swapchain();
                        }
                        std::printf("geom\n");
                        break; }
                    }
                    free(ev);
                }
                if (xcb_connection_has_error(a.xc)) break;
                if (FD_ISSET(0, &rd)) {
                    char buf[256]; ssize_t n = read(0, buf, sizeof buf);
                    if (n <= 0) break;
                    inbuf.append(buf, n);
                    size_t nl;
                    while ((nl = inbuf.find('\n')) != std::string::npos) {
                        std::string line = inbuf.substr(0, nl); inbuf.erase(0, nl + 1);
                        if (line[0] == 'q') running = false;
                        else if (line[0] == 'n' && line.size() > 2) neural = line[2] == '1';
                        else if (line[0] == 'c') {
                            float in = 1, tone = 1, st2 = 1; int sty = 0, skin = 0;
                            if (std::sscanf(line.c_str() + 1, "%f %d %f %f %d", &in, &sty, &tone, &st2, &skin) >= 2) {
                                ctl.intensity = in; ctl.style = std::clamp(sty, 0, 2);
                                ctl.local_tone = tone; ctl.local_structure = st2;
                                ctl.skin_protection = skin != 0; ctl.skin_detail = 0.0f; ctl.skin_colour = 0.35f;
                                std::printf("look %.2f %d %.2f %.2f %d\n", in, ctl.style, tone, st2, skin);
                            }
                        }
                    }
                }
                if (!running) break;
                // ---- which pictures are finished
                uint64_t v = 0; vkGetSemaphoreCounterValue(a.dev, tl, &v);
                while (done_id < v) {
                    ++done_id;
                    done_at.push_back(now_ms());
                    for (auto& f : frames) if (f.id == done_id) {
                        const double pr = done_at.back() - f.t;
                        proc = proc * 0.9 + pr * 0.1;
                        proc_hist.push_back(pr); if (proc_hist.size() > 90) proc_hist.erase(proc_hist.begin());
                    }
                }
                std::vector<Fr> ready;
                for (auto& f : frames) if (f.id <= done_id) ready.push_back(f);
                if (ready.empty() || !a.swap || a.swap_imgs.empty()) continue;
                // ---- the moment this refresh shows: one picture period + processing behind the card
                // the slowest recent picture decides: a picture that is not ready in time shows as a stop
                double pmax = proc;
                for (double v2 : proc_hist) pmax = std::max(pmax, v2);
                const double delay = period + pmax + 6.0;
                const double target = now_ms() - delay;
                int ia = -1; float t = 0.0f;
                for (size_t i = 0; i + 1 < ready.size(); ++i)
                    if (ready[i].t <= target && target < ready[i + 1].t) {
                        ia = int(i); t = float((target - ready[i].t) / (ready[i + 1].t - ready[i].t));
                    }
                gpu_wait();
                uint32_t idx;
                VkResult r = vkAcquireNextImageKHR(a.dev, a.swap, 1000000000ull, acquired, VK_NULL_HANDLE, &idx);
                if (r == VK_ERROR_OUT_OF_DATE_KHR) { vkDeviceWaitIdle(a.dev); a.create_swapchain(); continue; }
                VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                CK(vkBeginCommandBuffer(cmd, &bi));
                VkImage src;
                uint64_t need;
                if (ia >= 0) {
                    fg.interp(cmd, ready[ia].slot, ready[ia + 1].slot, t, out.view);
                    sbfg::FrameGen::barrier(cmd);
                    src = out.image; need = ready[ia + 1].id;
                } else {                                     // before the first pair / the next one is late
                    const Fr& f = target < ready.front().t ? ready.front() : ready.back();
                    src = fg.slot[f.slot].image; need = f.id;
                    if (target >= ready.back().t) { ++st_hold; if (target - ready.back().t > period) ++st_late; }
                }
                VkImage dst = a.swap_imgs[idx];
                image_barrier(cmd, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                VkClearColorValue black{}; VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vkCmdClearColorImage(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rng);
                const float sc = std::min(float(a.swap_ext.width) / a.w, float(a.swap_ext.height) / a.h);
                const int dw = int(a.w * sc), dh = int(a.h * sc);
                const int ox = (int(a.swap_ext.width) - dw) / 2, oy = (int(a.swap_ext.height) - dh) / 2;
                VkImageBlit blit{};
                blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                blit.srcOffsets[1] = {int(a.w), int(a.h), 1};
                blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                blit.dstOffsets[0] = {ox, oy, 0}; blit.dstOffsets[1] = {ox + dw, oy + dh, 1};
                vkCmdBlitImage(cmd, src, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                               VK_FILTER_LINEAR);
                image_barrier(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
                CK(vkEndCommandBuffer(cmd));
                VkSemaphore waits[2] = {acquired, tl};
                VkPipelineStageFlags wst[2] = {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT};
                uint64_t wvals[2] = {0, need};
                VkTimelineSemaphoreSubmitInfo ts{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
                ts.waitSemaphoreValueCount = 2; ts.pWaitSemaphoreValues = wvals;
                VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.pNext = &ts;
                si.waitSemaphoreCount = 2; si.pWaitSemaphores = waits; si.pWaitDstStageMask = wst;
                si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
                si.signalSemaphoreCount = 1; si.pSignalSemaphores = &rendered;
                CK(vkQueueSubmit(a.queue, 1, &si, fence));
                gpu_pending = true;
                VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
                pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &rendered;
                pi.swapchainCount = 1; pi.pSwapchains = &a.swap; pi.pImageIndices = &idx;
                r = vkQueuePresentKHR(a.queue, &pi);
                if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) { gpu_wait(); vkDeviceWaitIdle(a.dev); a.create_swapchain(); }
                ++st_pres;
                if (now_ms() - st_t >= 5000) {
                    std::fprintf(stderr, "sbfg: new %.1f/s shown %.1f/s hold %d late %d  period %.1f proc %.1f max %.1f ms\n",
                                 st_new / 5.0, st_pres / 5.0, st_hold, st_late, period, proc,
                                 proc_hist.empty() ? 0.0 : *std::max_element(proc_hist.begin(), proc_hist.end()));
                    std::fflush(stderr);
                    // for the app's statistics line: one "done" per new picture keeps its counter honest
                    st_new = st_pres = st_hold = st_late = 0; st_t = now_ms();
                }
            }
            gpu_wait();
            vkDeviceWaitIdle(a.dev);
        }
        // Even pacing, like a video player. The card does NOT deliver its pictures evenly: measured on the JVA11 at
        // 1440p60 the gaps go 17 17 17 17 19 14 ... (one picture ~2.5 ms late every 6th) and its own timestamps
        // jitter the same way. Shown as they arrive, on a 180 Hz monitor every ~6th picture stays 4 refreshes and the
        // next only 2 = a steady micro-judder, also with no frame generation at all. So a phase-locked clock follows
        // the card's real rate (picture counter × period, slowly corrected) and every picture is shown at its slot on
        // that clock + a small margin that covers the late ones (a few ms of extra delay). SB_NOPACE=1 turns it off.
        std::deque<std::pair<int, double>> pend;    // (staging slot, when to show it, CLOCK_MONOTONIC ms)
        // fast latency mode: every picture shown the moment it arrives (MAILBOX), no pacing margin
        const bool nopace = getenv("SB_NOPACE") && getenv("SB_NOPACE")[0] == '1';
        bool paced = direct && !nopace && a.latency_mode == 0;
        // one HUD key handler for both loops' window events
        auto on_key = [&](int code) -> bool {       // true: the picture must be drawn again
            if (code == 67) { hud_on = !hud_on; ov_dirty = true; say_state(); return true; }                  // F1
            if (code == 40) { neural = !neural; show_toast("DLSS 5", neural ? "Be" : "Ki", neural ? hud::ON : hud::DIM); return true; }   // D
            if (code == 30) { aspect = (aspect + 1) % 4; show_toast("Képarány", ASPECT_NAME[aspect], hud::VALUE); say_view(); return true; }  // U
            if (code == 39) { sharp = (sharp + 1) % 4; show_toast("Élesítés", SHARP_NAME[sharp], hud::VALUE); return true; }  // S
            if (code == 46) {                                                                                    // L
                a.latency_mode ^= 1;
                paced = direct && !nopace && a.latency_mode == 0;
                pend.clear();
                gpu_wait(); vkDeviceWaitIdle(a.dev); a.create_swapchain();
                show_toast("Késleltetés", a.latency_mode ? "Gyors reakció" : "Egyenletes", hud::VALUE);
                return true;
            }
            return false;
        };
        int prev_drawn = -1;
        double pll_t = 1000.0 / std::max(1u, card.fps), pll_p = 0, pll_margin = 3.0;   // period, phase, margin (ms)
        uint32_t pll_seq = 0; bool pll_lock = false;
        unsigned st_late = 0;                        // pictures that came after their slot (shown at once)
        FILE* pace_trace = getenv("SB_PACE_TRACE") ? std::fopen(getenv("SB_PACE_TRACE"), "w") : nullptr;
        auto mono_ms = [] { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000.0 + t.tv_nsec / 1e6; };
        acc.t0 = mono_now();
        while (running && !(a.fg && direct)) {
            {   const double tn = mono_now();
                if (tn - acc.t0 >= 1000) {
                    const double sec = (tn - acc.t0) / 1000.0;
                    shown_st.card = int(acc.card / sec + 0.5); shown_st.game = int(acc.game / sec + 0.5);
                    shown_st.shown = int(acc.shown / sec + 0.5);
                    shown_st.gpu = acc.gpu_n ? acc.gpu / acc.gpu_n : 0;
                    {   std::lock_guard<std::mutex> g(pw_mx);
                        if (!acc.lat.empty()) {
                            double sum = 0, mn = 1e9, mx = 0;
                            for (double v : acc.lat) { sum += v; mn = std::min(mn, v); mx = std::max(mx, v); }
                            shown_st.lat = sum / acc.lat.size(); shown_st.lat_min = mn; shown_st.lat_max = mx;
                            std::printf("lat %.1f %.1f %.1f %d %d\n", shown_st.lat, mn, mx, shown_st.game, shown_st.card);
                        }
                        acc.lat.clear(); }
                    acc.card = acc.game = acc.shown = 0; acc.gpu = 0; acc.gpu_n = 0; acc.t0 = tn;
                    if (hud_on) ov_dirty = true;
                }
            }
            fd_set rd; FD_ZERO(&rd); FD_SET(0, &rd); FD_SET(xfd, &rd);
            int maxfd = xfd;
            if (card.fd >= 0) { FD_SET(card.fd, &rd); maxfd = std::max(maxfd, card.fd); }
            timeval tv{0, direct ? 100000 : 200000};
            if (paced && !pend.empty()) {
                const double wait = std::clamp(pend.front().second - mono_ms(), 0.0, 100.0);
                tv.tv_sec = 0; tv.tv_usec = long(wait * 1000);
            }
            const long tv_req = tv.tv_usec;
            const double t_sel = mono_ms();
            const int sel_r = select(maxfd + 1, &rd, nullptr, nullptr, &tv);
            if (pace_trace) std::fprintf(pace_trace, "s %.3f %.3f %ld %d %d %d %zu\n", t_sel, mono_ms(), tv_req, sel_r,
                                         card.fd >= 0 && FD_ISSET(card.fd, &rd), FD_ISSET(xfd, &rd) ? 1 : 0, pend.size());
            bool redraw = false;
            if (direct) {
                const auto now = std::chrono::steady_clock::now();
                if (card.fd >= 0 && FD_ISSET(card.fd, &rd)) {
                    int slot = cur ^ 1;
                    if (paced) {                    // a staging buffer not queued and not just drawn
                        for (int k = 0; k < NSTAGE; ++k) {
                            bool used = k == cur || k == prev_drawn;
                            for (auto& q : pend) used = used || q.first == k;
                            if (!used) { slot = k; break; }
                        }
                    }
                    // the subtitle reader's copy (every SB_SHARE_MS) comes straight from the card's buffer
                    const bool share_due = std::chrono::duration<double, std::milli>(now - last_share).count() >= share_ms;
                    const double arr_t = mono_ms();        // arrival, before the copies
                    if (card.grab(static_cast<uint8_t*>(stage[slot].mapped),
                                  share_due ? a.shm + a.slot_bytes * (share_slot ^ 1) : nullptr)) {
                        reopen_tries = 0;
                        slot_ts[slot] = card.last_ts;
                        ++acc.card;
                        {   // the game's own new pictures (for the HUD), independent of the repeat logic below
                            int ch = 0;
                            for (int i = 0; i < 16384; ++i) {
                                if (std::abs(int(card.sig[i]) - int(stat_sig[i])) > 3) ++ch;
                                stat_sig[i] = card.sig[i];
                            }
                            if (ch >= 4 || card.fps <= 40) ++acc.game;
                        }
                        if (share_due) {
                            share_slot ^= 1;
                            std::printf("o %d\n", share_slot);
                            last_share = now;
                        }
                        double show_at = 0;
                        if (paced) {
                            const double arr = arr_t;
                            const double n = double(int32_t(card.last_seq - pll_seq));
                            const double e = arr - (pll_p + n * pll_t);
                            if (!pll_lock || std::abs(e) > 40.0 || n < 0 || n > 600) {   // start, stall, reopen
                                pll_t = 1000.0 / std::max(1u, card.fps); pll_p = arr; pll_seq = card.last_seq;
                                pll_margin = 3.0; pll_lock = true; show_at = arr;
                            } else {
                                pll_p += n * pll_t + 0.02 * e; pll_seq = card.last_seq;    // 2nd order loop, ~0.1 Hz
                                pll_t = std::clamp(pll_t + 0.0002 * e, 0.9 * 1000.0 / card.fps, 1.1 * 1000.0 / card.fps);
                                pll_margin = std::clamp(std::max(pll_margin * 0.998, e - 0.02 * e + 0.7), 1.0, 12.0);
                                show_at = pll_p + pll_margin;
                                if (show_at < arr) ++st_late;
                            }
                            if (pace_trace) std::fprintf(pace_trace, "g %.3f %.3f %u %.3f %.3f\n", arr, card.last_ts, card.last_seq, show_at, pll_margin);
                        }
                        if (stalled_said) { std::printf("card ok\n"); stalled_said = false; }
                        // a 60 Hz card repeats the game's pictures (it runs ~30-50 fps, not locked). Native: every
                        // picture. DLSS 5: every NEW picture (a repeat is skipped) – the network then runs at the
                        // game's own rate and a slow frame just means the newest picture is taken next; the old
                        // "every second picture" judders because the game's pictures do not land on even slots
                        bool fresh = true;
                        if ((neural || fresh_only) && card.fps > 40) {
                            // a repeat = (almost) every sampled pixel the same as in the last new picture. 16k
                            // points over the picture, a change of more than 3 levels in a handful of them is
                            // already new (slow movement); and never more than one repeat in a row: the game runs
                            // ~30 fps, so the picture after a repeat is always taken – DLSS 5 updates >= 30/s
                            int changed = 0;
                            for (int i = 0; i < 16384; ++i) {
                                const int v = card.sig[i];
                                if (std::abs(v - last_sig[i]) > 3) ++changed;
                                last_sig_new[i] = uint8_t(v);
                            }
                            fresh = changed >= 4 || repeats >= 2;   // a static scene: still updated 20/s
                            if (fresh) { std::memcpy(last_sig, last_sig_new, sizeof last_sig); repeats = 0; }
                            else ++repeats;
                        }
                        (void)seq;
                        // a repeat is NOT shown again: frame generation must only see the game's own pictures
                        // (two equal pictures give it nothing to interpolate). lsfg-vk paces properly only when
                        // multiplier × 30 is exactly the monitor's refresh rate – the launcher offers just those.
                        if (card.fps <= 40 || (!neural && !fresh_only) || fresh) {
                            // pacing statistics (stderr → sb-nrview.log every 5 s): gaps between new pictures and
                            // how long drawing took, in 1/60 s steps
                            const double gap = std::chrono::duration<double, std::milli>(now - st_last).count();
                            st_last = now;
                            const int bucket = std::min(5, int(gap / 16.67 + 0.5));
                            ++st_gaps[bucket];
                            if (!paced) { cur = slot; last_slot = slot; have_frame = true; }
                            if (paced) {
                                pend.push_back({slot, show_at});
                                while (pend.size() > size_t(NSTAGE - 2)) pend.pop_front();   // fell behind: drop the oldest
                            } else {
                            const auto d0 = std::chrono::steady_clock::now();
                            draw(slot, true);
                            const double dms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - d0).count();
                            st_draw_sum += dms; st_draw_max = std::max(st_draw_max, dms); ++st_n;
                            if (std::chrono::duration<double>(now - st_t0).count() >= 5.0) {
                                std::fprintf(stderr, "pace: gaps(x16.7ms) 0:%d 1:%d 2:%d 3:%d 4:%d 5+:%d  draw avg %.1f max %.1f ms  n=%d  card %u dropped %u\n",
                                             st_gaps[0], st_gaps[1], st_gaps[2], st_gaps[3], st_gaps[4], st_gaps[5],
                                             st_n ? st_draw_sum / st_n : 0.0, st_draw_max, st_n, card.grabbed, card.dropped);
                                card.grabbed = card.dropped = 0;
                                std::fflush(stderr);
                                for (int& g : st_gaps) g = 0;
                                st_draw_sum = st_draw_max = 0; st_n = 0; st_t0 = now;
                            }
                            }
                        }
                    }
                }
                if (paced && !pend.empty()) {
                    const double tnow = mono_ms();
                    while (pend.size() > 1 && pend[1].second <= tnow) pend.pop_front();   // two due: the newer one
                    if (pend.front().second <= tnow + 0.5) {
                        const int sl = pend.front().first; pend.pop_front();
                        prev_drawn = cur; cur = sl; last_slot = sl; have_frame = true;
                        const auto d0 = std::chrono::steady_clock::now();
                        if (pace_trace) std::fprintf(pace_trace, "d %.3f\n", mono_ms());
                        draw(sl, true);
                        if (pace_trace) std::fprintf(pace_trace, "e %.3f\n", mono_ms());
                        const double dms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - d0).count();
                        st_draw_sum += dms; st_draw_max = std::max(st_draw_max, dms); ++st_n;
                        if (std::chrono::duration<double>(now - st_t0).count() >= 5.0) {
                            std::fprintf(stderr, "pace: even, card %.3f Hz, margin %.1f ms, late %u  n=%d draw avg %.1f max %.1f  card %u dropped %u\n",
                                         1000.0 / pll_t, pll_margin, st_late, st_n, st_n ? st_draw_sum / st_n : 0.0, st_draw_max,
                                         card.grabbed, card.dropped);
                            std::fflush(stderr);
                            card.grabbed = card.dropped = 0; st_draw_sum = st_draw_max = 0; st_n = 0; st_t0 = now; st_late = 0;
                            for (int& g : st_gaps) g = 0;
                        }
                    }
                }
                // no picture for 4 s (console asleep, resolution change, USB reset): reopen, backing off
                const double idle = std::chrono::duration<double>(now - card.last_frame).count();
                const double since = std::chrono::duration<double>(now - last_try).count();
                if ((card.fd < 0 || idle > 4.0) && since > (reopen_tries < 3 ? 4.0 : 20.0)) {
                    if (!stalled_said) { std::printf("stall\n"); stalled_said = true; }
                    last_try = now; ++reopen_tries;
                    if (card.open_dev()) std::printf("card %u %u %u\n", card.w, card.h, card.fps);
                }
            }
            while (xcb_generic_event_t* ev = xcb_poll_for_event(a.xc)) {
                switch (ev->response_type & 0x7f) {
                case XCB_CLIENT_MESSAGE:
                    if (reinterpret_cast<xcb_client_message_event_t*>(ev)->data.data32[0] == a.wm_delete) running = false;
                    break;
                case XCB_KEY_PRESS: {
                    auto* k = reinterpret_cast<xcb_key_press_event_t*>(ev);
                    if (k->detail == 95 || k->detail == 41) a.set_fullscreen(!a.fullscreen);       // F11 / f
                    else if (k->detail == 9 && a.fullscreen) a.set_fullscreen(false);           // Esc
                    else if (on_key(k->detail)) redraw = have_frame;
                    break; }
                case XCB_BUTTON_PRESS: break;
                case XCB_CONFIGURE_NOTIFY: {
                    auto* c = reinterpret_cast<xcb_configure_notify_event_t*>(ev);
                    if (c->width != a.swap_ext.width || c->height != a.swap_ext.height) {
                        vkDeviceWaitIdle(a.dev); a.create_swapchain(); redraw = true;
                    }
                    std::printf("geom\n");
                    break; }
                }
                free(ev);
            }
            if (xcb_connection_has_error(a.xc)) break;
            if (FD_ISSET(0, &rd)) {
                char buf[256]; ssize_t n = read(0, buf, sizeof buf);
                if (n <= 0) break;
                inbuf.append(buf, n);
                size_t nl;
                int want = -1;
                while ((nl = inbuf.find('\n')) != std::string::npos) {
                    std::string line = inbuf.substr(0, nl); inbuf.erase(0, nl + 1);
                    if (line[0] == 'q') running = false;
                    else if (line[0] == 'n' && line.size() > 2) neural = line[2] == '1';
                    else if (line[0] == 'c') {   // c <intensity> <style 0 std,1 natural,2 cinematic> <tone> <structure> <skin 0/1>
                        float in = 1, tone = 1, st = 1; int sty = 0, skin = 0;
                        if (std::sscanf(line.c_str() + 1, "%f %d %f %f %d", &in, &sty, &tone, &st, &skin) >= 2) {
                            ctl.intensity = in; ctl.style = std::clamp(sty, 0, 2);
                            ctl.local_tone = tone; ctl.local_structure = st;
                            ctl.skin_protection = skin != 0;
                            ctl.skin_detail = 0.0f; ctl.skin_colour = 0.35f;   // faces: keep the game's own detail
                            std::printf("look %.2f %d %.2f %.2f %d\n", in, ctl.style, tone, st, skin);
                            redraw = have_frame;
                            if (redraw) { fresh_look = true; }
                        }
                    }
                    else if (line[0] == 'f' && line.size() > 2) want = std::atoi(line.c_str() + 2) & 1;
                    else if (line[0] == 'a' && line.size() > 2) { aspect = std::clamp(std::atoi(line.c_str() + 2), 0, 3); say_state(); say_view(); redraw = have_frame; }
                    else if (line[0] == 's' && line.size() > 2) { sharp = std::clamp(std::atoi(line.c_str() + 2), 0, 3); say_state(); redraw = have_frame; }
                    else if (line[0] == 'h' && line.size() > 2) { hud_on = line[2] == '1'; ov_dirty = true; say_state(); redraw = have_frame; }
                    else if (line[0] == 'l' && line.size() > 2 && (line[2] == '1') != (a.latency_mode == 1)) { on_key(46); redraw = have_frame; }
                }
                if (want >= 0 && running) {
                    std::memcpy(stage[want].mapped, a.shm + a.slot_bytes * want, a.slot_bytes);
                    last_slot = want; have_frame = true;
                    draw(want, true);
                    redraw = false;
                }
            }
            if (redraw && have_frame) { draw(last_slot, fresh_look); fresh_look = false; }
        }
        card.close_dev();
        pw_run = false;
        if (pw_thread.joinable()) pw_thread.join();
        std::printf("closed\n");
        vkDeviceWaitIdle(a.dev);
    } catch (const std::exception& e) {
        std::printf("err %s\n", e.what());
        return 1;
    }
    return 0;
}
