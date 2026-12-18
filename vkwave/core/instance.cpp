#include <vkwave/config.h>

#include <vulkan/vulkan.hpp>

// Dynamic dispatch loader storage (must be in exactly one cpp file)
VULKAN_HPP_DEFAULT_DISPATCH_LOADER_DYNAMIC_STORAGE

#ifndef __ANDROID__
#include <GLFW/glfw3.h>
#endif
#include <spdlog/spdlog.h>
#include <vkwave/core/exception.h>
#include <vkwave/core/instance.h>
#include <vkwave/core/representation.h>
#include <algorithm>
#include <array>
#include <string>
#include <utility>
#include <vulkan/vulkan_structs.hpp>

VKAPI_ATTR vk::Bool32 VKAPI_CALL debugCallback(
  vk::DebugUtilsMessageSeverityFlagBitsEXT messageSeverity,
  vk::DebugUtilsMessageTypeFlagsEXT messageType,
  const vk::DebugUtilsMessengerCallbackDataEXT* pCallbackData, void* pUserData)
{
  using Severity = vk::DebugUtilsMessageSeverityFlagBitsEXT;
  switch (messageSeverity)
  {
  case Severity::eError:   spdlog::error("Validation: {}", pCallbackData->pMessage); break;
  case Severity::eWarning: spdlog::warn("Validation: {}", pCallbackData->pMessage);  break;
  case Severity::eInfo:    spdlog::info("Validation: {}", pCallbackData->pMessage);  break;
  default:                 spdlog::trace("Validation: {}", pCallbackData->pMessage); break;
  }
  return vk::False;
}

namespace vkwave
{

Instance::Instance(Instance&& other) noexcept
{
  m_instance = std::exchange(other.m_instance, nullptr);
  m_debugMessenger = std::exchange(other.m_debugMessenger, nullptr);
}

Instance::~Instance()
{
#ifdef VKWAVE_DEBUG
  if (m_instance && m_debugMessenger)
    m_instance.destroy(m_debugMessenger, nullptr, m_dldi);
#endif
  if (m_instance)
    m_instance.destroy();
}

bool Instance::is_layer_supported(const std::string& layer_name)
{
  std::vector<vk::LayerProperties> supportedLayers = vk::enumerateInstanceLayerProperties();
  return std::find_if(supportedLayers.begin(), supportedLayers.end(),
           [&](const vk::LayerProperties instance_layer)
           { return layer_name == instance_layer.layerName.data(); }) != supportedLayers.end();
}

bool Instance::is_extension_supported(const std::string& extension_name)
{
  std::vector<vk::ExtensionProperties> supportedExtensions =
    vk::enumerateInstanceExtensionProperties();

  return std::find_if(supportedExtensions.begin(), supportedExtensions.end(),
           [&](const vk::ExtensionProperties instance_extension) {
             return extension_name == instance_extension.extensionName.data();
           }) != supportedExtensions.end();
}

void Instance::init()
{
  assert(!m_app_name.empty());
  assert(!m_engine_name.empty());

  spdlog::trace("Initializing Vulkan metaloader");

  // Initialize dynamic dispatch loader with vkGetInstanceProcAddr
  VULKAN_HPP_DEFAULT_DISPATCHER.init(vkGetInstanceProcAddr);

  uint32_t version{ 0 };
  vkEnumerateInstanceVersion(&version);

  spdlog::trace("System can support vulkan Variant: {}, Major: {}, Minor: {}, Patch: {}",
    VK_API_VERSION_VARIANT(version), VK_API_VERSION_MAJOR(version), VK_API_VERSION_MINOR(version),
    VK_API_VERSION_PATCH(version));

  spdlog::trace("Initialising Vulkan instance");
  spdlog::trace("Application name: {}", m_app_name);
  spdlog::trace("Application version: {}.{}.{}", VK_API_VERSION_MAJOR(m_app_version),
    VK_API_VERSION_MINOR(m_app_version), VK_API_VERSION_PATCH(m_app_version));
  spdlog::trace("Engine name: {}", m_engine_name);
  spdlog::trace("Engine version: {}.{}.{}", VK_API_VERSION_MAJOR(m_engine_version),
    VK_API_VERSION_MINOR(m_engine_version), VK_API_VERSION_PATCH(m_engine_version));
  spdlog::trace("Requested Vulkan API version: {}.{}.{}",
    VK_API_VERSION_MAJOR(REQUIRED_VK_API_VERSION), VK_API_VERSION_MINOR(REQUIRED_VK_API_VERSION),
    VK_API_VERSION_PATCH(REQUIRED_VK_API_VERSION));

  std::uint32_t available_api_version = 0;
  if (const VkResult result = vkEnumerateInstanceVersion(&available_api_version);
      result != VK_SUCCESS)
  {
    spdlog::error("Error: vkEnumerateInstanceVersion returned {}!", utils::as_string(result));
    return;
  }

  // This code will throw an exception if the required version of Vulkan API is not available on the
  // system
  if (VK_API_VERSION_MAJOR(REQUIRED_VK_API_VERSION) > VK_API_VERSION_MAJOR(available_api_version) ||
    (VK_API_VERSION_MAJOR(REQUIRED_VK_API_VERSION) == VK_API_VERSION_MAJOR(available_api_version) &&
      VK_API_VERSION_MINOR(REQUIRED_VK_API_VERSION) > VK_API_VERSION_MINOR(available_api_version)))
  {
    std::string exception_message = fmt::format(
      "Your system does not support the required version of Vulkan API. Required version: "
      "{}.{}.{}. Available "
      "Vulkan API version on this machine: {}.{}.{}. Please update your graphics drivers!",
      std::to_string(VK_API_VERSION_MAJOR(REQUIRED_VK_API_VERSION)),
      std::to_string(VK_API_VERSION_MINOR(REQUIRED_VK_API_VERSION)),
      std::to_string(VK_API_VERSION_PATCH(REQUIRED_VK_API_VERSION)),
      std::to_string(VK_API_VERSION_MAJOR(available_api_version)),
      std::to_string(VK_API_VERSION_MINOR(available_api_version)),
      std::to_string(VK_API_VERSION_PATCH(available_api_version)));
    throw std::runtime_error(exception_message);
  }

  vk::ApplicationInfo applicationInfo;
  applicationInfo.pApplicationName = m_app_name.c_str();
  applicationInfo.applicationVersion = m_app_version;
  applicationInfo.pEngineName = m_engine_name.c_str();
  applicationInfo.engineVersion = m_engine_version;
  applicationInfo.apiVersion = REQUIRED_VK_API_VERSION;

  std::vector<const char*> instance_extension_wishlist = {
#ifdef VKWAVE_DEBUG
    // In debug mode, we use the following instance extensions:
    // This one is for assigning internal names to Vulkan resources.
    VK_EXT_DEBUG_UTILS_EXTENSION_NAME,
    // This one is for setting up a Vulkan debug report callback function.
    VK_EXT_DEBUG_REPORT_EXTENSION_NAME,
#endif
  };

#ifdef __ANDROID__
  // No GLFW on Android: the surface comes from the activity's ANativeWindow.
  instance_extension_wishlist.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
  instance_extension_wishlist.push_back(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
#else
  std::uint32_t glfw_extension_count = 0;

  // Because this requires some dynamic libraries to be loaded, this may take even up to some
  // seconds!
  const char** glfw_extensions = glfwGetRequiredInstanceExtensions(&glfw_extension_count);

  if (glfw_extension_count == 0)
  {
    throw std::runtime_error("Error: glfwGetRequiredInstanceExtensions results 0 as number of "
                             "required instance extensions!");
  }

  spdlog::trace("Required GLFW instance extensions:");

  // Add all instance extensions which are required by GLFW to our wishlist.
  for (std::size_t i = 0; i < glfw_extension_count; i++)
  {
    spdlog::trace("   - {}", glfw_extensions[i]);              // NOLINT
    instance_extension_wishlist.push_back(glfw_extensions[i]); // NOLINT
  }

#endif

  // We have to check which instance extensions of our wishlist are available on the current system!
  // Add requested instance extensions to wishlist.
  for (const auto& requested_instance_extension : m_requested_extensions)
  {
    instance_extension_wishlist.push_back(requested_instance_extension.c_str());
  }

  std::vector<const char*> enabled_instance_extensions{};

  spdlog::trace("List of enabled instance extensions:");

  // Enumerate extensions once for efficiency
  std::vector<vk::ExtensionProperties> available_extensions =
    vk::enumerateInstanceExtensionProperties();

  auto is_ext_available = [&](const std::string& ext_name) {
    return std::find_if(available_extensions.begin(), available_extensions.end(),
             [&](const vk::ExtensionProperties& ext) {
               return ext_name == ext.extensionName.data();
             }) != available_extensions.end();
  };

  // We are not checking for duplicated entries but this is no problem.
  for (const auto& instance_extension : instance_extension_wishlist)
  {
    if (is_ext_available(instance_extension))
    {
      spdlog::trace("   - {} ", instance_extension);
      enabled_instance_extensions.push_back(instance_extension);
    }
    else
    {
      spdlog::error(
        "Requested instance extension {} is not available on this system!", instance_extension);
    }
  }

  std::vector<const char*> instance_layers_wishlist{};

  spdlog::trace("Instance layer wishlist:");

#ifdef VKWAVE_DEBUG
  // RenderDoc is a very useful open source graphics debugger for Vulkan and other APIs.
  // Not using it all the time during development is fine, but as soon as something crashes
  // you should enable it, take a snapshot and look up what's wrong.
  if (m_enable_renderdoc_layer)
  {
    spdlog::trace("   - VK_LAYER_RENDERDOC_Capture");
    instance_layers_wishlist.push_back("VK_LAYER_RENDERDOC_Capture");
  }

  // We can't stress enough how important it is to use validation layers during development!
  // Validation layers in Vulkan are in-depth error checks for the application's use of the API.
  // They check for a multitude of possible errors. They can be disabled easily for releases.
  // Understand that in contrary to other APIs, in Vulkan API the driver provides no error checks
  // for you! If you use Vulkan API incorrectly, your application will likely just crash.
  // To avoid this, you must use validation layers during development!
  if (m_enable_validation_layers)
  {
    spdlog::trace("   - VK_LAYER_KHRONOS_validation");
    instance_layers_wishlist.push_back("VK_LAYER_KHRONOS_validation");
  }

#endif

  // Add requested instance layers to wishlist.
  for (const auto& instance_layer : m_requested_layers)
  {
    instance_layers_wishlist.push_back(instance_layer.c_str());
  }

  std::vector<const char*> enabled_instance_layers{};

  spdlog::trace("List of enabled instance layers:");

  // Enumerate layers once for efficiency
  std::vector<vk::LayerProperties> available_layers = vk::enumerateInstanceLayerProperties();

  auto is_layer_available = [&](const std::string& layer_name) {
    return std::find_if(available_layers.begin(), available_layers.end(),
             [&](const vk::LayerProperties& layer) {
               return layer_name == layer.layerName.data();
             }) != available_layers.end();
  };

  // We have to check which instance layers of our wishlist are available on the current system!
  // We are not checking for duplicated entries but this is no problem.
  for (const auto& current_layer : instance_layers_wishlist)
  {
    if (is_layer_available(current_layer))
    {
      spdlog::trace("   - {}", current_layer);
      enabled_instance_layers.push_back(current_layer);
    }
    else
    {
#ifndef VKWAVE_DEBUG
      if (std::string(current_layer) == VK_EXT_DEBUG_MARKER_EXTENSION_NAME)
      {
        spdlog::error("You can't use command line argument -renderdoc in release mode");
      }
#else
      spdlog::trace("Requested instance layer {} is not available on this system!", current_layer);
#endif
    }
  }

  vk::InstanceCreateInfo instanceCreateInfo;
  instanceCreateInfo.setFlags(vk::InstanceCreateFlags());
  instanceCreateInfo.setPApplicationInfo(&applicationInfo);
  instanceCreateInfo.setPEnabledExtensionNames(enabled_instance_extensions);
  instanceCreateInfo.setPEnabledLayerNames(enabled_instance_layers);
  instanceCreateInfo.setEnabledLayerCount(static_cast<std::uint32_t>(enabled_instance_layers.size()));
  instanceCreateInfo.setEnabledExtensionCount(
    static_cast<std::uint32_t>(enabled_instance_extensions.size()));

  // Synchronization validation — a *feature* of VK_LAYER_KHRONOS_validation,
  // not on by default. Standard validation checks API/state correctness but not
  // GPU execution/memory hazards (RAW/WAR/WAW); this enables the layer to track
  // them and flag a missing or too-narrow barrier (it would have caught the
  // pbr->composite wait-stage bug). Only meaningful when the validation layer is
  // actually enabled, so gate on that. Must outlive createInstance() (pNext).
  const std::array enabled_validation_features{
    vk::ValidationFeatureEnableEXT::eSynchronizationValidation};
  vk::ValidationFeaturesEXT validation_features;
  const bool validation_layer_enabled =
    std::find_if(enabled_instance_layers.begin(), enabled_instance_layers.end(),
      [](const char* l) {
        return std::string("VK_LAYER_KHRONOS_validation") == l;
      }) != enabled_instance_layers.end();
  if (validation_layer_enabled)
  {
    spdlog::trace("   - synchronization validation feature");
    validation_features.setEnabledValidationFeatures(enabled_validation_features);
    instanceCreateInfo.setPNext(&validation_features);
  }

  if (const vk::Result result = vk::createInstance(&instanceCreateInfo, nullptr, &m_instance);
      result != vk::Result::eSuccess)
  {
    spdlog::trace("Bum. {}", vk::to_string(result));
    throw VulkanException("Failed to create Vulkan instance.", static_cast<VkResult>(result));
  }

  // Initialize default dispatcher with instance (for instance-level extension functions)
  VULKAN_HPP_DEFAULT_DISPATCHER.init(m_instance);

#ifdef VKWAVE_DEBUG
  // We cannot use this in release mode
  vk::DebugUtilsMessengerCreateInfoEXT createInfo{
    {},
    vk::DebugUtilsMessageSeverityFlagBitsEXT::eVerbose |
      vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning |
      vk::DebugUtilsMessageSeverityFlagBitsEXT::eError,
    vk::DebugUtilsMessageTypeFlagBitsEXT::eGeneral |
      vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation |
      vk::DebugUtilsMessageTypeFlagBitsEXT::ePerformance,
    debugCallback, nullptr};

  m_dldi = vk::detail::DispatchLoaderDynamic(m_instance, vkGetInstanceProcAddr);

  m_debugMessenger = m_instance.createDebugUtilsMessengerEXT(createInfo, nullptr, m_dldi);
#endif

  m_modified = false;
}

}
