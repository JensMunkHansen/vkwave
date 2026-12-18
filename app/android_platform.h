#pragma once

struct Input;

/// Route the activity's touch events to ImGui and to @a input (the camera).
/// Pass nullptr to stop (the Input is about to be destroyed).
void android_bind_input(Input* input);
