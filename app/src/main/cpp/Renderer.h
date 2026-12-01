#ifndef RENDERER_H
#define RENDERER_H

#define GLM_SWIZZLE

#include <atomic>
#include <chrono>
#include <mutex>
#include <vector>
#include <cmath>
#include <stdexcept>
#include <limits>
#include <cstring>
#include <iostream>
#include "3dgs.h"

#include "vulkan/Window.h"
#include "GSScene.h"
#include "vulkan/pipelines/ComputePipeline.h"
#include "vulkan/Swapchain.h"
#include <glm/gtc/quaternion.hpp>
#include <android/asset_manager_jni.h>

#include "GUIManager.h"
#include "vulkan/ImguiManager.h"
#include "vulkan/QueryManager.h"

#include <android/trace.h>

class Renderer {
public:
    struct alignas(16) UniformBuffer {
        glm::vec4 camera_position;
        glm::mat4 proj_mat;
        glm::mat4 view_mat;
        uint32_t width;
        uint32_t height;
        float tan_fovx;
        float tan_fovy;
        // Splats closer than this (view-space depth) are culled. Used to be a
        // hard-coded 0.2 in the shaders, which ate small scenes when zoomed in.
        float near_plane;
    };

    struct VertexAttributeBuffer {
        glm::vec4 conic_opacity;
        glm::vec4 color_radii;
        glm::uvec4 aabb;
        glm::vec2 uv;
        float depth;
        uint32_t __padding[1];
    };

    struct Camera {
        glm::vec3 position;
        glm::quat rotation;
        float fov;
        float nearPlane;
        float farPlane;

        void translate(glm::vec3 translation) {
            position += rotation * translation;
        }
    };

    std::vector<Camera> initialCameraPoses = {
            {
                    .position = glm::vec3(-2.297218, -0.014667, 1.49225),
                    .rotation = glm::quat(-0.184301, 0.557174, 0.293348, -0.754667),
                    .fov = 60.0f,
                    .nearPlane = 0.1f,
                    .farPlane = 1000.0f
            },
            {
                    .position = glm::vec3(0.019871, -2.197124, 4.127104),
                    .rotation = glm::quat(-0.034677, -0.024273, -0.171879, 0.984200),
                    .fov = 60.0f,
                    .nearPlane = 0.1f,
                    .farPlane = 1000.0f
            },
            {
                    .position = glm::vec3(-0.333627, 0.576428, -4.479182),
                    .rotation = glm::quat(-0.008759, 0.999741, -0.018794, -0.008470),
                    .fov = 60.0f,
                    .nearPlane = 0.1f,
                    .farPlane = 1000.0f
            },
    };

    // Element and workgroup counts come from the GPU-computed sort args buffer.
    struct RadixSortPushConstants {
        uint32_t g_shift;
        uint32_t g_num_blocks_per_workgroup;
    };

    explicit Renderer(VulkanSplatting::RendererConfiguration& configuration, int scene_path_index);

    void createGui();

    void initialize();

    void handleInput();

    void moveCameraForProfiling();

    void retrieveTimestamps(uint32_t slot);

    void writeTimestampsToFile(uint32_t slot);

    void recreateSwapchain();

    void draw();

    void run();

    void stop();
    
    // Helper functions to get window dimensions
    uint32_t getWindowWidth() const { return swapchain ? swapchain->swapchainExtent.width : 0; }
    uint32_t getWindowHeight() const { return swapchain ? swapchain->swapchainExtent.height : 0; }
    
    // Resolution control for external access
    void setHalfResolution(bool useHalf) {guiManager.useHalfResolution = useHalf; }
    bool isUsingHalfResolution() const { return guiManager.useHalfResolution; }

    void setGui(bool useGui) {
//        guiManager.showMetrics = useGui;
//        showMetrics = useGui;

        // temporary
        switchScene = true;

    }
    bool isUsingGui() const {return guiManager.showMetrics;}
    // False in release builds, where the overlay and its buttons are not drawn.
    bool isGuiEnabled() const { return configuration.enableGui; }

    ~Renderer();

    Camera camera;

    ProfilingMode profilingMode = NONE;
    std::vector<glm::mat3x3> rotations;
    std::vector<glm::vec3> translations;
    int cameraPosIndex = 0;
    AAssetManager * assetManager;
    bool showMetrics = true;
    bool switchScene = false;

    // for storing data in output
    std::string dataOutputPath;
    std::stringstream dataToWrite;
    int linesWritten = 0;

    // ---- Touch input ----
    // Motion events arrive on the Android UI thread (VulkanMotionEventFilter)
    // while rendering runs on the native thread at ~10-30 fps. Events are queued
    // under a mutex and replayed in order by handleInput() on the render thread,
    // so taps that start and end within a single frame are never lost (they used
    // to be, which made double-tap zoom unreliable).
    struct TouchEvent {
        int action = 0;              // AMOTION_EVENT_ACTION_* (masked)
        uint32_t pointerCount = 0;
        float x0 = 0, y0 = 0;        // pointer 0
        float x1 = 0, y1 = 0;        // pointer 1 (valid if pointerCount >= 2)
        std::chrono::steady_clock::time_point time;
    };
    void pushTouchEvent(const TouchEvent& event);

private:
    // Zoom toward the scene point under screen pixel (screenX, screenY): moves
    // the camera along the ray through that pixel by (1 - factor) times its
    // distance to the focus point (factor < 1 zooms in, > 1 zooms out). The
    // point under the finger stays under the finger, and the step shrinks as
    // the camera gets closer, so zooming can't fly through the scene.
    void zoomBy(float factor, float screenX, float screenY);
    void zoomBy(float factor);   // toward / away from the screen center
    float distanceToFocus() const;
    void pan(float dx, float dy);   // two-finger drag, in pixels (moves the camera only)
    void orbit(float yaw, float pitch);   // radians, free trackball rotation
    float movementStep() const;
    void handleTap(float x, float y, std::chrono::steady_clock::time_point downTime);

    std::mutex touchMutex;
    std::vector<TouchEvent> touchQueue;

    struct GestureState {
        bool down = false;           // a gesture is in progress
        bool moved = false;          // moved beyond the tap threshold
        bool multiTouch = false;     // a second finger was used (pinch)
        float startX = 0, startY = 0;
        float lastX = 0, lastY = 0;
        float pinchDistance = 0;
        float lastMidX = 0, lastMidY = 0;   // two-finger midpoint (pan)
        bool hasMid = false;
        std::chrono::steady_clock::time_point downTime;
        bool hasLastTap = false;
        std::chrono::steady_clock::time_point lastTapDownTime;
    } gesture;
    float initialSceneDistance = -1.0f;   // camera distance to scene center at load
    glm::vec3 focusPoint{0.0f};           // orbit pivot: the object (scene) center

    // Rotation not yet applied (eased in over a few frames) and fling velocity.
    float pendingYaw = 0.0f, pendingPitch = 0.0f;   // radians
    float flingYaw = 0.0f, flingPitch = 0.0f;       // radians per second
    struct DragSample {
        std::chrono::steady_clock::time_point time;
        float dx, dy;
    };
    std::vector<DragSample> dragSamples;            // last ~120 ms of drag
    std::chrono::steady_clock::time_point lastInteractionTime{};   // adaptive resolution
    std::chrono::steady_clock::time_point lastInputUpdate;
    bool hasLastInputUpdate = false;

    VulkanSplatting::RendererConfiguration configuration;
    std::shared_ptr<Window> window;
    std::shared_ptr<VulkanContext> context;
    std::shared_ptr<ImguiManager> imguiManager;
    std::shared_ptr<GSScene> scene;
    std::shared_ptr<QueryManager> queryManager = std::make_shared<QueryManager>();
    GUIManager guiManager {};

    std::shared_ptr<ComputePipeline> preprocessPipeline;
    std::shared_ptr<ComputePipeline> renderPipeline;
    std::shared_ptr<ComputePipeline> prefixSumPipeline;
    std::shared_ptr<ComputePipeline> preprocessSortPipeline;
    std::shared_ptr<ComputePipeline> sortHistPipeline;
    std::shared_ptr<ComputePipeline> sortPipeline;
    std::shared_ptr<ComputePipeline> tileBoundaryPipeline;

    std::shared_ptr<Buffer> uniformBuffer;
    std::shared_ptr<Buffer> vertexAttributeBuffer;
    std::shared_ptr<Buffer> tileOverlapBuffer;
    std::shared_ptr<Buffer> prefixSumPingBuffer;
    std::shared_ptr<Buffer> prefixSumPongBuffer;
    std::shared_ptr<Buffer> sortKBufferEven;
    std::shared_ptr<Buffer> sortKBufferOdd;
    std::shared_ptr<Buffer> sortHistBuffer;
    // GPU-computed instance count + indirect dispatch sizes (sort_args.comp),
    // and per frame slot a host copy of it for the CPU.
    std::shared_ptr<Buffer> sortArgsBuffer;
    std::array<std::shared_ptr<Buffer>, FRAMES_IN_FLIGHT> instanceReadback;
    std::shared_ptr<ComputePipeline> sortArgsPipeline;
    static constexpr vk::DeviceSize SORT_DISPATCH_OFFSET = 16;
    static constexpr vk::DeviceSize TILE_DISPATCH_OFFSET = 32;
    uint32_t lastNumInstances = 0;
    uint32_t lastRequestedInstances = 0;
    // Per-frame splat/tile pair budget. Above ~1M a frame takes ~0.5 s on an
    // Adreno 610, and much more triggers a GPU reset (device lost).
    static constexpr uint32_t MAX_INSTANCES = 800000;
    static constexpr uint32_t ZOOM_IN_LIMIT_INSTANCES = 500000;
    std::array<bool, FRAMES_IN_FLIGHT> frameSubmitted{};
    UniformBuffer frameUniforms{};
    static constexpr uint32_t QUERIES_PER_FRAME = 16;
    uint32_t queryBase = 0;
    std::shared_ptr<Buffer> tileBoundaryBuffer;
    std::shared_ptr<Buffer> sortVBufferEven;
    std::shared_ptr<Buffer> sortVBufferOdd;

    std::shared_ptr<DescriptorSet> inputSet;

    int prevNumInstances = 0;

    std::atomic<bool> running = true;

    std::vector<vk::UniqueFence> inflightFences;

    std::shared_ptr<Swapchain> swapchain;

    vk::UniqueCommandPool commandPool;

    std::array<vk::UniqueCommandBuffer, FRAMES_IN_FLIGHT> computeCommandBuffers;
    std::array<vk::UniqueCommandBuffer, FRAMES_IN_FLIGHT> renderCommandBuffers;

    uint32_t currentImageIndex;   // Swapchain's choice of frame to present?
    uint32_t currentFrame = 0;    // we control this one

    std::vector<vk::UniqueSemaphore> renderFinishedSemaphores;

    // Number of 8-bit radix passes for the 32-bit (tile | depth) keys.
    static constexpr int RADIX_SORT_PASSES = 4;

    // Blocks of 256 elements each sort workgroup processes. Unrelated to the
    // subgroup size (sort.comp no longer uses subgroup operations).
#ifdef __ANDROID__
    uint32_t numRadixSortBlocksPerWorkgroup = 64;
#elif defined(__APPLE__)
    uint32_t numRadixSortBlocksPerWorkgroup = 256;
#else
    uint32_t numRadixSortBlocksPerWorkgroup = 32;
#endif

    int realFps = 0;
    int fpsCounter = 0;
    int sum = 0;
    std::chrono::high_resolution_clock::time_point lastFpsTime = std::chrono::high_resolution_clock::now();

    unsigned int sortBufferSizeMultiplier = 1;
    
    // Removed half resolution toggle - now using guiManager.useHalfResolution

    // Add these variables for 30-second FPS tracking
    std::chrono::time_point<std::chrono::high_resolution_clock> thirtySecondIntervalStart;
    uint32_t thirtySecondFrameCount = 0;
    float thirtySecondAvgFps = 0.0f;
    bool thirtySecondIntervalStarted = false;

    void initializeVulkan();

    void loadSceneToGPU();

    void createPreprocessPipeline();

    void createPrefixSumPipeline();

    void createRadixSortPipeline();

    void createPreprocessSortPipeline();

    void createTileBoundaryPipeline();

    void createRenderPipeline();

    void writeTimestamp(const std::string &name, vk::UniqueCommandBuffer & buffer);

    void recordFrameCommandBuffers();
    void createSortArgsPipeline();
    uint32_t sortCapacity() const;
    void growSortBuffers(uint32_t requested);


    void createCommandPool();

    void updateUniforms();

    static float computePSNR(const std::vector<float>& rendered, const std::vector<float>& groundTruth, float maxValue = 1.0f);

    std::vector<unsigned char> loadAssetBytes(AAssetManager* assetManager, const char* filename);

    std::vector<float> loadGroundTruthImage(AAssetManager* assetManager, const char* filename, int targetWidth, int targetHeight, int req_channels);

    std::vector<float> resizeGroundTruth(const std::vector<float>& groundTruthFloat, int gtWidth, int gtHeight,
                                         int targetWidth, int targetHeight, int channels);

    std::vector<float> retrieveRenderedImage();
};


#endif //RENDERER_H
