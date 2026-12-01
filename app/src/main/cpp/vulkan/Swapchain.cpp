#include "Swapchain.h"

#include "glm/glm.hpp"
#include "spdlog/spdlog.h"
#include <vk_enum_string_helper.h>

#include "../base_utils.h"

Swapchain::Swapchain(const std::shared_ptr<VulkanContext>& context, const std::shared_ptr<Window>& window,
                     bool immediate) : context(context), window(window), immediate(immediate) {
    createSwapchain();
    createSwapchainImages();
}

void Swapchain::createSwapchain() {
    auto physicalDevice = context->physicalDevice;

    auto capabilities = physicalDevice.getSurfaceCapabilitiesKHR(*context->surface.value());
    auto formats = physicalDevice.getSurfaceFormatsKHR(*context->surface.value());
    auto presentModes = physicalDevice.getSurfacePresentModesKHR(*context->surface.value());

    auto [width, height] = window->getFramebufferSize();

    // render.comp writes straight into the swapchain image, so the surface must
    // allow STORAGE usage and the format must support storage images. sRGB
    // formats generally don't, which is why only UNORM formats are considered.
    if (!(capabilities.supportedUsageFlags & vk::ImageUsageFlagBits::eStorage)) {
        throw std::runtime_error("Surface does not support STORAGE usage for swapchain images");
    }
    auto supportsStorage = [&](vk::Format format) {
        auto props = physicalDevice.getFormatProperties(format);
        return static_cast<bool>(props.optimalTilingFeatures & vk::FormatFeatureFlagBits::eStorageImage);
    };
    bool found = false;
    for (auto preferred: {vk::Format::eB8G8R8A8Unorm, vk::Format::eR8G8B8A8Unorm}) {
        for (const auto& availableFormat: formats) {
            if (availableFormat.format == preferred &&
                availableFormat.colorSpace == vk::ColorSpaceKHR::eSrgbNonlinear &&
                supportsStorage(availableFormat.format)) {
                surfaceFormat = availableFormat;
                found = true;
                break;
            }
        }
        if (found) break;
    }
    if (!found) {
        for (const auto& availableFormat: formats) {
            if (supportsStorage(availableFormat.format)) {
                surfaceFormat = availableFormat;
                found = true;
                break;
            }
        }
    }
    if (!found) {
        throw std::runtime_error("No swapchain surface format supports storage images");
    }
    LOGO("Surface format: %s", string_VkFormat(static_cast<VkFormat>(surfaceFormat.format)));

    presentMode = vk::PresentModeKHR::eFifo;
    for (const auto& availablePresentMode: presentModes) {
        if (immediate && availablePresentMode == vk::PresentModeKHR::eImmediate) {
            presentMode = availablePresentMode;
            break;
        }

        if (availablePresentMode == vk::PresentModeKHR::eMailbox) {
            presentMode = availablePresentMode;
            break;
        }
    }
    LOGO("Present mode: %s", string_VkPresentModeKHR(static_cast<VkPresentModeKHR>(presentMode)));

    auto extent = capabilities.currentExtent;
    if (capabilities.currentExtent.width == UINT32_MAX || capabilities.currentExtent.width == 0) {
        extent.width = std::clamp(width, capabilities.minImageExtent.width, capabilities.maxImageExtent.width);
        extent.height = std::clamp(height, capabilities.minImageExtent.height, capabilities.maxImageExtent.height);
    }

    LOGD("Swapchain extent range: %ux%u - %ux%u", capabilities.minImageExtent.width, capabilities.minImageExtent.height,
                  capabilities.maxImageExtent.width, capabilities.maxImageExtent.height);

//    imageCount = capabilities.minImageCount + 1;
//    if (capabilities.maxImageCount > 0 && imageCount > capabilities.maxImageCount) {
//        imageCount = capabilities.maxImageCount;
//    } else if (capabilities.maxImageCount == 0) {
//        imageCount = capabilities.minImageCount;
//    }

    // Best performance according to: https://docs.qualcomm.com/bundle/publicresource/topics/80-78185-2/best_practices.html?product=1601111740035277#graphics-submits-compute-dispatches-separate
    imageCount = 3;

    vk::SwapchainCreateInfoKHR createInfo = {};
    createInfo.surface = *context->surface.value();
    createInfo.minImageCount = imageCount;
    createInfo.imageFormat = surfaceFormat.format;
    createInfo.imageColorSpace = surfaceFormat.colorSpace;
    createInfo.imageExtent = extent;
    createInfo.imageArrayLayers = 1;
    createInfo.imageUsage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eStorage;

    std::vector<uint32_t> uniqueQueueFamilies;
    // context->queues is keyed by queue *type*; the sharing list needs the
    // actual queue family indices.
    for (auto& queue: context->queues) {
        uint32_t family = queue.second.queueFamily;
        if (std::find(uniqueQueueFamilies.begin(), uniqueQueueFamilies.end(), family) ==
            uniqueQueueFamilies.end()) {
            uniqueQueueFamilies.push_back(family);
        }
    }

    if (uniqueQueueFamilies.size() > 1) {
        createInfo.imageSharingMode = vk::SharingMode::eConcurrent;
        createInfo.queueFamilyIndexCount = (uint32_t) uniqueQueueFamilies.size();
        createInfo.pQueueFamilyIndices = uniqueQueueFamilies.data();
    } else {
        createInfo.imageSharingMode = vk::SharingMode::eExclusive;
    }

    createInfo.preTransform = capabilities.currentTransform;
    // Android surfaces often only advertise INHERIT (e.g. Adreno 610). Requesting
    // an unsupported mode is invalid usage and can leave the layer invisible.
    createInfo.compositeAlpha = vk::CompositeAlphaFlagBitsKHR::eOpaque;
    for (auto mode: {vk::CompositeAlphaFlagBitsKHR::eOpaque, vk::CompositeAlphaFlagBitsKHR::eInherit,
                     vk::CompositeAlphaFlagBitsKHR::ePreMultiplied, vk::CompositeAlphaFlagBitsKHR::ePostMultiplied}) {
        if (capabilities.supportedCompositeAlpha & mode) {
            createInfo.compositeAlpha = mode;
            break;
        }
    }
    createInfo.presentMode = presentMode;
    createInfo.clipped = VK_TRUE;

    LOGO("Swapchain extent: %ux%u. Preferred extent: %ux%u", extent.width, extent.height, width, height);
    swapchainExtent = extent;
    swapchainFormat = surfaceFormat.format;

    swapchain = context->device->createSwapchainKHRUnique(createInfo);
    LOGD("Swapchain created");
}

void Swapchain::createSwapchainImages() {
    auto images = context->device->getSwapchainImagesKHR(*swapchain);

    for (auto& image: images) {
        auto imageView = context->device->createImageViewUnique({
            {}, image, vk::ImageViewType::e2D,
            swapchainFormat, {},
            {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}
        });
        swapchainImages.push_back(std::make_shared<Image>(
                image,
                std::move(imageView),
                swapchainFormat,
                swapchainExtent,
                std::nullopt
            )
        );
    }

    for (int i = 0; i < swapchainImages.size(); i++) {
        imageAvailableSemaphores.emplace_back(context->device->createSemaphoreUnique({}));
    }
}

void Swapchain::recreate() {
    context->device->waitIdle();
    swapchain.reset();
    swapchainImages.clear();

    createSwapchain();
    createSwapchainImages();
    LOGD("Swapchain recreated");
}
