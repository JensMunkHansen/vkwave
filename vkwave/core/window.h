#pragma once

#ifdef __ANDROID__
struct ANativeWindow;
struct android_app;
#else
#include <GLFW/glfw3.h>
#endif

#include <cstdint>
#include <functional>
#include <string>

namespace vkwave
{
class Window
{
public:
  enum class Mode
  {
    WINDOWED,
    FULLSCREEN,
    WINDOWED_FULLSCREEN
  };

  /// The platform's window handle: what a surface is created from.
#ifdef __ANDROID__
  using NativeHandle = ANativeWindow*;
#else
  using NativeHandle = GLFWwindow*;
#endif

private:
  std::uint32_t m_width;
  std::uint32_t m_height;
  Mode m_mode;
#ifdef __ANDROID__
  std::function<void()> m_surface_lost;
  int m_refresh_rate{ 60 };
#else
  GLFWwindow* m_window{ nullptr };
#endif

  // Resize state
  bool m_resize_pending{ false };
  std::uint32_t m_pending_width{ 0 };
  std::uint32_t m_pending_height{ 0 };

public:
  Window(const std::string& title, std::uint32_t width, std::uint32_t height, bool visible,
    bool resizable, Mode mode);
  Window(const Window&) = delete;
  Window(Window&&) = delete;
  ~Window();

  Window& operator=(const Window&) = delete;
  Window& operator=(Window&&) = delete;

#ifdef __ANDROID__
  /// The NativeActivity's app, from android_main(). Set before constructing a Window.
  static void set_android_app(android_app* app);

  /// The activity's current window; null while the app is in the background.
  [[nodiscard]] NativeHandle get() const;

  /// Called (from poll()) just before Android takes the window away: every
  /// surface and swapchain made from it must be destroyed in the callback.
  void set_surface_lost_callback(std::function<void()> callback)
  {
    m_surface_lost = std::move(callback);
  }

  /// Activity lifecycle command (APP_CMD_*), dispatched from poll().
  void on_app_cmd(std::int32_t cmd);
#else
  [[nodiscard]] NativeHandle get() const { return m_window; }
#endif

  /// False while there is nothing to render to (Android: the app is paused or
  /// its window is gone). Always true on the desktop.
  [[nodiscard]] bool renderable() const;

  /// Block until an event has been processed.
  static void wait_events();

  /// Framebuffer pixels per UI unit (HiDPI scale; Android: density / 160).
  [[nodiscard]] float content_scale() const;

  [[nodiscard]] std::uint32_t width() const { return m_width; }

  [[nodiscard]] std::uint32_t height() const { return m_height; }

  // Get actual framebuffer size (may differ from window size on HiDPI)
  void get_framebuffer_size(std::uint32_t& width, std::uint32_t& height) const;

  [[nodiscard]] Mode mode() const { return m_mode; }

  // Resize support
  void set_resize_pending(std::uint32_t width, std::uint32_t height);
  [[nodiscard]] bool has_pending_resize() const { return m_resize_pending; }
  void get_pending_resize(std::uint32_t& width, std::uint32_t& height);
  void wait_for_focus();
#ifndef __ANDROID__
  void set_user_ptr(void* user_ptr);
  void set_resize_callback(GLFWframebuffersizefun callback);
#endif

  void set_title(const std::string& title);

  [[nodiscard]] int refresh_rate() const;

  static void poll();

  bool should_close() const;
};
}
