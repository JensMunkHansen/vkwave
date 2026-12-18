#pragma once

#include "app_config.h"

/// Run the application with a loaded configuration: create the engine and the
/// scene, render until the window closes. Shared by main() (desktop) and
/// android_main() (Android). Returns the process exit code.
int vkwave_run(AppConfig config);
