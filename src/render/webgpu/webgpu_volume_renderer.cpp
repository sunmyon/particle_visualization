#ifdef VOLUME_RENDERING
#include "render/webgpu/webgpu_volume_renderer.h"
#include "render/volume_uniform.h"
#include "webgpu_shader_source.h"

#include <iostream>
#include <cstring>

namespace {
constexpr char fullscreen[] = R"(
  struct Vertex { @builtin(position) pos: vec4f, @location(0) uv: vec2f }
  @vertex fn main(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
    let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
    return vec4f(p * 2.0 - 1.0, 0, 1);
  }
  @vertex fn blit(@builtin(vertex_index) i: u32) -> Vertex {
    let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
    return Vertex(vec4f(p * 2.0 - 1.0, 0, 1), vec2f(p.x, 1.0-p.y));
  }
  @group(0) @binding(0) var image: texture_2d<f32>;
  @group(0) @binding(1) var linearSampler: sampler;
  @fragment fn sampleVolume(in: Vertex) -> @location(0) vec4f {
    return textureSample(image, linearSampler, in.uv);
  }
)";

} // namespace

void WebGPUVolumeRenderer::initPipeline()
{
  auto device = context_.device();
  auto vertex = CreateWebGPUShader(device, fullscreen);
  auto shader = CreateWebGPUGlslShader(device, webgpu_shader::volume, WGPUShaderStage_Fragment);
  WGPUBindGroupLayoutEntry entries[8]{};
  for (uint32_t i = 0; i < 8; ++i) {
    entries[i].binding = i;
    entries[i].visibility = WGPUShaderStage_Fragment;
    entries[i].buffer.type = i == 0 ? WGPUBufferBindingType_Uniform : WGPUBufferBindingType_ReadOnlyStorage;
  }
  WGPUBindGroupLayoutDescriptor bindings{};
  bindings.entries = entries;
  bindings.entryCount = 8;
  WebGPUBindLayout layout(wgpuDeviceCreateBindGroupLayout(device, &bindings));
  WGPUBindGroupLayout raw = layout;
  WGPUPipelineLayoutDescriptor layoutDesc{};
  layoutDesc.bindGroupLayoutCount = 1;
  layoutDesc.bindGroupLayouts = &raw;
  WebGPUHandle<WGPUPipelineLayout, wgpuPipelineLayoutRelease> pipelineLayout(
      wgpuDeviceCreatePipelineLayout(device, &layoutDesc));
  WGPUBlendState blend{};
  blend.color =
      blend.alpha = {WGPUBlendOperation_Add, WGPUBlendFactor_One, WGPUBlendFactor_OneMinusSrcAlpha};
  WGPUColorTargetState target{};
  target.format = context_.format();
  target.blend = &blend;
  target.writeMask = WGPUColorWriteMask_All;
  WGPUFragmentState fragment{};
  fragment.module = shader;
  fragment.entryPoint = "main";
  fragment.targets = &target;
  fragment.targetCount = 1;
  WGPUDepthStencilState depth{};
  depth.format = WGPUTextureFormat_Depth24Plus;
  depth.depthCompare = depth.stencilFront.compare = depth.stencilBack.compare = WGPUCompareFunction_Always;
  WGPURenderPipelineDescriptor desc{};
  desc.vertex.module = vertex;
  desc.vertex.entryPoint = "main";
  desc.fragment = &fragment;
  desc.depthStencil = &depth;
  desc.primitive.topology = WGPUPrimitiveTopology_TriangleList;
  desc.multisample.count = 1;
  desc.multisample.mask = UINT32_MAX;
  desc.layout = pipelineLayout;
  direct_.reset(wgpuDeviceCreateRenderPipeline(device, &desc));
  desc.depthStencil = nullptr;
  target.format = WGPUTextureFormat_RGBA16Float;
  target.blend = nullptr;
  cachedRay_.reset(wgpuDeviceCreateRenderPipeline(device, &desc));
  target.format = WGPUTextureFormat_RGBA32Float;
  statsRay_.reset(wgpuDeviceCreateRenderPipeline(device, &desc));

  target.format = context_.format();
  target.blend = &blend;
  desc.layout = nullptr;
  desc.depthStencil = &depth;
  desc.vertex.entryPoint = "blit";
  fragment.module = vertex;
  fragment.entryPoint = "sampleVolume";
  composite_.reset(wgpuDeviceCreateRenderPipeline(device, &desc));
  const auto usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst;
  uniforms_.reset(context_.makeBuffer(usage, sizeof(Uniform)));
  statsUniforms_.reset(context_.makeBuffer(usage, sizeof(Uniform)));
}

void WebGPUVolumeRenderer::uploadTree(const AdaptiveVolumeTree& tree, WGPUBuffer palette)
{
  const size_t bytes = tree.nodes.size() * sizeof(glm::vec4);
  if (bytes > context_.limits().maxStorageBufferBindingSize) {
    std::cerr << "WebGPU volume octree exceeds the storage binding limit.\n";
    return;
  }
  // The shader reads separate arrays. Pack one channel at a time to bound
  // the host staging allocation while replacing the tree.
  std::array<WebGPUBuffer, 6> arrays;
  auto upload = [&](size_t index, auto pack) {
    using V = decltype(pack(tree.nodes.front()));
    static_assert(sizeof(V) == 16);
    std::vector<V> data;
    data.reserve(tree.nodes.size());
    for (const auto& node : tree.nodes)
      data.push_back(pack(node));
    arrays[index].reset(context_.makeBuffer(WGPUBufferUsage_Storage, bytes, data.data()));
  };
  upload(0, [](const auto& n) { return glm::vec4(n.boundsMin, n.sigmaAvg); });
  upload(1, [](const auto& n) { return glm::vec4(n.boundsMax, n.sigmaMax); });
  for (int half = 0; half < 2; ++half) {
    const int i = half * 4;
    upload(2 + half, [i](const auto& n) {
      return glm::ivec4(n.child[i], n.child[i + 1], n.child[i + 2], n.child[i + 3]);
    });
    upload(4 + half, [i](const auto& n) {
      const auto& c = n.cornerSigma;
      return glm::vec4(c[i], c[i + 1], c[i + 2], c[i + 3]);
    });
  }
  WGPUBindGroupEntry entries[8]{};
  entries[0].buffer = uniforms_;
  entries[7].buffer = palette;
  for (size_t i = 0; i < arrays.size(); ++i)
    entries[i + 1].buffer = arrays[i];
  for (uint32_t i = 0; i < 8; ++i) {
    entries[i].binding = i;
    entries[i].size = wgpuBufferGetSize(entries[i].buffer);
  }
  WebGPUBindLayout layout(wgpuRenderPipelineGetBindGroupLayout(direct_, 0));
  WGPUBindGroupDescriptor group{};
  group.layout = layout;
  group.entryCount = 8;
  group.entries = entries;
  group_.reset(wgpuDeviceCreateBindGroup(context_.device(), &group));
  entries[0].buffer = statsUniforms_;
  statsGroup_.reset(wgpuDeviceCreateBindGroup(context_.device(), &group));
}

void WebGPUVolumeRenderer::resizeCache(int width, int height)
{
  WebGPUTexture texture(
      context_.makeTarget(width, height, WGPUTextureFormat_RGBA16Float, WGPUTextureUsage_TextureBinding));
  cacheView_.reset(wgpuTextureCreateView(texture, nullptr));
  WGPUSamplerDescriptor filter{};
  filter.addressModeU = filter.addressModeV = filter.addressModeW = WGPUAddressMode_ClampToEdge;
  filter.minFilter = filter.magFilter = WGPUFilterMode_Linear;
  filter.mipmapFilter = WGPUMipmapFilterMode_Nearest;
  filter.maxAnisotropy = 1;
  WebGPUHandle<WGPUSampler, wgpuSamplerRelease> sampler(wgpuDeviceCreateSampler(context_.device(), &filter));
  WGPUBindGroupEntry entries[2]{};
  entries[0].textureView = cacheView_;
  entries[1].binding = 1;
  entries[1].sampler = sampler;
  WebGPUBindLayout layout(wgpuRenderPipelineGetBindGroupLayout(composite_, 0));
  WGPUBindGroupDescriptor group{};
  group.layout = layout;
  group.entries = entries;
  group.entryCount = 2;
  compositeGroup_.reset(wgpuDeviceCreateBindGroup(context_.device(), &group));
  cacheWidth_ = width;
  cacheHeight_ = height;
  cached_.reset();
}

void WebGPUVolumeRenderer::rayPass(WGPUCommandEncoder encoder, WGPUTextureView view,
                                   WGPURenderPipeline pipeline, WGPUBindGroup group)
{
  WGPURenderPassColorAttachment color{};
  color.view = view;
  color.loadOp = WGPULoadOp_Clear;
  color.storeOp = WGPUStoreOp_Store;
  WGPURenderPassDescriptor desc{};
  desc.colorAttachments = &color;
  desc.colorAttachmentCount = 1;
  WebGPUHandle<WGPURenderPassEncoder, wgpuRenderPassEncoderRelease> pass(
      wgpuCommandEncoderBeginRenderPass(encoder, &desc));
  wgpuRenderPassEncoderSetPipeline(pass, pipeline);
  wgpuRenderPassEncoderSetBindGroup(pass, 0, group, 0, nullptr);
  wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
  wgpuRenderPassEncoderEnd(pass);
}

void WebGPUVolumeRenderer::draw(const RenderFrameState& frame, const RenderSceneData& scene,
                                WGPUBuffer palette, glm::uvec2 colormap)
{
  lastDraw_.reset();
  timing_ = {};
  const auto& tree = scene.volume;
  if (tree.root < 0 || size_t(tree.root) >= tree.nodes.size()) {
    group_.reset();
    statsGroup_.reset();
    cached_.reset();
    nodeCount_ = 0;
    return;
  }
  const auto& schedule = frame.runtime.scheduling;
  if (!frame.runtime.volume.show ||
      (schedule.responsiveInteraction && schedule.interactionActive && schedule.skipVolumeWhileInteracting))
    return;
  if (!direct_)
    initPipeline();
  if (version_ != scene.volumeVersion || nodeCount_ != tree.nodes.size()) {
    group_.reset();
    statsGroup_.reset();
    cached_.reset();
    version_ = scene.volumeVersion;
    nodeCount_ = tree.nodes.size();
    uploadTree(tree, palette);
  }
  if (!group_)
    return;
  const auto& vp = frame.viewport;
  Uniform uniform{BuildVolumeUniform(frame, tree.root),
                  glm::vec4(vp.x, vp.framebufferHeight - vp.y - vp.height, vp.width, vp.height)};
  uniform.ray.colorControl.z = colormap.x;
  uniform.ray.colorControl.w = colormap.y;
  lastDraw_ = uniform;
  auto pass = context_.pass();
  if (schedule.cacheVolumeFrames) {
    const float scale = std::clamp(schedule.volumeFrameCacheScale, 0.25f, 1.0f);
    const int width = std::max(1, int(std::ceil(vp.width * scale)));
    const int height = std::max(1, int(std::ceil(vp.height * scale)));
    if (cacheWidth_ != width || cacheHeight_ != height)
      resizeCache(width, height);
    uniform.viewport = {0, 0, width, height};
    uniform.ray.cameraForwardFocal.w *= scale;
    timing_.volumeCacheScale = scale;
    timing_.volumeCacheUsed = true;
    if (cached_ && std::memcmp(&*cached_, &uniform, sizeof(uniform)) == 0) {
      timing_.volumeCacheHit = true;
    } else {
      wgpuQueueWriteBuffer(context_.queue(), uniforms_, 0, &uniform, sizeof(uniform));
      WebGPUHandle<WGPUCommandEncoder, wgpuCommandEncoderRelease> encoder(
          wgpuDeviceCreateCommandEncoder(context_.device(), nullptr));
      rayPass(encoder, cacheView_, cachedRay_, group_);
      context_.submit(encoder);
      cached_ = uniform;
      timing_.volumeCacheUpdated = true;
    }
    wgpuRenderPassEncoderSetPipeline(pass, composite_);
    wgpuRenderPassEncoderSetBindGroup(pass, 0, compositeGroup_, 0, nullptr);
  } else {
    wgpuQueueWriteBuffer(context_.queue(), uniforms_, 0, &uniform, sizeof(uniform));
    wgpuRenderPassEncoderSetPipeline(pass, direct_);
    wgpuRenderPassEncoderSetBindGroup(pass, 0, group_, 0, nullptr);
  }
  wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
}

RenderBackendVolumeStats WebGPUVolumeRenderer::stats(int sampleStep)
{
  RenderBackendVolumeStats out;
  if (!lastDraw_)
    return out;
  Uniform uniform = *lastDraw_;
  sampleStep = std::max(sampleStep, 1);
  const int width = std::max(int(uniform.viewport.z) / sampleStep, 1);
  const int height = std::max(int(uniform.viewport.w) / sampleStep, 1);
  const uint32_t stride = (uint32_t(width) * 16u + 255u) & ~255u;
  const uint64_t bytes = uint64_t(stride) * height;
  if (bytes > context_.limits().maxBufferSize)
    return out;
  uniform.ray.cameraForwardFocal.w *= height / uniform.viewport.w;
  uniform.ray.tfControl.w = 20;
  uniform.viewport = {0, 0, width, height};
  wgpuQueueWriteBuffer(context_.queue(), statsUniforms_, 0, &uniform, sizeof(uniform));
  WebGPUTexture texture(
      context_.makeTarget(width, height, WGPUTextureFormat_RGBA32Float, WGPUTextureUsage_CopySrc));
  WebGPUView view(wgpuTextureCreateView(texture, nullptr));
  WebGPUBuffer staging(context_.makeBuffer(WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead, bytes));
  WebGPUHandle<WGPUCommandEncoder, wgpuCommandEncoderRelease> encoder(
      wgpuDeviceCreateCommandEncoder(context_.device(), nullptr));
  rayPass(encoder, view, statsRay_, statsGroup_);
  WGPUImageCopyTexture src{};
  src.texture = texture;
  WGPUImageCopyBuffer dst{};
  dst.buffer = staging;
  dst.layout.bytesPerRow = stride;
  dst.layout.rowsPerImage = height;
  const WGPUExtent3D size{uint32_t(width), uint32_t(height), 1};
  wgpuCommandEncoderCopyTextureToBuffer(encoder, &src, &dst, &size);
  context_.submit(encoder);
  bool mapped = false;
  wgpuBufferMapAsync(
      staging, WGPUMapMode_Read, 0, bytes,
      [](WGPUBufferMapAsyncStatus status, void* value) {
        *static_cast<bool*>(value) = status == WGPUBufferMapAsyncStatus_Success;
      },
      &mapped);
  wgpuDevicePoll(context_.device(), true, nullptr);
  if (!mapped)
    return out;
  const auto* data = static_cast<const float*>(wgpuBufferGetConstMappedRange(staging, 0, bytes));
  size_t hits = 0;
  for (int y = 0; y < height; ++y) {
    const auto* p = data + size_t(y) * (stride / sizeof(float));
    for (int x = 0; x < width; ++x, p += 4) {
      hits += p[0] > 0;
      out.nodeVisits += p[0];
      out.childHits += p[1];
      out.leafStops += p[2];
    }
  }
  wgpuBufferUnmap(staging);
  out.known = true;
  out.width = width;
  out.height = height;
  out.sampleStep = sampleStep;
  out.sampledRays = double(width) * height;
  out.rootHitFraction = hits / out.sampledRays;
  out.avgNodeVisitsPerRay = out.nodeVisits / out.sampledRays;
  out.avgChildHitsPerRay = out.childHits / out.sampledRays;
  out.avgLeafStopsPerRay = out.leafStops / out.sampledRays;
  return out;
}

void WebGPUVolumeRenderer::clear()
{
  lastDraw_.reset();
  cached_.reset();
  cacheWidth_ = cacheHeight_ = 0;
  group_.reset();
  statsGroup_.reset();
  compositeGroup_.reset();
  cacheView_.reset();
  uniforms_.reset();
  statsUniforms_.reset();
  direct_.reset();
  cachedRay_.reset();
  statsRay_.reset();
  composite_.reset();
  nodeCount_ = 0;
}
#endif
