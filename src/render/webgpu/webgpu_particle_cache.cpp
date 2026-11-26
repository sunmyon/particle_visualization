#include "render/webgpu/webgpu_particle_cache.h"

void WebGPUParticleCache::initPipeline()
{
  constexpr char source[] = R"(
    struct Vertex { @builtin(position) pos: vec4f, @location(0) uv: vec2f }
    @vertex fn triangle(@builtin(vertex_index) i: u32) -> Vertex {
      let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
      return Vertex(vec4f(p*2.0-1.0,0,1), vec2f(p.x,1.0-p.y));
    }
    struct Sample { @location(0) rgba: vec4f, @builtin(frag_depth) depth: f32 }
    @group(0) @binding(0) var color: texture_2d<f32>;
    @group(0) @binding(1) var depth: texture_depth_2d;
    @fragment fn copy(in: Vertex) -> Sample {
      let xy = vec2i(in.uv * vec2f(textureDimensions(color)));
      let rgba = textureLoad(color,xy,0);
      if (rgba.a == 0.0) { discard; }
      return Sample(rgba,textureLoad(depth,xy,0));
    }
  )";
  auto shader = CreateWebGPUShader(context_.device(), source);
  WGPUBlendState blend{};
  blend.color =
      blend.alpha = {WGPUBlendOperation_Add, WGPUBlendFactor_One, WGPUBlendFactor_OneMinusSrcAlpha};
  WGPUColorTargetState target{};
  target.format = context_.format();
  target.writeMask = WGPUColorWriteMask_All;
  target.blend = &blend;
  WGPUFragmentState fragment{};
  fragment.module = shader;
  fragment.entryPoint = "copy";
  fragment.targetCount = 1;
  fragment.targets = &target;
  WGPUDepthStencilState depth{};
  depth.format = WGPUTextureFormat_Depth24Plus;
  depth.depthCompare = WGPUCompareFunction_Less;
  depth.depthWriteEnabled = true;
  depth.stencilFront.compare = depth.stencilBack.compare = WGPUCompareFunction_Always;
  WGPURenderPipelineDescriptor desc{};
  desc.vertex.module = shader;
  desc.vertex.entryPoint = "triangle";
  desc.fragment = &fragment;
  desc.primitive.topology = WGPUPrimitiveTopology_TriangleList;
  desc.multisample.count = 1;
  desc.multisample.mask = UINT32_MAX;
  desc.depthStencil = &depth;
  pipeline_.reset(wgpuDeviceCreateRenderPipeline(context_.device(), &desc));
}

WGPURenderPassEncoder WebGPUParticleCache::begin(int width, int height)
{
  if (!pipeline_)
    initPipeline();
  if (width_ != width || height_ != height) {
    auto targetView = [&](WGPUTextureFormat format) {
      WebGPUTexture target(context_.makeTarget(width, height, format, WGPUTextureUsage_TextureBinding));
      return wgpuTextureCreateView(target, nullptr);
    };
    color_.reset(targetView(context_.format()));
    depth_.reset(targetView(WGPUTextureFormat_Depth24Plus));
    WGPUBindGroupEntry entries[2]{};
    entries[0].textureView = color_;
    entries[1].binding = 1;
    entries[1].textureView = depth_;
    WebGPUBindLayout layout(wgpuRenderPipelineGetBindGroupLayout(pipeline_, 0));
    WGPUBindGroupDescriptor bindings{};
    bindings.layout = layout;
    bindings.entryCount = 2;
    bindings.entries = entries;
    group_.reset(wgpuDeviceCreateBindGroup(context_.device(), &bindings));
    width_ = width;
    height_ = height;
  }
  WGPURenderPassColorAttachment color{};
  color.view = color_;
  color.loadOp = WGPULoadOp_Clear;
  color.storeOp = WGPUStoreOp_Store;
  WGPURenderPassDepthStencilAttachment depth{};
  depth.view = depth_;
  depth.depthLoadOp = WGPULoadOp_Clear;
  depth.depthClearValue = 1;
  depth.depthStoreOp = WGPUStoreOp_Store;
  WGPURenderPassDescriptor desc{};
  desc.colorAttachmentCount = 1;
  desc.colorAttachments = &color;
  desc.depthStencilAttachment = &depth;
  encoder_.reset(wgpuDeviceCreateCommandEncoder(context_.device(), nullptr));
  pass_.reset(wgpuCommandEncoderBeginRenderPass(encoder_, &desc));
  return pass_;
}

void WebGPUParticleCache::finish()
{
  wgpuRenderPassEncoderEnd(pass_);
  pass_.reset();
  context_.submit(encoder_);
  encoder_.reset();
}

void WebGPUParticleCache::composite()
{
  auto pass = context_.pass();
  wgpuRenderPassEncoderSetPipeline(pass, pipeline_);
  wgpuRenderPassEncoderSetBindGroup(pass, 0, group_, 0, nullptr);
  wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
}
