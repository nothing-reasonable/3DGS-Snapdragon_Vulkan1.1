#ifndef IMGUIMANAGER_H
#define IMGUIMANAGER_H

#include <functional>

#include "VulkanContext.h"
#include "Swapchain.h"
#include "Window.h"

class ImguiManager {
public:
    ImguiManager(std::shared_ptr<VulkanContext> context, std::shared_ptr<Swapchain> swapchain, std::shared_ptr<Window> window);

    void createCommandPool();

    void setStyle();

    void init();
    void immediateSubmit(std::function<void(VkCommandBuffer cmd)>&& function);

    // Builds the ImGui frame (CPU only). Call it while the GPU is busy so the
    // CPU cost does not leave the GPU idle; draw() then only records commands.
    void prepare(std::function<void(void)> imguiFunction);

    // Records the ImGui draw commands (calls prepare() first if it wasn't).
    void draw(vk::CommandBuffer commandBuffer, uint32_t currentImageIndex, std::function<void(void)> imguiFunction);

    // Must be called after the swapchain was recreated (new image views).
    void recreateFramebuffers();

    ~ImguiManager();

private:
    // Vulkan 1.1 port: ImGui renders through a classic VkRenderPass instead of
    // VK_KHR_dynamic_rendering (which is core only in Vulkan 1.3).
    void createRenderPass();
    void createFramebuffers();

    std::shared_ptr<VulkanContext> context;
    std::shared_ptr<Swapchain> swapchain;
    std::shared_ptr<Window> window;
    vk::UniqueCommandPool commandPool;
    vk::UniqueCommandBuffer commandBuffer;
    vk::UniqueFence fence;
    vk::UniqueDescriptorPool descriptorPool;
    bool prepared = false;
    // Declared after `context` so they are destroyed before the device.
    vk::UniqueRenderPass renderPass;
    std::vector<vk::UniqueFramebuffer> framebuffers;
};



#endif //IMGUIMANAGER_H
