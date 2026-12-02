// SubBridge frame generation (sbfg): motion-compensated in-between pictures for a video source, any output rate.
// MIT. Plain Vulkan compute, push descriptors (VK_KHR_push_descriptor). Two pictures A, B (RGBA8, the same size),
// a luma pyramid of each (1/4, 1/8, 1/16), a block motion field both ways (coarse to fine), and on demand the
// picture at any time t between them.
//
//   sbfg::FrameGen fg; fg.init(dev, phys, w, h);
//   fg.analyze(cmd, slotA, slotB);      // once per new source picture (B = the new one); ~1 ms at 1440p
//   fg.interp(cmd, slotA, slotB, t, out_image_view);   // per displayed frame; < 1 ms
// The RGBA pictures live in fg.slot[i] (3 slots, the caller copies each new source picture into one).
#pragma once
#include <vulkan/vulkan.h>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "fg_down.h"
#include "fg_interp.h"
#include "fg_luma.h"
#include "fg_me.h"
#include "fg_pack.h"

namespace sbfg {

#define SBFG_CK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) throw std::runtime_error("sbfg vk " #x); } while (0)

struct Img {
    VkImage image{}; VkDeviceMemory mem{}; VkImageView view{}; uint32_t w{}, h{}; VkFormat fmt{};
};

struct FrameGen {
    VkDevice dev{}; VkPhysicalDevice phys{};
    uint32_t w{}, h{};
    static constexpr int SLOTS = 4, LEVELS = 3;
    Img slot[SLOTS];                    // RGBA source pictures
    Img luma[SLOTS][LEVELS];            // 1/4, 1/8, 1/16
    Img flow[SLOTS][2][LEVELS];         // per later picture b: [0] a->b, [1] b->a, grid = level / 4
    VkSampler lin{}, nearest{};
    VkDescriptorSetLayout dsl_luma{}, dsl_down{}, dsl_me{}, dsl_interp{}, dsl_pack{};
    VkPipelineLayout pl_luma{}, pl_down{}, pl_me{}, pl_interp{}, pl_pack{};
    VkPipeline p_luma{}, p_down{}, p_me{}, p_interp{}, p_pack{};
    PFN_vkCmdPushDescriptorSetKHR push{};
    std::vector<uint32_t> families;     // queue families that touch the images (concurrent sharing if > 1)

    uint32_t memtype(uint32_t bits) {
        VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(phys, &mp);
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return i;
        throw std::runtime_error("sbfg: no device memory");
    }

    Img make(uint32_t iw, uint32_t ih, VkFormat f, VkImageUsageFlags extra = 0) {
        Img m; m.w = iw; m.h = ih; m.fmt = f;
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D; ii.format = f; ii.extent = {iw, ih, 1};
        ii.mipLevels = 1; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT | extra;
        if (families.size() > 1) {
            ii.sharingMode = VK_SHARING_MODE_CONCURRENT;
            ii.queueFamilyIndexCount = uint32_t(families.size()); ii.pQueueFamilyIndices = families.data();
        }
        SBFG_CK(vkCreateImage(dev, &ii, nullptr, &m.image));
        VkMemoryRequirements rq; vkGetImageMemoryRequirements(dev, m.image, &rq);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = rq.size; ai.memoryTypeIndex = memtype(rq.memoryTypeBits);
        SBFG_CK(vkAllocateMemory(dev, &ai, nullptr, &m.mem));
        SBFG_CK(vkBindImageMemory(dev, m.image, m.mem, 0));
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = m.image; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = f;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        SBFG_CK(vkCreateImageView(dev, &vi, nullptr, &m.view));
        return m;
    }

    VkDescriptorSetLayout layout(std::vector<VkDescriptorType> types) {
        std::vector<VkDescriptorSetLayoutBinding> b(types.size());
        for (size_t i = 0; i < types.size(); ++i) b[i] = {uint32_t(i), types[i], 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        ci.bindingCount = uint32_t(b.size()); ci.pBindings = b.data();
        VkDescriptorSetLayout l; SBFG_CK(vkCreateDescriptorSetLayout(dev, &ci, nullptr, &l)); return l;
    }

    void pipeline(const uint32_t* code, size_t bytes, VkDescriptorSetLayout dsl, uint32_t pc, VkPipelineLayout& pl,
                  VkPipeline& p) {
        VkPushConstantRange r{VK_SHADER_STAGE_COMPUTE_BIT, 0, pc};
        VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        li.setLayoutCount = 1; li.pSetLayouts = &dsl; li.pushConstantRangeCount = 1; li.pPushConstantRanges = &r;
        SBFG_CK(vkCreatePipelineLayout(dev, &li, nullptr, &pl));
        VkShaderModuleCreateInfo si{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        si.codeSize = bytes; si.pCode = code;
        VkShaderModule m; SBFG_CK(vkCreateShaderModule(dev, &si, nullptr, &m));
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main", nullptr};
        ci.layout = pl;
        SBFG_CK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &p));
        vkDestroyShaderModule(dev, m, nullptr);
    }

    void init(VkDevice d, VkPhysicalDevice ph, uint32_t width, uint32_t height, std::vector<uint32_t> fams = {}) {
        dev = d; phys = ph; w = width; h = height; families = fams;
        push = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(vkGetDeviceProcAddr(dev, "vkCmdPushDescriptorSetKHR"));
        if (!push) throw std::runtime_error("sbfg: VK_KHR_push_descriptor missing");
        for (int s = 0; s < SLOTS; ++s) {
            slot[s] = make(w, h, VK_FORMAT_R8G8B8A8_UNORM);
            uint32_t lw = (w + 3) / 4, lh = (h + 3) / 4;
            for (int l = 0; l < LEVELS; ++l) { luma[s][l] = make(lw, lh, VK_FORMAT_R16_SFLOAT); lw = (lw + 1) / 2; lh = (lh + 1) / 2; }
        }
        for (int s = 0; s < SLOTS; ++s)
            for (int dir = 0; dir < 2; ++dir)
                for (int l = 0; l < LEVELS; ++l)
                    flow[s][dir][l] = make((luma[0][l].w + 3) / 4, (luma[0][l].h + 3) / 4, VK_FORMAT_R16G16B16A16_SFLOAT);
        VkSamplerCreateInfo sc{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sc.magFilter = sc.minFilter = VK_FILTER_LINEAR;
        sc.addressModeU = sc.addressModeV = sc.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        SBFG_CK(vkCreateSampler(dev, &sc, nullptr, &lin));
        sc.magFilter = sc.minFilter = VK_FILTER_NEAREST;
        SBFG_CK(vkCreateSampler(dev, &sc, nullptr, &nearest));
        const auto SI = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, CS = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        dsl_luma = layout({SI, SI}); dsl_down = layout({SI, SI}); dsl_me = layout({SI, SI, SI, SI});
        dsl_interp = layout({CS, CS, CS, CS, SI});
        pipeline(fg_luma_spv, sizeof fg_luma_spv, dsl_luma, 16, pl_luma, p_luma);
        pipeline(fg_down_spv, sizeof fg_down_spv, dsl_down, 16, pl_down, p_down);
        pipeline(fg_me_spv, sizeof fg_me_spv, dsl_me, 32, pl_me, p_me);
        pipeline(fg_interp_spv, sizeof fg_interp_spv, dsl_interp, 16, pl_interp, p_interp);
        dsl_pack = layout({SI, SI});
        pipeline(fg_pack_spv, sizeof fg_pack_spv, dsl_pack, 16, pl_pack, p_pack);
    }

    // every image in GENERAL layout from the first use on
    void prepare(VkCommandBuffer cmd) {
        std::vector<VkImageMemoryBarrier> b;
        auto add = [&](Img& m) {
            VkImageMemoryBarrier x{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            x.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; x.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            x.srcQueueFamilyIndex = x.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            x.image = m.image; x.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            x.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
            b.push_back(x);
        };
        for (int s = 0; s < SLOTS; ++s) { add(slot[s]); for (int l = 0; l < LEVELS; ++l) add(luma[s][l]); }
        for (int s = 0; s < SLOTS; ++s) for (int d = 0; d < 2; ++d) for (int l = 0; l < LEVELS; ++l) add(flow[s][d][l]);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                             nullptr, uint32_t(b.size()), b.data());
    }

    static void barrier(VkCommandBuffer cmd) {
        VkMemoryBarrier m{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        m.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        m.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &m, 0,
                             nullptr, 0, nullptr);
    }

    VkWriteDescriptorSet st(uint32_t b, const VkDescriptorImageInfo* ii) {
        VkWriteDescriptorSet x{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        x.dstBinding = b; x.descriptorCount = 1; x.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; x.pImageInfo = ii;
        return x;
    }
    VkWriteDescriptorSet smp(uint32_t b, const VkDescriptorImageInfo* ii) {
        VkWriteDescriptorSet x = st(b, ii); x.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; return x;
    }

    // an RGBA32F picture (GENERAL) into slot s
    void pack(VkCommandBuffer cmd, VkImageView src32, int s) {
        VkDescriptorImageInfo a{VK_NULL_HANDLE, src32, VK_IMAGE_LAYOUT_GENERAL}, b{VK_NULL_HANDLE, slot[s].view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet wr[2] = {st(0, &a), st(1, &b)};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p_pack);
        push(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_pack, 0, 2, wr);
        int32_t pc[4] = {int32_t(w), int32_t(h), 0, 0};
        vkCmdPushConstants(cmd, pl_pack, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc);
        vkCmdDispatch(cmd, (w + 15) / 16, (h + 15) / 16, 1);
        barrier(cmd);
    }

    // the luma pyramid of one slot (after its RGBA picture was written)
    void pyramid(VkCommandBuffer cmd, int s) {
        VkDescriptorImageInfo src{VK_NULL_HANDLE, slot[s].view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo dst{VK_NULL_HANDLE, luma[s][0].view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet wr[2] = {st(0, &src), st(1, &dst)};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p_luma);
        push(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_luma, 0, 2, wr);
        int32_t pc[4] = {int32_t(w), int32_t(h), int32_t(luma[s][0].w), int32_t(luma[s][0].h)};
        vkCmdPushConstants(cmd, pl_luma, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc);
        vkCmdDispatch(cmd, (luma[s][0].w + 15) / 16, (luma[s][0].h + 15) / 16, 1);
        for (int l = 1; l < LEVELS; ++l) {
            barrier(cmd);
            VkDescriptorImageInfo a{VK_NULL_HANDLE, luma[s][l - 1].view, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo b{VK_NULL_HANDLE, luma[s][l].view, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet w2[2] = {st(0, &a), st(1, &b)};
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p_down);
            push(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_down, 0, 2, w2);
            int32_t q[4] = {int32_t(luma[s][l - 1].w), int32_t(luma[s][l - 1].h), int32_t(luma[s][l].w), int32_t(luma[s][l].h)};
            vkCmdPushConstants(cmd, pl_down, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, q);
            vkCmdDispatch(cmd, (luma[s][l].w + 15) / 16, (luma[s][l].h + 15) / 16, 1);
        }
        barrier(cmd);
    }

    // motion fields between slot a (earlier) and slot b (later), both pyramids already built
    void motion(VkCommandBuffer cmd, int sa, int sb) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p_me);
        for (int dir = 0; dir < 2; ++dir) {
            const int x = dir == 0 ? sa : sb, y = dir == 0 ? sb : sa;
            for (int l = LEVELS - 1; l >= 0; --l) {
                VkDescriptorImageInfo ia{VK_NULL_HANDLE, luma[x][l].view, VK_IMAGE_LAYOUT_GENERAL};
                VkDescriptorImageInfo ib{VK_NULL_HANDLE, luma[y][l].view, VK_IMAGE_LAYOUT_GENERAL};
                const int cl = l + 1 < LEVELS ? l + 1 : l;
                VkDescriptorImageInfo ic{VK_NULL_HANDLE, flow[sb][dir][cl].view, VK_IMAGE_LAYOUT_GENERAL};
                VkDescriptorImageInfo io{VK_NULL_HANDLE, flow[sb][dir][l].view, VK_IMAGE_LAYOUT_GENERAL};
                VkWriteDescriptorSet wr[4] = {st(0, &ia), st(1, &ib), st(2, &ic), st(3, &io)};
                push(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_me, 0, 4, wr);
                int32_t pc[8] = {int32_t(luma[x][l].w), int32_t(luma[x][l].h), int32_t(flow[sb][dir][l].w), int32_t(flow[sb][dir][l].h),
                                 int32_t(flow[sb][dir][cl].w), int32_t(flow[sb][dir][cl].h), l + 1 < LEVELS ? 1 : 0, 0};
                vkCmdPushConstants(cmd, pl_me, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, pc);
                vkCmdDispatch(cmd, (flow[sb][dir][l].w + 7) / 8, (flow[sb][dir][l].h + 7) / 8, 1);
                barrier(cmd);
            }
        }
    }

    // the picture at time t between slot a and slot b into a storage image view (RGBA8, w x h)
    void interp(VkCommandBuffer cmd, int sa, int sb, float t, VkImageView out) {
        VkDescriptorImageInfo a{lin, slot[sa].view, VK_IMAGE_LAYOUT_GENERAL}, b{lin, slot[sb].view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo f{lin, flow[sb][0][0].view, VK_IMAGE_LAYOUT_GENERAL}, k{lin, flow[sb][1][0].view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo o{VK_NULL_HANDLE, out, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet wr[5] = {smp(0, &a), smp(1, &b), smp(2, &f), smp(3, &k), st(4, &o)};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p_interp);
        push(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_interp, 0, 5, wr);
        struct { int32_t w, h; float t, vs; } pc{int32_t(w), int32_t(h), t, 4.0f};   // quarter-res px -> full px
        vkCmdPushConstants(cmd, pl_interp, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, &pc);
        vkCmdDispatch(cmd, (w + 15) / 16, (h + 15) / 16, 1);
    }
};

}  // namespace sbfg
