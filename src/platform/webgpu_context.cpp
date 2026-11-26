#include "platform/webgpu_context.h"
#include "platform/window_backend.h"

#ifndef PARTICLE_VIS_HEADLESS_ONLY
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#endif

#include <algorithm>
#include <cstring>
#include <iostream>

void WebGPUContext::configureWindowHints() const
{
#ifndef PARTICLE_VIS_HEADLESS_ONLY
  glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
#endif
}

bool WebGPUContext::initFromWindow(NativeWindowHandle window)
{
#ifndef PARTICLE_VIS_HEADLESS_ONLY
  if (window.backend != NativeWindowBackend::GLFW || !window.valid()) return false;
  instance_.reset(wgpuCreateInstance(nullptr));
  if (!instance_) return false;
  surface_.reset(CreateWebGPUWindowSurface(instance_, window));
  return surface_ && initDevice();
#else
  (void)window;
  return false;
#endif
}

bool WebGPUContext::initHeadless(int width, int height)
{
  instance_.reset(wgpuCreateInstance(nullptr));
  return width > 0 && height > 0 && instance_ && initDevice();
}

bool WebGPUContext::initDevice()
{
  WGPURequestAdapterOptions options{};
  options.compatibleSurface = surface_;
  WGPUAdapter rawAdapter = nullptr;
  // wgpu-native 0.19 completes these two request callbacks before returning.
  wgpuInstanceRequestAdapter(instance_, &options,
    [](WGPURequestAdapterStatus status, WGPUAdapter adapter, const char* msg, void* out) {
      if (status == WGPURequestAdapterStatus_Success) *static_cast<WGPUAdapter*>(out) = adapter;
      else std::cerr << "WebGPU adapter request failed: " << (msg ? msg : "") << '\n';
    }, &rawAdapter);
  WebGPUHandle<WGPUAdapter, wgpuAdapterRelease> adapter(rawAdapter);
  if (!adapter) return false;

  if (surface_) {
    WGPUSurfaceCapabilities caps{};
    wgpuSurfaceGetCapabilities(surface_, adapter, &caps);
    surfaceFormat_ = WGPUTextureFormat_Undefined;
    for (auto fmt : {WGPUTextureFormat_BGRA8Unorm, WGPUTextureFormat_RGBA8Unorm,
                     WGPUTextureFormat_BGRA8UnormSrgb, WGPUTextureFormat_RGBA8UnormSrgb}) {
      for (size_t i = 0; i < caps.formatCount; ++i) {
        if (fmt == caps.formats[i]) surfaceFormat_ = fmt;
      }
      if (surfaceFormat_ != WGPUTextureFormat_Undefined) break;
    }
    wgpuSurfaceCapabilitiesFreeMembers(caps);
    if (surfaceFormat_ == WGPUTextureFormat_Undefined) {
      std::cerr << "WebGPU surface has no supported RGBA/BGRA format.\n";
      return false;
    }
  }

  WGPUDevice rawDevice = nullptr;
  WGPUSupportedLimits supported{};
  if (!wgpuAdapterGetLimits(adapter, &supported)) return false;
  // Use the adapter's storage limits for large label grids and octrees.
  WGPURequiredLimits required{};
  required.limits = supported.limits;
  WGPUDeviceDescriptor descriptor{};
  descriptor.requiredLimits = &required;
  wgpuAdapterRequestDevice(adapter, &descriptor,
    [](WGPURequestDeviceStatus status, WGPUDevice device, const char* msg, void* out) {
      if (status == WGPURequestDeviceStatus_Success) *static_cast<WGPUDevice*>(out) = device;
      else std::cerr << "WebGPU device request failed: " << (msg ? msg : "") << '\n';
    }, &rawDevice);
  device_.reset(rawDevice);
  if (!device_) return false;
  if (!wgpuDeviceGetLimits(device_, &supported)) return false;
  limits_ = supported.limits;
  queue_.reset(wgpuDeviceGetQueue(device_));
  WGPUAdapterProperties props{};
  wgpuAdapterGetProperties(adapter, &props);
  softwareAdapter_ = props.adapterType == WGPUAdapterType_CPU;
  adapterName_ = props.name ? props.name : "unknown adapter";
  std::cerr << "WebGPU renderer: " << adapterName_ << '\n';
  if (surface_) initPresentPipeline();
  return queue_;
}

// Window surfaces only guarantee RenderAttachment usage. Keep the RGBA
// scene texture readable for snapshots and composite it onto the window.
void WebGPUContext::initPresentPipeline()
{
  constexpr char source[] = R"(
    @group(0) @binding(0) var scene: texture_2d<f32>;
    @vertex fn triangle(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
      let uv = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
      return vec4f(uv * 2.0 - 1.0, 0, 1);
    }
    @fragment fn copy(@builtin(position) p: vec4f) -> @location(0) vec4f {
      return textureLoad(scene, vec2i(p.xy), 0);
    }
    @fragment fn copyToSrgb(@builtin(position) p: vec4f) -> @location(0) vec4f {
      let c = textureLoad(scene, vec2i(p.xy), 0);
      let linear = select(pow((c.rgb + 0.055) / 1.055, vec3f(2.4)),
                          c.rgb / 12.92, c.rgb <= vec3f(0.04045));
      return vec4f(linear, c.a);
    }
  )";
  WGPUShaderModuleWGSLDescriptor wgsl{};
  wgsl.chain.sType = WGPUSType_ShaderModuleWGSLDescriptor;
  wgsl.code = source;
  WGPUShaderModuleDescriptor shaderDesc{};
  shaderDesc.nextInChain = &wgsl.chain;
  WebGPUHandle<WGPUShaderModule, wgpuShaderModuleRelease> shader(
    wgpuDeviceCreateShaderModule(device_, &shaderDesc));

  WGPUColorTargetState target{};
  target.format = surfaceFormat_;
  target.writeMask = WGPUColorWriteMask_All;
  const bool srgb = surfaceFormat_ == WGPUTextureFormat_BGRA8UnormSrgb ||
                    surfaceFormat_ == WGPUTextureFormat_RGBA8UnormSrgb;
  WGPUFragmentState fragment{};
  fragment.module = shader;
  fragment.entryPoint = srgb ? "copyToSrgb" : "copy";
  fragment.targetCount = 1;
  fragment.targets = &target;
  WGPURenderPipelineDescriptor desc{};
  desc.vertex.module = shader;
  desc.vertex.entryPoint = "triangle";
  desc.fragment = &fragment;
  desc.primitive.topology = WGPUPrimitiveTopology_TriangleList;
  desc.multisample.count = 1;
  desc.multisample.mask = UINT32_MAX;
  presentPipeline_.reset(wgpuDeviceCreateRenderPipeline(device_, &desc));
}

bool WebGPUContext::beginFrame(int width, int height)
{
  if (width <= 0 || height <= 0) return false;
  const WGPUExtent3D size{uint32_t(width), uint32_t(height), 1};
  if (width != width_ || height != height_) {
    WGPUTextureDescriptor tex{};
    tex.size = size;
    tex.dimension = WGPUTextureDimension_2D;
    tex.mipLevelCount = tex.sampleCount = 1;
    tex.format = WGPUTextureFormat_Depth24Plus;
    tex.usage = WGPUTextureUsage_RenderAttachment;
    WebGPUTexture depth(wgpuDeviceCreateTexture(device_, &tex));
    depthView_.reset(wgpuTextureCreateView(depth, nullptr));
    tex.format = format();
    tex.usage |= WGPUTextureUsage_CopySrc | WGPUTextureUsage_TextureBinding;
    color_.reset(wgpuDeviceCreateTexture(device_, &tex));
    colorView_.reset(wgpuTextureCreateView(color_, nullptr));
    if (surface_) {
      WGPUSurfaceConfiguration config{};
      config.device = device_;
      config.format = surfaceFormat_;
      config.usage = WGPUTextureUsage_RenderAttachment;
      config.width = size.width;
      config.height = size.height;
      config.presentMode = WGPUPresentMode_Fifo;
      config.alphaMode = WGPUCompositeAlphaMode_Auto;
      wgpuSurfaceConfigure(surface_, &config);

      WebGPUHandle<WGPUBindGroupLayout, wgpuBindGroupLayoutRelease> layout(
        wgpuRenderPipelineGetBindGroupLayout(presentPipeline_, 0));
      WGPUBindGroupEntry entry{};
      entry.textureView = colorView_;
      WGPUBindGroupDescriptor group{};
      group.layout = layout;
      group.entryCount = 1;
      group.entries = &entry;
      presentGroup_.reset(wgpuDeviceCreateBindGroup(device_, &group));
    }
    width_ = width;
    height_ = height;
  }
  if (surface_) {
    WGPUSurfaceTexture current{};
    wgpuSurfaceGetCurrentTexture(surface_, &current);
    surfaceTexture_.reset(current.texture);
    if (current.status != WGPUSurfaceGetCurrentTextureStatus_Success) {
      surfaceTexture_.reset();
      if (current.status != WGPUSurfaceGetCurrentTextureStatus_Timeout) width_ = 0;
      return false;
    }
  }

  WGPURenderPassColorAttachment color{};
  color.view = colorView_;
  color.clearValue = {0, 0, 0, 1};
  color.loadOp = WGPULoadOp_Clear;
  color.storeOp = WGPUStoreOp_Store;
  WGPURenderPassDepthStencilAttachment depth{};
  depth.view = depthView_;
  depth.depthLoadOp = WGPULoadOp_Clear;
  depth.depthClearValue = 1;
  depth.depthStoreOp = WGPUStoreOp_Discard;
  WGPURenderPassDescriptor desc{};
  desc.colorAttachmentCount = 1;
  desc.colorAttachments = &color;
  desc.depthStencilAttachment = &depth;
  encoder_.reset(wgpuDeviceCreateCommandEncoder(device_, nullptr));
  pass_.reset(wgpuCommandEncoderBeginRenderPass(encoder_, &desc));
  return pass_;
}

void WebGPUContext::endPass()
{
  if (pass_) {
    wgpuRenderPassEncoderEnd(pass_);
    pass_.reset();
  }
}

void WebGPUContext::submit()
{
  if (!encoder_) return;
  endPass();
  submit(encoder_);
  encoder_.reset();
}

void WebGPUContext::present(NativeWindowHandle)
{
  endPass();
  if (surfaceTexture_) {
    // A readback may already have submitted the scene command buffer.
    if (!encoder_) encoder_.reset(wgpuDeviceCreateCommandEncoder(device_, nullptr));
    WebGPUView view(wgpuTextureCreateView(surfaceTexture_, nullptr));
    WGPURenderPassColorAttachment target{};
    target.view = view;
    target.loadOp = WGPULoadOp_Clear;
    target.storeOp = WGPUStoreOp_Store;
    WGPURenderPassDescriptor desc{};
    desc.colorAttachmentCount = 1;
    desc.colorAttachments = &target;
    pass_.reset(wgpuCommandEncoderBeginRenderPass(encoder_, &desc));
    wgpuRenderPassEncoderSetPipeline(pass_, presentPipeline_);
    wgpuRenderPassEncoderSetBindGroup(pass_, 0, presentGroup_, 0, nullptr);
    wgpuRenderPassEncoderDraw(pass_, 3, 1, 0, 0);
    submit();
    wgpuSurfacePresent(surface_);
    surfaceTexture_.reset();
  } else {
    submit();
  }
  wgpuDevicePoll(device_, false, nullptr);
}

RenderedFrame WebGPUContext::readDefaultFramebuffer(int width, int height)
{
  if (!encoder_ || width != width_ || height != height_) return {};
  endPass();
  const uint32_t stride = (uint32_t(width) * 4 + 255u) & ~255u;
  WGPUBufferDescriptor desc{};
  desc.size = uint64_t(stride) * height;
  desc.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead;
  WebGPUBuffer staging(wgpuDeviceCreateBuffer(device_, &desc));
  WGPUImageCopyTexture src{};
  src.texture = color_;
  WGPUImageCopyBuffer dst{};
  dst.buffer = staging;
  dst.layout.bytesPerRow = stride;
  dst.layout.rowsPerImage = height;
  const WGPUExtent3D extent{uint32_t(width), uint32_t(height), 1};
  wgpuCommandEncoderCopyTextureToBuffer(encoder_, &src, &dst, &extent);
  submit();
  bool mapped = false;
  wgpuBufferMapAsync(staging, WGPUMapMode_Read, 0, desc.size,
    [](WGPUBufferMapAsyncStatus status, void* out) {
      *static_cast<bool*>(out) = status == WGPUBufferMapAsyncStatus_Success;
    }, &mapped);
  wgpuDevicePoll(device_, true, nullptr);
  if (!mapped) return {};
  const auto* data = static_cast<const uint8_t*>(wgpuBufferGetConstMappedRange(staging, 0, desc.size));
  RenderedFrame frame;
  frame.format = RenderedFrameFormat::RGBA8;
  frame.width = width;
  frame.height = height;
  const size_t rowSize = size_t(width) * 4;
  frame.pixels.resize(rowSize * height);
  for (int y = 0; y < height; ++y) {
    auto* row = frame.pixels.data() + y * rowSize;
    std::memcpy(row, data + size_t(y) * stride, rowSize);
  }
  wgpuBufferUnmap(staging);
  return frame;
}

void WebGPUContext::destroy()
{
  endPass();
  encoder_.reset();
  presentGroup_.reset();
  presentPipeline_.reset();
  surfaceTexture_.reset();
  colorView_.reset();
  color_.reset();
  depthView_.reset();
  if (device_) wgpuDevicePoll(device_, true, nullptr);
  surface_.reset();
  queue_.reset();
  device_.reset();
  instance_.reset();
  width_ = height_ = 0;
}

WebGPUShader CreateWebGPUShader(WGPUDevice device, const char* source)
{
  WGPUShaderModuleWGSLDescriptor wgsl{};
  wgsl.chain.sType = WGPUSType_ShaderModuleWGSLDescriptor;
  wgsl.code = source;
  WGPUShaderModuleDescriptor desc{};
  desc.nextInChain = &wgsl.chain;
  return WebGPUShader(wgpuDeviceCreateShaderModule(device, &desc));
}

WebGPUShader CreateWebGPUGlslShader(WGPUDevice device, const char* source, WGPUShaderStage stage)
{
  WGPUShaderDefine define{"PARTICLE_VIS_WEBGPU", "1"};
  WGPUShaderModuleGLSLDescriptor glsl{};
  glsl.chain.sType = static_cast<WGPUSType>(WGPUSType_ShaderModuleGLSLDescriptor);
  glsl.code = source;
  glsl.stage = stage;
  glsl.defines = &define;
  glsl.defineCount = 1;
  WGPUShaderModuleDescriptor desc{};
  desc.nextInChain = &glsl.chain;
  return WebGPUShader(wgpuDeviceCreateShaderModule(device, &desc));
}

WGPUBuffer WebGPUContext::makeBuffer(WGPUBufferUsageFlags usage, size_t size, const void* data) const
{
  WGPUBufferDescriptor desc{};
  desc.usage = usage;
  if (data) desc.usage |= WGPUBufferUsage_CopyDst;
  desc.size = size;
  auto buffer = wgpuDeviceCreateBuffer(device_, &desc);
  if (data) wgpuQueueWriteBuffer(queue_, buffer, 0, data, size);
  return buffer;
}

void WebGPUContext::submit(WGPUCommandEncoder encoder) const
{
  WebGPUHandle<WGPUCommandBuffer, wgpuCommandBufferRelease> commands(wgpuCommandEncoderFinish(encoder, nullptr));
  WGPUCommandBuffer buffer = commands;
  wgpuQueueSubmit(queue_, 1, &buffer);
}

WGPUTexture WebGPUContext::makeTarget(int width, int height, WGPUTextureFormat format,
                                            WGPUTextureUsageFlags usage) const
{
  WGPUTextureDescriptor desc{};
  desc.format = format;
  desc.dimension = WGPUTextureDimension_2D;
  desc.size = {uint32_t(width), uint32_t(height), 1};
  desc.sampleCount = desc.mipLevelCount = 1;
  desc.usage = WGPUTextureUsage_RenderAttachment | usage;
  return wgpuDeviceCreateTexture(device_, &desc);
}
