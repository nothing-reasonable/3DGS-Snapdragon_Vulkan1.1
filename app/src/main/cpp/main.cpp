#include <filesystem>
#include <iostream>
#include <fstream>
#include <libenvpp/env.hpp>
#include <unistd.h>

#include "3dgs.h"
#include "Renderer.h"   // added to access Renderer class to pass touch events
#include "GSScene.h"
#include "args.hxx"
#include "spdlog/spdlog.h"

#include <android/log.h>
#include <android/asset_manager_jni.h>
#include <android/native_window_jni.h>
#include <game-activity/native_app_glue/android_native_app_glue.h>

#include "base_utils.h"
#include "vulkan/windowing/AndroidWindow.h"

#if BUILD_TYPE == 1
#define IS_DEBUG_BUILD
#elif BUILD_TYPE == 2
#define IS_PROFILING_BUILD
#elif BUILD_TYPE == 3
#define IS_RELEASE_BUILD
#endif


static std::unique_ptr<VulkanSplatting> vulkanSplatting = nullptr;
/*
 * Key events filter to GameActivity's android_native_app_glue. This sample does
 * not use/process any input events, return false for all input events so system
 * can still process them.
 */
extern "C" bool VulkanKeyEventFilter(const GameActivityKeyEvent *event) {
    return false;
}

// marciric : Filter for touch events by user
extern "C" bool VulkanMotionEventFilter(const GameActivityMotionEvent *event) {
    int action = event->action & AMOTION_EVENT_ACTION_MASK;
    float x = GameActivityPointerAxes_getX(&event->pointers[0]);
    float y = GameActivityPointerAxes_getY(&event->pointers[0]);

    if(!vulkanSplatting){
        return false;
    }
    Renderer * renderer = vulkanSplatting->getRenderer();
    if (!renderer)
        return false;

    // Define a touch area for the resolution toggle button
    float screenHeight = renderer->getWindowHeight();
    float screenWidth = renderer->getWindowWidth();

    // Same layout as the buttons drawn by GUIManager::buildGui.
    GUIManager::ButtonRect resolutionButton{}, sceneButton{};
    GUIManager::bottomButtonRects(screenWidth, screenHeight, resolutionButton, sceneButton);
    const bool isInResolutionButtonArea = resolutionButton.contains(x, y);
    const bool isInGUIButtonArea = sceneButton.contains(x, y);

    // On-screen buttons react immediately on touch-down and don't start a
    // camera gesture (the following MOVE/UP events are ignored by the renderer
    // because no DOWN was queued).
    if (action == AMOTION_EVENT_ACTION_DOWN && renderer->isGuiEnabled()) {
        if (isInResolutionButtonArea) {
            bool currentRes = renderer->isUsingHalfResolution();
            renderer->setHalfResolution(!currentRes);
            LOGD("Resolution changed to: %s", !currentRes ? "HALF" : "FULL");
            return true;
        }
        if (isInGUIButtonArea) {
            bool currentGui = renderer->isUsingGui();
            renderer->setGui(!currentGui);
            return true;
        }
    }

    // This runs on the Android UI thread. Don't touch camera state here; queue
    // the event for the render thread (see Renderer::handleInput).
    switch (action) {
        case AMOTION_EVENT_ACTION_DOWN:
        case AMOTION_EVENT_ACTION_MOVE:
        case AMOTION_EVENT_ACTION_UP:
        case AMOTION_EVENT_ACTION_CANCEL:
        case AMOTION_EVENT_ACTION_POINTER_DOWN:
        case AMOTION_EVENT_ACTION_POINTER_UP: {
            Renderer::TouchEvent touch;
            touch.action = action;
            touch.pointerCount = event->pointerCount;
            touch.x0 = x;
            touch.y0 = y;
            if (event->pointerCount >= 2) {
                touch.x1 = GameActivityPointerAxes_getX(&event->pointers[1]);
                touch.y1 = GameActivityPointerAxes_getY(&event->pointers[1]);
            }
            touch.time = std::chrono::steady_clock::now();
            renderer->pushTouchEvent(touch);
            break;
        }
        default:
            break;
    }
    return true; // Event was handled
}

void file_to_string(const char * file_name, AAssetManager *assetManager, std::string & output){
    AAsset *asset = AAssetManager_open(assetManager, file_name, AASSET_MODE_BUFFER);
    // check that the scene file exists
    if (asset == nullptr) {
        LOGO("File does not exist: %s", file_name);
        return;
    }

    // read file into a string and pass it to be parsed via VulkanSplatting.configuration
    size_t size = AAsset_getLength(asset);
    const void *buffer = AAsset_getBuffer(asset);
    std::string ret(static_cast<const char*>(buffer), size);
    output = ret;

    AAsset_close(asset);
}

void processForProfiler(
        AAssetManager * assetManager,
        const char * posePath,
        ProfilingMode profilingMode,
        std::vector<glm::mat3x3> & rotations,
        std::vector<glm::vec3> & translations)
{
    if(profilingMode == PSNR) {
        cnpy::NpyArray arr = cnpy::npy_load(assetManager, posePath);
        std::vector<double> vec = arr.as_vec<double>();

//        int elems_to_read = vec.size();
        int elems_to_read = 1;

        for (int view_i = 0; view_i < elems_to_read * arr.shape[1]; view_i += arr.shape[1]) {
            glm::mat3x3 cur_rot;
            for (int j = 0; j < 3; j++) {
                for (int k = 0; k < 3; k++) {
                    int index = view_i + j * 5;
                    cur_rot[j][k] = float(vec[index + k]);
                }
            }
            rotations.push_back(cur_rot);

            glm::vec3 cur_trans = glm::vec3{
                    static_cast<float>(vec[view_i + 3]),
                    static_cast<float>(vec[view_i + 8]),
                    static_cast<float>(vec[view_i + 13]),
            };
            translations.push_back(cur_trans);
        }
    }
}

// Reads all .ply file names from the assets/ directory root
std::vector<std::string> getPlyFilesFromAssets(AAssetManager* mgr) {
    std::vector<std::string> plyFiles;

    if (!mgr) {
        std::cerr << "AAssetManager is null!" << std::endl;
        return plyFiles;
    }

    // Open asset directory ("" means root of assets/)
    AAssetDir* assetDir = AAssetManager_openDir(mgr, "");
    if (!assetDir) {
        std::cerr << "Failed to open asset directory" << std::endl;
        return plyFiles;
    }

    const char* filename = nullptr;
    while ((filename = AAssetDir_getNextFileName(assetDir)) != nullptr) {
        std::string name(filename);
        // Check extension
        if (name.size() >= 4 && name.substr(name.size() - 4) == ".ply") {
            plyFiles.push_back(name);
        }
    }

    AAssetDir_close(assetDir);
    return plyFiles;
}

// Set from handleAppCmd (same thread as the render loop).
static bool g_windowLost = false;

// Processes all pending Android events without blocking.
static void pollAndroidEvents(android_app* state, int timeoutMs) {
    int events;
    android_poll_source* source;
    while (ALooper_pollOnce(timeoutMs, nullptr, &events, (void**)&source) >= 0) {
        if (source) {
            source->process(state, source);
        }
        if (timeoutMs != 0 && (state->window != nullptr || state->destroyRequested)) {
            break;
        }
    }
}

int main_cpp(const char *pose_path, android_app *state) {

    ProfilingMode profilingMode = NONE;
    bool useValidationLayers = false;
    bool noGuiFlag = true;

#if defined(IS_DEBUG_BUILD)
    profilingMode = NONE;
    // ImGui now renders through a VkRenderPass (no VK_KHR_dynamic_rendering),
    // so the debug GUI works on Vulkan 1.1 devices again.
    noGuiFlag = false;

    // for testing and debugging
    useValidationLayers = true;
//    useValidationLayers = false;
#elif defined(IS_PROFILING_BUILD)
    // set this manually to what you want to measure
    //    profilingMode = NONE;
    profilingMode = PIPELINE;
    noGuiFlag = true;

    // for testing and debugging
    useValidationLayers = false;
//    useValidationLayers = true;
#endif

    std::string dataOutputPath = "/data/data/com.android.hellovk/files/data.txt";
    // delete old data file, so content is fresh and doesn't bloat the phone
    if (std::filesystem::exists(dataOutputPath)) {
        if (std::filesystem::remove(dataOutputPath)) {
            LOGD("Deleted: %s", dataOutputPath.c_str());
        } else {
            LOGD("Failed to delete: %s", dataOutputPath.c_str());
        }
    }

    auto pre = env::prefix("VKGS");
    auto validationLayers = pre.register_variable<bool>("VALIDATION_LAYERS");
    auto physicalDeviceId = pre.register_variable<uint8_t>("PHYSICAL_DEVICE");
    auto immediateSwapchain = pre.register_variable<bool>("IMMEDIATE_SWAPCHAIN");
    auto envVars = pre.parse_and_validate();

    AAssetManager *assetManager = state->activity->assetManager;

    int scene_path_index = 0;
//    std::vector<std::string> scene_paths = {"point_cloud.ply", "export.ply", "afshin_27k.ply"};
//    std::vector<std::string> scene_paths = {"bonsai.ply"};
    std::vector<std::string> scene_paths = getPlyFilesFromAssets(assetManager);
    int num_scenes = scene_paths.size();
    if (num_scenes == 0) {
        LOGO("No .ply scene found in assets/");
        return 0;
    }

    // Lets the render loop acknowledge lifecycle commands every frame and stop
    // when the window goes away.
    AndroidWindow::eventPump = [state]() {
        pollAndroidEvents(state, 0);
        return !g_windowLost && !state->destroyRequested && state->window != nullptr;
    };

    while(true){
        android_app_set_motion_event_filter(state, NULL);
        vulkanSplatting.reset();

        if (state->destroyRequested) {
            return 0;
        }
        // App in the background (no window): release everything and wait until
        // Android gives us a window again, then reload the same scene.
        while (state->window == nullptr || g_windowLost) {
            pollAndroidEvents(state, -1);
            if (state->destroyRequested) {
                return 0;
            }
        }

        LOGD("Loading .ply file %s", scene_paths[scene_path_index].c_str());
        std::string assetContent;
        const char * scene_path = scene_paths[scene_path_index].c_str();
        file_to_string(scene_path, assetManager, assetContent);

        std::vector<glm::mat3x3> rotations;
        std::vector<glm::vec3> translations;
        if(profilingMode == PSNR) {
            processForProfiler(assetManager, pose_path, profilingMode, rotations, translations);
        }

        LOGD("Configuring Renderer...");
        VulkanSplatting::RendererConfiguration config{
                useValidationLayers,
                envVars.get(physicalDeviceId).has_value()
                ? std::make_optional(envVars.get(physicalDeviceId).value())
                : std::nullopt,
                envVars.get_or(immediateSwapchain, false),
                assetContent,
                .profilingMode = profilingMode,
                .rotations = rotations,
                .translations = translations,
                .assetManager = assetManager,
                .dataOutputPath = dataOutputPath,
        };

        int validationLayersFlag = 0;
        int physicalDeviceIdFlag = 0;
        int immediateSwapchainFlag = 0;

        if (validationLayersFlag) {
            config.enableVulkanValidationLayers = validationLayersFlag;
        }

        if (physicalDeviceIdFlag) {
            config.physicalDeviceId = std::make_optional<uint8_t>(static_cast<uint8_t>(0));
        }

        if (immediateSwapchainFlag) {
            config.immediateSwapchain = immediateSwapchainFlag;
        }

        if (noGuiFlag) {
            config.enableGui = false;
        } else {
            config.enableGui = true;
        }

        int width = 0;
        int height = 0;
        config.window = VulkanSplatting::createAndroidWindow(state->window, width, height);

        // auto renderer = VulkanSplatting(config);
        vulkanSplatting = std::make_unique<VulkanSplatting>(config);
        vulkanSplatting->initialize(scene_path_index);

        // read touch inputs
        state->motionEventFilter = VulkanMotionEventFilter;
        android_app_set_motion_event_filter(state, VulkanMotionEventFilter);

        vulkanSplatting->run();

        // run() returns for a scene switch or because the window went away;
        // only a scene switch moves on to the next scene.
        if (!g_windowLost && state->window != nullptr && !state->destroyRequested) {
            scene_path_index = (scene_path_index + 1) % num_scenes;
        }
    }

    return 0;
}

void handleAppCmd(android_app* app, int32_t cmd) {
    switch (cmd) {
        case APP_CMD_INIT_WINDOW:
            LOGD("APP_CMD_INIT_WINDOW: Window is ready.");
            g_windowLost = false;
            break;
        case APP_CMD_TERM_WINDOW:
            // The surface is going away (app backgrounded, screen off): the
            // render loop stops and resources are released.
            LOGO("Window lost, pausing rendering");
            g_windowLost = true;
            break;
        case APP_CMD_GAINED_FOCUS:
            //LOGD("APP_CMD_GAINED_FOCUS: App gained focus.");
            break;
        case APP_CMD_LOST_FOCUS:
            //LOGD("APP_CMD_LOST_FOCUS: App lost focus.");
            break;
        default:
            //LOGD("Unhandled app command: %d", cmd);
            break;
    }
}

void android_main(struct android_app *state) {
    LOGD("in android main");
    // Assign command handler
    state->onAppCmd = handleAppCmd;


    // wait for window
    while (!state->window) {

        int events;
        android_poll_source* source;

        // Poll and process events
        // ALooper_pollAll is unavailable in recent NDKs (r27+); pollOnce in a
        // loop is the documented replacement.
        if (ALooper_pollOnce(-1, nullptr, &events, (void**)&source) >= 0) {
            if (source) {
                source->process(state, source);
            }
        }
    }

    const char * poses_path = "poses_bounds.npy";

    main_cpp(poses_path, state);
}
