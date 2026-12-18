#include "input.h"

#include <vkwave/core/camera.h>

#include <android/input.h>

#include <imgui.h>

#include <cmath>
#include <cstddef>
#include <cstdint>

// Touch gestures:
//   one finger     orbit
//   two fingers    pinch = dolly, drag = pan
//
// A gesture that starts on an ImGui window belongs to ImGui. ImGui only knows
// that (WantCaptureMouse) after the frame that follows the touch-down, so the
// gesture is not acted upon before one ImGui frame has passed.
void Input::on_touch(const AInputEvent* event)
{
  const std::int32_t action_and_index = AMotionEvent_getAction(event);
  const std::int32_t action = action_and_index & AMOTION_EVENT_ACTION_MASK;
  const std::size_t event_pointers = AMotionEvent_getPointerCount(event);

  // The pointer that is going up is still part of the event: leave it out.
  std::size_t lifted = event_pointers;
  if (action == AMOTION_EVENT_ACTION_POINTER_UP)
    lifted = static_cast<std::size_t>((action_and_index & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK)
      >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT);
  else if (action == AMOTION_EVENT_ACTION_UP || action == AMOTION_EVENT_ACTION_CANCEL)
    lifted = 0;

  // Centroid of the fingers that stay down, and the distance of the first two.
  double cx = 0.0, cy = 0.0;
  double px[2] = { 0.0, 0.0 }, py[2] = { 0.0, 0.0 };
  int count = 0;
  for (std::size_t i = 0; i < event_pointers; ++i)
  {
    if (i == lifted)
      continue;
    const double x = AMotionEvent_getX(event, i);
    const double y = AMotionEvent_getY(event, i);
    cx += x;
    cy += y;
    if (count < 2)
    {
      px[count] = x;
      py[count] = y;
    }
    ++count;
  }
  if (count > 0)
  {
    cx /= count;
    cy /= count;
  }
  const double pinch = (count >= 2) ? std::hypot(px[1] - px[0], py[1] - py[0]) : 0.0;

  if (action == AMOTION_EVENT_ACTION_DOWN)
  {
    gesture_decided = false;
    gesture_for_ui = false;
    gesture_down_frame = ImGui::GetCurrentContext() ? ImGui::GetFrameCount() : 0;
  }

  // Anything but a move changes the set of fingers: new baseline, no motion.
  const bool moved = (action == AMOTION_EVENT_ACTION_MOVE) && count == pointer_count
    && mouse_tracked;
  const double dx = cx - last_mouse_x;
  const double dy = cy - last_mouse_y;
  const double last_pinch = last_pinch_distance;

  last_mouse_x = cx;
  last_mouse_y = cy;
  last_pinch_distance = pinch;
  pointer_count = count;
  mouse_tracked = count > 0;

  if (!moved || !camera)
    return;

  if (!gesture_decided)
  {
    if (!ImGui::GetCurrentContext() || ImGui::GetFrameCount() <= gesture_down_frame)
      return;
    gesture_for_ui = ImGui::GetIO().WantCaptureMouse;
    gesture_decided = true;
  }
  if (gesture_for_ui)
    return;

  // Pixels to the desktop's units: 0.3 degrees per (density-independent) pixel.
  const float to_dp = 1.0f / touch_scale;

  if (count == 1)
  {
    camera->azimuth(static_cast<float>(-dx) * 0.3f * to_dp);
    camera->elevation(static_cast<float>(-dy) * 0.3f * to_dp);
    return;
  }

  // Two fingers: spreading them moves the camera closer
  if (last_pinch > 1.0 && pinch > 1.0)
    camera->dolly(static_cast<float>(pinch / last_pinch));

  const float scale = camera->distance() * 0.002f * to_dp;
  camera->pan(static_cast<float>(-dx) * scale, static_cast<float>(dy) * scale);
}
