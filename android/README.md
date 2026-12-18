# vkwave on Android

The same engine and app as on the desktop, as a `NativeActivity`: no Java, no
Gradle. `libvkwave_app.so` is built by CMake with the NDK toolchain and
packaged by `build_apk.sh` with the SDK build-tools.

First run 2026-12-18 on a Lenovo TB323FU (Snapdragon SM8850P, Adreno 840,
Vulkan 1.4.295, Android 17, 3040x1904 at 120 Hz), NDK r30, Release.

## Prerequisites

    ~/Android/ndk/android-ndk-r30      NDK (ANDROID_NDK)
    ~/Android/sdk                      build-tools and a platform (ANDROID_SDK)
    ~/Android/platform-tools/adb       Google's adb (Debian's drops the connection)

The device needs Vulkan 1.2 and Android 13 (API 33: the first level whose
`libvulkan.so` exports the Vulkan 1.2/1.3 entry points).

## Build

    export ANDROID_NDK=$HOME/Android/ndk/android-ndk-r30

    ./build_dependencies.sh --android      # once: ~/vkwavepkg/android/arm64-v8a/install
    cmake --preset android-arm64
    cmake --build build/android-arm64 --config Release
    android/build_apk.sh                   # build/android-arm64/vkwave-Release.apk

`build_dependencies.sh --android` cross-builds everything from
`NativeDeps/CMakeLists.txt` at the versions of `versions.txt`, as static
libraries: the desktop set without GLFW, Catch2 and args, plus what the desktop
takes from system packages (glm, Vulkan-Headers for `vulkan.hpp`, SPIRV-Tools,
glslang). The NDK itself provides the Vulkan C headers and `libvulkan.so` only.

## Install and run

    ADB=~/Android/platform-tools/adb
    $ADB install -r build/android-arm64/vkwave-Release.apk
    $ADB shell am start -n com.vkwave.app/android.app.NativeActivity
    $ADB logcat -s vkwave                  # spdlog; the frame rate every 0.5 s
    $ADB shell svc power stayon true       # keep the screen on while charging

## Files: models and environments

The app works in its external files directory, which needs no permission and
which adb can write to:

    /sdcard/Android/data/com.vkwave.app/files
      shaders/       GLSL sources from the APK, rewritten at every start and
                     compiled on the device by glslang
      bundled/       DamagedHelmet.glb and neutral.hdr from the APK
      vkwave.toml    optional, the format of the desktop (present mode,
                     swapchain images, default model, ...)
      screenshot_*.png, imgui.ini

At startup every `.glb`, `.gltf` and `.hdr` below that directory is added to
the Model and Environment combo boxes. So, to render something else:

    $ADB push data /sdcard/Android/data/com.vkwave.app/files/
    $ADB push MyScan /sdcard/Android/data/com.vkwave.app/files/

and restart the app (`$ADB shell am force-stop com.vkwave.app`). Multi-file
glTFs keep their folder (`.gltf`, `.bin` and textures side by side). Files
given to `build_apk.sh` are bundled into the APK instead.

## Touch

    one finger            orbit
    two fingers, pinch    dolly (the camera moves; near/far follow)
    two fingers, drag     pan

A gesture that starts on the ImGui panel belongs to ImGui.

## What is different from the desktop

- **Window.** `vkwave::Window` is implemented by `core/window_android.cpp` on
  top of `android_native_app_glue`; `Window::NativeHandle` is the
  `ANativeWindow*` (`GLFWwindow*` on the desktop). ImGui uses its Android
  platform backend.
- **Lifecycle.** Android takes the window away whenever the app leaves the
  foreground. The surface and the swapchain are destroyed then
  (`Window::set_surface_lost_callback`), and made again by
  `Engine::handle_resize()` from the next window; device, graph and scene
  stay. While there is no window, or the activity is paused, the main loop
  sleeps in `Window::wait_events()`.
- **Rotation** is a resize: all frames in flight are drained and the swapchain
  is recreated. The number of swapchain images is not the same every time
  (the Adreno 840 asked for a minimum of 5 or 6), so the ring depth changes
  with it.
- **Entry point.** `android_main()` in `app/android_main.cpp` builds the
  configuration (no command line) and calls `vkwave_run()`, as `main()` does.

## Not done yet

- **Pre-rotation.** The swapchain is created with the identity transform, so
  in an orientation other than the display's natural one (portrait on the
  TB323FU) Android has to rotate every frame when compositing. Rendering
  pre-rotated (`preTransform = currentTransform`, rotation in the projection)
  removes that cost. Its size has not been measured here.
- **Debug configuration.** Not run on a device. The validation layer is not
  in the APK.
- **A file picker.** Files are chosen from what is in the app's directory;
  Android's document picker would need Java and hands out content URIs, which
  do not work for multi-file glTFs.
