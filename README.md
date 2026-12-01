# 3DGS-Snapdragon
3DGS-Snapdragon is a 3D Gaussian Splatting renderer. It's a modification of [3DGS.cpp](https://github.com/shg8/3DGS.cpp) changed to run inside an Android app to be compatible with the Snapdragon 8 Gen 2 chip.

## Vulkan 1.1 port
This fork runs on Vulkan **1.1** devices (e.g. Adreno 6xx such as Adreno 610), not only Vulkan 1.3. Required device support:

- Vulkan 1.1 instance/device, `VK_KHR_swapchain`
- `shaderStorageImageWriteWithoutFormat`, and a swapchain format/surface that allows `STORAGE` usage
- `maxComputeWorkGroupInvocations >= 256`, `maxComputeSharedMemorySize >= 16 KB`

What changed compared to upstream:

- Shaders are compiled with `--target-env vulkan1.1`; they need only core SPIR-V capabilities (no `Int64`, `Int16`, `Float16`, 64-bit atomics or subgroup operations).
- Sort keys are 32 bit: `(tileIndex & 0xFFFF) << 16 | (depthBits >> 16)`, sorted with 4 radix passes. The cross-bin prefix sum in `sort.comp` uses a shared-memory scan, so it does not depend on the subgroup size.
- No `VkPhysicalDeviceVulkan11/12Features` structs and no `VK_KHR_dynamic_rendering`. ImGui renders through a classic `VkRenderPass`.
- Fixed synchronization between the preprocess, copy, prefix-sum, sort and render passes and the swapchain image transition. Missing compute↔transfer barriers caused incomplete or flickering tiles.

## Pre-requisites

- Android Studio 4.2+ with [NDK](https://developer.android.com/ndk/) bundle.
- CMake
- A physical Android device (we have only tested this on the OnePlus12R mobile phone, which has a Snapdragon 8 Gen 2 SoC).

## Getting Started

1. `git clone` this project
1. Launch Android Studio.
1. Open the cloned directory.
1. Open *File/Project Structure...*
1. Click *File/Sync Project with Gradle Files*.
1. Then, add the .ply file you want to render in the `assets/` directory (`/app/src/main/assets/`). You can have multiple scenes and can switch between them in app when running in `debug` mode. Scenes are framed automatically when loaded.
   Full captures (millions of splats) are too heavy for low-end GPUs. Shrink them first, keeping the most opaque and largest splats:
   `python tools/downsample_ply.py scene.ply app/src/main/assets/scene_150k.ply 150000`
   For example, Open3D's [`mipnerf360_garden_crop_table.ply`](https://github.com/isl-org/open3d_downloads/releases/download/3dgs-1/mipnerf360_garden_crop_table.ply) (773k splats) reduced to 150k runs at ~5 fps on an Adreno 610.
1. Click *Run/Run 'app'*.

### Build modes
Android Studio allows you to select between the different build variants we've configured.
The `debug` mode will display realtime pipeline stage times and allow you to swap between multiple scenes in-app.
The `profiling` mode collects these pipeline stage time metrics and store it to a file. To retrieve this collected data on your local machine run:

`adb shell cat /data/data/com.android.hellovk/files/data.txt > data.txt`

### Controls
| Gesture | Effect |
|---|---|
| One-finger drag | Rotate the object freely, 360 degrees in any direction (flick to spin) |
| Two-finger drag | Move the object on screen (it keeps rotating around its own center) |
| Pinch / double tap (center) | Zoom toward the fingers / tapped point |
| Press and hold (center) | Zoom out |
| Tap left / right / top / bottom | Step the camera sideways |

While the camera moves, frames render at half resolution for a higher frame rate. Zoom stops before a view becomes too expensive, which prevents GPU timeouts on low-end devices.

### Releases
Pushing a version tag (`git tag v1.0.0 && git push origin v1.0.0`) runs `.github/workflows/release.yml`. It builds the release APK with the garden-table sample scene and attaches it to a GitHub Release. The release build has no metrics overlay and no validation layers, and is signed with a debug key for sideloading.

### Toolchain (tested)
- Gradle 9.9.1 + Android Gradle Plugin 9.5.1, running on JDK 26 (any JDK supported by Gradle 9.9 works)
- NDK 29.0.14206865, SDK CMake 3.31.6 (`sdkmanager "cmake;3.31.6"`)
- Shaders are compiled with `glslangValidator` from the Vulkan SDK if it is found, otherwise with the NDK's own `glslc`, so the Vulkan SDK is not required.
- Command line: `./gradlew assembleDebug`, then `adb install -r app/build/outputs/apk/debug/app-debug.apk`. On MIUI/HyperOS, accept the "Install via USB" prompt on the phone.

Tested on a Redmi 10C (Adreno 610, Vulkan 1.1.128, Android 13).

### Building on Windows
If you are building the app on windows, you likely have to manually compile the C program that CMake uses to compile the shaders. To do this run:
`cd app/src/main/cpp/cmake`
`bash compile_embedfile.sh`
This should generate an executable named `embedfile` in this `cmake` directory for your CMake to use.

## Issues
You may have to specify the location of your cmake download in `local.properties`.
Under `cmake.dir` specify the directory to your cmake download without the `/bin/cmake` part of the path.
So, if your cmake is installed at `/opt/homebrew/bin/cmake`, have `cmake.dir` as `/opt/homebrew/`

## Profiling
We use the [Snapdragon Profiler](https://www.qualcomm.com/developer/software/snapdragon-profiler) to profile the app.
When using it, some profiling features (System Trace Analysis) will crash if the ValidationLayers are enabled.
Thus, make sure to set `useValidationLayers` to false in `main()`.
