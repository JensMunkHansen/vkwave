#pragma once

#ifdef __ANDROID__
struct AInputEvent;
#else
#include <GLFW/glfw3.h>
#endif

namespace vkwave { class Camera; }

/// Pointer input state. Desktop: GLFW callbacks are registered in main.cpp
/// (since the user pointer is shared with resize handling). Android: touch
/// events are forwarded from the activity's input queue (android_main.cpp).
struct Input
{
  double last_mouse_x{0.0};
  double last_mouse_y{0.0};
  bool mouse_tracked{false};

  vkwave::Camera* camera{nullptr};

  void bind(vkwave::Camera& cam) { camera = &cam; }

#ifdef __ANDROID__
  // Touch gesture state
  float touch_scale{1.0f};      // pixels per density-independent pixel
  int pointer_count{0};
  double last_pinch_distance{0.0};
  bool gesture_decided{false};  // has it been settled who owns this gesture?
  bool gesture_for_ui{false};   // ...ImGui (true) or the camera (false)
  int gesture_down_frame{0};    // ImGui frame count when the first finger went down

  /// One finger orbits, two fingers pinch (dolly) and drag (pan).
  void on_touch(const AInputEvent* event);
#else
  /// Called from cursor position callback.
  void on_cursor_pos(GLFWwindow* window, double xpos, double ypos);

  /// Called from scroll callback.
  void on_scroll(GLFWwindow* window, double yoffset);
#endif
};
