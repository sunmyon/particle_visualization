#pragma once

#include "platform/webgpu_context.h"

// Cache both attachments so scene geometry still tests against particle depths.
class WebGPUParticleCache {
public:
  explicit WebGPUParticleCache(WebGPUContext& context) : context_(context) {}
  WGPURenderPassEncoder begin(int width, int height);
  void finish();
  void composite();

private:
  void initPipeline();
  WebGPUContext& context_;
  WebGPUHandle<WGPURenderPipeline, wgpuRenderPipelineRelease> pipeline_;
  WebGPUBindGroup group_;
  WebGPUView color_, depth_;
  WebGPUHandle<WGPUCommandEncoder, wgpuCommandEncoderRelease> encoder_;
  WebGPUHandle<WGPURenderPassEncoder, wgpuRenderPassEncoderRelease> pass_;
  int width_ = 0, height_ = 0;
};
