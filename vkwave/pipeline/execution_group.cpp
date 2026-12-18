#include <vkwave/pipeline/execution_group.h>

#include <vkwave/core/commands.h>
#include <vkwave/core/device.h>
#include <vkwave/core/swapchain.h>
#include <vkwave/pipeline/framebuffer.h>
#include <vkwave/pipeline/pipeline.h>
#include <vkwave/pipeline/shader_compiler.h>

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <cassert>

namespace vkwave
{

static vk::BufferUsageFlags usage_for_descriptor_type(vk::DescriptorType type)
{
  switch (type)
  {
  case vk::DescriptorType::eUniformBuffer:
  case vk::DescriptorType::eUniformBufferDynamic:
    return vk::BufferUsageFlagBits::eUniformBuffer;
  case vk::DescriptorType::eStorageBuffer:
  case vk::DescriptorType::eStorageBufferDynamic:
    return vk::BufferUsageFlagBits::eStorageBuffer;
  default:
    assert(false && "unsupported descriptor type for auto-buffer");
    return {};
  }
}

ExecutionGroup::ExecutionGroup(
  const Device& device, const std::string& name,
  const PipelineSpec& spec, vk::Format swapchain_format,
  bool debug)
  : SubmissionGroup(device, name, debug)
  , m_depth_enabled(spec.depth_test)
  , m_depth_format(spec.depth_format)
  , m_msaa_samples(spec.msaa_samples)
  , m_color_format(swapchain_format)
{
  // Compile shaders
  auto compiler = ShaderCompiler::get();
  assert(compiler && "ShaderCompiler not created — call ShaderCompiler::create() first");
  auto vert = compiler->compile(spec.vertex_shader, vk::ShaderStageFlagBits::eVertex);
  auto frag = compiler->compile(spec.fragment_shader, vk::ShaderStageFlagBits::eFragment);

  // Reflect layout
  ShaderReflection reflection;
  reflection.set_debug(compiler->debug_info());
  reflection.add_stage(vert.spirv, vk::ShaderStageFlagBits::eVertex);
  reflection.add_stage(frag.spirv, vk::ShaderStageFlagBits::eFragment);
  reflection.finalize();

  // Store reflected descriptor set info for auto-creating UBOs later
  m_reflected_sets = reflection.descriptor_set_infos();

  // Register buffer specs for each UBO binding with blockSize > 0.
  // Storage buffers are intentionally excluded: they are managed manually
  // (single immutable instance, written via write_buffer_descriptor) rather
  // than ring-buffered per slot. Auto-buffers also assume the set's descriptor
  // count equals the ring depth, which doesn't hold for singleton SSBO sets.
  for (auto& set_info : m_reflected_sets)
  {
    for (auto& b : set_info.bindings)
    {
      if (b.blockSize > 0 && b.type != vk::DescriptorType::eStorageBuffer)
      {
        BufferHandle handle = m_buffer_specs.size();
        m_buffer_specs.push_back({
          fmt::format("set{}_binding{}", set_info.set, b.binding),
          b.blockSize,
          usage_for_descriptor_type(b.type),
          vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent
        });
        m_binding_to_handle[{ set_info.set, b.binding }] = handle;
      }
    }
  }

  auto d = device.device();
  auto vert_mod = ShaderCompiler::create_module(d, vert.spirv);
  auto frag_mod = ShaderCompiler::create_module(d, frag.spirv);

  // Build GraphicsPipelineInBundle from PipelineSpec + reflection
  GraphicsPipelineInBundle bundle_in{};
  bundle_in.device = d;
  bundle_in.swapchainExtent = vk::Extent2D{ 1, 1 }; // viewport/scissor are dynamic state
  bundle_in.swapchainImageFormat = swapchain_format;
  bundle_in.backfaceCulling = spec.backface_culling;
  bundle_in.wireframe = spec.wireframe;
  bundle_in.depthTestEnabled = spec.depth_test;
  bundle_in.depthWriteEnabled = spec.depth_write;
  bundle_in.depthFormat = spec.depth_format;
  bundle_in.blendEnabled = spec.blend;
  bundle_in.dynamicCullMode = spec.dynamic_cull_mode;
  bundle_in.dynamicDepthWrite = spec.dynamic_depth_write;
  bundle_in.msaaSamples = spec.msaa_samples;
  bundle_in.vertexModule = vert_mod;
  bundle_in.fragmentModule = frag_mod;
  bundle_in.reflection = &reflection;
  bundle_in.vertexBindings = spec.vertex_bindings;
  bundle_in.vertexAttributes = spec.vertex_attributes;
  bundle_in.existingRenderPass = spec.existing_renderpass;

  auto bundle_out = create_graphics_pipeline(bundle_in, debug);
  m_pipeline = bundle_out.pipeline;
  m_layout = bundle_out.layout;
  m_renderpass = bundle_out.renderpass;
  m_owns_renderpass = !spec.existing_renderpass;
  m_descriptor_layouts = std::move(bundle_out.descriptorSetLayouts);

  // Destroy shader modules (no longer needed after pipeline creation)
  d.destroyShaderModule(vert_mod);
  d.destroyShaderModule(frag_mod);

  // Default clear values (attachment order matches render pass)
  // No MSAA: [color, depth]
  // MSAA:    [msaa_color, depth, resolve]
  {
    const bool msaa = m_msaa_samples != vk::SampleCountFlagBits::e1;
    uint32_t n = 1; // color
    if (m_depth_enabled) ++n; // depth
    if (msaa) ++n; // resolve
    m_clear_values.resize(n);

    m_clear_values[0].color = std::array<float, 4>{ 0.1f, 0.1f, 0.1f, 1.0f };
    if (m_depth_enabled)
      m_clear_values[1].depthStencil = vk::ClearDepthStencilValue{ 1.0f, 0 };
    if (msaa)
      m_clear_values[n - 1].color = std::array<float, 4>{ 0.0f, 0.0f, 0.0f, 1.0f };
  }

  spdlog::debug("ExecutionGroup '{}': pipeline created, {} auto-buffered bindings",
    name, m_binding_to_handle.size());
}

ExecutionGroup::~ExecutionGroup()
{
  // Frame resources must be destroyed before pipeline state,
  // because framebuffers reference the renderpass.
  destroy_frame_resources();

  auto d = m_device.device();
  if (m_pipeline)
    d.destroyPipeline(m_pipeline);
  if (m_layout)
    d.destroyPipelineLayout(m_layout);
  if (m_renderpass && m_owns_renderpass)
    d.destroyRenderPass(m_renderpass);
  for (auto layout : m_descriptor_layouts)
    d.destroyDescriptorSetLayout(layout);
}

void ExecutionGroup::set_clear_values(std::vector<vk::ClearValue> values)
{
  m_clear_values = std::move(values);
}

void ExecutionGroup::set_color_views(std::vector<vk::ImageView> views)
{
  m_color_views = std::move(views);
}

void ExecutionGroup::set_color_attachment(
  const FrameResourcePool& pool, FrameResourcePool::ColorHandle handle)
{
  m_color_pool = &pool;
  m_color_handle = handle;
}

void ExecutionGroup::set_depth_attachment(
  const FrameResourcePool& pool, FrameResourcePool::DepthHandle handle)
{
  m_depth_pool = &pool;
  m_depth_handle = handle;
}

void ExecutionGroup::set_msaa_color_source(const ExecutionGroup* source)
{
  m_msaa_source = source;
}

vk::ImageView ExecutionGroup::msaa_view(uint32_t slot) const
{
  assert(slot < m_msaa_images.size() && "msaa_view: slot out of range");
  return m_msaa_images[slot].image_view();
}

void ExecutionGroup::create_frame_resources(
  const Swapchain& swapchain, uint32_t count)
{
  // Base class creates command pools/buffers, present semaphores, timeline tracking
  SubmissionGroup::create_frame_resources(swapchain, count);

  create_frame_resources_internal(swapchain.extent(), count,
    m_color_views.empty() ? swapchain.image_views() : m_color_views);
}

void ExecutionGroup::create_frame_resources(vk::Extent2D extent, uint32_t count)
{
  // For offscreen groups: create base resources without swapchain
  SubmissionGroup::create_frame_resources_offscreen(extent, count);

  // Prefer a graph-owned pool color resource (resolved per slot); fall back to
  // explicitly-set color views.
  std::vector<vk::ImageView> color_views;
  if (m_color_pool)
  {
    color_views.reserve(count);
    for (uint32_t i = 0; i < count; ++i)
      color_views.push_back(m_color_pool->color_view(m_color_handle, i));
  }
  else
  {
    color_views = m_color_views;
  }

  create_frame_resources_internal(extent, count, color_views);
}

void ExecutionGroup::create_frame_resources_internal(
  vk::Extent2D extent, uint32_t count,
  const std::vector<vk::ImageView>& color_views)
{
  const bool msaa = m_msaa_samples != vk::SampleCountFlagBits::e1;

  // Depth: prefer a graph-owned pool depth (per slot); otherwise create an
  // owned single depth buffer (legacy path for groups without a pool depth).
  if (m_depth_enabled && !m_depth_pool)
  {
    m_depth_buffer = std::make_unique<DepthStencilAttachment>(
      m_device, m_depth_format, extent, m_msaa_samples);
  }

  // Create per-slot MSAA color images (transient render targets that resolve
  // into color_views) — unless another group's images are shared via
  // set_msaa_color_source().
  if (msaa && !m_msaa_source)
  {
    m_msaa_images.clear();
    m_msaa_images.reserve(count);
    for (uint32_t i = 0; i < count; ++i)
    {
      m_msaa_images.emplace_back(m_device, m_color_format, extent,
        vk::ImageUsageFlagBits::eColorAttachment,
        fmt::format("{}_msaa_{}", m_name, i), m_msaa_samples);
    }
  }

  // Create framebuffers
  // Attachment order matches make_scene_renderpass():
  //   MSAA:     [msaa_color, depth, resolve]
  //   No MSAA:  [color, depth]
  for (uint32_t i = 0; i < count; ++i)
  {
    // Per-slot depth from the pool when set, else the single owned buffer.
    vk::ImageView depth_view = VK_NULL_HANDLE;
    if (m_depth_pool)
      depth_view = m_depth_pool->depth_view(m_depth_handle, i);
    else if (m_depth_buffer)
      depth_view = m_depth_buffer->combined_view();

    std::vector<vk::ImageView> attachments;
    if (msaa)
    {
      attachments.push_back(m_msaa_source
        ? m_msaa_source->msaa_view(i)
        : m_msaa_images[i].image_view());                    // attachment 0: MSAA color
      if (depth_view)
        attachments.push_back(depth_view);                   // attachment 1: depth
      attachments.push_back(color_views[i]);                 // attachment 2: resolve target
    }
    else
    {
      attachments.push_back(color_views[i]);                 // attachment 0: color
      if (depth_view)
        attachments.push_back(depth_view);                   // attachment 1: depth
    }

    vk::FramebufferCreateInfo fb_info{};
    fb_info.renderPass = m_renderpass;
    fb_info.attachmentCount = static_cast<uint32_t>(attachments.size());
    fb_info.pAttachments = attachments.data();
    fb_info.width = extent.width;
    fb_info.height = extent.height;
    fb_info.layers = 1;

    m_frames[i].framebuffer = m_device.device().createFramebuffer(fb_info);
  }

  // Allocate ring-buffered managed buffers (specs populated from reflection in constructor)
  m_buffers.resize(m_buffer_specs.size());
  for (size_t h = 0; h < m_buffer_specs.size(); ++h)
  {
    auto& spec = m_buffer_specs[h];
    m_buffers[h].clear();
    m_buffers[h].reserve(count);
    for (uint32_t i = 0; i < count; ++i)
    {
      m_buffers[h].push_back(std::make_unique<Buffer>(
        m_device, fmt::format("{}_{}_{}", m_name, spec.name, i),
        spec.size, spec.usage, spec.properties));
    }
  }

  // Create descriptor pool and sets if layouts were provided
  if (!m_descriptor_layouts.empty())
  {
    const auto num_sets = static_cast<uint32_t>(m_descriptor_layouts.size());

    // Resolve set counts: ring-buffered (= count) for any set not overridden.
    // 0 in m_set_counts means "not explicitly set". Resolve into a local copy —
    // m_set_counts must keep its zeros, or the count of this build would stick
    // when the ring depth changes (a swapchain recreated with another number
    // of images), leaving the later slots without a descriptor set.
    std::vector<uint32_t> set_counts(m_set_counts);
    set_counts.resize(num_sets, 0);
    for (auto& c : set_counts)
      if (c == 0) c = count;

    // Compute pool sizes: each binding type × that set's allocation count
    uint32_t total_sets = 0;
    std::vector<vk::DescriptorPoolSize> pool_sizes;
    for (auto& set_info : m_reflected_sets)
    {
      uint32_t set_count = (set_info.set < num_sets) ? set_counts[set_info.set] : count;
      total_sets += set_count;
      for (auto& b : set_info.bindings)
        pool_sizes.push_back({ b.type, set_count });
    }

    if (!pool_sizes.empty())
    {
      vk::DescriptorPoolCreateInfo pool_info{};
      pool_info.maxSets = total_sets;
      pool_info.poolSizeCount = static_cast<uint32_t>(pool_sizes.size());
      pool_info.pPoolSizes = pool_sizes.data();

      m_descriptor_pool = m_device.device().createDescriptorPool(pool_info);

      // Allocate descriptor sets per set index with each set's own count
      m_descriptor_sets.resize(num_sets);
      for (uint32_t s = 0; s < num_sets; ++s)
      {
        uint32_t n = set_counts[s];
        std::vector<vk::DescriptorSetLayout> alloc_layouts(n, m_descriptor_layouts[s]);

        vk::DescriptorSetAllocateInfo alloc_info{};
        alloc_info.descriptorPool = m_descriptor_pool;
        alloc_info.descriptorSetCount = n;
        alloc_info.pSetLayouts = alloc_layouts.data();

        m_descriptor_sets[s] = m_device.device().allocateDescriptorSets(alloc_info);
      }

      // Write UBO/SSBO buffer descriptors to sets that contain buffer bindings.
      // Buffers are ring-buffered by slot, so the set's allocation count must
      // match `count` for the buffer index to make sense.
      for (auto& [key, handle] : m_binding_to_handle)
      {
        uint32_t s = key.first;
        if (s >= num_sets) continue;
        assert(set_counts[s] == count &&
          "set with auto-created buffers must have allocation count == ring-buffer count");

        // Find the descriptor type
        vk::DescriptorType dtype = vk::DescriptorType::eUniformBuffer;
        for (auto& set_info : m_reflected_sets)
        {
          if (set_info.set != s) continue;
          for (auto& b : set_info.bindings)
          {
            if (b.binding == key.second)
            {
              dtype = b.type;
              break;
            }
          }
        }

        for (uint32_t i = 0; i < count; ++i)
        {
          auto& buf = *m_buffers[handle][i];
          vk::DescriptorBufferInfo buffer_info{ buf.buffer(), 0, buf.size() };

          vk::WriteDescriptorSet write{};
          write.dstSet = m_descriptor_sets[s][i];
          write.dstBinding = key.second;
          write.dstArrayElement = 0;
          write.descriptorCount = 1;
          write.descriptorType = dtype;
          write.pBufferInfo = &buffer_info;

          m_device.device().updateDescriptorSets(write, {});
        }
      }
    }
  }
}

void ExecutionGroup::destroy_frame_resources()
{
  // Destroy ExecutionGroup-specific resources first
  if (m_descriptor_pool)
  {
    m_device.device().destroyDescriptorPool(m_descriptor_pool);
    m_descriptor_pool = VK_NULL_HANDLE;
  }
  for (auto& group : m_descriptor_sets)
    group.clear();
  m_descriptor_sets.clear();
  m_buffers.clear();
  m_msaa_images.clear();
  m_depth_buffer.reset();

  // Then base class destroys command pools, present semaphores, timeline tracking
  SubmissionGroup::destroy_frame_resources();
}

void ExecutionGroup::set_descriptor_count(uint32_t set_index, uint32_t n)
{
  if (m_set_counts.size() <= set_index)
    m_set_counts.resize(set_index + 1, 0);
  m_set_counts[set_index] = n;
}

void ExecutionGroup::write_image_descriptor(
  uint32_t set, uint32_t binding,
  vk::ImageView view, vk::Sampler sampler, vk::ImageLayout layout)
{
  assert(set < m_descriptor_sets.size() && "set index out of range");

  for (size_t i = 0; i < m_descriptor_sets[set].size(); ++i)
  {
    vk::DescriptorImageInfo image_info{};
    image_info.sampler = sampler;
    image_info.imageView = view;
    image_info.imageLayout = layout;

    vk::WriteDescriptorSet write{};
    write.dstSet = m_descriptor_sets[set][i];
    write.dstBinding = binding;
    write.dstArrayElement = 0;
    write.descriptorCount = 1;
    write.descriptorType = vk::DescriptorType::eCombinedImageSampler;
    write.pImageInfo = &image_info;

    m_device.device().updateDescriptorSets(write, {});
  }
}

void ExecutionGroup::write_image_descriptor(
  uint32_t set, uint32_t binding, uint32_t index,
  vk::ImageView view, vk::Sampler sampler, vk::ImageLayout layout)
{
  assert(set < m_descriptor_sets.size() && "set index out of range");
  assert(index < m_descriptor_sets[set].size() && "index out of range");

  vk::DescriptorImageInfo image_info{};
  image_info.sampler = sampler;
  image_info.imageView = view;
  image_info.imageLayout = layout;

  vk::WriteDescriptorSet write{};
  write.dstSet = m_descriptor_sets[set][index];
  write.dstBinding = binding;
  write.dstArrayElement = 0;
  write.descriptorCount = 1;
  write.descriptorType = vk::DescriptorType::eCombinedImageSampler;
  write.pImageInfo = &image_info;

  m_device.device().updateDescriptorSets(write, {});
}

uint32_t ExecutionGroup::binding_index(uint32_t set, const std::string& name) const
{
  for (auto& set_info : m_reflected_sets)
  {
    if (set_info.set != set) continue;
    for (auto& b : set_info.bindings)
    {
      if (b.name == name)
        return b.binding;
    }
  }
  throw std::runtime_error(
    "Descriptor binding '" + name + "' not found in set " + std::to_string(set));
}

void ExecutionGroup::write_buffer_descriptor(
  uint32_t set, uint32_t binding, vk::Buffer buf, vk::DeviceSize size,
  vk::DescriptorType type)
{
  assert(set < m_descriptor_sets.size() && "set index out of range");

  for (size_t i = 0; i < m_descriptor_sets[set].size(); ++i)
  {
    vk::DescriptorBufferInfo buffer_info{ buf, 0, size };

    vk::WriteDescriptorSet write{};
    write.dstSet = m_descriptor_sets[set][i];
    write.dstBinding = binding;
    write.dstArrayElement = 0;
    write.descriptorCount = 1;
    write.descriptorType = type;
    write.pBufferInfo = &buffer_info;

    m_device.device().updateDescriptorSets(write, {});
  }
}

void ExecutionGroup::write_buffer_descriptor(
  uint32_t set, const std::string& name, vk::Buffer buf, vk::DeviceSize size,
  vk::DescriptorType type)
{
  write_buffer_descriptor(set, binding_index(set, name), buf, size, type);
}

void ExecutionGroup::write_image_descriptor(
  uint32_t set, const std::string& name,
  vk::ImageView view, vk::Sampler sampler, vk::ImageLayout layout)
{
  write_image_descriptor(set, binding_index(set, name), view, sampler, layout);
}

void ExecutionGroup::write_image_descriptor(
  uint32_t set, const std::string& name, uint32_t slot,
  vk::ImageView view, vk::Sampler sampler, vk::ImageLayout layout)
{
  write_image_descriptor(set, binding_index(set, name), slot, view, sampler, layout);
}

void ExecutionGroup::record_commands(
  vk::CommandBuffer cmd, uint32_t slot_index, FrameResources& frame)
{
  // Begin render pass
  vk::RenderPassBeginInfo rp_info{};
  rp_info.renderPass = m_renderpass;
  rp_info.framebuffer = frame.framebuffer;
  rp_info.renderArea.extent = m_extent;
  rp_info.clearValueCount = static_cast<uint32_t>(m_clear_values.size());
  rp_info.pClearValues = m_clear_values.data();

  cmd.beginRenderPass(rp_info, vk::SubpassContents::eInline);

  // Record pass commands
  m_record_fn(cmd, slot_index);

  cmd.endRenderPass();
}

Buffer& ExecutionGroup::buffer(BufferHandle handle)
{
  assert(handle < m_buffers.size() && "invalid BufferHandle");
  assert(m_current_slot < m_buffers[handle].size() && "buffer() called before create_frame_resources()");
  return *m_buffers[handle][m_current_slot];
}

Buffer& ExecutionGroup::buffer(BufferHandle handle, uint32_t slot)
{
  assert(handle < m_buffers.size() && "invalid BufferHandle");
  assert(slot < m_buffers[handle].size() && "slot out of range");
  return *m_buffers[handle][slot];
}

Buffer& ExecutionGroup::ubo(uint32_t set, uint32_t binding)
{
  auto it = m_binding_to_handle.find({ set, binding });
  assert(it != m_binding_to_handle.end() && "no auto-created buffer for this (set, binding)");
  return buffer(it->second);
}

Buffer& ExecutionGroup::ubo(uint32_t set, uint32_t binding, uint32_t slot)
{
  auto it = m_binding_to_handle.find({ set, binding });
  assert(it != m_binding_to_handle.end() && "no auto-created buffer for this (set, binding)");
  return buffer(it->second, slot);
}

vk::DescriptorSet ExecutionGroup::descriptor_set() const
{
  return descriptor_set(0, m_current_slot);
}

vk::DescriptorSet ExecutionGroup::descriptor_set(uint32_t slot) const
{
  return descriptor_set(0, slot);
}

vk::DescriptorSet ExecutionGroup::descriptor_set(uint32_t set_index, uint32_t i) const
{
  assert(set_index < m_descriptor_sets.size() && "set index out of range");
  assert(i < m_descriptor_sets[set_index].size() && "index out of range");
  return m_descriptor_sets[set_index][i];
}

} // namespace vkwave
