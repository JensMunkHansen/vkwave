set(TARGET_NAME vkwave)

# --- Resolve dependency targets ---

# spdlog
if(TARGET spdlog::spdlog)
  set(SPDLOG_TARGET spdlog::spdlog)
elseif(TARGET spdlog)
  set(SPDLOG_TARGET spdlog)
endif()
message(STATUS "spdlog: using ${SPDLOG_TARGET}")

# Platform window: GLFW on the desktop, the NativeActivity's ANativeWindow
# (android_native_app_glue) on Android.
if(ANDROID)
  set(GLFW_TARGET "")
  set(VKWAVE_WINDOW_SOURCE core/window_android.cpp)
  set(VKWAVE_NATIVE_APP_GLUE_DIR "${CMAKE_ANDROID_NDK}/sources/android/native_app_glue")
else()
  if(TARGET glfw)
    set(GLFW_TARGET glfw)
  elseif(TARGET glfw3::glfw3)
    set(GLFW_TARGET glfw3::glfw3)
  endif()
  message(STATUS "glfw: using ${GLFW_TARGET}")
  set(VKWAVE_WINDOW_SOURCE core/window.cpp)
endif()

# imgui (pre-built with GLFW/Vulkan backends)
add_library(imgui_impl INTERFACE)
target_link_libraries(imgui_impl INTERFACE imgui::imgui)

# --- Generate config.h from template ---
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/config.h.in"
  "${CMAKE_CURRENT_BINARY_DIR}/config.h"
  @ONLY
)

# --- Library sources ---
add_library(${TARGET_NAME}
  # core
  ${VKWAVE_WINDOW_SOURCE}
  core/instance.cpp
  core/device.cpp
  core/fence.cpp
  core/semaphore.cpp
  core/exception.cpp
  core/swapchain.cpp
  core/windowsurface.cpp
  core/commands.cpp
  core/buffer.cpp
  core/image.cpp
  core/mesh.cpp
  core/texture.cpp
  core/depth_stencil_attachment.cpp
  core/camera.cpp
  core/enumerate.cpp
  core/representation.cpp
  core/frame_resources.cpp
  core/timeline_semaphore.cpp
  core/renderdoc.cpp
  # pipeline
  pipeline/shaders.cpp
  pipeline/shader_compiler.cpp
  pipeline/shader_reflection.cpp
  pipeline/pipeline.cpp
  pipeline/framebuffer.cpp
  pipeline/triangle_pass.cpp
  pipeline/cube_pass.cpp
  pipeline/pbr_pass.cpp
  pipeline/transmission_pass.cpp
  pipeline/composite_pass.cpp
  pipeline/submission_group.cpp
  pipeline/execution_group.cpp
  pipeline/frame_resource_pool.cpp
  pipeline/imgui_overlay.cpp
  pipeline/render_graph.cpp
  pipeline/acceleration_structure.cpp
  pipeline/raytracing_pipeline.cpp
  # loaders
  loaders/gltf_loader.cpp
  loaders/ply_loader.cpp
  loaders/miniply.cpp
  loaders/ibl.cpp
)

# Include paths:
#   BUILD:   ${CMAKE_SOURCE_DIR} so #include <vkwave/core/buffer.h> works
#   INSTALL: ${CMAKE_INSTALL_INCLUDEDIR} (standard install tree)
target_include_directories(${TARGET_NAME}
  PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}>"
    "$<BUILD_INTERFACE:${CMAKE_BINARY_DIR}>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
  PRIVATE
    "${CGLTF_INCLUDE_DIR}"
    "${STB_INCLUDE_DIR}"
)

target_link_libraries(${TARGET_NAME}
  PUBLIC build
  ${SPDLOG_TARGET}
  ${GLFW_TARGET}
  Vulkan::Vulkan
  imgui::imgui
  spirv-reflect::spirv-reflect-static
  glslang::glslang
  glslang::SPIRV
  glslang::glslang-default-resource-limits
  ${CMAKE_THREAD_LIBS_INIT}
  ${CMAKE_DL_LIBS}
)

# Vulkan dynamic dispatch + GLM depth range
target_compile_definitions(${TARGET_NAME}
  PUBLIC VULKAN_HPP_DISPATCH_LOADER_DYNAMIC=1
  PUBLIC GLM_FORCE_DEPTH_ZERO_TO_ONE
  # VKWAVE_DEBUG (validation layers + debug messenger + debug logging) must be
  # per-config: with the Ninja Multi-Config generator, config.h is generated once
  # at configure time and shared by every config, so a #cmakedefine cannot vary
  # Debug vs Release. A generator expression is the only correct mechanism — it
  # defines the macro only in the Debug config, keeping Release validation-free.
  # PUBLIC so app/test TUs (which also use #ifdef VKWAVE_DEBUG / kDebug) see it.
  PUBLIC $<$<CONFIG:Debug>:VKWAVE_DEBUG>
)

if(ANDROID)
  target_include_directories(${TARGET_NAME} PUBLIC
    "${VKWAVE_NATIVE_APP_GLUE_DIR}"
    "${GLM_INCLUDE_DIR}")
  target_link_libraries(${TARGET_NAME} PUBLIC android log)
  # vkCreateAndroidSurfaceKHR and friends in vulkan.hpp
  target_compile_definitions(${TARGET_NAME} PUBLIC VK_USE_PLATFORM_ANDROID_KHR)
  set(VKWAVE_NATIVE_APP_GLUE_DIR "${VKWAVE_NATIVE_APP_GLUE_DIR}" PARENT_SCOPE)
endif()

# Optional RenderDoc programmatic capture API (header-only, runtime-loaded).
if(VKWAVE_HAVE_RENDERDOC)
  target_link_libraries(${TARGET_NAME} PRIVATE vkwave::renderdoc_headers)
  target_compile_definitions(${TARGET_NAME} PRIVATE VKWAVE_HAVE_RENDERDOC=1)
endif()


# LTO for GCC/Clang only — MSVC 14.44 /GL triggers ICE (C1001) during LTCG
# on multiple source files (exception.cpp, commands.cpp).
# The exe targets still get /LTCG via sps_link_optimization().
include(spsCompilerPlatformFlags)
if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
  sps_link_optimization(${TARGET_NAME})
endif()

# Export GLFW target for app
set(GLFW_TARGET ${GLFW_TARGET} PARENT_SCOPE)
