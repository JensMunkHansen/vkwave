#include "scene_pipeline.h"
#include "scene_data.h"
#include "engine.h"

#include <cmath>
#include <vector>

#include <vkwave/core/buffer.h>
#include <vkwave/core/device.h>
#include <vkwave/core/pbr_ubo.h>
#include <vkwave/core/swapchain.h>
#include <vkwave/pipeline/pipeline.h>
#include <vkwave/pipeline/pbr_pass.h>
#include <vkwave/pipeline/transmission_pass.h>
#include <vkwave/pipeline/composite_pass.h>

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

static constexpr bool kDebug =
#ifdef VKWAVE_DEBUG
  true;
#else
  false;
#endif

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

ScenePipeline::ScenePipeline(Engine& engine, SceneData& data,
                             vk::SampleCountFlagBits msaa)
  : msaa_samples(msaa)
  , m_engine(&engine)
{
  // Structure-independent render pass (created once, survives rebuilds):
  // composite (swapchain format, no MSAA). The transmission render pass is
  // sample-count-dependent, so it is (re)created in add_transmission_group().
  composite_renderpass = vkwave::make_composite_renderpass(
    engine.device->device(), engine.swapchain->image_format(), kDebug);

  // Create sampler (persistent across resize / rebuild)
  {
    vk::SamplerCreateInfo info{};
    info.magFilter = vk::Filter::eLinear;
    info.minFilter = vk::Filter::eLinear;
    info.addressModeU = vk::SamplerAddressMode::eClampToEdge;
    info.addressModeV = vk::SamplerAddressMode::eClampToEdge;
    info.addressModeW = vk::SamplerAddressMode::eClampToEdge;
    info.anisotropyEnable = VK_FALSE;
    info.unnormalizedCoordinates = VK_FALSE;
    info.mipmapMode = vk::SamplerMipmapMode::eLinear;
    hdr_sampler = engine.device->device().createSampler(info);
  }

  // ImGui overlay -- records into the composite group's command buffer. Survives
  // a structural rebuild (its framebuffers reference unchanged swapchain views).
  imgui = std::make_unique<vkwave::ImGuiOverlay>(
    engine.instance.instance(), *engine.device,
    engine.window, engine.swapchain->image_format(),
    engine.swapchain->image_count(), kDebug);

  // Build the scene graph (scene render pass, pool resources, groups, DAG,
  // descriptors), deciding the transmission pass in from the scene's materials.
  build_scene_graph(data);

  // Overlay framebuffers reference swapchain image views -- create after build
  imgui->create_frame_resources(*engine.swapchain, engine.swapchain->image_count());
}

void ScenePipeline::build_scene_graph(SceneData& data)
{
  auto& engine = *m_engine;
  auto dev = engine.device->device();
  auto& pool = engine.graph->resources();

  const bool has_glass = data.has_transmission();
  // The transmission pass runs at the scene's sample count: under MSAA it LOADs
  // the scene pass's stored multisampled color + depth, draws glass, and
  // re-resolves into the HDR (see make_transmission_renderpass).
  m_graph_has_transmission = has_glass;

  // (Re)create the scene render pass at the current MSAA. The transmission group
  // LOADs this depth, so the scene pass must STORE it (only when the group exists).
  if (scene_renderpass)
    dev.destroyRenderPass(scene_renderpass);
  scene_renderpass = vkwave::make_scene_renderpass(
    dev, kHdrFormat, kDepthFormat, kDebug, msaa_samples, m_graph_has_transmission);

  // Register the graph-owned, per-slot HDR target (eliminates the WAW hazard)
  // and depth buffer. Per-slot depth lets frames overlap on the GPU yet lets
  // same-frame passes (opaque + transmission) share one depth buffer.
  hdr_handle = pool.add_color("hdr_image", kHdrFormat,
    vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled
      | vk::ImageUsageFlagBits::eTransferSrc);
  depth_handle = pool.add_depth("scene_depth", kDepthFormat, msaa_samples);

  // Per-slot sampleable snapshot of the opaque HDR for the refraction pass to
  // read. Registered for any glass scene (single-sample, filled via copy:
  // eSampled | eTransferDst). Per-slot so it participates in cross-frame overlap.
  snapshot_handle.reset();
  if (has_glass)
  {
    snapshot_handle = pool.add_color("transmission_snapshot", kHdrFormat,
      vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst);
  }
  if (m_graph_has_transmission)
    spdlog::info("Scene has transmissive materials — transmission pass enabled");

  // PBR opaque group: renders to the graph-owned HDR target + depth.
  auto pbr_spec = vkwave::PBRPass::pipeline_spec();
  pbr_spec.existing_renderpass = scene_renderpass;
  pbr_spec.msaa_samples = msaa_samples;
  auto& pbr_grp = engine.graph->add_offscreen_group("pbr", pbr_spec, kHdrFormat, kDebug);
  pbr_grp.set_color_attachment(pool, hdr_handle);
  pbr_grp.set_depth_attachment(pool, depth_handle);
  //   Set 0: per-frame UBO (ring-buffered) -- default
  //   Set 1: per-material textures (count = number of materials)
  //   Set 2: per-scene IBL (count = 1)
  pbr_grp.set_descriptor_count(1, data.material_count());
  pbr_grp.set_descriptor_count(2, 1);

  // Transmission group: own pipeline + render pass + submission (Requirement #5).
  if (m_graph_has_transmission)
    add_transmission_group(data);

  // Composite present group: samples HDR, tonemaps, writes to swapchain.
  auto comp_spec = vkwave::CompositePass::pipeline_spec();
  comp_spec.existing_renderpass = composite_renderpass;
  auto& comp_grp = engine.graph->set_present_group(
    "composite", comp_spec, engine.swapchain->image_format(), kDebug);

  // Gate present based on present mode: FIFO is vsync'd, so always present;
  // non-FIFO gates at display refresh to avoid unnecessary acquire/present.
  auto pm = engine.swapchain->present_mode();
  bool fifo = (pm == vk::PresentModeKHR::eFifo || pm == vk::PresentModeKHR::eFifoRelaxed);
  if (fifo)
    comp_grp.set_gating(vkwave::GatingMode::always);
  else
  {
    float refresh = static_cast<float>(engine.window.refresh_rate());
    if (refresh > 0.0f)
      comp_grp.set_gating(vkwave::GatingMode::wall_clock, refresh);
  }

  // Pass-dependency DAG. Without glass: composite waits on pbr. With glass:
  // pbr -> transmission -> composite (transmission samples the opaque snapshot,
  // composite samples the HDR after glass is drawn into it).
  if (auto* tr = transmission_group())
  {
    tr->depends_on(pbr_grp);
    comp_grp.depends_on(*tr);
  }
  else
  {
    comp_grp.depends_on(pbr_grp);
  }

  engine.graph->build(*engine.swapchain);

  // Write descriptors (after build allocates descriptor sets). This also writes
  // the transmission group's material SSBO when present (see upload_material_buffer).
  write_pbr_descriptors(data);

  // HDR descriptor for composite (slot 0; the per-frame record callback rebinds
  // the correct slot each frame).
  comp_grp.write_image_descriptor(0, "hdrImage",
    pool.color_view(hdr_handle, 0), hdr_sampler);
}

void ScenePipeline::rebuild_graph(SceneData& data)
{
  // reset_structure() drains, tears down groups + pool registrations; then we
  // re-register and rebuild for the new scene structure.
  m_engine->graph->reset_structure();
  build_scene_graph(data);
}

ScenePipeline::~ScenePipeline()
{
  imgui.reset();

  auto dev = m_engine->device->device();
  if (hdr_sampler)
    dev.destroySampler(hdr_sampler);
  if (scene_renderpass)
    dev.destroyRenderPass(scene_renderpass);
  if (composite_renderpass)
    dev.destroyRenderPass(composite_renderpass);
  if (transmission_renderpass)
    dev.destroyRenderPass(transmission_renderpass);
}

// ---------------------------------------------------------------------------
// Descriptor writes
// ---------------------------------------------------------------------------

void ScenePipeline::write_pbr_descriptors(SceneData& data)
{
  auto tex_or = [](const std::unique_ptr<vkwave::Texture>& tex,
                   const std::unique_ptr<vkwave::Texture>& fallback)
    -> const vkwave::Texture&
  {
    return tex ? *tex : *fallback;
  };

  auto& group = pbr_group();
  const bool use_scene = data.has_multi_material();
  const uint32_t mat_count = data.material_count();

  // Set 1: per-material textures (one descriptor set per material)
  for (uint32_t m = 0; m < mat_count; ++m)
  {
    // Empty handle used as the "no texture" source for single-material models,
    // which have no clearcoat slots — tex_or() falls back appropriately.
    static const std::unique_ptr<vkwave::Texture> none;

    auto& mat_base  = use_scene ? data.gltf_scene.materials[m].baseColorTexture         : data.gltf_model.baseColorTexture;
    auto& mat_norm  = use_scene ? data.gltf_scene.materials[m].normalTexture            : data.gltf_model.normalTexture;
    auto& mat_mr    = use_scene ? data.gltf_scene.materials[m].metallicRoughnessTexture : data.gltf_model.metallicRoughnessTexture;
    auto& mat_emis  = use_scene ? data.gltf_scene.materials[m].emissiveTexture          : data.gltf_model.emissiveTexture;
    auto& mat_ao    = use_scene ? data.gltf_scene.materials[m].aoTexture                : data.gltf_model.aoTexture;
    auto& mat_cc    = use_scene ? data.gltf_scene.materials[m].clearcoatTexture          : none;
    auto& mat_ccr   = use_scene ? data.gltf_scene.materials[m].clearcoatRoughnessTexture : none;
    auto& mat_ccn   = use_scene ? data.gltf_scene.materials[m].clearcoatNormalTexture    : none;
    auto& mat_ani   = use_scene ? data.gltf_scene.materials[m].anisotropyTexture          : none;

    auto& base = tex_or(mat_base, data.fallback_white);
    group.write_image_descriptor(1, "baseColorTexture", m, base.image_view(), base.sampler());

    auto& norm = tex_or(mat_norm, data.fallback_normal);
    group.write_image_descriptor(1, "normalTexture", m, norm.image_view(), norm.sampler());

    auto& mr = tex_or(mat_mr, data.fallback_mr);
    group.write_image_descriptor(1, "metallicRoughnessTexture", m, mr.image_view(), mr.sampler());

    auto& emis = tex_or(mat_emis, data.fallback_black);
    group.write_image_descriptor(1, "emissiveTexture", m, emis.image_view(), emis.sampler());

    auto& ao = tex_or(mat_ao, data.fallback_white);
    group.write_image_descriptor(1, "aoTexture", m, ao.image_view(), ao.sampler());

    // Clear coat: white fallback => texture multiplier of 1.0 (factor-only path).
    auto& cc = tex_or(mat_cc, data.fallback_white);
    group.write_image_descriptor(1, "clearcoatTexture", m, cc.image_view(), cc.sampler());

    auto& ccr = tex_or(mat_ccr, data.fallback_white);
    group.write_image_descriptor(1, "clearcoatRoughnessTexture", m, ccr.image_view(), ccr.sampler());

    auto& ccn = tex_or(mat_ccn, data.fallback_normal);
    group.write_image_descriptor(1, "clearcoatNormalTexture", m, ccn.image_view(), ccn.sampler());

    // Anisotropy: gated by the AnisotropyMap flag, so fallback content is unused.
    auto& ani = tex_or(mat_ani, data.fallback_white);
    group.write_image_descriptor(1, "anisotropyTexture", m, ani.image_view(), ani.sampler());
  }

  // Set 2: per-scene IBL textures (single descriptor set)
  write_ibl_descriptors(data);

  // Set 2, binding 3: immutable per-material SSBO (shared across all frames)
  upload_material_buffer(data);
}

void ScenePipeline::upload_material_buffer(SceneData& data)
{
  // KHR_texture_transform → precomputed affine (matrix = T * R * S), packed as
  // mat2 (col0.xy, col1.xy) + offset (col2.xy). Matches the GLSL spec example.
  auto pack_xform = [](vkwave::GpuMaterial& gm, int slot, const vkwave::TexTransform& t) {
    const float c = std::cos(t.rotation), s = std::sin(t.rotation);
    glm::mat3 T(1, 0, 0, 0, 1, 0, t.offset.x, t.offset.y, 1);
    glm::mat3 R(c, s, 0, -s, c, 0, 0, 0, 1);
    glm::mat3 S(t.scale.x, 0, 0, 0, t.scale.y, 0, 0, 0, 1);
    glm::mat3 M = T * R * S;
    gm.texXform[2 * slot + 0] = glm::vec4(M[0][0], M[0][1], M[1][0], M[1][1]);
    gm.texXform[2 * slot + 1] = glm::vec4(M[2][0], M[2][1], 0.0f, 0.0f);
  };

  auto to_gpu = [&](const vkwave::SceneMaterial& m) {
    vkwave::GpuMaterial gm{};
    vkwave::set_identity_tex_xforms(gm);
    for (int s = 0; s < 9; ++s)
      pack_xform(gm, s, m.texXforms[s]);
    gm.baseColorFactor = m.baseColorFactor;
    gm.metallicFactor = m.metallicFactor;
    gm.roughnessFactor = m.roughnessFactor;
    gm.clearcoatFactor = m.clearcoatFactor;
    gm.clearcoatRoughnessFactor = m.clearcoatRoughnessFactor;
    gm.anisotropyStrength = m.anisotropyStrength;
    gm.anisotropyRotation = m.anisotropyRotation;
    gm.alphaCutoff = m.alphaCutoff;
    gm.alphaMode = static_cast<uint32_t>(m.alphaMode);
    gm.materialFlags = 0;
    if (m.hasClearcoatNormal)   gm.materialFlags |= vkwave::PbrFlags::ClearcoatNormalMap;
    if (m.hasAnisotropyTexture) gm.materialFlags |= vkwave::PbrFlags::AnisotropyMap;
    gm.uvSets = m.uvSets;
    gm.normalScale = m.normalScale;
    gm.transmissionFactor = m.transmissionFactor;
    gm.ior = m.ior;
    gm.thicknessFactor = m.thicknessFactor;
    gm.attenuation = glm::vec4(m.attenuationColor, m.attenuationDistance);
    return gm;
  };

  std::vector<vkwave::GpuMaterial> gpu_materials;
  if (data.has_multi_material())
  {
    gpu_materials.reserve(data.gltf_scene.materials.size());
    for (auto& m : data.gltf_scene.materials)
      gpu_materials.push_back(to_gpu(m));
  }
  else
  {
    // Single-material / cube fallback: one default material (white,
    // metallic=1, roughness=1) matching the legacy push-constant defaults.
    vkwave::GpuMaterial gm{};
    vkwave::set_identity_tex_xforms(gm);
    gpu_materials.push_back(gm);
  }

  const vk::DeviceSize bytes =
    gpu_materials.size() * sizeof(vkwave::GpuMaterial);

  // (Re)create the buffer only when missing or too small. Rebuild/resize paths
  // drain the GPU before calling this, so replacing the buffer here is safe.
  if (!material_buffer || material_buffer->size() < bytes)
  {
    material_buffer = std::make_unique<vkwave::Buffer>(
      *m_engine->device, "material_ssbo", bytes,
      vk::BufferUsageFlagBits::eStorageBuffer,
      vk::MemoryPropertyFlagBits::eHostVisible
        | vk::MemoryPropertyFlagBits::eHostCoherent);
  }
  material_buffer->update(gpu_materials.data(), bytes);

  // Singleton set 2, binding 3 — one descriptor shared by every frame.
  pbr_group().write_buffer_descriptor(2, 3, material_buffer->buffer(), bytes);

  // The transmission group has the same immutable SSBO at its own set 1, binding
  // 0 (compact layout), plus per-material transmission masks at set 2. Write both
  // when the glass pass is present.
  if (auto* tr = transmission_group())
  {
    tr->write_buffer_descriptor(1, 0, material_buffer->buffer(), bytes);
    // (set 1 binding 1 prefilterMap is written in write_ibl_descriptors, so an
    //  IBL switch refreshes it.)

    // Set 2: per-material transmission mask (white fallback => scalar factor).
    static const std::unique_ptr<vkwave::Texture> none;
    const bool use_scene = data.has_multi_material();
    for (uint32_t m = 0; m < data.material_count(); ++m)
    {
      auto& mask = use_scene ? data.gltf_scene.materials[m].transmissionTexture : none;
      auto& t = mask ? *mask : *data.fallback_white;
      tr->write_image_descriptor(2, "transmissionMask", m, t.image_view(), t.sampler());
    }
  }
}

void ScenePipeline::write_ibl_descriptors(SceneData& data)
{
  auto& group = pbr_group();
  group.write_image_descriptor(2, "brdfLUT",
    data.ibl->brdf_lut_view(), data.ibl->brdf_lut_sampler());
  group.write_image_descriptor(2, "irradianceMap",
    data.ibl->irradiance_view(), data.ibl->irradiance_sampler());
  group.write_image_descriptor(2, "prefilterMap",
    data.ibl->prefiltered_view(), data.ibl->prefiltered_sampler());

  // The transmission group reflects the same prefiltered env at its Fresnel rim
  // (set 1, binding 1). Refreshed here so an IBL switch updates the glass too.
  if (auto* tr = transmission_group())
    tr->write_image_descriptor(1, "prefilterMap",
      data.ibl->prefiltered_view(), data.ibl->prefiltered_sampler());
}

void ScenePipeline::rebuild_pbr_descriptors(SceneData& data)
{
  auto& grp = pbr_group();

  // Save extent before destroying (group resets to zero)
  const auto extent = grp.extent();

  const uint32_t os_depth = m_engine->graph->offscreen_depth();
  grp.destroy_frame_resources();
  grp.set_descriptor_count(1, data.material_count());
  grp.set_descriptor_count(2, 1);
  grp.create_frame_resources(extent, os_depth);

  // The transmission group also has per-material descriptors (set 2 mask), so it
  // must be rebuilt when the material set changes (glass -> glass model switch).
  if (auto* tr = transmission_group())
  {
    tr->destroy_frame_resources();
    tr->set_descriptor_count(1, 1);
    tr->set_descriptor_count(2, data.material_count());
    tr->create_frame_resources(extent, os_depth);
  }

  write_pbr_descriptors(data);
}

// ---------------------------------------------------------------------------
// MSAA rebuild
// ---------------------------------------------------------------------------

vkwave::ExecutionGroup& ScenePipeline::add_transmission_group(SceneData& data)
{
  auto& pool = m_engine->graph->resources();
  auto dev = m_engine->device->device();

  // The render pass is sample-count-dependent — recreate at the current MSAA.
  // Callers guarantee no live group references the old pass (initial build, or
  // the group was removed + graph drained before re-adding).
  if (transmission_renderpass)
    dev.destroyRenderPass(transmission_renderpass);
  transmission_renderpass = vkwave::make_transmission_renderpass(
    dev, kHdrFormat, kDepthFormat, kDebug, msaa_samples);

  auto tr_spec = vkwave::TransmissionPass::pipeline_spec();
  tr_spec.existing_renderpass = transmission_renderpass;
  tr_spec.msaa_samples = msaa_samples;
  auto& tr_grp = m_engine->graph->add_offscreen_group(
    "transmission", tr_spec, kHdrFormat, kDebug);
  tr_grp.set_color_attachment(pool, hdr_handle);   // resolve target (MSAA) / direct (e1)
  tr_grp.set_depth_attachment(pool, depth_handle); // depth-test vs opaque depth
  // Under MSAA, LOAD the pbr group's stored multisampled color instead of
  // creating an own scratch set (glass draws into the opaque samples).
  if (msaa_samples != vk::SampleCountFlagBits::e1)
    tr_grp.set_msaa_color_source(&pbr_group());
  tr_grp.set_descriptor_count(1, 1);               // set 1: singleton material SSBO
  tr_grp.set_descriptor_count(2, data.material_count()); // set 2: per-material mask
  return tr_grp;
}

void ScenePipeline::rebuild_for_msaa(vk::SampleCountFlagBits new_samples,
                                     SceneData& data)
{
  // INCREMENTAL path (must NOT route through the structural rebuild_graph — that
  // frees+reallocates every resource and 2x-peaks GPU memory, OOMing at
  // 8x/fullscreen). Replace only the pbr group + depth; keep HDR/composite/
  // semaphores. The transmission group's pipeline + render pass are baked at a
  // sample count, so it is dropped here and re-added at the new count in step 3.
  msaa_samples = new_samples;
  auto& graph = *m_engine->graph;
  auto& pool = graph.resources();
  const uint32_t os_depth = graph.offscreen_depth();
  const bool want_group = data.has_transmission();

  // 1. Drop the transmission group BEFORE the depth changes sample count (it
  //    shares that depth, and under MSAA also the pbr group's color scratch).
  if (m_graph_has_transmission)
  {
    graph.remove_last_offscreen_group();
    m_graph_has_transmission = false;
  }

  // 2. Rebuild the pbr group at the new sample count (the proven incremental
  //    path). storeDepth only when the transmission group will consume it.
  auto& old_pbr = pbr_group();
  const auto extent = old_pbr.extent();
  old_pbr.destroy_frame_resources();

  auto dev = m_engine->device->device();
  if (scene_renderpass)
    dev.destroyRenderPass(scene_renderpass);
  scene_renderpass = vkwave::make_scene_renderpass(
    dev, kHdrFormat, kDepthFormat, kDebug, msaa_samples, want_group);

  auto pbr_spec = vkwave::PBRPass::pipeline_spec();
  pbr_spec.existing_renderpass = scene_renderpass;
  pbr_spec.msaa_samples = msaa_samples;
  auto& new_pbr = graph.replace_offscreen_group(0, "pbr", pbr_spec, kHdrFormat, kDebug);
  new_pbr.set_color_attachment(pool, hdr_handle);

  // Depth must match the new MSAA: update + re-allocate the pool (the snapshot
  // stays single-sample; only the depth sample count changes).
  pool.set_depth_samples(depth_handle, msaa_samples);
  pool.recreate(*m_engine->device);
  new_pbr.set_depth_attachment(pool, depth_handle);
  new_pbr.set_descriptor_count(1, data.material_count());
  new_pbr.set_descriptor_count(2, 1);
  new_pbr.create_frame_resources(extent, os_depth);

  // 3. Re-add the transmission group at the new sample count (it references the
  //    new pbr group's MSAA scratch + the re-allocated depth).
  if (want_group)
  {
    auto& tr_grp = add_transmission_group(data);
    tr_grp.create_frame_resources(extent, os_depth);
    m_graph_has_transmission = true;
  }

  // 4. Re-wire the HDR descriptor + dependency DAG (the pool re-alloc gave fresh
  //    views; replace_offscreen_group made a new pbr group, dangling old edges).
  auto& comp = composite_group();
  comp.write_image_descriptor(0, "hdrImage", pool.color_view(hdr_handle, 0), hdr_sampler);
  comp.clear_dependencies();
  if (auto* tr = transmission_group())
  {
    tr->clear_dependencies();
    tr->depends_on(new_pbr);
    comp.depends_on(*tr);
  }
  else
  {
    comp.depends_on(new_pbr);
  }

  write_pbr_descriptors(data);
  spdlog::info("MSAA changed to {}x", static_cast<int>(msaa_samples));
}

// ---------------------------------------------------------------------------
// Resize
// ---------------------------------------------------------------------------

void ScenePipeline::resize(const vkwave::Swapchain& swapchain, SceneData& data)
{
  if (imgui)
  {
    imgui->set_window(m_engine->window);
    imgui->destroy_frame_resources();
    imgui->create_frame_resources(swapchain, swapchain.image_count());
  }

  // Update composite pass's HDR image descriptor after resize rebuilt everything
  composite_group().write_image_descriptor(
    0, "hdrImage", m_engine->graph->resources().color_view(hdr_handle, 0), hdr_sampler);

  // Re-write PBR texture descriptors (descriptor sets were recreated)
  write_pbr_descriptors(data);
}

// ---------------------------------------------------------------------------
// Group accessors
// ---------------------------------------------------------------------------

vkwave::ExecutionGroup& ScenePipeline::pbr_group()
{
  return static_cast<vkwave::ExecutionGroup&>(m_engine->graph->offscreen_group(0));
}

vkwave::ExecutionGroup& ScenePipeline::composite_group()
{
  return static_cast<vkwave::ExecutionGroup&>(m_engine->graph->present_group());
}

vkwave::ExecutionGroup* ScenePipeline::transmission_group()
{
  if (!m_graph_has_transmission)
    return nullptr;
  // Offscreen group order: 0 = pbr, 1 = transmission (added second).
  return static_cast<vkwave::ExecutionGroup*>(&m_engine->graph->offscreen_group(1));
}
