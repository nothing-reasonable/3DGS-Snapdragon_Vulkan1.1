#include "Renderer.h"

#include <fstream>
#include <algorithm>
#include <android/input.h>

#include "vulkan/Swapchain.h"

#include <memory>
#include "shaders.h"
#include <utility>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include "vulkan/Utils.h"
#include "base_utils.h"

#include <spdlog/spdlog.h>

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb_image_resize.h"

// Global memory barrier helper. Used where a dependency crosses pipeline stages
// (compute <-> transfer <-> host), which per-buffer compute->compute barriers
// do not cover.
static void globalBarrier(vk::CommandBuffer cmd,
                          vk::PipelineStageFlags srcStage, vk::AccessFlags srcAccess,
                          vk::PipelineStageFlags dstStage, vk::AccessFlags dstAccess) {
    vk::MemoryBarrier barrier{srcAccess, dstAccess};
    cmd.pipelineBarrier(srcStage, dstStage, {}, barrier, nullptr, nullptr);
}

void Renderer::initialize() {
    initializeVulkan();
    createGui();
    loadSceneToGPU();
    createPreprocessPipeline();
    createPrefixSumPipeline();
    createSortArgsPipeline();
    createRadixSortPipeline();
    createPreprocessSortPipeline();
    createTileBoundaryPipeline();
    createRenderPipeline();
    createCommandPool();
}

void Renderer::pushTouchEvent(const TouchEvent& event) {
    std::lock_guard<std::mutex> lock(touchMutex);
    // Bound the queue in case the render thread stalls (e.g. while loading).
    if (touchQueue.size() < 1024) {
        touchQueue.push_back(event);
    }
}

// Focus point: the object center. One-finger drags orbit around it and zoom
// distances are measured to it. It stays fixed in the world: panning only moves
// the camera, so after moving the object on screen it still rotates in place
// (rotating the camera around a point keeps that point's screen position).
float Renderer::distanceToFocus() const {
    return glm::length(camera.position - focusPoint);
}

void Renderer::pan(float dx, float dy) {
    // World units per pixel at the focus depth, so the content under the
    // fingers follows them.
    const float h = std::max(1.0f, static_cast<float>(getWindowHeight()));
    const float tanFovX = std::tan(glm::radians(camera.fov) / 2.0f);
    const float tanFovY = tanFovX * h / std::max(1.0f, static_cast<float>(getWindowWidth()));
    const float unitsPerPixel = 2.0f * distanceToFocus() * tanFovY / h;
    const glm::vec3 right = camera.rotation * glm::vec3(1.0f, 0.0f, 0.0f);
    const glm::vec3 up = camera.rotation * glm::vec3(0.0f, 1.0f, 0.0f);
    // Fingers right -> content right -> camera left; fingers down (+y) ->
    // content down -> camera up.
    const glm::vec3 translation = (-right * dx + up * dy) * unitsPerPixel;
    camera.position += translation;
}

// Step used for discrete camera moves (taps), relative to how far the camera
// is from the scene, so it behaves the same for small and large scenes.
float Renderer::movementStep() const {
    return std::max(0.25f * distanceToFocus(), 0.05f * scene->getRadius());
}

void Renderer::zoomBy(float factor) {
    zoomBy(factor, 0.5f * static_cast<float>(getWindowWidth()), 0.5f * static_cast<float>(getWindowHeight()));
}

void Renderer::zoomBy(float factor, float screenX, float screenY) {
    // Soft wall: very close views explode into millions of splat/tile pairs,
    // and a frame that takes too long makes the GPU watchdog reset the device
    // (VK_ERROR_DEVICE_LOST). Stop zooming in once the view gets that heavy.
    if (factor < 1.0f && lastRequestedInstances > ZOOM_IN_LIMIT_INSTANCES) {
        return;
    }
    const float distance = distanceToFocus();
    // Closest zoom distance to the scene center: one scene radius, i.e. the
    // object fills the screen but the camera stays outside it. Going further
    // puts the camera inside the splats, where their screen footprints explode
    // (millions of tile instances, seconds per frame). If the camera started
    // inside the scene (room captures), allow half of the starting distance.
    if (initialSceneDistance < 0.0f) {
        initialSceneDistance = distance;
    }
    const float minDistance = std::max(std::min(scene->getRadius(), 0.5f * initialSceneDistance), 1e-4f);
    const float target = std::max(distance * factor, minDistance);
    const float delta = distance - target;   // > 0: move forward
    if (factor < 1.0f && delta <= 0.0f) {
        return;                               // already at the minimum distance
    }

    // Camera-space ray through the pixel. Same projection as updateUniforms():
    // camera looks down -Z, +Y is up, pixel y grows downwards.
    const float w = std::max(1.0f, static_cast<float>(getWindowWidth()));
    const float h = std::max(1.0f, static_cast<float>(getWindowHeight()));
    const float tanFovX = std::tan(glm::radians(camera.fov) / 2.0f);
    const float tanFovY = tanFovX * h / w;
    const float ndcX = 2.0f * screenX / w - 1.0f;
    const float ndcY = 2.0f * screenY / h - 1.0f;
    glm::vec3 rayCamera = glm::normalize(glm::vec3(ndcX * tanFovX, -ndcY * tanFovY, -1.0f));
    glm::vec3 ray = glm::normalize(glm::mat3_cast(camera.rotation) * rayCamera);
    camera.position += ray * delta;
}

void Renderer::handleTap(float x, float y, std::chrono::steady_clock::time_point downTime) {
    using namespace std::chrono;
    const float w = static_cast<float>(getWindowWidth());
    const float h = static_cast<float>(getWindowHeight());
    const float centerX1 = w / 3.0f, centerX2 = 2.0f * w / 3.0f;
    const float centerY1 = h / 6.0f, centerY2 = 5.0f * h / 6.0f;
    const bool isInButtonArea = (y > h * 0.95f);   // resolution / scene buttons

    // Double tap = two taps whose touch-downs are < 300 ms apart (Android's
    // standard double-tap timeout), measured with event times, not frames.
    const bool isDoubleTap = gesture.hasLastTap &&
                             duration_cast<milliseconds>(downTime - gesture.lastTapDownTime).count() < 300;
    gesture.hasLastTap = !isDoubleTap;          // a triple tap is double + single
    gesture.lastTapDownTime = downTime;

    const float step = movementStep();
    if (x >= centerX1 && x <= centerX2 && y >= centerY1 && y <= centerY2) {
        if (isDoubleTap) {
            zoomBy(0.7f, x, y);                 // 30 % closer, toward the tapped point
        }
    } else {
        // Edge taps move the camera sideways (a pan). The focus point (object
        // center) stays put, so orbiting afterwards turns the object in place.
        const glm::vec3 right = camera.rotation * glm::vec3(1.0f, 0.0f, 0.0f);
        const glm::vec3 up = camera.rotation * glm::vec3(0.0f, 1.0f, 0.0f);
        glm::vec3 move(0.0f);
        if (x < centerX1 && y >= centerY1 && y <= centerY2) {
            move = -right * step;   // left
        } else if (x > centerX2 && y >= centerY1 && y <= centerY2) {
            move = right * step;    // right
        } else if (y < centerY1 && x >= centerX1 && x <= centerX2) {
            move = up * step;       // up
        } else if (y > centerY2 && x >= centerX1 && x <= centerX2 && !isInButtonArea) {
            move = -up * step;      // down
        }
        camera.position += move;
    }
}

// Free (trackball) rotation: horizontal drags turn around the camera's current
// up axis, vertical drags around its current right axis. There is no limit, so
// the object can be turned a full 360 degrees in any direction, including over
// the top and underneath, without flipping at the poles. Outside the scene the
// camera orbits around the focus point (the object turns in place); inside a
// scene (room captures) it turns in place.
void Renderer::orbit(float yaw, float pitch) {
    const glm::vec3 up = glm::normalize(camera.rotation * glm::vec3(0.0f, 1.0f, 0.0f));
    const glm::vec3 right = glm::normalize(camera.rotation * glm::vec3(1.0f, 0.0f, 0.0f));

    const glm::quat q = glm::angleAxis(yaw, up) * glm::angleAxis(pitch, right);
    const bool orbitAroundFocus = distanceToFocus() > scene->getRadius();
    camera.rotation = glm::normalize(q * camera.rotation);
    if (orbitAroundFocus) {
        camera.position = focusPoint + q * (camera.position - focusPoint);
    }
}

void Renderer::handleInput() {
    using namespace std::chrono;

    std::vector<TouchEvent> events;
    {
        std::lock_guard<std::mutex> lock(touchMutex);
        events.swap(touchQueue);
    }

    const float tapMovementThreshold = 15.0f;   // pixels
    auto pinchDistanceOf = [](const TouchEvent& e) {
        return std::hypot(e.x1 - e.x0, e.y1 - e.y0);
    };
    // One-finger drag: the finger movement is not applied directly. It is
    // added to a pending rotation that is eased in over the next frames (see
    // the end of this function), which evens out the uneven number of touch
    // events per frame at low frame rates. Drag right = object turns right,
    // drag down = object tips toward you.
    const float radiansPerPixel = 0.005f;
    auto rotate = [&](float dx, float dy, std::chrono::steady_clock::time_point time) {
        pendingYaw += -dx * radiansPerPixel;
        pendingPitch += -dy * radiansPerPixel;
        dragSamples.push_back({time, dx, dy});
        while (!dragSamples.empty() &&
               duration_cast<milliseconds>(time - dragSamples.front().time).count() > 120) {
            dragSamples.erase(dragSamples.begin());
        }
    };

    for (const auto& e: events) {
        switch (e.action) {
            case AMOTION_EVENT_ACTION_DOWN:
                gesture.down = true;
                gesture.moved = false;
                gesture.multiTouch = false;
                gesture.pinchDistance = 0.0f;
                gesture.startX = gesture.lastX = e.x0;
                gesture.startY = gesture.lastY = e.y0;
                gesture.downTime = e.time;
                // Touching the screen catches a spinning object.
                flingYaw = flingPitch = 0.0f;
                dragSamples.clear();
                break;

            case AMOTION_EVENT_ACTION_POINTER_DOWN:
                // Second finger: this gesture is a pinch from now on. It is
                // never treated as a tap or a rotation, even after one finger
                // is lifted, so the camera doesn't jump.
                if (gesture.down && e.pointerCount >= 2) {
                    gesture.multiTouch = true;
                    flingYaw = flingPitch = 0.0f;
                    gesture.pinchDistance = pinchDistanceOf(e);
                    gesture.lastMidX = 0.5f * (e.x0 + e.x1);
                    gesture.lastMidY = 0.5f * (e.y0 + e.y1);
                    gesture.hasMid = true;
                }
                break;

            case AMOTION_EVENT_ACTION_MOVE:
                if (!gesture.down) {
                    break;
                }
                if (gesture.multiTouch) {
                    if (e.pointerCount >= 2) {
                        // Two fingers: moving them together pans (and moves
                        // the focus point), spreading/pinching zooms toward
                        // the point between them. Both can happen at once.
                        const float midX = 0.5f * (e.x0 + e.x1);
                        const float midY = 0.5f * (e.y0 + e.y1);
                        if (gesture.hasMid) {
                            pan(midX - gesture.lastMidX, midY - gesture.lastMidY);
                        }
                        gesture.lastMidX = midX;
                        gesture.lastMidY = midY;
                        gesture.hasMid = true;

                        const float d = pinchDistanceOf(e);
                        if (gesture.pinchDistance > 1.0f && d > 1.0f) {
                            // Fingers apart -> d grows -> factor < 1 -> zoom in.
                            zoomBy(gesture.pinchDistance / d, midX, midY);
                        }
                        gesture.pinchDistance = d;
                    }
                } else {
                    rotate(e.x0 - gesture.lastX, e.y0 - gesture.lastY, e.time);
                    gesture.lastX = e.x0;
                    gesture.lastY = e.y0;
                    if (std::hypot(e.x0 - gesture.startX, e.y0 - gesture.startY) > tapMovementThreshold) {
                        gesture.moved = true;
                    }
                }
                break;

            case AMOTION_EVENT_ACTION_POINTER_UP:
                // One finger of a pinch lifted; restart distance/midpoint
                // tracking if two fingers remain (pointer indices shift).
                gesture.pinchDistance = 0.0f;
                gesture.hasMid = false;
                break;

            case AMOTION_EVENT_ACTION_UP:
                if (gesture.down && !gesture.multiTouch && !gesture.moved) {
                    handleTap(gesture.startX, gesture.startY, gesture.downTime);
                }
                if (gesture.down && !gesture.multiTouch && gesture.moved && !dragSamples.empty() &&
                    duration_cast<milliseconds>(e.time - dragSamples.back().time).count() < 80) {
                    // Released while moving: keep spinning with the velocity
                    // of the last ~120 ms of the drag (inertia).
                    float sumX = 0.0f, sumY = 0.0f;
                    for (const auto& sample: dragSamples) {
                        sumX += sample.dx;
                        sumY += sample.dy;
                    }
                    const float span = std::max(0.016f,
                        duration<float>(e.time - dragSamples.front().time).count());
                    const float maxSpeed = 6.0f;   // rad/s
                    flingYaw = std::clamp(-sumX * radiansPerPixel / span, -maxSpeed, maxSpeed);
                    flingPitch = std::clamp(-sumY * radiansPerPixel / span, -maxSpeed, maxSpeed);
                }
                dragSamples.clear();
                gesture.down = false;
                break;

            case AMOTION_EVENT_ACTION_CANCEL:
                gesture.down = false;
                break;

            default:
                break;
        }
    }

    // Over the instance budget (e.g. after panning into the object): ease the
    // camera back until the view is cheap enough again.
    if (lastRequestedInstances > MAX_INSTANCES) {
        lastRequestedInstances = 0;   // one step per measured frame
        const glm::vec3 forward = glm::normalize(glm::mat3_cast(camera.rotation) * glm::vec3(0.0f, 0.0f, -1.0f));
        camera.position -= forward * (0.15f * std::max(distanceToFocus(), 0.1f * scene->getRadius()));
    }

    // Press and hold in the center (> 700 ms, no movement): move away from the
    // scene. Time based (it used to move 1 unit *per frame*), proportional to
    // the distance so it feels the same at any zoom level.
    const auto now = steady_clock::now();
    float dt = hasLastInputUpdate ? duration<float>(now - lastInputUpdate).count() : 0.0f;
    dt = std::min(dt, 0.1f);
    lastInputUpdate = now;
    hasLastInputUpdate = true;

    // Inertia: a released fling keeps adding rotation and slows down.
    if (flingYaw != 0.0f || flingPitch != 0.0f) {
        pendingYaw += flingYaw * dt;
        pendingPitch += flingPitch * dt;
        const float decay = std::exp(-dt / 0.35f);
        flingYaw *= decay;
        flingPitch *= decay;
        if (std::abs(flingYaw) + std::abs(flingPitch) < 0.05f) {
            flingYaw = flingPitch = 0.0f;
        }
    }
    // Anything that moves the camera counts as interaction (see the adaptive
    // resolution in recordFrameCommandBuffers).
    if (gesture.down || flingYaw != 0.0f || flingPitch != 0.0f ||
        std::abs(pendingYaw) + std::abs(pendingPitch) > 1e-4f) {
        lastInteractionTime = now;
    }

    // Ease the pending rotation in (time constant 50 ms), so each frame turns
    // by an even amount instead of jumping with the touch-event count.
    {
        const float ease = 1.0f - std::exp(-dt / 0.05f);
        const float yaw = pendingYaw * ease;
        const float pitch = pendingPitch * ease;
        pendingYaw -= yaw;
        pendingPitch -= pitch;
        if (std::abs(yaw) + std::abs(pitch) > 1e-7f) {
            orbit(yaw, pitch);
        }
    }

    if (gesture.down && !gesture.moved && !gesture.multiTouch &&
        duration_cast<milliseconds>(now - gesture.downTime).count() > 700) {
        const float w = static_cast<float>(getWindowWidth());
        const float h = static_cast<float>(getWindowHeight());
        if (gesture.startX >= w / 3.0f && gesture.startX <= 2.0f * w / 3.0f &&
            gesture.startY >= h / 6.0f && gesture.startY <= 5.0f * h / 6.0f) {
            zoomBy(1.0f + 0.8f * dt, gesture.startX, gesture.startY);   // ~80 % farther per second
        }
    }
}

void Renderer::moveCameraForProfiling() {
    if(profilingMode == FPS){
        camera.rotation = glm::rotate(camera.rotation, static_cast<float>(1) * 0.005f,
                                      glm::vec3(0.0f, 1.0f, 0.0f));
    }
    if(profilingMode == PSNR){
//        glm::quat rot_quat = camera.rotation;
//        LOGO("QUATERNION: %f, %f, %f, %f", rot_quat[0], rot_quat[1], rot_quat[2], rot_quat[3]);
//
//        glm::vec3 translation = camera.position;
//        LOGO("TRANSLATION: %f, %f, %f", translation[0], translation[1], translation[2]);

        // read from camera pose array

        // change camera rotation
        glm::mat3x3 rotation = rotations[cameraPosIndex];
        glm::quat rot_quat = glm::quat_cast(rotation);

        LOGO("QUATERNION: %f, %f, %f, %f", rot_quat[0], rot_quat[1], rot_quat[2], rot_quat[3]);
        camera.rotation = rot_quat;

        glm::vec3 translation = (-glm::transpose(rotation)) * translations[cameraPosIndex];
        LOGO("TRANSLATION: %f, %f, %f", translation[0], translation[1], translation[2]);

        camera.position = glm::vec3(static_cast<float>(translation[0]), static_cast<float>(translation[1]), static_cast<float>(translation[2]));

        cameraPosIndex = (cameraPosIndex + 1) % rotations.size();
    }
}

void Renderer::retrieveTimestamps(uint32_t slot) {
    std::vector<uint64_t> timestamps(queryManager->nextId);
    auto res = context->device->getQueryPoolResults(context->queryPool.get(), slot * QUERIES_PER_FRAME,
                                                    queryManager->nextId,
                                                    timestamps.size() * sizeof(uint64_t),
                                                    timestamps.data(), sizeof(uint64_t),
                                                    vk::QueryResultFlagBits::e64);
    // Never blocks: it is called after this slot's fence, when all of the
    // slot's queries are available. (It used to wait on the GPU every frame,
    // which serialized CPU and GPU.)
    if (res != vk::Result::eSuccess) {
        return;
    }

    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(context->physicalDevice, &properties);
    float timestampPeriod = properties.limits.timestampPeriod;

    auto metrics = queryManager->parseResults(timestamps, timestampPeriod);
    for (auto& metric: metrics) {
        if (configuration.enableGui) {
            // This is in milliseconds
            guiManager.pushMetric(metric.first, metric.second / 1000000.0);
        }
    }
}

void Renderer::writeTimestampsToFile(uint32_t slot) {
    std::vector<uint64_t> timestamps(queryManager->nextId);
    auto res = context->device->getQueryPoolResults(context->queryPool.get(), slot * QUERIES_PER_FRAME,
                                                    queryManager->nextId,
                                                    timestamps.size() * sizeof(uint64_t),
                                                    timestamps.data(), sizeof(uint64_t),
                                                    vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWait);
    if (res != vk::Result::eSuccess) {
        throw std::runtime_error("Failed to retrieve timestamps");
    }

    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(context->physicalDevice, &properties);
    float timestampPeriod = properties.limits.timestampPeriod;

    auto metrics = queryManager->parseResults(timestamps, timestampPeriod);

    // write data to file with buffering
    std::ofstream file;
    if(profilingMode == PIPELINE){
        if(linesWritten >= 100){
            file.open(dataOutputPath, std::ios::app);
            file << dataToWrite.str();
            // reset string stream content
            dataToWrite.str("");
            dataToWrite.clear();
            file.close();
            linesWritten = 0;
        } else {
            dataToWrite << "instances: " << lastNumInstances << ", ";
            for (auto& metric: metrics) {
                // This is in milliseconds
                dataToWrite << metric.first << ": " << metric.second / 1000000.0 << ", ";
            }
            dataToWrite << "fps: " << realFps << "\n";
            linesWritten++;
        }
    }

}

void Renderer::recreateSwapchain() {
    auto oldExtent = swapchain->swapchainExtent;
    LOGD("Recreating swapchain");
    swapchain->recreate();

    // The swapchain images (and their views) are always new after recreate(),
    // even when the extent is unchanged, so anything referencing them must be
    // rebuilt unconditionally: the render pipeline's storage-image descriptors
    // and the ImGui framebuffers.
    if (imguiManager) {
        imguiManager->recreateFramebuffers();
    }

    if (swapchain->swapchainExtent != oldExtent) {
        auto [width, height] = swapchain->swapchainExtent;
        auto tileX = (width + 16 - 1) / 16;
        auto tileY = (height + 16 - 1) / 16;
        tileBoundaryBuffer->realloc(tileX * tileY * sizeof(uint32_t) * 2);
    }
    createRenderPipeline();
}

void Renderer::initializeVulkan() {
    LOGD("Initializing Vulkan");
    window = configuration.window;
    context = std::make_shared<VulkanContext>(
            window->getRequiredInstanceExtensions(),
            std::vector<std::string>{},
            configuration.enableVulkanValidationLayers
            );

    context->createInstance();
    auto surface = static_cast<vk::SurfaceKHR>(window->createSurface(context));

    // physical device represents what your hardware can do
    // e.g. tesselation, shading, etc.
    context->selectPhysicalDevice(configuration.physicalDeviceId, surface);

    // Vulkan 1.1 port: the shaders only need core SPIR-V capabilities plus
    // StorageImageWriteWithoutFormat (render.comp writes the swapchain image).
    // No shaderInt64 / shaderInt16 / shaderFloat16 / 64-bit atomics / subgroup
    // arithmetic is required anymore.
    vk::PhysicalDeviceFeatures pdf{};
    pdf.shaderStorageImageWriteWithoutFormat = true;

    context->createLogicalDevice(pdf);
    LOGD("Created Logical Device");
    context->createDescriptorPool(FRAMES_IN_FLIGHT);

    swapchain = std::make_shared<Swapchain>(context, window, configuration.immediateSwapchain);

    for (int i = 0; i < FRAMES_IN_FLIGHT; i++) {
        inflightFences.emplace_back(
            context->device->createFenceUnique(vk::FenceCreateInfo(vk::FenceCreateFlagBits::eSignaled)));
    }

    renderFinishedSemaphores.resize(FRAMES_IN_FLIGHT);
    for (int i = 0; i < FRAMES_IN_FLIGHT; i++) {
        renderFinishedSemaphores[i] = context->device->createSemaphoreUnique(vk::SemaphoreCreateInfo());
    }
}

void Renderer::loadSceneToGPU() {
    LOGD("Loading scene to GPU");
    scene = std::make_shared<GSScene>(configuration.assetContent);
    scene->load(context);

    // Frame the scene. The hand-tuned initial poses belong to specific scenes;
    // for any other scene (or a pose that doesn't look at it from a sensible
    // distance) keep the pose's orientation but move the camera so the scene
    // center is straight ahead, 6 scene radii away (closer views of a whole
    // scene produce several 100k splat/tile pairs, which low-end GPUs render
    // at only a few fps).
    {
        const glm::vec3 center = scene->getCenter();
        const float radius = scene->getRadius();
        const glm::vec3 forward = glm::normalize(glm::mat3_cast(camera.rotation) * glm::vec3(0.0f, 0.0f, -1.0f));
        const glm::vec3 toCenter = center - camera.position;
        const float distance = glm::length(toCenter);
        const float cosAngle = distance > 0.0f ? glm::dot(toCenter / distance, forward) : -1.0f;
        if (cosAngle < std::cos(glm::radians(20.0f)) || distance > 12.0f * radius || distance < 1.5f * radius) {
            camera.position = center - forward * (6.0f * radius);
            LOGO("Framed scene: camera moved to (%f, %f, %f)", camera.position.x, camera.position.y, camera.position.z);
        }
    }

    focusPoint = scene->getCenter();
    initialSceneDistance = distanceToFocus();

    // reset descriptor pool
    context->device->resetDescriptorPool(context->descriptorPool.get());
}

void Renderer::createPreprocessPipeline() {
    LOGD("Creating preprocess pipeline");
    // Written with vkCmdUpdateBuffer inside each frame's command buffer.
    uniformBuffer = std::make_shared<Buffer>(context, sizeof(UniformBuffer),
                                             vk::BufferUsageFlagBits::eUniformBuffer |
                                             vk::BufferUsageFlagBits::eTransferDst,
                                             VMA_MEMORY_USAGE_GPU_ONLY, 0, false, 0, "uniforms");
    vertexAttributeBuffer = Buffer::storage(context, scene->getNumVertices() * sizeof(VertexAttributeBuffer), false);
    tileOverlapBuffer = Buffer::storage(context, scene->getNumVertices() * sizeof(uint32_t), false);

    preprocessPipeline = std::make_shared<ComputePipeline>(
        context, std::make_shared<Shader>(context, "preprocess", SPV_PREPROCESS, SPV_PREPROCESS_len));
    inputSet = std::make_shared<DescriptorSet>(context, FRAMES_IN_FLIGHT);
    inputSet->bindBufferToDescriptorSet(0, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                        scene->vertexBuffer);
    inputSet->bindBufferToDescriptorSet(1, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                        scene->cov3DBuffer);
    inputSet->build();
    preprocessPipeline->addDescriptorSet(0, inputSet);

    auto uniformOutputSet = std::make_shared<DescriptorSet>(context, FRAMES_IN_FLIGHT);
    uniformOutputSet->bindBufferToDescriptorSet(0, vk::DescriptorType::eUniformBuffer,
                                                vk::ShaderStageFlagBits::eCompute,
                                                uniformBuffer);
    uniformOutputSet->bindBufferToDescriptorSet(1, vk::DescriptorType::eStorageBuffer,
                                                vk::ShaderStageFlagBits::eCompute,
                                                vertexAttributeBuffer);
    uniformOutputSet->bindBufferToDescriptorSet(2, vk::DescriptorType::eStorageBuffer,
                                                vk::ShaderStageFlagBits::eCompute,
                                                tileOverlapBuffer);
    uniformOutputSet->build();

    preprocessPipeline->addDescriptorSet(1, uniformOutputSet);
    try {
        preprocessPipeline->build();
        LOGD("preprocessPipeline built OK");
    } catch (std::exception& e) {
        LOGO("preprocessPipeline FAILED: %s", e.what());
        throw;
    }
}

Renderer::Renderer(VulkanSplatting::RendererConfiguration& configuration, int scene_path_index) {
    this->configuration = configuration;
    this->profilingMode = configuration.profilingMode;
    this->rotations = configuration.rotations;
    this->translations = configuration.translations;
    this->assetManager = configuration.assetManager;
    this->dataOutputPath = configuration.dataOutputPath;

    LOGD("SCENE INDEX: %i", scene_path_index);
    this->camera = initialCameraPoses[scene_path_index];
    LOGD("Initial Rotation: %f, %f, %f, %f", this->camera.rotation[0], this->camera.rotation[1], this->camera.rotation[2], this->camera.rotation[3]);
    LOGD("Initial Position: %f, %f, %f", this->camera.position[0], this->camera.position[1], this->camera.position[2]);
}

void Renderer::createGui() {
    if (!configuration.enableGui) {
        return;
    }

    LOGD("Creating GUI");

    imguiManager = std::make_shared<ImguiManager>(context, swapchain, window);
    imguiManager->init();
    guiManager.init();
}

void Renderer::createPrefixSumPipeline() {
    LOGD("Creating prefix sum pipeline");
    prefixSumPingBuffer = Buffer::storage(context, scene->getNumVertices() * sizeof(uint32_t), false);
    prefixSumPongBuffer = Buffer::storage(context, scene->getNumVertices() * sizeof(uint32_t), false);

    prefixSumPipeline = std::make_shared<ComputePipeline>(
        context, std::make_shared<Shader>(context, "prefix_sum", SPV_PREFIX_SUM, SPV_PREFIX_SUM_len));
    auto descriptorSet = std::make_shared<DescriptorSet>(context, FRAMES_IN_FLIGHT);
    descriptorSet->bindBufferToDescriptorSet(0, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             prefixSumPingBuffer);
    descriptorSet->bindBufferToDescriptorSet(1, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             prefixSumPongBuffer);
    descriptorSet->build();

    prefixSumPipeline->addDescriptorSet(0, descriptorSet);
    prefixSumPipeline->addPushConstant(vk::ShaderStageFlagBits::eCompute, 0, 2 * sizeof(uint32_t));
    try {
        prefixSumPipeline->build();
        LOGD("prefixSumPipeline built OK");
    } catch (std::exception& e) {
        LOGO("prefixSumPipeline FAILED: %s", e.what());
        throw;
    }
}

void Renderer::createSortArgsPipeline() {
    LOGD("Creating sort args pipeline");
    sortArgsBuffer = std::make_shared<Buffer>(context, 48,
                                              vk::BufferUsageFlagBits::eStorageBuffer |
                                              vk::BufferUsageFlagBits::eIndirectBuffer |
                                              vk::BufferUsageFlagBits::eTransferSrc,
                                              VMA_MEMORY_USAGE_GPU_ONLY, 0, false, 0, "sortArgs");
    for (auto& readback: instanceReadback) {
        readback = Buffer::staging(context, 16);
    }

    sortArgsPipeline = std::make_shared<ComputePipeline>(
        context, std::make_shared<Shader>(context, "sort_args", SPV_SORT_ARGS, SPV_SORT_ARGS_len));
    auto descriptorSet = std::make_shared<DescriptorSet>(context, FRAMES_IN_FLIGHT);
    descriptorSet->bindBufferToDescriptorSet(0, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             prefixSumPingBuffer);
    descriptorSet->bindBufferToDescriptorSet(1, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             sortArgsBuffer);
    descriptorSet->build();
    sortArgsPipeline->addDescriptorSet(0, descriptorSet);
    sortArgsPipeline->addPushConstant(vk::ShaderStageFlagBits::eCompute, 0, 3 * sizeof(uint32_t));
    sortArgsPipeline->build();
}

void Renderer::createRadixSortPipeline() {
    LOGD("Creating radix sort pipeline");
    sortKBufferEven = Buffer::storage(context, scene->getNumVertices() * sizeof(uint32_t) * sortBufferSizeMultiplier,
                                      false, 0, "sortKBufferEven");
    sortKBufferOdd = Buffer::storage(context, scene->getNumVertices() * sizeof(uint32_t) * sortBufferSizeMultiplier,
                                     false, 0, "sortKBufferOdd");
    sortVBufferEven = Buffer::storage(context, scene->getNumVertices() * sizeof(uint32_t) * sortBufferSizeMultiplier,
                                      false, 0, "sortVBufferEven");
    sortVBufferOdd = Buffer::storage(context, scene->getNumVertices() * sizeof(uint32_t) * sortBufferSizeMultiplier,
                                     false, 0, "sortVBufferOdd");

    uint32_t globalInvocationSize = scene->getNumVertices() * sortBufferSizeMultiplier / numRadixSortBlocksPerWorkgroup;
    uint32_t remainder = scene->getNumVertices() * sortBufferSizeMultiplier % numRadixSortBlocksPerWorkgroup;
    globalInvocationSize += remainder > 0 ? 1 : 0;

    auto numWorkgroups = (globalInvocationSize + 256 - 1) / 256;

    sortHistBuffer = Buffer::storage(context, numWorkgroups * 256 * sizeof(uint32_t), false);

    sortHistPipeline = std::make_shared<ComputePipeline>(
        context, std::make_shared<Shader>(context, "hist", SPV_HIST, SPV_HIST_len));

    // The sort shader is causing the sortPipeline->build() to fail
    sortPipeline = std::make_shared<ComputePipeline>(
            context, std::make_shared<Shader>(context, "sort", SPV_SORT, SPV_SORT_len));

    auto descriptorSet = std::make_shared<DescriptorSet>(context, FRAMES_IN_FLIGHT);
    descriptorSet->bindBufferToDescriptorSet(0, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             sortKBufferEven);
    descriptorSet->bindBufferToDescriptorSet(0, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             sortKBufferOdd);
    descriptorSet->bindBufferToDescriptorSet(1, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             sortHistBuffer);
    descriptorSet->bindBufferToDescriptorSet(2, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             sortArgsBuffer);
    descriptorSet->build();
    sortHistPipeline->addDescriptorSet(0, descriptorSet);
    sortHistPipeline->addPushConstant(vk::ShaderStageFlagBits::eCompute, 0, sizeof(RadixSortPushConstants));
    try {
        sortHistPipeline->build();
        LOGD("sortHistPipeline built OK");
    } catch (std::exception& e) {
        LOGO("sortHistPipeline FAILED: %s", e.what());
        throw;
    }

    descriptorSet = std::make_shared<DescriptorSet>(context, FRAMES_IN_FLIGHT);
    descriptorSet->bindBufferToDescriptorSet(0, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             sortKBufferEven);
    descriptorSet->bindBufferToDescriptorSet(0, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             sortKBufferOdd);
    descriptorSet->bindBufferToDescriptorSet(1, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             sortKBufferOdd);
    descriptorSet->bindBufferToDescriptorSet(1, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             sortKBufferEven);
    descriptorSet->bindBufferToDescriptorSet(2, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             sortVBufferEven);
    descriptorSet->bindBufferToDescriptorSet(2, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             sortVBufferOdd);
    descriptorSet->bindBufferToDescriptorSet(3, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             sortVBufferOdd);
    descriptorSet->bindBufferToDescriptorSet(3, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             sortVBufferEven);
    descriptorSet->bindBufferToDescriptorSet(4, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             sortHistBuffer);
    descriptorSet->bindBufferToDescriptorSet(5, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             sortArgsBuffer);
    descriptorSet->build();
    sortPipeline->addDescriptorSet(0, descriptorSet);
    sortPipeline->addPushConstant(vk::ShaderStageFlagBits::eCompute, 0, sizeof(RadixSortPushConstants));
    try {
        sortPipeline->build();
        LOGD("sortPipeline built OK");
    } catch (std::exception& e) {
        LOGO("sortPipeline FAILED: %s", e.what());
        throw;
    }
}

void Renderer::createPreprocessSortPipeline() {
    LOGD("Creating preprocess sort pipeline");
    preprocessSortPipeline = std::make_shared<ComputePipeline>(
        context, std::make_shared<Shader>(context, "preprocess_sort", SPV_PREPROCESS_SORT, SPV_PREPROCESS_SORT_len));

    auto descriptorSet = std::make_shared<DescriptorSet>(context, FRAMES_IN_FLIGHT);
    descriptorSet->bindBufferToDescriptorSet(0, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             vertexAttributeBuffer);
    descriptorSet->bindBufferToDescriptorSet(1, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             prefixSumPingBuffer);
    descriptorSet->bindBufferToDescriptorSet(1, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             prefixSumPongBuffer);
    descriptorSet->bindBufferToDescriptorSet(2, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             sortKBufferEven);
    descriptorSet->bindBufferToDescriptorSet(3, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             sortVBufferEven);
    descriptorSet->build();

    preprocessSortPipeline->addDescriptorSet(0, descriptorSet);
    preprocessSortPipeline->addPushConstant(vk::ShaderStageFlagBits::eCompute, 0, 2 * sizeof(uint32_t));
    try {
        preprocessSortPipeline->build();
        LOGD("preprocessSortPipeline built OK");
    } catch (std::exception& e) {
        LOGO("preprocessSortPipeline FAILED: %s", e.what());
        throw;
    }
}

void Renderer::createTileBoundaryPipeline() {
    LOGD("Creating tile boundary pipeline");
    auto [width, height] = swapchain->swapchainExtent;
    auto tileX = (width + 16 - 1) / 16;
    auto tileY = (height + 16 - 1) / 16;
    tileBoundaryBuffer = Buffer::storage(context, tileX * tileY * sizeof(uint32_t) * 2, false);

    tileBoundaryPipeline = std::make_shared<ComputePipeline>(
        context, std::make_shared<Shader>(context, "tile_boundary", SPV_TILE_BOUNDARY, SPV_TILE_BOUNDARY_len));
    auto descriptorSet = std::make_shared<DescriptorSet>(context, FRAMES_IN_FLIGHT);
    descriptorSet->bindBufferToDescriptorSet(0, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             sortKBufferEven);
    // descriptorSet->bindBufferToDescriptorSet(0, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
    //                                          sortKBufferOdd);
    descriptorSet->bindBufferToDescriptorSet(1, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             tileBoundaryBuffer);
    descriptorSet->bindBufferToDescriptorSet(2, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                             sortArgsBuffer);
    descriptorSet->build();

    tileBoundaryPipeline->addDescriptorSet(0, descriptorSet);
    try {
        tileBoundaryPipeline->build();
        LOGD("tileBoundaryPipeline built OK");
    } catch (std::exception& e) {
        LOGO("tileBoundaryPipeline FAILED: %s", e.what());
        throw;
    }
}

void Renderer::createRenderPipeline() {
    LOGD("Creating render pipeline");
    renderPipeline = std::make_shared<ComputePipeline>(
        context, std::make_shared<Shader>(context, "render", SPV_RENDER, SPV_RENDER_len));
    auto inputSet = std::make_shared<DescriptorSet>(context, FRAMES_IN_FLIGHT);
    inputSet->bindBufferToDescriptorSet(0, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                        vertexAttributeBuffer);
    inputSet->bindBufferToDescriptorSet(1, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                        tileBoundaryBuffer);
    inputSet->bindBufferToDescriptorSet(2, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
                                        sortVBufferEven);
    // inputSet->bindBufferToDescriptorSet(2, vk::DescriptorType::eStorageBuffer, vk::ShaderStageFlagBits::eCompute,
    //                                     sortKBufferOdd);
    inputSet->build();

    auto outputSet = std::make_shared<DescriptorSet>(context, 1);
    for (auto& image: swapchain->swapchainImages) {
        outputSet->bindImageToDescriptorSet(0, vk::DescriptorType::eStorageImage, vk::ShaderStageFlagBits::eCompute,
                                            image);
    }
    outputSet->build();
    renderPipeline->addDescriptorSet(0, inputSet);
    renderPipeline->addDescriptorSet(1, outputSet);
    renderPipeline->addPushConstant(vk::ShaderStageFlagBits::eCompute, 0, sizeof(uint32_t) * 3); // Added useHalfResolution flag
    try {
        renderPipeline->build();
        LOGD("renderPipeline built OK");
    } catch (std::exception& e) {
        LOGO("renderPipeline FAILED: %s", e.what());
        throw;
    }
}

void Renderer::draw() {
    auto now = std::chrono::high_resolution_clock::now();

    // Initialize the 30-second timer on first frame
    if (!thirtySecondIntervalStarted) {
        thirtySecondIntervalStart = now;
        thirtySecondFrameCount = 0;
        thirtySecondIntervalStarted = true;
    }

    // Increment frame counters
    fpsCounter++;
    thirtySecondFrameCount++;

    // Current 1-second FPS counter
    auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastFpsTime).count();
    if (diff > 1000) {
        realFps = fpsCounter;
        sum += fpsCounter;
        fpsCounter = 0;
        lastFpsTime = now;
    }

    // Check if 30 seconds have elapsed
    if(profilingMode == FPS) {
        auto thirtySecondDiff = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - thirtySecondIntervalStart).count();
        if (thirtySecondDiff >= 30000) {  // 30 seconds in milliseconds
            // Calculate average FPS over the 30-second interval
            thirtySecondAvgFps = static_cast<float>(thirtySecondFrameCount) / 30.0f;

            // Log the 30-second average FPS
            LOGO("30-SECOND AVERAGE FPS: %.2f (%u frames)",
                 thirtySecondAvgFps, thirtySecondFrameCount);

            // Reset for next 30-second interval
            thirtySecondIntervalStart = now;
            thirtySecondFrameCount = 0;
        }
    }

    // Frames are GPU-driven: the whole frame (preprocess -> sort -> render) is
    // recorded up front and the GPU computes the instance count and the sort
    // dispatch sizes itself (sort_args.comp). The CPU never waits in the middle
    // of a frame; it only waits here for the frame that used this slot
    // FRAMES_IN_FLIGHT frames ago, so it records the next frame while the GPU
    // is still rendering the previous one and the GPU stays busy.
    const uint32_t slot = currentFrame;
    auto ret = context->device->waitForFences(inflightFences[slot].get(), VK_TRUE, UINT64_MAX);
    if (ret != vk::Result::eSuccess) {
        throw std::runtime_error("Failed to wait for fence");
    }

    // That frame has finished: read its instance count and GPU timings.
    if (frameSubmitted[slot]) {
        const auto* readback = static_cast<const uint32_t*>(instanceReadback[slot]->allocation_info.pMappedData);
        lastNumInstances = readback[0];
        const uint32_t requested = readback[2];
        lastRequestedInstances = requested;
        if (showMetrics && configuration.enableGui) {
            retrieveTimestamps(slot);
        }
        if (profilingMode == PIPELINE) {
            writeTimestampsToFile(slot);
        }
        if (requested > sortCapacity() && sortCapacity() < MAX_INSTANCES) {
            // That frame dropped instances; make room for the next frames
            // (up to the instance budget).
            growSortBuffers(std::min(requested, MAX_INSTANCES));
        }
    }

    auto res = context->device->acquireNextImageKHR(swapchain->swapchain.get(), UINT64_MAX,
                                                    swapchain->imageAvailableSemaphores[slot].get(),
                                                    nullptr, &currentImageIndex);
    if (res == vk::Result::eErrorOutOfDateKHR) {
        LOGO("Recreating swapchain");
        recreateSwapchain();
        return;
    } else if (res != vk::Result::eSuccess && res != vk::Result::eSuboptimalKHR) {
        throw std::runtime_error("Failed to acquire swapchain image");
    }

    if(profilingMode == PSNR){
        moveCameraForProfiling();
    } else {
        handleInput();
    }

    updateUniforms();

    guiManager.pushTextMetric("instances", lastNumInstances);
    guiManager.pushTextMetric("fps", realFps);
    if (configuration.enableGui && imguiManager) {
        imguiManager->prepare(std::bind(&GUIManager::buildGui, &guiManager));
    }

    recordFrameCommandBuffers();

    // Two batches in one submit: the compute part doesn't need the swapchain
    // image, so only the render part waits for it.
    vk::PipelineStageFlags waitStage = vk::PipelineStageFlagBits::eComputeShader;
    std::array<vk::SubmitInfo, 2> submitInfos = {
        vk::SubmitInfo{}.setCommandBuffers(computeCommandBuffers[slot].get()),
        vk::SubmitInfo{}
            .setWaitSemaphores(swapchain->imageAvailableSemaphores[slot].get())
            .setWaitDstStageMask(waitStage)
            .setCommandBuffers(renderCommandBuffers[slot].get())
            .setSignalSemaphores(renderFinishedSemaphores[slot].get())
    };
    context->device->resetFences(inflightFences[slot].get());
    context->queues[VulkanContext::Queue::COMPUTE].queue.submit(submitInfos, inflightFences[slot].get());
    frameSubmitted[slot] = true;

    vk::PresentInfoKHR presentInfo{};
    presentInfo.waitSemaphoreCount = 1;
    presentInfo.pWaitSemaphores = &renderFinishedSemaphores[slot].get();
    presentInfo.swapchainCount = 1;
    presentInfo.pSwapchains = &swapchain->swapchain.get();
    presentInfo.pImageIndices = &currentImageIndex;

    try {
        ret = context->queues[VulkanContext::Queue::PRESENT].queue.presentKHR(presentInfo);
    } catch (vk::OutOfDateKHRError& e) {
        currentFrame = (currentFrame + 1) % FRAMES_IN_FLIGHT;
        recreateSwapchain();
        return;
    }

    currentFrame = (currentFrame + 1) % FRAMES_IN_FLIGHT;

    if (ret == vk::Result::eErrorOutOfDateKHR || ret == vk::Result::eSuboptimalKHR) {
        recreateSwapchain();
    } else if (ret != vk::Result::eSuccess) {
        throw std::runtime_error("Failed to present swapchain image");
    }
}

uint32_t Renderer::sortCapacity() const {
    return static_cast<uint32_t>(scene->getNumVertices() * sortBufferSizeMultiplier);
}

// Grows the key/payload/histogram buffers so `requested` instances fit. Rare
// (only when the view gets much denser), so a full GPU idle is acceptable.
void Renderer::growSortBuffers(uint32_t requested) {
    context->device->waitIdle();
    const auto numVertices = static_cast<uint32_t>(scene->getNumVertices());
    const auto old = sortBufferSizeMultiplier;
    while (requested > numVertices * sortBufferSizeMultiplier) {
        sortBufferSizeMultiplier++;
    }
    // Some headroom, so slowly growing instance counts don't realloc every frame,
    // but never beyond the instance budget.
    sortBufferSizeMultiplier += std::max(1u, sortBufferSizeMultiplier / 4);
    while (sortBufferSizeMultiplier > 1 &&
           static_cast<uint64_t>(numVertices) * (sortBufferSizeMultiplier - 1) >= MAX_INSTANCES) {
        sortBufferSizeMultiplier--;
    }
    LOGO("Reallocating sort buffers. %i -> %i", old, sortBufferSizeMultiplier);

    const uint64_t capacity = sortCapacity();
    sortKBufferEven->realloc(capacity * sizeof(uint32_t));
    sortKBufferOdd->realloc(capacity * sizeof(uint32_t));
    sortVBufferEven->realloc(capacity * sizeof(uint32_t));
    sortVBufferOdd->realloc(capacity * sizeof(uint32_t));

    const uint64_t blocks = (capacity + numRadixSortBlocksPerWorkgroup - 1) / numRadixSortBlocksPerWorkgroup;
    const uint64_t numWorkgroups = (blocks + 255) / 256;
    sortHistBuffer->realloc(std::max<uint64_t>(numWorkgroups, 1) * 256 * sizeof(uint32_t));
}

void Renderer::run() {
    const int frames_to_measure = 1000;
    float fps_results[frames_to_measure];
    int num_frames = 0;
    static int frameCounter = 0;

    while (running) {
        if (!window->tick()) {
            break;
        }

//        auto before = std::chrono::high_resolution_clock::now();
        draw();
//        float seconds_per_frame = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::high_resolution_clock::now() - before).count();


//        frameCounter++;
//        if (profilingMode == PSNR && frameCounter % 100 == 0) {
//            auto renderedImage = retrieveRenderedImage();
//            // Get the dimensions of the rendered image.
//            int renderedWidth  = static_cast<int>(swapchain->swapchainExtent.width);
//            int renderedHeight = static_cast<int>(swapchain->swapchainExtent.height);
//            auto groundTruth = loadGroundTruthImage(assetManager, "DSCF5572.JPG", renderedWidth, renderedHeight, 4);
//            float psnrValue = computePSNR(renderedImage, groundTruth, 1.0f);
//            LOGO("PSNR for current frame: %f dB", psnrValue);
//        }

        if(switchScene){
            LOGD("Swapping scenes");
            // Frames run ahead on the GPU; wait until none uses these buffers.
            context->device->waitIdle();
            uniformBuffer.reset();
            vertexAttributeBuffer.reset();
            tileOverlapBuffer.reset();
            prefixSumPingBuffer.reset();
            prefixSumPongBuffer.reset();
            sortKBufferEven.reset();
            sortKBufferOdd.reset();
            sortHistBuffer.reset();
            sortArgsBuffer.reset();
            for (auto& readback: instanceReadback) readback.reset();
            tileBoundaryBuffer.reset();
            sortVBufferEven.reset();
            sortVBufferOdd.reset();
            switchScene = false;
            break;
        }
    }
    context->device->waitIdle();
}

void Renderer::stop() {
    // wait till device is idle
    running = false;

    context->device->waitIdle();
}

void Renderer::createCommandPool() {
    LOGD("Creating command pool");
    vk::CommandPoolCreateInfo poolInfo = {};
    poolInfo.queueFamilyIndex = context->queues[VulkanContext::Queue::COMPUTE].queueFamily;
    poolInfo.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer;

    commandPool = context->device->createCommandPoolUnique(poolInfo, nullptr);
}

void Renderer::writeTimestamp(const std::string &name, vk::UniqueCommandBuffer & buffer){
    if(showMetrics){
        // BOTTOM_OF_PIPE: the timestamp is written once all previous commands
        // have finished. With COMPUTE_SHADER, Adreno attributed unfinished
        // earlier work to the next stage (e.g. sort time showed up as render).
        const uint32_t id = queryManager->registerQuery(name);
        assert(id < QUERIES_PER_FRAME);
        buffer->writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, context->queryPool.get(),
                               queryBase + id);
    }
}

// Records one frame into the command buffers of slot `currentFrame`:
//  - computeCommandBuffers: uniforms -> preprocess -> prefix sum -> sort args
//    -> preprocess sort -> radix sort -> tile boundaries (+ count readback)
//  - renderCommandBuffers: render into the swapchain image (+ ImGui)
void Renderer::recordFrameCommandBuffers() {
    const uint32_t slot = currentFrame;
    auto allocate = [this](vk::UniqueCommandBuffer& commandBuffer) {
        if (!commandBuffer) {
            commandBuffer = std::move(context->device->allocateCommandBuffersUnique(
                vk::CommandBufferAllocateInfo(commandPool.get(), vk::CommandBufferLevel::ePrimary, 1))[0]);
        }
    };
    allocate(computeCommandBuffers[slot]);
    allocate(renderCommandBuffers[slot]);

    const auto numVertices = static_cast<uint32_t>(scene->getNumVertices());
    const uint32_t numGroups = (numVertices + 255) / 256;
    const uint32_t capacity = sortCapacity();

    // Each frame slot owns its own range of timestamp queries.
    queryBase = slot * QUERIES_PER_FRAME;

    auto& cmd = computeCommandBuffers[slot];
    cmd->reset({});
    cmd->begin(vk::CommandBufferBeginInfo{vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    cmd->resetQueryPool(context->queryPool.get(), queryBase, QUERIES_PER_FRAME);

    // The previous frame may still be running on the GPU (same queue). Order
    // this frame after all its compute/transfer work before overwriting the
    // shared buffers.
    globalBarrier(cmd.get(),
                  vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eTransfer,
                  vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eTransferWrite,
                  vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eTransfer,
                  vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite |
                  vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite);

    // Camera uniforms go through the command buffer, so they are ordered on the
    // GPU timeline: the CPU can prepare the next frame's camera while this
    // frame is still being processed.
    cmd->updateBuffer(uniformBuffer->buffer, 0, sizeof(UniformBuffer), &frameUniforms);
    globalBarrier(cmd.get(),
                  vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                  vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eUniformRead);

    // ---- preprocess: project splats, count touched tiles
    preprocessPipeline->bind(cmd, 0, 0);
    writeTimestamp("preprocess_start", cmd);
    cmd->dispatch(numGroups, 1, 1);
    // preprocess (compute write) -> copy (transfer read)
    globalBarrier(cmd.get(),
                  vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderWrite,
                  vk::PipelineStageFlagBits::eTransfer | vk::PipelineStageFlagBits::eComputeShader,
                  vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eShaderRead);

    vk::BufferCopy copyRegion = {0, 0, tileOverlapBuffer->size};
    cmd->copyBuffer(tileOverlapBuffer->buffer, prefixSumPingBuffer->buffer, 1, &copyRegion);

    // copy (transfer write) -> prefix sum (compute read/write)
    globalBarrier(cmd.get(),
                  vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                  vk::PipelineStageFlagBits::eComputeShader,
                  vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);
    writeTimestamp("preprocess_end", cmd);

    // ---- prefix sum of the tile counts
    prefixSumPipeline->bind(cmd, 0, 0);
    writeTimestamp("prefix_sum_start", cmd);
    // Three-step scan in place in prefixSumPingBuffer (pong holds the block sums).
    auto prefixStep = [&](uint32_t mode, uint32_t groups) {
        const uint32_t constants[2] = {mode, numVertices};
        cmd->pushConstants(prefixSumPipeline->pipelineLayout.get(), vk::ShaderStageFlagBits::eCompute, 0,
                           sizeof(constants), constants);
        cmd->dispatch(groups, 1, 1);
        globalBarrier(cmd.get(),
                      vk::PipelineStageFlagBits::eComputeShader,
                      vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite,
                      vk::PipelineStageFlagBits::eComputeShader,
                      vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);
    };
    prefixStep(0, numGroups);   // scan each block of 256
    prefixStep(1, 1);           // exclusive offsets of the blocks
    prefixStep(2, numGroups);   // add block offsets
    writeTimestamp("prefix_sum_end", cmd);

    // ---- instance count and indirect dispatch sizes, computed on the GPU
    // from the final prefix sums in prefixSumPingBuffer.
    sortArgsPipeline->bind(cmd, 0, 0);
    const uint32_t argsConstants[3] = {numVertices, capacity, numRadixSortBlocksPerWorkgroup};
    cmd->pushConstants(sortArgsPipeline->pipelineLayout.get(), vk::ShaderStageFlagBits::eCompute, 0,
                       sizeof(argsConstants), argsConstants);
    cmd->dispatch(1, 1, 1);
    globalBarrier(cmd.get(),
                  vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderWrite,
                  vk::PipelineStageFlagBits::eDrawIndirect | vk::PipelineStageFlagBits::eComputeShader |
                  vk::PipelineStageFlagBits::eTransfer,
                  vk::AccessFlagBits::eIndirectCommandRead | vk::AccessFlagBits::eShaderRead |
                  vk::AccessFlagBits::eTransferRead);

    // ---- keys (tile | depth) and payloads (splat index) per instance
    preprocessSortPipeline->bind(cmd, 0, 0);   // option 0: prefix sums in the ping buffer
    writeTimestamp("preprocess_sort_start", cmd);
    const uint32_t tileX = (swapchain->swapchainExtent.width + 16 - 1) / 16;
    const uint32_t preprocessSortConstants[2] = {tileX, capacity};
    cmd->pushConstants(preprocessSortPipeline->pipelineLayout.get(), vk::ShaderStageFlagBits::eCompute, 0,
                       sizeof(preprocessSortConstants), preprocessSortConstants);
    cmd->dispatch(numGroups, 1, 1);
    globalBarrier(cmd.get(),
                  vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderWrite,
                  vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderRead);
    writeTimestamp("preprocess_sort_end", cmd);

    // ---- radix sort, sized by the GPU-computed args (dispatch indirect)
    writeTimestamp("sort_start", cmd);
    // Keys are 32 bit (16-bit tile id | 16-bit depth), so exactly 4 passes of
    // 8 bits. Shifts >= 32 are undefined in GLSL, so never go beyond 4. An even
    // number of passes leaves the sorted result in the *Even buffers, which is
    // what the tile boundary and render pipelines bind (descriptor set 0).
    static_assert(RADIX_SORT_PASSES % 2 == 0, "sort result must end in the even buffers");
    for (int i = 0; i < RADIX_SORT_PASSES; i++) {
        RadixSortPushConstants pushConstants{};
        pushConstants.g_shift = i * 8;
        pushConstants.g_num_blocks_per_workgroup = numRadixSortBlocksPerWorkgroup;

        sortHistPipeline->bind(cmd, 0, i % 2 == 0 ? 0 : 1);
        cmd->pushConstants(sortHistPipeline->pipelineLayout.get(), vk::ShaderStageFlagBits::eCompute, 0,
                           sizeof(RadixSortPushConstants), &pushConstants);
        cmd->dispatchIndirect(sortArgsBuffer->buffer, SORT_DISPATCH_OFFSET);
        globalBarrier(cmd.get(),
                      vk::PipelineStageFlagBits::eComputeShader,
                      vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite,
                      vk::PipelineStageFlagBits::eComputeShader,
                      vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);

        sortPipeline->bind(cmd, 0, i % 2 == 0 ? 0 : 1);
        cmd->pushConstants(sortPipeline->pipelineLayout.get(), vk::ShaderStageFlagBits::eCompute, 0,
                           sizeof(RadixSortPushConstants), &pushConstants);
        cmd->dispatchIndirect(sortArgsBuffer->buffer, SORT_DISPATCH_OFFSET);
        globalBarrier(cmd.get(),
                      vk::PipelineStageFlagBits::eComputeShader,
                      vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite,
                      vk::PipelineStageFlagBits::eComputeShader,
                      vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);
    }
    writeTimestamp("sort_end", cmd);

    // ---- tile boundaries (start/end of every tile's range in the sorted list)
    globalBarrier(cmd.get(),
                  vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderRead,
                  vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite);
    cmd->fillBuffer(tileBoundaryBuffer->buffer, 0, VK_WHOLE_SIZE, 0);
    globalBarrier(cmd.get(),
                  vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                  vk::PipelineStageFlagBits::eComputeShader,
                  vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);

    tileBoundaryPipeline->bind(cmd, 0, 0);
    writeTimestamp("tile_boundary_start", cmd);
    cmd->dispatchIndirect(sortArgsBuffer->buffer, TILE_DISPATCH_OFFSET);
    globalBarrier(cmd.get(),
                  vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderWrite,
                  vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderRead);
    writeTimestamp("tile_boundary_end", cmd);

    // ---- instance counts for the CPU (read after this frame's fence)
    vk::BufferCopy argsRegion = {0, 0, 3 * sizeof(uint32_t)};
    cmd->copyBuffer(sortArgsBuffer->buffer, instanceReadback[slot]->buffer, 1, &argsRegion);
    globalBarrier(cmd.get(),
                  vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                  vk::PipelineStageFlagBits::eHost, vk::AccessFlagBits::eHostRead);
    cmd->end();

    // ================= render part (waits for the swapchain image)
    auto& cmdBuffer = renderCommandBuffers[slot];
    cmdBuffer->reset({});
    cmdBuffer->begin(vk::CommandBufferBeginInfo{vk::CommandBufferUsageFlagBits::eOneTimeSubmit});

    renderPipeline->bind(cmdBuffer, 0, std::vector<uint32_t>{0, currentImageIndex});
    writeTimestamp("render_start", cmdBuffer);

    auto [width, height] = swapchain->swapchainExtent;
    // Adaptive resolution: while the user is rotating / zooming / panning (and
    // shortly after), shade at half resolution for a higher frame rate; the
    // full-resolution image comes back 200 ms after the motion stops.
    const bool interacting = std::chrono::steady_clock::now() - lastInteractionTime <
                             std::chrono::milliseconds(200);
    const bool halfResolution = isUsingHalfResolution() || interacting;
    uint32_t constants[3] = {width, height, halfResolution ? 1u : 0u};
    cmdBuffer->pushConstants(renderPipeline->pipelineLayout.get(),
                                       vk::ShaderStageFlagBits::eCompute, 0,
                                       sizeof(uint32_t) * 3, constants);

    // image layout transition: undefined -> general
    vk::ImageMemoryBarrier imageMemoryBarrier{};
    imageMemoryBarrier.oldLayout = vk::ImageLayout::eUndefined;
    imageMemoryBarrier.newLayout = vk::ImageLayout::eGeneral;
    imageMemoryBarrier.image = swapchain->swapchainImages[currentImageIndex]->image;
    imageMemoryBarrier.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
    imageMemoryBarrier.srcAccessMask = {};
    imageMemoryBarrier.dstAccessMask = vk::AccessFlagBits::eShaderWrite;
    imageMemoryBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    imageMemoryBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    // srcStage must be the stage the imageAvailable semaphore is waited on
    // (eComputeShader, see draw()). With eTopOfPipe the layout transition is not
    // ordered after the acquire and can race with the presentation engine.
    cmdBuffer->pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
                                         vk::PipelineStageFlagBits::eComputeShader,
                                         vk::DependencyFlagBits::eByRegion, nullptr, nullptr, imageMemoryBarrier);

    // One workgroup per 16x16 screen tile in both modes. In half resolution,
    // render.comp shades one pixel per 2x2 block inside each tile (the tile's
    // splat list is shared through workgroup memory, so a workgroup must map to
    // exactly one tile).
    cmdBuffer->dispatch((width + 15) / 16, (height + 15) / 16, 1);

    // image layout transition: general -> present
    imageMemoryBarrier.oldLayout = vk::ImageLayout::eGeneral;
    imageMemoryBarrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
    imageMemoryBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    imageMemoryBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

    if (configuration.enableGui) {
        imageMemoryBarrier.newLayout = vk::ImageLayout::eColorAttachmentOptimal;
        // The ImGui render pass uses loadOp = LOAD, so the attachment is read too.
        imageMemoryBarrier.dstAccessMask = vk::AccessFlagBits::eColorAttachmentRead |
                                           vk::AccessFlagBits::eColorAttachmentWrite;
        cmdBuffer->pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
                                             vk::PipelineStageFlagBits::eColorAttachmentOutput,
                                             vk::DependencyFlagBits::eByRegion, nullptr, nullptr, imageMemoryBarrier);
    } else {
        imageMemoryBarrier.newLayout = vk::ImageLayout::ePresentSrcKHR;
        imageMemoryBarrier.dstAccessMask = vk::AccessFlagBits::eMemoryRead;
        cmdBuffer->pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
                                             vk::PipelineStageFlagBits::eBottomOfPipe,
                                             vk::DependencyFlagBits::eByRegion, nullptr, nullptr, imageMemoryBarrier);
    }
    writeTimestamp("render_end", cmdBuffer);

    if (configuration.enableGui) {
        imguiManager->draw(cmdBuffer.get(), currentImageIndex, std::bind(&GUIManager::buildGui, &guiManager));

        imageMemoryBarrier.oldLayout = vk::ImageLayout::eColorAttachmentOptimal;
        imageMemoryBarrier.srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite;

        imageMemoryBarrier.newLayout = vk::ImageLayout::ePresentSrcKHR;
        imageMemoryBarrier.dstAccessMask = vk::AccessFlagBits::eMemoryRead;

        cmdBuffer->pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
                                             vk::PipelineStageFlagBits::eBottomOfPipe,
                                             vk::DependencyFlagBits::eByRegion, nullptr, nullptr, imageMemoryBarrier);
    }
    cmdBuffer->end();
}

void Renderer::updateUniforms() {
    UniformBuffer data{};
    auto [width, height] = swapchain->swapchainExtent;
    data.width = width;
    data.height = height;
    data.camera_position = glm::vec4(camera.position, 1.0f);

    auto rotation = glm::mat4_cast(camera.rotation);
    auto translation = glm::translate(glm::mat4(1.0f), camera.position);
    auto view = glm::inverse(translation * rotation);

    float tan_fovx = std::tan(glm::radians(camera.fov) / 2.0);
    float tan_fovy = tan_fovx * static_cast<float>(height) / static_cast<float>(width);
    data.view_mat = view;
    data.proj_mat = glm::perspective(std::atan(tan_fovy) * 2.0f,
                                     static_cast<float>(width) / static_cast<float>(height),
                                     camera.nearPlane,
                                     camera.farPlane) * view;

    data.view_mat[0][1] *= -1.0f;
    data.view_mat[1][1] *= -1.0f;
    data.view_mat[2][1] *= -1.0f;
    data.view_mat[3][1] *= -1.0f;
    data.view_mat[0][2] *= -1.0f;
    data.view_mat[1][2] *= -1.0f;
    data.view_mat[2][2] *= -1.0f;
    data.view_mat[3][2] *= -1.0f;

    data.proj_mat[0][1] *= -1.0f;
    data.proj_mat[1][1] *= -1.0f;
    data.proj_mat[2][1] *= -1.0f;
    data.proj_mat[3][1] *= -1.0f;
    data.tan_fovx = tan_fovx;
    data.tan_fovy = tan_fovy;
    // Scene-relative near cull: large (room-scale) scenes keep the original
    // 0.2, small objects get a proportionally smaller value so zooming in
    // doesn't cull the parts closest to the camera.
    data.near_plane = std::min(0.2f, 0.05f * scene->getRadius());
    frameUniforms = data;   // uploaded by the frame's command buffer
}

float Renderer::computePSNR(const std::vector<float>& rendered, const std::vector<float>& groundTruth, float maxValue) {
    if (rendered.size() != groundTruth.size()) {
        throw std::runtime_error("Rendered and ground truth images must have the same number of pixels");
    }

    double mse = 0.0;
    for (size_t i = 0; i < rendered.size(); ++i) {
        double diff = rendered[i] - groundTruth[i];
        mse += diff * diff;
    }
    mse /= rendered.size();

    if (mse == 0.0)
        return std::numeric_limits<float>::infinity(); // perfect match

    float psnr = 20.0f * std::log10(maxValue) - 10.0f * std::log10(mse);
    return psnr;
}

std::vector<unsigned char> Renderer::loadAssetBytes(AAssetManager* assetManager, const char* filename) {
    AAsset* asset = AAssetManager_open(assetManager, filename, AASSET_MODE_BUFFER);
    if (!asset) {
        throw std::runtime_error(std::string("Failed to open asset: ") + filename);
    }
    size_t size = AAsset_getLength(asset);
    std::vector<unsigned char> buffer(size);
    AAsset_read(asset, buffer.data(), size);
    AAsset_close(asset);
    return buffer;
}

// Resize ground-truth image to match the rendered image dimensions.
std::vector<float> Renderer::resizeGroundTruth(const std::vector<float>& groundTruthFloat, int gtWidth, int gtHeight,
                                               int targetWidth, int targetHeight, int channels)
{
    // Allocate output vector with the new size.
    std::vector<float> resizedImage(targetWidth * targetHeight * channels);

    // stbir_resize_float expects the input and output strides in bytes.
    int input_stride = gtWidth * channels * sizeof(float);
    int output_stride = targetWidth * channels * sizeof(float);

    int result = stbir_resize_float(groundTruthFloat.data(), gtWidth, gtHeight, input_stride,
                                    resizedImage.data(), targetWidth, targetHeight, output_stride,
                                    channels);
    if (result == 0) {
        throw std::runtime_error("Failed to resize ground truth image");
    }
    return resizedImage;
}

std::vector<float> Renderer::loadGroundTruthImage(AAssetManager* assetManager, const char* filename, int targetWidth, int targetHeight, int req_channels) {
    // Load asset bytes into memory.
    auto fileData = loadAssetBytes(assetManager, filename);
    int width, height, channels;
    unsigned char* imgData = stbi_load_from_memory(fileData.data(),static_cast<int>(fileData.size()),
                                                   &width, &height, &channels,req_channels);
    if (!imgData) {
        throw std::runtime_error(std::string("Failed to load image from asset: ") + filename);
    }
    // Convert to float [0,1]
    size_t pixelCount = static_cast<size_t>(width) * height * req_channels;
    std::vector<float> imageFloat(pixelCount);
    for (size_t i = 0; i < pixelCount; i++) {
        imageFloat[i] = imgData[i] / 255.0f;
    }
    stbi_image_free(imgData);

    // If the loaded image size doesn't match the target size, resize it.
    if (width != targetWidth || height != targetHeight) {
        std::vector<float> resizedImage = resizeGroundTruth(imageFloat, width, height,
                                                            targetWidth, targetHeight, req_channels);
        return resizedImage;
    }
    return imageFloat;
}

std::vector<float> Renderer::retrieveRenderedImage() {
    uint32_t width = swapchain->swapchainExtent.width;
    uint32_t height = swapchain->swapchainExtent.height;
    // Assuming the swapchain image is stored as 8-bit per channel RGBA.
    vk::DeviceSize imageSize = static_cast<vk::DeviceSize>(width) * height * 4 * sizeof(unsigned char);

    // Create a staging buffer that is host-visible.
    std::shared_ptr<Buffer> stagingBuffer = Buffer::staging(context, static_cast<uint32_t>(imageSize));

    // Begin a one-time command buffer.
    vk::UniqueCommandBuffer cmdBuffer = context->beginOneTimeCommandBuffer();

    // Transition the swapchain image from PRESENT to TRANSFER_SRC.
    vk::ImageMemoryBarrier barrier{};
    barrier.oldLayout = vk::ImageLayout::ePresentSrcKHR;
    barrier.newLayout = vk::ImageLayout::eTransferSrcOptimal;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = swapchain->swapchainImages[currentImageIndex]->image;
    barrier.subresourceRange.aspectMask = vk::ImageAspectFlagBits::eColor;
    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = 1;
    barrier.srcAccessMask = vk::AccessFlagBits::eMemoryRead;
    barrier.dstAccessMask = vk::AccessFlagBits::eTransferRead;
    cmdBuffer->pipelineBarrier(
            vk::PipelineStageFlagBits::eBottomOfPipe,
            vk::PipelineStageFlagBits::eTransfer,
            vk::DependencyFlagBits::eByRegion,
            nullptr, nullptr, barrier
    );

    // Define the region to copy.
    vk::BufferImageCopy region{};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;   // Tightly packed.
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = vk::ImageAspectFlagBits::eColor;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageOffset = vk::Offset3D{0, 0, 0};
    region.imageExtent = vk::Extent3D{width, height, 1};

    // Copy the image into the staging buffer.
    cmdBuffer->copyImageToBuffer(
            swapchain->swapchainImages[currentImageIndex]->image,
            vk::ImageLayout::eTransferSrcOptimal,
            stagingBuffer->buffer,
            region
    );

    // Transition the swapchain image back to PRESENT layout.
    barrier.oldLayout = vk::ImageLayout::eTransferSrcOptimal;
    barrier.newLayout = vk::ImageLayout::ePresentSrcKHR;
    barrier.srcAccessMask = vk::AccessFlagBits::eTransferRead;
    barrier.dstAccessMask = vk::AccessFlagBits::eMemoryRead;
    cmdBuffer->pipelineBarrier(
            vk::PipelineStageFlagBits::eTransfer,
            vk::PipelineStageFlagBits::eBottomOfPipe,
            vk::DependencyFlagBits::eByRegion,
            nullptr, nullptr, barrier
    );

    cmdBuffer->end();

    // Submit the command buffer and wait for it to finish.
    vk::SubmitInfo submitInfo{};
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &*cmdBuffer;
    context->queues[VulkanContext::Queue::PRESENT].queue.submit(submitInfo, nullptr);
    context->queues[VulkanContext::Queue::PRESENT].queue.waitIdle();

    // Retrieve the pixel data from the staging buffer as unsigned char.
    std::vector<unsigned char> rawPixels(width * height * 4);
    std::memcpy(rawPixels.data(), stagingBuffer->allocation_info.pMappedData, static_cast<size_t>(imageSize));

    // Convert the raw pixel values (0-255) to floats in the range [0, 1].
    std::vector<float> pixels;
    pixels.reserve(width * height * 4);
    for (unsigned char val : rawPixels) {
        pixels.push_back(static_cast<float>(val) / 255.0f);
    }
    return pixels;
}

Renderer::~Renderer() {
}
