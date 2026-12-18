set(VKWAVE_APP_SOURCES
  main.cpp
  engine.cpp
  scene.cpp
  scene_data.cpp
  scene_pipeline.cpp
  screenshot.cpp
  transmission.cpp
  app_config.cpp
)

if(ANDROID)
  # A NativeActivity: libvkwave_app.so, loaded by android.app.NativeActivity
  # (android/AndroidManifest.xml) and packaged by android/build_apk.sh.
  add_library(vkwave_app SHARED
    ${VKWAVE_APP_SOURCES}
    android_main.cpp
    input_android.cpp
    "${VKWAVE_NATIVE_APP_GLUE_DIR}/android_native_app_glue.c"
  )
  # NativeActivity looks the entry point up by name; keep it from being dropped.
  target_link_options(vkwave_app PRIVATE "-u" "ANativeActivity_onCreate")
else()
  add_executable(vkwave_app
    ${VKWAVE_APP_SOURCES}
    input.cpp
    cli.cpp
  )

  # MSVC 14.44 ICE (C1001) during LTCG — skip on MSVC
  if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    sps_link_optimization(vkwave_app)
  endif()
  sps_copy_runtime_dlls(vkwave_app)
endif()

target_include_directories(vkwave_app PRIVATE "${STB_INCLUDE_DIR}")

target_link_libraries(vkwave_app
  PUBLIC
    vkwave
    imgui_impl
    Vulkan::Headers
  PRIVATE
    ${GLFW_TARGET}
    toml11::toml11
)
if(NOT ANDROID)
  target_link_libraries(vkwave_app PRIVATE taywee::args)
endif()

# The generated vkwave.toml points into the source tree: of no use on a device.
if(ANDROID)
  return()
endif()

# Generate vkwave.toml from template, then copy to each per-config output directory.
# SPS_LLVM_COVERAGE builds get max_frames=10 so the app exits for automated coverage.
if(NOT DEFINED VKWAVE_MAX_FRAMES)
  if(SPS_LLVM_COVERAGE)
    set(VKWAVE_MAX_FRAMES 10)
  else()
    set(VKWAVE_MAX_FRAMES 0)
  endif()
endif()

configure_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/vkwave.toml.in
  ${CMAKE_CURRENT_BINARY_DIR}/vkwave.toml
  @ONLY
)

foreach(CFG ${CMAKE_CONFIGURATION_TYPES})
  configure_file(
    ${CMAKE_CURRENT_BINARY_DIR}/vkwave.toml
    ${CMAKE_BINARY_DIR}/${CFG}/${CMAKE_INSTALL_BINDIR}/vkwave.toml
    COPYONLY
  )
endforeach()
