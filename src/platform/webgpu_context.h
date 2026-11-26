#pragma once

#include "platform/graphics_context.h"
#include <webgpu/wgpu.h>
#include <utility>
#include <string>

// Own one reference returned by the wgpu-native C API.
template<class T, void (*Release)(T)>
class WebGPUHandle {
public:
  WebGPUHandle() = default;
  explicit WebGPUHandle(T value) : value_(value) {}
  ~WebGPUHandle() { reset(); }
  WebGPUHandle(const WebGPUHandle&) = delete;
  WebGPUHandle& operator=(const WebGPUHandle&) = delete;
  WebGPUHandle(WebGPUHandle&& other) noexcept
    : value_(std::exchange(other.value_, nullptr)) {}
  WebGPUHandle& operator=(WebGPUHandle&& other) noexcept
  {
    if (this != &other) reset(std::exchange(other.value_, nullptr));
    return *this;
  }
  operator T() const { return value_; }
  void reset(T value = nullptr)
  {
    if (value_) Release(value_);
    value_ = value;
  }

private:
  T value_ = nullptr;
};

using WebGPUBuffer = WebGPUHandle<WGPUBuffer, wgpuBufferRelease>;
using WebGPUTexture = WebGPUHandle<WGPUTexture, wgpuTextureRelease>;
using WebGPUView = WebGPUHandle<WGPUTextureView, wgpuTextureViewRelease>;

class WebGPUContext final : public GraphicsContext {
public:
  void configureWindowHints() const override;
  bool initFromWindow(NativeWindowHandle window) override;
  bool initHeadless(int width, int height) override;
  void destroy() override;
  void present(NativeWindowHandle window) override;
  RenderedFrame readDefaultFramebuffer(int width, int height) override;
  bool isHeadless() const override { return !surface_; }

  bool softwareAdapter() const { return softwareAdapter_; }
  const std::string& adapterName() const { return adapterName_; }
  const WGPULimits& limits() const { return limits_; }
  WGPUBuffer makeBuffer(WGPUBufferUsageFlags usage, size_t size, const void* data = nullptr) const;
  WGPUTexture makeTarget(int width, int height, WGPUTextureFormat format, WGPUTextureUsageFlags usage) const;
  void submit(WGPUCommandEncoder encoder) const;
  bool beginFrame(int width, int height);
  WGPUDevice device() const { return device_; }
  WGPUQueue queue() const { return queue_; }
  WGPURenderPassEncoder pass() const { return pass_; }
  WGPUTextureFormat format() const { return WGPUTextureFormat_RGBA8Unorm; }

private:
  bool initDevice();
  void initPresentPipeline();
  void submit();
  void endPass();
  WebGPUHandle<WGPUInstance, wgpuInstanceRelease> instance_;
  WebGPUHandle<WGPUSurface, wgpuSurfaceRelease> surface_;
  WebGPUHandle<WGPUDevice, wgpuDeviceRelease> device_;
  WebGPUHandle<WGPUQueue, wgpuQueueRelease> queue_;
  WebGPUTexture surfaceTexture_;
  WebGPUHandle<WGPURenderPipeline, wgpuRenderPipelineRelease> presentPipeline_;
  WebGPUHandle<WGPUBindGroup, wgpuBindGroupRelease> presentGroup_;
  WebGPUTexture color_;
  WebGPUView colorView_;
  WebGPUView depthView_;
  WebGPUHandle<WGPUCommandEncoder, wgpuCommandEncoderRelease> encoder_;
  WebGPUHandle<WGPURenderPassEncoder, wgpuRenderPassEncoderRelease> pass_;
  WGPUTextureFormat surfaceFormat_ = WGPUTextureFormat_Undefined;
  WGPULimits limits_{};
  bool softwareAdapter_ = false;
  std::string adapterName_;
  int width_ = 0, height_ = 0;
};

#ifndef PARTICLE_VIS_HEADLESS_ONLY
WGPUSurface CreateWebGPUWindowSurface(WGPUInstance instance, NativeWindowHandle window);
#endif

using WebGPUShader = WebGPUHandle<WGPUShaderModule, wgpuShaderModuleRelease>;
using WebGPUBindGroup = WebGPUHandle<WGPUBindGroup, wgpuBindGroupRelease>;
using WebGPUBindLayout = WebGPUHandle<WGPUBindGroupLayout, wgpuBindGroupLayoutRelease>;

WebGPUShader CreateWebGPUShader(WGPUDevice device, const char* wgsl);
WebGPUShader CreateWebGPUGlslShader(WGPUDevice device, const char* glsl, WGPUShaderStage stage);

void ForgetWebGPUImGuiTexture(WGPUTextureView view);
