#pragma once
#include <vulkan/vulkan.h>
#include "shader.hpp"
#include <memory>
#include <array>
#include <string>

// Vulkan callers own every create-info pointer. Freeze only supported conventional
// graphics pipelines, retain shader words, and expire the recipe at parent teardown.
namespace live {
struct Shader {
    Words code;
    Outputs outputs;
};
struct Recipe {
    // Members of ci point into this object after save().
    Recipe() = default;
    Recipe(const Recipe&) = delete;
    Recipe& operator=(const Recipe&) = delete;
    VkGraphicsPipelineCreateInfo ci{};
    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    std::array<std::shared_ptr<Shader>, 2> shaders;
    VkPipelineVertexInputStateCreateInfo vertex{};
    VkPipelineInputAssemblyStateCreateInfo assembly{};
    VkPipelineViewportStateCreateInfo vp{};
    VkPipelineRasterizationStateCreateInfo raster{};
    VkPipelineMultisampleStateCreateInfo ms{};
    VkPipelineDepthStencilStateCreateInfo depth{};
    VkPipelineColorBlendStateCreateInfo color{};
    VkPipelineDynamicStateCreateInfo dynamic{};
    std::vector<VkVertexInputBindingDescription> bindings;
    std::vector<VkVertexInputAttributeDescription> attributes;
    std::vector<VkViewport> viewports;
    std::vector<VkRect2D> scissors;
    std::vector<VkSampleMask> masks;
    std::vector<VkPipelineColorBlendAttachmentState> attachments;
    std::vector<VkDynamicState> states;
    int frag = -1;
    template <class T> static bool copy(const T*& p, T& field) {
        if (!p) return true;
        if (p->pNext) return false;
        field = *p;
        p = &field;
        return true;
    }
    template <class T> static bool freeze(const T*& p, uint32_t n, std::vector<T>& store) {
        if (!n) {
            p = nullptr;
            return true;
        }
        if (!p || n > 1024) return false;
        store.assign(p, p + n);
        p = store.data();
        return true;
    }
    bool save(const VkGraphicsPipelineCreateInfo& g,
              const std::unordered_map<VkShaderModule, std::shared_ptr<Shader>>& modules) {
        if (g.pNext || g.stageCount != 2 || !g.renderPass || !g.pRasterizationState ||
            g.pRasterizationState->rasterizerDiscardEnable ||
            (g.flags & ~(VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT | VK_PIPELINE_CREATE_DERIVATIVE_BIT |
                         VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT)))
            return false;
        ci = g;
        ci.flags = 0;
        ci.basePipelineHandle = {};
        ci.basePipelineIndex = -1;
        ci.pTessellationState = nullptr;
        for (int i = 0; i < 2; i++) {
            auto& t = stages[i];
            t = g.pStages[i];
            if (t.pNext || t.pSpecializationInfo || !t.pName || std::strcmp(t.pName, "main")) return false;
            if (t.stage == VK_SHADER_STAGE_FRAGMENT_BIT)
                frag = i;
            else if (t.stage != VK_SHADER_STAGE_VERTEX_BIT)
                return false;
            auto found = modules.find(t.module);
            if (found == modules.end()) return false;
            shaders[i] = found->second;
            t.pName = "main";
            t.module = {};
        }
        if (frag < 0 || !shaders[frag]->outputs.color) return false;
        ci.pStages = stages.data();
        if (!copy(ci.pVertexInputState, vertex) || !copy(ci.pInputAssemblyState, assembly) ||
            !copy(ci.pViewportState, vp) || !copy(ci.pRasterizationState, raster) ||
            !copy(ci.pMultisampleState, ms) || !copy(ci.pDepthStencilState, depth) ||
            !copy(ci.pColorBlendState, color) || !copy(ci.pDynamicState, dynamic))
            return false;
        if (!ci.pColorBlendState || !color.attachmentCount || !ci.pMultisampleState ||
            !freeze(vertex.pVertexBindingDescriptions, vertex.vertexBindingDescriptionCount, bindings) ||
            !freeze(vertex.pVertexAttributeDescriptions, vertex.vertexAttributeDescriptionCount,
                    attributes) ||
            !freeze(color.pAttachments, color.attachmentCount, attachments) ||
            !freeze(dynamic.pDynamicStates, dynamic.dynamicStateCount, states))
            return false;
        if (!attachments[0].colorWriteMask) return false;
        auto dyn = [&](VkDynamicState v) {
            return std::find(states.begin(), states.end(), v) != states.end();
        };
        if (dyn(VK_DYNAMIC_STATE_VIEWPORT))
            vp.pViewports = nullptr;
        else if (!freeze(vp.pViewports, vp.viewportCount, viewports))
            return false;
        if (dyn(VK_DYNAMIC_STATE_SCISSOR))
            vp.pScissors = nullptr;
        else if (!freeze(vp.pScissors, vp.scissorCount, scissors))
            return false;
        if (ms.pSampleMask && !freeze(ms.pSampleMask, (ms.rasterizationSamples + 31) / 32, masks))
            return false;
        return true;
    }
    bool uv() const { return shaders[frag]->outputs.uv != 0; }
    VkPipeline create(VkDevice d, PFN_vkGetDeviceProcAddr next, const std::string& mode, uint32_t rgb) {
        const auto& fs = *shaders[frag];
        Words code = patch(fs.code, fs.outputs, mode, rgb);
        if (code.empty()) return {};
        auto make = (PFN_vkCreateShaderModule)next(d, "vkCreateShaderModule");
        auto drop = (PFN_vkDestroyShaderModule)next(d, "vkDestroyShaderModule");
        auto build = (PFN_vkCreateGraphicsPipelines)next(d, "vkCreateGraphicsPipelines");
        if (!make || !drop || !build) return {};
        auto tmp = stages;
        VkPipeline out{};
        for (int i = 0; i < 2; i++) {
            auto& words = i == frag ? code : shaders[i]->code;
            VkShaderModuleCreateInfo sc{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            sc.codeSize = words.size() * 4;
            sc.pCode = words.data();
            if (make(d, &sc, nullptr, &tmp[i].module) != VK_SUCCESS) {
                tmp[i].module = {};
                break;
            }
        }
        if (tmp[0].module && tmp[1].module) {
            auto pipeline = ci;
            pipeline.pStages = tmp.data();
            if (build(d, VK_NULL_HANDLE, 1, &pipeline, nullptr, &out) != VK_SUCCESS) out = {};
        }
        for (auto& stage : tmp)
            if (stage.module) drop(d, stage.module, nullptr);
        return out;
    }
};
} // namespace live
