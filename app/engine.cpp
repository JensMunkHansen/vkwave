#include "engine.h"

#include <vkwave/config.h>

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <cassert>
#include <span>

static constexpr bool kDebug =
#ifdef VKWAVE_DEBUG
  true;
#else
  false;
#endif

Engine::Engine(const AppConfig& cfg)
  : window(cfg.window_title, cfg.window_width, cfg.window_height,
      true, true, parse_window_mode(cfg.window_mode))
  , config(cfg)
{
  instance.set_application_name(cfg.window_title);
  instance.set_engine_name(cfg.window_title);
  instance.set_validation_layers(kDebug);
  instance.init();

  surface.emplace(instance.instance(), window.get());
  device.emplace(create_device(cfg.preferred_gpu));
  swapchain.emplace(*device, surface->get(), window.width(), window.height(), false,
    parse_present_mode(cfg.present_mode), cfg.swapchain_images);
  graph.emplace(*device);
  // Limit offscreen frames-in-flight (per-slot resource copies) when requested —
  // the main lever on GPU memory at high MSAA/resolution. 0 = use swapchain count.
  if (cfg.frames_in_flight > 0)
    graph->set_offscreen_depth(cfg.frames_in_flight);

#ifdef __ANDROID__
  // Android takes the window away whenever the app leaves the foreground: the
  // surface and its swapchain go with it, and handle_resize() makes new ones
  // from the next window. Device, graph and scene stay.
  window.set_surface_lost_callback([this]() {
    graph->drain();
    swapchain.reset();
    surface.reset();
    spdlog::info("Window lost: surface and swapchain destroyed");
  });
#endif
}

Engine::~Engine()
{
  graph->drain();
}

bool Engine::render_frame()
{
  return graph->render_frame(*swapchain);
}

double Engine::update_fps()
{
  ++m_fps_frames;
  auto now = std::chrono::steady_clock::now();
  auto elapsed = std::chrono::duration<double>(now - m_fps_time).count();
  if (elapsed >= 0.5)
  {
    m_avg_fps = m_fps_frames / elapsed;
    window.set_title(fmt::format("{} — {:.0f} fps", config.window_title, m_avg_fps));
    // Also log so throughput is visible headlessly (e.g. immediate present mode).
    spdlog::info("{:.0f} fps", m_avg_fps);
    m_fps_frames = 0;
    m_fps_time = now;
  }
  return m_avg_fps;
}

bool Engine::handle_resize()
{
  if (!window.has_pending_resize())
    return false;

  uint32_t w, h;
  window.get_pending_resize(w, h);

  if (w == 0 || h == 0)
  {
    window.wait_for_focus();
    window.get_framebuffer_size(w, h);
    if (w == 0 || h == 0)
      return true;  // Still minimized — skip frame
  }

  graph->drain();
  if (swapchain)
  {
    swapchain->recreate(w, h);
  }
  else
  {
    // The surface was lost with its window (Android): start over from the new one.
    surface.emplace(instance.instance(), window.get());
    swapchain.emplace(*device, surface->get(), w, h, false,
      parse_present_mode(config.present_mode), config.swapchain_images);
  }
  graph->resize(*swapchain);

  spdlog::info("Resized to {}x{}", w, h);
  return true;
}

void Engine::set_shader_compiler(std::shared_ptr<vkwave::ShaderCompiler> compiler)
{
  m_shader_compiler = std::move(compiler);
}

vkwave::ShaderCompiler& Engine::shader_compiler()
{
  assert(m_shader_compiler && "ShaderCompiler not set — call set_shader_compiler() first");
  return *m_shader_compiler;
}

vkwave::Device Engine::create_device(const std::string& preferred_gpu)
{
  static const char* extensions[] = {
    VK_KHR_SWAPCHAIN_EXTENSION_NAME
  };
  std::span<const char*> ext_span(extensions);

  vk::PhysicalDeviceFeatures required_features{};
  required_features.fillModeNonSolid = VK_TRUE;

  auto physical_device = vkwave::Device::pick_best_physical_device(
    instance, surface->get(), required_features, ext_span, preferred_gpu);

  return vkwave::Device(
    instance, surface->get(), false, physical_device, ext_span,
    required_features, {}, false);
}
