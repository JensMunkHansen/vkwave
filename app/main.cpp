#include "engine.h"
#include "input.h"
#include "run.h"
#include "scene.h"
#include "screenshot.h"

#include <vkwave/core/renderdoc.h>
#include <vkwave/pipeline/shader_compiler.h>

#include <imgui.h>

#include <vulkan/vulkan_to_string.hpp>

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <csignal>
#include <cstdlib>

static constexpr bool kDebug =
#ifdef VKWAVE_DEBUG
  true;
#else
  false;
#endif

#ifdef __ANDROID__
#include "android_platform.h"
#else
// ---------------------------------------------------------------------------
// GLFW callback context — shared user pointer for all callbacks
// ---------------------------------------------------------------------------

struct Callbacks
{
  Engine* app;
  Input* input;
};

// ---------------------------------------------------------------------------
// Signal handling — graceful shutdown on SIGINT / SIGTERM
// ---------------------------------------------------------------------------

static GLFWwindow* g_window = nullptr;

static void signal_handler(int /*sig*/)
{
  if (g_window)
    glfwSetWindowShouldClose(g_window, GLFW_TRUE);
}

// ---------------------------------------------------------------------------
// Main (desktop). On Android the entry point is android_main(), in
// android_main.cpp; both end up in vkwave_run().
// ---------------------------------------------------------------------------

int main(int argc, char** argv)
{
  spdlog::set_level(kDebug ? spdlog::level::debug : spdlog::level::info);
  spdlog::info("vkwave -- async GPU rendering engine");

  auto maybe_config = load_config_with_cli(argc, argv);
  if (!maybe_config)
    return EXIT_SUCCESS;

  return vkwave_run(std::move(*maybe_config));
}
#endif // !__ANDROID__

// ---------------------------------------------------------------------------
// The application: everything from a loaded configuration to the last frame
// ---------------------------------------------------------------------------

int vkwave_run(AppConfig config)
{
  // Resolve the RenderDoc API if launched under RenderDoc. Always safe to
  // call; becomes a no-op when the capture library isn't attached.
  vkwave::RenderDoc::initialize();

  try {

  // Override log level from config if specified
  if (!config.log_level.empty())
  {
    auto lvl = spdlog::level::from_str(config.log_level);
    spdlog::set_level(lvl);
  }

#ifndef __ANDROID__
#ifndef _WIN32
  if (config.use_x11)
    setenv("VKWAVE_USE_X11", "1", 1);
#endif

  std::signal(SIGINT, signal_handler);
  std::signal(SIGTERM, signal_handler);
#endif

  // Create and configure shader compiler before anything builds pipelines
  auto compiler = vkwave::ShaderCompiler::create();
  compiler->set_debug_info(kDebug || config.shader_debug);
  compiler->set_optimization(!kDebug && config.shader_optimize);

  Engine app(config);
  app.set_shader_compiler(compiler);
  // Bind RenderDoc to our Vulkan instance so user-defined captures aren't empty.
  vkwave::RenderDoc::set_vulkan_instance(app.instance.instance());
  Input input;

#ifdef __ANDROID__
  // Touch events reach ImGui and the camera through the activity's input queue.
  android_bind_input(&input);
  struct InputBinding
  {
    ~InputBinding() { android_bind_input(nullptr); }
  } input_binding;
#else
  g_window = app.window.get();

  // Register GLFW callbacks BEFORE Scene construction so ImGui
  // (init with install_callbacks=true) chains to them automatically.
  Callbacks ctx{&app, &input};
  app.window.set_user_ptr(&ctx);

  app.window.set_resize_callback([](GLFWwindow* w, int /*width*/, int /*height*/) {
    int fb_w, fb_h;
    glfwGetFramebufferSize(w, &fb_w, &fb_h);
    auto* c = static_cast<Callbacks*>(glfwGetWindowUserPointer(w));
    c->app->window.set_resize_pending(
      static_cast<uint32_t>(fb_w), static_cast<uint32_t>(fb_h));
  });

  glfwSetCursorPosCallback(app.window.get(), [](GLFWwindow* w, double xpos, double ypos) {
    auto* c = static_cast<Callbacks*>(glfwGetWindowUserPointer(w));
    c->input->on_cursor_pos(w, xpos, ypos);
  });

  glfwSetScrollCallback(app.window.get(), [](GLFWwindow* w, double /*xoffset*/, double yoffset) {
    auto* c = static_cast<Callbacks*>(glfwGetWindowUserPointer(w));
    c->input->on_scroll(w, yoffset);
  });
#endif

  Scene scene(app);

  // Populate scene data -- explicit, not hidden in a constructor
  scene.data.create_fallback_textures(*app.device);
  scene.data.load_model(*app.device, app.config.model_path);
  // Apply default_hdr_index: override hdr_path from hdr_paths if index is valid
  if (app.config.default_hdr_index >= 0
    && app.config.default_hdr_index < static_cast<int>(app.config.hdr_paths.size()))
  {
    app.config.hdr_path = app.config.hdr_paths[app.config.default_hdr_index];
  }
  else if (app.config.default_hdr_index >= 0)
  {
    spdlog::warn("default_hdr_index {} out of range (0..{}), falling back to 0",
      app.config.default_hdr_index, app.config.hdr_paths.size() - 1);
    if (!app.config.hdr_paths.empty())
      app.config.hdr_path = app.config.hdr_paths[0];
  }

  scene.data.load_ibl(*app.device, app.config.hdr_path);

  // Track which config entries are active (for UI combo boxes)
  for (int i = 0; i < static_cast<int>(app.config.model_paths.size()); ++i)
  {
    if (app.config.model_paths[i] == app.config.model_path)
    { scene.data.current_model_index = i; break; }
  }
  scene.data.current_hdr_index = -1;
  for (int i = 0; i < static_cast<int>(app.config.hdr_paths.size()); ++i)
  {
    if (app.config.hdr_paths[i] == app.config.hdr_path)
    { scene.data.current_hdr_index = i; break; }
  }
  if (scene.data.current_hdr_index < 0 && !app.config.hdr_paths.empty())
    scene.data.current_hdr_index = 0;

  // Apply default tonemap from config (clamp to valid range, fall back to 0)
  constexpr int kMaxTonemapIndex = 5;
  int tm = app.config.default_tonemap_index;
  scene.composite_pass.tonemap_mode = (tm >= 0 && tm <= kMaxTonemapIndex) ? tm : 0;

  // Optional headless override of the PBR debug visualization (-1 = GUI-controlled)
  if (app.config.debug_mode >= 0)
    scene.pbr_ctx.debug_mode = app.config.debug_mode;

  // Optional texture LOD bias (for headless mipmapping A/B captures)
  scene.pbr_ctx.mip_bias = app.config.mip_bias;

  // Fit camera to loaded model bounds
  if (scene.data.gltf_scene.bounds.valid())
  {
    float bounds[6];
    scene.data.gltf_scene.bounds.to_bounds(bounds);
    scene.data.camera.reset_camera(bounds);
  }
  else
  {
    scene.data.camera.set_position(0.0f, 1.5f, 3.0f);
    scene.data.camera.set_focal_point(0.0f, 0.0f, 0.0f);
  }

  // Optional camera orbit (mainly for headless screenshots / testing)
  if (app.config.cam_azimuth != 0.0f)
    scene.data.camera.azimuth(app.config.cam_azimuth);
  if (app.config.cam_elevation != 0.0f)
    scene.data.camera.elevation(app.config.cam_elevation);
  if (app.config.cam_dolly != 1.0f)
  {
    scene.data.camera.dolly(app.config.cam_dolly);
    // Dolly moved the camera; refresh the clipping range or the model can fall
    // outside the near/far planes that were set for the original distance.
    if (scene.data.gltf_scene.bounds.valid())
    {
      float bounds[6];
      scene.data.gltf_scene.bounds.to_bounds(bounds);
      scene.data.camera.reset_clipping_range(bounds);
    }
  }

  scene.data.camera.set_aspect_ratio(
    static_cast<float>(app.swapchain->extent().width) /
    static_cast<float>(app.swapchain->extent().height));

  // Build rendering pipeline from populated data
  scene.build_pipeline();
  input.bind(scene.data.camera);

  spdlog::info("Swapchain images: {}", app.swapchain->image_count());
  spdlog::info("Present mode: {}", vk::to_string(app.swapchain->present_mode()));
  spdlog::info("Display refresh rate: {} Hz", app.window.refresh_rate());

  while (!app.should_close() && !app.frame_limit_reached())
  {
    app.poll();

    // Nothing to render to (Android: app in the background) — sleep until an
    // event arrives. Never taken on the desktop.
    if (!app.window.renderable())
    {
      vkwave::Window::wait_events();
      continue;
    }

    if (app.handle_resize())
    {
      scene.resize(*app.swapchain);
      continue;
    }

    double avg_fps = app.update_fps();
    scene.update(*app.graph);
    scene.draw_ui(app, avg_fps);

    // Headless auto-capture: trigger a screenshot at the configured frame.
    if (app.config.screenshot_frame != 0 &&
        app.graph->cpu_frame() == app.config.screenshot_frame &&
        !scene.screenshot_requested && !scene.screenshot_in_flight && !scene.screenshot_compressing)
    {
      scene.screenshot_requested = true;
    }

    // Grow readback buffer if needed (before render_frame so it's ready for post_record_fn)
    if (scene.screenshot_requested && !scene.screenshot_in_flight && !scene.screenshot_compressing)
    {
      auto extent = app.swapchain->extent();
      vk::DeviceSize needed = static_cast<vk::DeviceSize>(extent.width) * extent.height * 8;
      scene.ensure_screenshot_readback(needed);

      if (!scene.screenshot_fence)
        scene.screenshot_fence = std::make_unique<vkwave::Fence>(*app.device, "screenshot_fence", true);
    }

    if (!app.render_frame())
    {
      ImGui::EndFrame();
      app.window.set_resize_pending(app.window.width(), app.window.height());
      continue;
    }

    // When present was skipped (rate-gated), Render() wasn't called —
    // EndFrame() closes the ImGui frame. Safe to call after Render() too (no-op).
    ImGui::EndFrame();

    // Poll screenshot fence — non-blocking, only the copy is serialized
    if (scene.screenshot_in_flight)
    {
      if (scene.screenshot_fence->status() == vk::Result::eSuccess)
      {
        // GPU copy complete — spawn worker thread for PNG compression
        scene.screenshot_in_flight = false;
        scene.screenshot_compressing = true;

        if (!app.config.screenshot_path.empty())
        {
          scene.screenshot_filename = app.config.screenshot_path;
        }
        else
        {
          auto now = std::chrono::system_clock::now();
          auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            now.time_since_epoch()).count();
          scene.screenshot_filename = fmt::format("screenshot_{}.png", ms);
        }

        auto* readback = scene.screenshot_readback.get();
        auto format = scene.screenshot_format;
        auto extent = scene.screenshot_extent;

        if (scene.screenshot_thread.joinable())
          scene.screenshot_thread.join();

        scene.screenshot_thread = std::thread(
          [readback, format, extent, &scene]() {
            scene.screenshot_png = compress_screenshot(*readback, format, extent);
            scene.screenshot_compressing = false;
          });
      }
    }

    // Write PNG on main thread (readback buffer is persistent — not freed)
    if (!scene.screenshot_compressing && !scene.screenshot_png.empty())
    {
      write_screenshot(scene.screenshot_png, scene.screenshot_filename);
      scene.screenshot_png.clear();
    }
  }

  // Drain GPU before scene destroys its mesh buffers
  app.graph->drain();

  spdlog::info("Exiting after {} frames", app.graph->cpu_frame());

  } catch (const vk::SystemError& e) {
    spdlog::critical("Vulkan error: {}", e.what());
    return EXIT_FAILURE;
  } catch (const std::exception& e) {
    spdlog::critical("Fatal error: {}", e.what());
    return EXIT_FAILURE;
  }

  return EXIT_SUCCESS;
}
