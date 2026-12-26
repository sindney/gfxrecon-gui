extern "C" {
VK_LAYER_EXPORT VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(uint32_t* count,
                                                                       VkLayerProperties* props) {
    if (!props) {
        *count = 1;
        return VK_SUCCESS;
    }
    if (!*count) return VK_INCOMPLETE;
    *count = 1;
    *props = {"VK_LAYER_GFXRECON_live", VK_API_VERSION_1_0, 1, "GFXRECON Vulkan diagnostics"};
    return VK_SUCCESS;
}
VK_LAYER_EXPORT VkResult VKAPI_CALL vkEnumerateDeviceLayerProperties(VkPhysicalDevice, uint32_t* count,
                                                                     VkLayerProperties* props) {
    return vkEnumerateInstanceLayerProperties(count, props);
}
VK_LAYER_EXPORT VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(const char* name, uint32_t* count,
                                                                           VkExtensionProperties*) {
    if (!name || std::strcmp(name, "VK_LAYER_GFXRECON_live")) return VK_ERROR_LAYER_NOT_PRESENT;
    *count = 0;
    return VK_SUCCESS;
}
VK_LAYER_EXPORT VkResult VKAPI_CALL vkEnumerateDeviceExtensionProperties(VkPhysicalDevice, const char* name,
                                                                         uint32_t* count,
                                                                         VkExtensionProperties* props) {
    return vkEnumerateInstanceExtensionProperties(name, count, props);
}
VK_LAYER_EXPORT PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance inst, const char* name) {
    return gipa(inst, name);
}
VK_LAYER_EXPORT PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice dev, const char* name) {
    return gdpa(dev, name);
}
}
