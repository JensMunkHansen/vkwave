// Window on Android: the NativeActivity's ANativeWindow, driven by
// android_native_app_glue. There is one window, and Android owns it: it is
// handed out with APP_CMD_INIT_WINDOW and taken away with APP_CMD_TERM_WINDOW
// whenever the app leaves the foreground.

#include <vkwave/core/window.h>

#include <android/configuration.h>
#include <android/native_window.h>
#include <android_native_app_glue.h>
#include <jni.h>

#include <spdlog/spdlog.h>

#include <cassert>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>

namespace
{
android_app* g_app = nullptr;
vkwave::Window* g_window = nullptr;
bool g_resumed = false;

void handle_app_cmd(android_app* /*app*/, std::int32_t cmd)
{
  if (cmd == APP_CMD_RESUME)
    g_resumed = true;
  else if (cmd == APP_CMD_PAUSE)
    g_resumed = false;
  if (g_window)
    g_window->on_app_cmd(cmd);
}

/// Process what is queued; with @a block, wait for the first event.
void pump(bool block)
{
  int events = 0;
  android_poll_source* source = nullptr;
  int timeout = block ? -1 : 0;
  while (ALooper_pollOnce(timeout, nullptr, &events, reinterpret_cast<void**>(&source)) >= 0)
  {
    if (source)
      source->process(g_app, source);
    if (g_app->destroyRequested)
      return;
    timeout = 0;
  }
}

/// Display refresh rate, from Activity.getWindowManager().getDefaultDisplay().
int query_refresh_rate()
{
  JNIEnv* env = nullptr;
  if (g_app->activity->vm->AttachCurrentThread(&env, nullptr) != JNI_OK)
    return 60;
  float rate = 60.0f;
  jobject activity = g_app->activity->clazz;
  jclass activity_class = env->GetObjectClass(activity);
  jmethodID get_wm = env->GetMethodID(
    activity_class, "getWindowManager", "()Landroid/view/WindowManager;");
  jobject wm = env->CallObjectMethod(activity, get_wm);
  if (!env->ExceptionCheck() && wm)
  {
    jclass wm_class = env->GetObjectClass(wm);
    jmethodID get_display =
      env->GetMethodID(wm_class, "getDefaultDisplay", "()Landroid/view/Display;");
    jobject display = env->CallObjectMethod(wm, get_display);
    if (!env->ExceptionCheck() && display)
    {
      jclass display_class = env->GetObjectClass(display);
      jmethodID get_rate = env->GetMethodID(display_class, "getRefreshRate", "()F");
      rate = env->CallFloatMethod(display, get_rate);
    }
  }
  if (env->ExceptionCheck())
  {
    env->ExceptionClear();
    rate = 60.0f;
  }
  g_app->activity->vm->DetachCurrentThread();
  return static_cast<int>(rate + 0.5f);
}
}

namespace vkwave
{

void Window::set_android_app(android_app* app)
{
  g_app = app;
}

Window::Window(const std::string& /*title*/, const std::uint32_t width,
  const std::uint32_t height, const bool /*visible*/, const bool /*resizable*/, const Mode mode)
  : m_width(width)
  , m_height(height)
  , m_mode(mode)
{
  assert(g_app && "Window::set_android_app() must be called first");
  g_window = this;
  g_app->onAppCmd = handle_app_cmd;

  // The window arrives asynchronously, after the activity has started.
  spdlog::trace("Waiting for the activity's window");
  while (!g_app->window && !g_app->destroyRequested)
    pump(true);
  if (!g_app->window)
    throw std::runtime_error("The activity was destroyed before it got a window");

  m_width = static_cast<std::uint32_t>(ANativeWindow_getWidth(g_app->window));
  m_height = static_cast<std::uint32_t>(ANativeWindow_getHeight(g_app->window));
  m_resize_pending = false; // the caller creates its swapchain at this size
  m_refresh_rate = query_refresh_rate();
  spdlog::info("Android window {}x{}, {} Hz, content scale {:.2f}",
    m_width, m_height, m_refresh_rate, content_scale());
}

Window::~Window()
{
  g_app->onAppCmd = nullptr;
  g_window = nullptr;
}

void Window::on_app_cmd(const std::int32_t cmd)
{
  switch (cmd)
  {
    case APP_CMD_INIT_WINDOW:
      // A new ANativeWindow: surface and swapchain are created by the resize path.
      set_resize_pending(static_cast<std::uint32_t>(ANativeWindow_getWidth(g_app->window)),
        static_cast<std::uint32_t>(ANativeWindow_getHeight(g_app->window)));
      break;
    case APP_CMD_TERM_WINDOW:
      // The window is released as soon as this returns.
      if (m_surface_lost)
        m_surface_lost();
      break;
    default:
      break;
  }
}

Window::NativeHandle Window::get() const
{
  return g_app->window;
}

bool Window::should_close() const
{
  return g_app->destroyRequested != 0;
}

bool Window::renderable() const
{
  return g_resumed && g_app->window != nullptr && g_app->destroyRequested == 0;
}

void Window::poll()
{
  pump(false);

  // Android has no reliable "resized" command (rotation, split screen):
  // compare the window's size with the one last acted upon.
  if (g_window && g_app->window)
  {
    const auto w = static_cast<std::uint32_t>(ANativeWindow_getWidth(g_app->window));
    const auto h = static_cast<std::uint32_t>(ANativeWindow_getHeight(g_app->window));
    const bool pending = g_window->m_resize_pending;
    const std::uint32_t known_w = pending ? g_window->m_pending_width : g_window->m_width;
    const std::uint32_t known_h = pending ? g_window->m_pending_height : g_window->m_height;
    if (w != known_w || h != known_h)
      g_window->set_resize_pending(w, h);
  }
}

void Window::wait_events()
{
  pump(true);
}

void Window::set_resize_pending(std::uint32_t width, std::uint32_t height)
{
  m_pending_width = width;
  m_pending_height = height;
  m_resize_pending = true;
  spdlog::debug("Window resize pending: {} x {}", width, height);
}

void Window::get_pending_resize(std::uint32_t& width, std::uint32_t& height)
{
  width = m_pending_width;
  height = m_pending_height;
  m_width = m_pending_width;
  m_height = m_pending_height;
  m_resize_pending = false;
}

void Window::wait_for_focus()
{
  while (!g_app->destroyRequested)
  {
    if (renderable())
    {
      const int w = ANativeWindow_getWidth(g_app->window);
      const int h = ANativeWindow_getHeight(g_app->window);
      if (w > 0 && h > 0)
      {
        m_width = static_cast<std::uint32_t>(w);
        m_height = static_cast<std::uint32_t>(h);
        return;
      }
    }
    pump(true);
  }
}

void Window::set_title(const std::string& /*title*/) {}

int Window::refresh_rate() const
{
  return m_refresh_rate;
}

float Window::content_scale() const
{
  const int density = AConfiguration_getDensity(g_app->config);
  if (density <= 0 || density >= ACONFIGURATION_DENSITY_ANY)
    return 2.0f;
  return static_cast<float>(density) / 160.0f;
}

void Window::get_framebuffer_size(std::uint32_t& width, std::uint32_t& height) const
{
  width = g_app->window ? static_cast<std::uint32_t>(ANativeWindow_getWidth(g_app->window)) : 0;
  height = g_app->window ? static_cast<std::uint32_t>(ANativeWindow_getHeight(g_app->window)) : 0;
}

}
