// sbfg test: two RGBA raw pictures in, in-between pictures out (LOCAL tool).
//   fg_test w h a.rgba b.rgba out_prefix   -> out_prefix_25.rgba, _50, _75
#include "fg.hpp"
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <vector>
using namespace sbfg;
int main(int argc, char** argv) {
    if (argc < 6) { std::fprintf(stderr, "usage\n"); return 2; }
    uint32_t w = std::atoi(argv[1]), h = std::atoi(argv[2]);
    auto load = [&](const char* p) { std::ifstream f(p, std::ios::binary); std::vector<uint8_t> v(size_t(w) * h * 4);
                                     f.read(reinterpret_cast<char*>(v.data()), v.size()); return v; };
    auto A = load(argv[3]), B = load(argv[4]);
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ii.pApplicationInfo = &app;
    VkInstance inst; SBFG_CK(vkCreateInstance(&ii, nullptr, &inst));
    uint32_t n = 0; vkEnumeratePhysicalDevices(inst, &n, nullptr); std::vector<VkPhysicalDevice> ds(n);
    vkEnumeratePhysicalDevices(inst, &n, ds.data());
    VkPhysicalDevice phys = ds[0];
    for (auto d : ds) { VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(d, &p);
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) { phys = d; break; } }
    uint32_t qn = 0; vkGetPhysicalDeviceQueueFamilyProperties(phys, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qs(qn); vkGetPhysicalDeviceQueueFamilyProperties(phys, &qn, qs.data());
    uint32_t fam = 0; for (uint32_t i = 0; i < qn; ++i) if (qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { fam = i; break; }
    for (uint32_t i = 0; i < qn; ++i) std::printf("queue family %u: flags %x count %u\n", i, qs[i].queueFlags, qs[i].queueCount);
    float prio = 1; VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = fam; qi.queueCount = 1; qi.pQueuePriorities = &prio;
    const char* ext[] = {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; di.queueCreateInfoCount = 1; di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = 1; di.ppEnabledExtensionNames = ext;
    VkDevice dev; SBFG_CK(vkCreateDevice(phys, &di, nullptr, &dev));
    VkQueue q; vkGetDeviceQueue(dev, fam, 0, &q);
    FrameGen fg; fg.init(dev, phys, w, h);
    Img out = fg.make(w, h, VK_FORMAT_R8G8B8A8_UNORM);
    // staging buffer
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; bi.size = size_t(w) * h * 4 * 2;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buf; SBFG_CK(vkCreateBuffer(dev, &bi, nullptr, &buf));
    VkMemoryRequirements rq; vkGetBufferMemoryRequirements(dev, buf, &rq);
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    uint32_t mt = 0; for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((rq.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) == (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) { mt = i; break; }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ai.allocationSize = rq.size; ai.memoryTypeIndex = mt;
    VkDeviceMemory bm; SBFG_CK(vkAllocateMemory(dev, &ai, nullptr, &bm)); vkBindBufferMemory(dev, buf, bm, 0);
    uint8_t* map; vkMapMemory(dev, bm, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&map));
    std::memcpy(map, A.data(), A.size()); std::memcpy(map + A.size(), B.data(), B.size());
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; pci.queueFamilyIndex = fam;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool; vkCreateCommandPool(dev, &pci, nullptr, &pool);
    VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; ca.commandPool = pool; ca.commandBufferCount = 1;
    VkCommandBuffer cmd; vkAllocateCommandBuffers(dev, &ca, &cmd);
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VkFence fence; vkCreateFence(dev, &fi, nullptr, &fence);
    auto run = [&](auto rec) {
        VkCommandBufferBeginInfo b{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; vkBeginCommandBuffer(cmd, &b);
        rec(); vkEndCommandBuffer(cmd);
        VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO}; s.commandBufferCount = 1; s.pCommandBuffers = &cmd;
        auto t0 = std::chrono::steady_clock::now();
        vkQueueSubmit(q, 1, &s, fence); vkWaitForFences(dev, 1, &fence, 1, ~0ull); vkResetFences(dev, 1, &fence);
        vkResetCommandBuffer(cmd, 0);
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    };
    VkBufferImageCopy rg{}; rg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; rg.imageExtent = {w, h, 1};
    run([&] {
        fg.prepare(cmd);
        VkImageMemoryBarrier x{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}; x.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        x.newLayout = VK_IMAGE_LAYOUT_GENERAL; x.image = out.image; x.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        x.srcQueueFamilyIndex = x.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &x);
        rg.bufferOffset = 0; vkCmdCopyBufferToImage(cmd, buf, fg.slot[0].image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
        rg.bufferOffset = A.size(); vkCmdCopyBufferToImage(cmd, buf, fg.slot[1].image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
        FrameGen::barrier(cmd);
    });
    double ta = run([&] { fg.pyramid(cmd, 0); fg.pyramid(cmd, 1); fg.motion(cmd, 0, 1); });
    ta = run([&] { fg.pyramid(cmd, 1); fg.motion(cmd, 0, 1); });       // warm: one new picture's work
    std::printf("analyze %.2f ms\n", ta);
    for (int k : {25, 50, 75}) {
        double ti = run([&] { fg.interp(cmd, 0, 1, k / 100.0f, out.view); FrameGen::barrier(cmd);
                             rg.bufferOffset = 0; vkCmdCopyImageToBuffer(cmd, out.image, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &rg); });
        std::printf("interp t=%.2f %.2f ms\n", k / 100.0, ti);
        std::ofstream f(std::string(argv[5]) + "_" + std::to_string(k) + ".rgba", std::ios::binary);
        f.write(reinterpret_cast<char*>(map), size_t(w) * h * 4);
    }
    return 0;
}
