// Android entry point: a NativeActivity (no Java) run by android_native_app_glue.
//
// Files. The app works in its external files directory,
//   /sdcard/Android/data/com.vkwave.app/files
// which needs no permission, and which adb can write to:
//   shaders/      GLSL sources from the APK, rewritten at every start
//                 (they are compiled on the device by glslang)
//   bundled/      the model and environment that ship in the APK
//   vkwave.toml   optional, the same format as on the desktop
//   **/*.glb, **/*.gltf, **/*.hdr
//                 anything pushed there is listed in the Model and Environment
//                 combo boxes. Multi-file glTFs keep their folder.
// Screenshots and imgui.ini are written there too (it is the working directory).

#include "android_platform.h"
#include "app_config.h"
#include "input.h"
#include "run.h"

#include <vkwave/core/window.h>

#include <android/asset_manager.h>
#include <android/configuration.h>
#include <android/window.h>
#include <android_native_app_glue.h>

#include <imgui.h>
#include <imgui_impl_android.h>

#include <spdlog/sinks/android_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

namespace
{
android_app* g_app = nullptr;
Input* g_input = nullptr;

std::int32_t handle_input(android_app* /*app*/, AInputEvent* event)
{
  if (AInputEvent_getType(event) != AINPUT_EVENT_TYPE_MOTION)
    return 0; // keys: default handling (Back finishes the activity)

  if (ImGui::GetCurrentContext())
    ImGui_ImplAndroid_HandleInputEvent(event);
  if (g_input)
    g_input->on_touch(event);
  return 1;
}

/// Copy the files of an APK asset folder to @a dest. Existing files of the
/// same size are kept unless @a overwrite.
void extract_assets(AAssetManager* manager, const char* folder, const fs::path& dest,
  bool overwrite)
{
  AAssetDir* dir = AAssetManager_openDir(manager, folder);
  if (!dir)
    return;
  std::error_code ec;
  fs::create_directories(dest, ec);

  std::vector<char> buffer(1 << 16);
  while (const char* name = AAssetDir_getNextFileName(dir))
  {
    const std::string asset_path = std::string(folder) + "/" + name;
    AAsset* asset = AAssetManager_open(manager, asset_path.c_str(), AASSET_MODE_STREAMING);
    if (!asset)
      continue;

    const fs::path out_path = dest / name;
    const auto size = static_cast<std::uintmax_t>(AAsset_getLength64(asset));
    if (!overwrite && fs::exists(out_path, ec) && fs::file_size(out_path, ec) == size)
    {
      AAsset_close(asset);
      continue;
    }

    if (FILE* out = std::fopen(out_path.c_str(), "wb"))
    {
      int n = 0;
      while ((n = AAsset_read(asset, buffer.data(), buffer.size())) > 0)
        std::fwrite(buffer.data(), 1, static_cast<std::size_t>(n), out);
      std::fclose(out);
      spdlog::debug("Extracted {}", out_path.string());
    }
    else
    {
      spdlog::error("Cannot write {}", out_path.string());
    }
    AAsset_close(asset);
  }
  AAssetDir_close(dir);
}

std::string lower_extension(const fs::path& path)
{
  std::string ext = path.extension().string();
  std::transform(ext.begin(), ext.end(), ext.begin(),
    [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return ext;
}

void append_unique(std::vector<std::string>& list, std::vector<std::string>& found)
{
  std::sort(found.begin(), found.end());
  for (auto& path : found)
    if (std::find(list.begin(), list.end(), path) == list.end())
      list.push_back(std::move(path));
}

/// First entry whose file name contains @a preferred, else the first entry.
std::string pick_default(const std::vector<std::string>& list, const std::string& preferred)
{
  for (const auto& path : list)
    if (fs::path(path).filename().string().find(preferred) != std::string::npos)
      return path;
  return list.empty() ? std::string{} : list.front();
}

/// vkwave.toml of the data directory if there is one, plus every model and
/// environment found below it.
AppConfig make_config(const fs::path& data_dir)
{
  AppConfig config;
  std::error_code ec;
  if (fs::exists(data_dir / "vkwave.toml", ec))
    config = load_config((data_dir / "vkwave.toml").string());

  std::vector<std::string> models;
  std::vector<std::string> environments;
  for (fs::recursive_directory_iterator it(
         data_dir, fs::directory_options::skip_permission_denied, ec), end;
       !ec && it != end; it.increment(ec))
  {
    if (!it->is_regular_file(ec))
      continue;
    const std::string ext = lower_extension(it->path());
    if (ext == ".glb" || ext == ".gltf")
      models.push_back(it->path().string());
    else if (ext == ".hdr")
      environments.push_back(it->path().string());
  }
  append_unique(config.model_paths, models);
  append_unique(config.hdr_paths, environments);

  if (config.model_path.empty())
    config.model_path = pick_default(config.model_paths, "DamagedHelmet");
  if (config.hdr_path.empty() && config.default_hdr_index < 0)
    config.hdr_path = pick_default(config.hdr_paths, "neutral");

  spdlog::info("{} models, {} environments below {}",
    config.model_paths.size(), config.hdr_paths.size(), data_dir.string());
  return config;
}
}

void android_bind_input(Input* input)
{
  g_input = input;
  if (input)
  {
    const int density = AConfiguration_getDensity(g_app->config);
    input->touch_scale =
      (density > 0 && density < ACONFIGURATION_DENSITY_ANY) ? density / 160.0f : 2.0f;
  }
  g_app->onInputEvent = input ? handle_input : nullptr;
}

void android_main(android_app* app)
{
  g_app = app;

  // spdlog -> logcat (adb logcat -s vkwave)
  spdlog::drop("vkwave");
  spdlog::set_default_logger(spdlog::android_logger_mt("vkwave", "vkwave"));
#ifdef VKWAVE_DEBUG
  spdlog::set_level(spdlog::level::debug);
#else
  spdlog::set_level(spdlog::level::info);
#endif
  spdlog::info("vkwave -- async GPU rendering engine");

  // A renderer has no touch to keep the screen awake with.
  ANativeActivity_setWindowFlags(app->activity, AWINDOW_FLAG_KEEP_SCREEN_ON, 0);

  const char* external = app->activity->externalDataPath;
  const fs::path data_dir = external ? external : app->activity->internalDataPath;
  std::error_code ec;
  fs::create_directories(data_dir, ec);
  fs::current_path(data_dir, ec); // SHADER_DIR is relative: "shaders/"
  if (ec)
    spdlog::error("Cannot use data directory {}: {}", data_dir.string(), ec.message());

  extract_assets(app->activity->assetManager, "shaders", data_dir / "shaders", true);
  extract_assets(app->activity->assetManager, "bundled", data_dir / "bundled", false);

  vkwave::Window::set_android_app(app);
  const int result = vkwave_run(make_config(data_dir));
  spdlog::info("vkwave_run returned {}", result);

  // An error ends the run with the activity still alive: finish it, and wait
  // for the destroy request the glue expects before android_main returns.
  if (!app->destroyRequested)
  {
    ANativeActivity_finish(app->activity);
    while (!app->destroyRequested)
    {
      int events = 0;
      android_poll_source* source = nullptr;
      if (ALooper_pollOnce(-1, nullptr, &events, reinterpret_cast<void**>(&source)) >= 0 && source)
        source->process(app, source);
    }
  }
}
