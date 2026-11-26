#include "platform/webgpu_context.h"
#include "image/rgb_image.h"
#include "projection/projection_map_ui_state.h"
#include "render/colormap_defs.h"
#include "render/render_system.h"
#include "render/scene_overlays.h"
#include "render/webgpu/webgpu_scene_renderer.h"
#include "render/webgpu/webgpu_particle_lod.h"

#ifdef VOLUME_RENDERING
#include "render/webgpu/webgpu_volume_renderer.h"
#endif

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <chrono>
#include <cstring>
#include <optional>
#include "render/webgpu/webgpu_particle_cache.h"

namespace {

// Each instance expands to a four-vertex strip. WebGPU point primitives
// cover a single pixel regardless of the requested particle diameter.
constexpr char particleShader[] = R"(
struct Visuals {
  mvp: mat4x4f,
  ranges: array<vec4f, 6>, // diameter, minimum, maximum, log scale
  maps: array<vec4u, 6>,   // palette offset, length, periodic, hidden
  viewport: vec4f, // framebuffer width, height, highlight pass
}
@group(0) @binding(0) var<uniform> visual: Visuals;
@group(0) @binding(1) var<storage, read> palette: array<vec4f>;

struct Varyings {
  @builtin(position) pos: vec4f,
  @location(0) local: vec2f,
  @location(1) color: vec3f,
}

fn particleVertex(pos: vec3f, flags: vec4u, value: f32, i: u32) -> Varyings {
  let kind = min(flags.x, 5u);
  let range = visual.ranges[kind];
  let map = visual.maps[kind];
  var clip = visual.mvp * vec4f(pos, 1);
  clip.z = (clip.z + clip.w) * 0.5;
  let corner = vec2f(f32(i & 1u), f32(i >> 1u)) * 2.0 - 1.0;
  let highlighted = visual.viewport.z != 0.0;
  let diameter = max(1.0, range.x * select(1.0, 1.35, highlighted));
  if (diameter == 1.0 && clip.w > 0.0) {
    let pixel = (clip.xy / clip.w * 0.5 + 0.5) * visual.viewport.xy;
    clip = vec4f(((floor(pixel) + 0.5) / visual.viewport.xy * 2.0 - 1.0) * clip.w, clip.zw);
  }
  var out: Varyings;
  out.pos = clip + vec4f(corner * diameter / visual.viewport.xy * clip.w, 0, 0);
  if (map.w != 0u || (visual.viewport.w != 0.0 && flags.y == 0u)) { out.pos = vec4f(2, 2, 2, 1); }
  out.local = corner;
  var scalar = value;
  if (range.w != 0.0) { scalar = log(max(value, 1e-30)) / log(10.0); }
  var t = 0.0;
  if (range.z > range.y) { t = (scalar - range.y) / (range.z - range.y); }
  t = select(clamp(t, 0.0, 1.0), fract(t), map.z != 0u);
  let x = t * f32(map.y - 1u);
  let lo = min(u32(x), map.y - 1u);
  let hi = min(lo + 1u, map.y - 1u);
  out.color = mix(palette[map.x + lo].rgb, palette[map.x + hi].rgb, fract(x));
  if (highlighted) { out.color = vec3f(1.0,0.9,0.2); }
  return out;
}

@vertex fn particle(@location(0) pos: vec3f, @location(1) flags: vec4u,
                    @location(2) value: f32, @builtin(vertex_index) i: u32) -> Varyings {
  return particleVertex(pos, flags, value, i);
}

struct LodParticle { x: f32, y: f32, z: f32, flags: u32, hsml: f32, value: f32 }
@group(1) @binding(0) var<storage,read> ordered: array<LodParticle>;
@group(1) @binding(1) var<storage,read> representatives: array<LodParticle>;

@vertex fn lodParticle(@location(0) run: vec2u, @builtin(vertex_index) vertex: u32) -> Varyings {
  let offset = vertex / 6u;
  if (offset >= max(1u,run.y)) {
    return Varyings(vec4f(2,2,2,1),vec2f(0),vec3f(0));
  }
  var p: LodParticle;
  if (run.y == 0u) { p = representatives[run.x]; }
  else { p = ordered[run.x+offset]; }
  var corners = array<u32,6>(0u,1u,2u,2u,1u,3u);
  let flags = vec4u(p.flags & 255u, (p.flags >> 8u) & 255u, 0u, 0u);
  return particleVertex(vec3f(p.x,p.y,p.z),flags,p.value,corners[vertex%6u]);
}

@fragment fn shade(in: Varyings) -> @location(0) vec4f {
  let r2 = dot(in.local, in.local);
  if (r2 > 1.0) { discard; }
  return vec4f(in.color, (1.0 - smoothstep(0.90, 1.0, r2)) * select(1.0,0.92,visual.viewport.z != 0.0));
}
)";

struct ParticleUniforms {
  glm::mat4 mvp;
  glm::vec4 ranges[kNumParticleTypes];
  glm::uvec4 maps[kNumParticleTypes];
  glm::vec4 viewport;
};
static_assert(sizeof(ParticleUniforms) == 272);

class WebGPURenderBackend final : public RenderBackend {
public:
  explicit WebGPURenderBackend(WebGPUContext& context) : context_(context) {}

  void init() override
  {
    const char* gpuLod = std::getenv("PARTICLE_VIS_GPU_PARTICLE_LOD");
    cache_ = std::make_unique<WebGPUParticleCache>(context_);
    geometry_ = std::make_unique<WebGPUSceneRenderer>(context_);
    WGPUShaderModuleWGSLDescriptor wgsl{};
    wgsl.chain.sType = WGPUSType_ShaderModuleWGSLDescriptor;
    wgsl.code = particleShader;
    WGPUShaderModuleDescriptor shaderDesc{};
    shaderDesc.nextInChain = &wgsl.chain;
    WebGPUHandle<WGPUShaderModule, wgpuShaderModuleRelease> shader(
        wgpuDeviceCreateShaderModule(context_.device(), &shaderDesc));

    WGPUVertexAttribute attrs[] = {
        {WGPUVertexFormat_Float32x3, offsetof(RenderParticle, pos), 0},
        {WGPUVertexFormat_Uint8x4, offsetof(RenderParticle, type), 1},
        {WGPUVertexFormat_Float32, offsetof(RenderParticle, val_show), 2},
    };
    WGPUVertexBufferLayout layout{};
    layout.arrayStride = sizeof(RenderParticle);
    layout.stepMode = WGPUVertexStepMode_Instance;
    layout.attributeCount = 3;
    layout.attributes = attrs;
    WGPUBlendState blend{};
    blend.color = {WGPUBlendOperation_Add, WGPUBlendFactor_SrcAlpha, WGPUBlendFactor_OneMinusSrcAlpha};
    blend.alpha = {WGPUBlendOperation_Add, WGPUBlendFactor_One, WGPUBlendFactor_OneMinusSrcAlpha};
    WGPUColorTargetState target{};
    target.format = context_.format();
    target.writeMask = WGPUColorWriteMask_All;
    target.blend = &blend;
    WGPUFragmentState fragment{};
    fragment.module = shader;
    fragment.entryPoint = "shade";
    fragment.targetCount = 1;
    fragment.targets = &target;
    WGPUDepthStencilState depth{};
    depth.format = WGPUTextureFormat_Depth24Plus;
    depth.depthWriteEnabled = true;
    depth.depthCompare = WGPUCompareFunction_Less;
    depth.stencilFront.compare = depth.stencilBack.compare = WGPUCompareFunction_Always;
    WGPURenderPipelineDescriptor desc{};
    desc.vertex.module = shader;
    desc.vertex.entryPoint = "particle";
    desc.vertex.buffers = &layout;
    desc.vertex.bufferCount = 1;
    desc.fragment = &fragment;
    desc.primitive.topology = WGPUPrimitiveTopology_TriangleStrip;
    desc.multisample.count = 1;
    desc.multisample.mask = UINT32_MAX;
    desc.depthStencil = &depth;
    auto bindings = [&](bool visuals) {
      WGPUBindGroupLayoutEntry entries[2]{};
      for (unsigned i = 0; i < 2; ++i) {
        entries[i].binding = i;
        entries[i].visibility = WGPUShaderStage_Vertex;
        entries[i].buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
      }
      if (visuals) {
        entries[0].visibility |= WGPUShaderStage_Fragment;
        entries[0].buffer.type = WGPUBufferBindingType_Uniform;
      }
      WGPUBindGroupLayoutDescriptor group{};
      group.entries = entries;
      group.entryCount = 2;
      return WebGPUBindLayout(wgpuDeviceCreateBindGroupLayout(context_.device(), &group));
    };
    auto renderLayout = [&](std::initializer_list<WGPUBindGroupLayout> groups) {
      WGPUPipelineLayoutDescriptor descriptor{};
      descriptor.bindGroupLayouts = groups.begin();
      descriptor.bindGroupLayoutCount = groups.size();
      return WebGPUHandle<WGPUPipelineLayout, wgpuPipelineLayoutRelease>(
          wgpuDeviceCreatePipelineLayout(context_.device(), &descriptor));
    };
    auto visuals = bindings(true);
    auto regularLayout = renderLayout({visuals});
    desc.layout = regularLayout;
    pipeline_.reset(wgpuDeviceCreateRenderPipeline(context_.device(), &desc));

    depth.depthWriteEnabled = false;
    depth.depthCompare = WGPUCompareFunction_LessEqual;
    stressPipeline_.reset(wgpuDeviceCreateRenderPipeline(context_.device(), &desc));

    if ((!gpuLod || std::strcmp(gpuLod, "0") != 0) &&
        context_.limits().maxStorageBuffersPerShaderStage >= 5) {
      auto storage = bindings(false);
      auto lodLayout = renderLayout({visuals, storage});
      WGPUVertexAttribute run{WGPUVertexFormat_Uint32x2, 0, 0};
      layout.arrayStride = sizeof(glm::uvec2);
      layout.attributeCount = 1;
      layout.attributes = &run;
      desc.layout = lodLayout;
      desc.vertex.entryPoint = "lodParticle";
      desc.primitive.topology = WGPUPrimitiveTopology_TriangleList;
      depth.depthWriteEnabled = true;
      depth.depthCompare = WGPUCompareFunction_Less;
      lodPipeline_.reset(wgpuDeviceCreateRenderPipeline(context_.device(), &desc));
      depth.depthWriteEnabled = false;
      depth.depthCompare = WGPUCompareFunction_LessEqual;
      lodStressPipeline_.reset(wgpuDeviceCreateRenderPipeline(context_.device(), &desc));
      lod_ = std::make_unique<WebGPUParticleLod>(context_, lodPipeline_);
    }

    // Upload the original control points once. Per-type uniforms select a
    // contiguous range for the shader to interpolate.
    std::vector<glm::vec4> colors;
    for (int i = 0; i < AvailableColormapCount(); ++i) {
      const auto& map = AvailableColormaps()[i];
      palettes_.emplace_back(colors.size(), map.count);
      for (int j = 0; j < map.count; ++j) {
        const float* rgb = map.data + j * 3;
        colors.emplace_back(rgb[0], rgb[1], rgb[2], 1.0f);
      }
    }
    const size_t paletteBytes = colors.size() * sizeof(colors[0]);
    palette_.reset(context_.makeBuffer(WGPUBufferUsage_Storage, paletteBytes, colors.data()));
    auto initLayer = [&](ParticleLayer& layer, WGPURenderPipeline pipeline) {
      layer.uniforms.reset(context_.makeBuffer(WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst,
                                               sizeof(ParticleUniforms), nullptr));
      WGPUBindGroupEntry entries[2]{};
      entries[0].buffer = layer.uniforms;
      entries[0].size = sizeof(ParticleUniforms);
      entries[1].binding = 1;
      entries[1].buffer = palette_;
      entries[1].size = paletteBytes;
      WebGPUHandle<WGPUBindGroupLayout, wgpuBindGroupLayoutRelease> bindings(
          wgpuRenderPipelineGetBindGroupLayout(pipeline, 0));
      WGPUBindGroupDescriptor group{};
      group.layout = bindings;
      group.entryCount = 2;
      group.entries = entries;
      layer.group.reset(wgpuDeviceCreateBindGroup(context_.device(), &group));
    };
    initLayer(particles_, pipeline_);
    initLayer(stress_, stressPipeline_);
  }

  void render(const RenderFrameState& frame, const RenderSceneData& scene) override
  {
    const auto& vp = frame.viewport;
    if (!frame.valid || !context_.pass() || vp.width <= 0 || vp.height <= 0)
      return;
    ParticleUniforms data{};
    data.mvp = frame.matrices.projection * frame.matrices.view * frame.matrices.model;
    data.viewport = glm::vec4(vp.width, vp.height, 0, 0);
    for (int i = 0; i < kNumParticleTypes; ++i) {
      const auto& cfg = frame.particleVisual.types[i];
      data.ranges[i] = {cfg.pointSize, cfg.colorMin, cfg.colorMax, cfg.useLogScale};
      const auto& palette = palettes_[std::clamp(cfg.colormapIndex, 0, int(palettes_.size()) - 1)];
      data.maps[i] = glm::uvec4(palette, cfg.periodicColorBar, cfg.hideParticles);
    }

    const auto& schedule = frame.runtime.scheduling;
    const bool requestLod = schedule.particleLod.mode == ParticleLodMode::Always ||
                            (schedule.interactionActive &&
                             (schedule.particleLod.mode == ParticleLodMode::WhileInteracting ||
                              (schedule.autoParticleLodOnSoftwareRenderer && context_.softwareAdapter())));
    if (lod_ && !scene.particleLodGpu.valid)
      lod_->clear();
    const auto start = std::chrono::steady_clock::now();
    gpuLodActive_ = requestLod && lod_ && scene.particleLodGpu.valid && lod_->prepare(frame, scene);
    if (gpuLodActive_ && !lod_->cacheHit()) {
      lodUpdateMs_ =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    }
    const bool useProxy = requestLod && !gpuLodActive_ && !scene.particleLodProxy.empty();
    const auto& particles = useProxy ? scene.particleLodProxy : scene.particles;
    const auto version = useProxy ? scene.particleLodVersion : scene.particlesVersion;
    auto upload = [&](ParticleLayer& layer, const std::vector<RenderParticle>& source,
                      RenderSceneVersion revision) {
      if (revision == layer.version && useProxy == layer.proxy)
        return false;
      layer.batches.clear();
      constexpr size_t batchLimit = 1024 * 1024;
      for (size_t start = 0; start < source.size(); start += batchLimit) {
        const auto count = uint32_t(std::min(batchLimit, source.size() - start));
        layer.batches.push_back(
            {WebGPUBuffer(context_.makeBuffer(WGPUBufferUsage_Vertex, count * sizeof(RenderParticle),
                                              source.data() + start)),
             count});
      }
      layer.version = revision;
      layer.proxy = useProxy;
      return true;
    };
    if (!gpuLodActive_) {
      if (upload(particles_, particles, version))
        cachedVisuals_.reset();
      upload(stress_, useProxy ? scene.particleLodStressProxy : scene.stressParticles,
             useProxy ? scene.particleLodVersion : scene.stressParticlesVersion);
    }
    auto pass = context_.pass();
    const int top = vp.framebufferHeight - vp.y - vp.height;
    wgpuRenderPassEncoderSetViewport(pass, vp.x, top, vp.width, vp.height, 0, 1);
    wgpuRenderPassEncoderSetScissorRect(pass, vp.x, top, vp.width, vp.height);
#ifdef VOLUME_RENDERING
    volume_.draw(frame, scene, palette_,
                 palettes_[std::clamp(frame.runtime.volume.colormapIndex, 0, int(palettes_.size()) - 1)]);
#endif
    auto drawParticles = [&](WGPURenderPassEncoder target, const ParticleLayer& layer,
                             WGPURenderPipeline pipeline) {
      wgpuQueueWriteBuffer(context_.queue(), layer.uniforms, 0, &data, sizeof(data));
      wgpuRenderPassEncoderSetPipeline(target, pipeline);
      wgpuRenderPassEncoderSetBindGroup(target, 0, layer.group, 0, nullptr);
      if (gpuLodActive_) {
        lod_->draw(target);
        return;
      }
      for (const auto& batch : layer.batches) {
        wgpuRenderPassEncoderSetVertexBuffer(target, 0, batch.buffer, 0,
                                             batch.count * sizeof(RenderParticle));
        wgpuRenderPassEncoderDraw(target, 4, batch.count, 0, 0);
      }
    };
    particleCacheHit_ = false;
    if (gpuLodActive_) {
      drawParticles(pass, particles_, lodPipeline_);
    } else if (!particles_.batches.empty()) {
      if (schedule.cacheParticleFrames && !schedule.interactionActive && !useProxy) {
        particleCacheHit_ = cachedVisuals_ && std::memcmp(&*cachedVisuals_, &data, sizeof(data)) == 0;
        if (!particleCacheHit_) {
          drawParticles(cache_->begin(vp.width, vp.height), particles_, pipeline_);
          cache_->finish();
          cachedVisuals_ = data;
        }
        cache_->composite();
      } else {
        drawParticles(pass, particles_, pipeline_);
      }
    }
    if (gpuLodActive_ ? !scene.stressParticles.empty() : !stress_.batches.empty()) {
      data.viewport.w = gpuLodActive_ ? 1.0f : 0.0f;
      data.viewport.z = 1;
      drawParticles(pass, stress_, gpuLodActive_ ? lodStressPipeline_ : stressPipeline_);
    }
    geometry_->draw(frame, scene);
    DrawParticleSceneOverlays(frame);
  }

  void updateProjectionPreview(const RgbImage& image) override
  {
    if (!image.valid() || uint32_t(image.width) > context_.limits().maxTextureDimension2D ||
        uint32_t(image.height) > context_.limits().maxTextureDimension2D) {
      clearPreview();
      return;
    }
    const bool resize = !previewView_ || image.width != preview_.width || image.height != preview_.height;
    if (!resize && image.version == preview_.version)
      return;
    const WGPUExtent3D extent{uint32_t(image.width), uint32_t(image.height), 1};
    if (resize) {
      clearPreview();
      WGPUTextureDescriptor desc{};
      desc.format = WGPUTextureFormat_RGBA8Unorm;
      desc.dimension = WGPUTextureDimension_2D;
      desc.size = extent;
      desc.sampleCount = desc.mipLevelCount = 1;
      desc.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
      previewTexture_.reset(wgpuDeviceCreateTexture(context_.device(), &desc));
      previewView_.reset(wgpuTextureCreateView(previewTexture_, nullptr));
    }
    const size_t count = size_t(image.width) * image.height;
    std::vector<uint8_t> rgba(count * 4, 255);
    for (size_t i = 0; i < count; ++i)
      std::copy_n(image.rgb.data() + i * 3, 3, rgba.data() + i * 4);
    WGPUImageCopyTexture dst{};
    dst.texture = previewTexture_;
    WGPUTextureDataLayout layout{};
    layout.bytesPerRow = extent.width * 4;
    layout.rowsPerImage = extent.height;
    wgpuQueueWriteTexture(context_.queue(), &dst, rgba.data(), rgba.size(), &layout, &extent);
    preview_ = {previewView_, image.width, image.height, image.version, true};
  }

  ProjectionPreviewUIState makeProjectionPreviewUIState() const override { return preview_; }

  RenderBackendCapabilities capabilities() const override
  {
    RenderBackendCapabilities caps;
    caps.projectionPreview = caps.velocityField = caps.instancedObjects = caps.lines = caps.polyhedra = true;
#ifdef ISO_CONTOUR
    caps.isoContour = true;
#endif
    caps.particleGpuLod = bool(lod_);
    caps.particleFrameCache = caps.particles = caps.particleLod = caps.gizmos = caps.colorbar = true;
#ifdef VOLUME_RENDERING
    caps.volumeRendering = caps.volumeFrameCache = true;
#endif
    return caps;
  }

  bool isSoftwareRenderer() const override { return context_.softwareAdapter(); }
  RenderBackendMemoryInfo queryMemoryInfo() const override
  {
    RenderBackendMemoryInfo info;
    info.gpuDeviceName = context_.adapterName();
    return info;
  }

  RenderBackendTimingInfo queryTimingInfo() const override
  {
    RenderBackendTimingInfo info;
#ifdef VOLUME_RENDERING
    info = volume_.timing();
#endif
    info.particleDrawCacheHit = particleCacheHit_;
    info.particleDrawActive = gpuLodActive_ || !particles_.batches.empty();
    info.particleGpuLodActive = gpuLodActive_;
    if (gpuLodActive_) {
      lod_->reportStats(info);
      info.particleGpuLodCacheHit = lod_->cacheHit();
      info.particleGpuLodUpdated = !lod_->cacheHit();
      info.particleGpuLodWallTimeKnown = true;
      info.particleGpuLodWallMs = lodUpdateMs_;
      info.particleGpuLodRefreshHz = lodUpdateMs_ > 0 ? 1000 / lodUpdateMs_ : 0;
    }
    return info;
  }
#ifdef VOLUME_RENDERING
  RenderBackendVolumeStats queryVolumeStats(int sampleStep) override { return volume_.stats(sampleStep); }
#endif

  void waitIdle() override { wgpuDevicePoll(context_.device(), true, nullptr); }
  void destroy() override
  {
#ifdef VOLUME_RENDERING
    volume_.clear();
#endif
    clearPreview();
    lod_.reset();
    gpuLodActive_ = false;
    geometry_.reset();
    cache_.reset();
    cachedVisuals_.reset();
    particles_ = {};
    stress_ = {};
    lodPipeline_.reset();
    lodStressPipeline_.reset();
    stressPipeline_.reset();
    palette_.reset();
    pipeline_.reset();
    palettes_.clear();
    particleCacheHit_ = false;
  }

private:
  void clearPreview()
  {
    ForgetWebGPUImGuiTexture(previewView_);
    previewView_.reset();
    previewTexture_.reset();
    preview_ = {};
  }
  WebGPUTexture previewTexture_;
  WebGPUView previewView_;
  ProjectionPreviewUIState preview_;
  struct Batch {
    WebGPUBuffer buffer;
    uint32_t count;
  };
  WebGPUContext& context_;
  WebGPUHandle<WGPURenderPipeline, wgpuRenderPipelineRelease> pipeline_;
  WebGPUHandle<WGPURenderPipeline, wgpuRenderPipelineRelease> stressPipeline_, lodPipeline_,
      lodStressPipeline_;
  struct ParticleLayer {
    std::vector<Batch> batches;
    WebGPUBindGroup group;
    WebGPUBuffer uniforms;
    RenderSceneVersion version = 0;
    bool proxy = false;
  };
  ParticleLayer particles_, stress_;
  std::unique_ptr<WebGPUParticleLod> lod_;
  bool gpuLodActive_ = false;
  double lodUpdateMs_ = 0;
  std::unique_ptr<WebGPUParticleCache> cache_;
  std::optional<ParticleUniforms> cachedVisuals_;
  bool particleCacheHit_ = false;
  std::unique_ptr<WebGPUSceneRenderer> geometry_;
  WebGPUBuffer palette_;
#ifdef VOLUME_RENDERING
  WebGPUVolumeRenderer volume_{context_};
#endif
  std::vector<glm::uvec2> palettes_;
};

} // namespace

std::unique_ptr<RenderBackend> CreateWebGPURenderBackend(WebGPUContext& context)
{
  return std::make_unique<WebGPURenderBackend>(context);
}
