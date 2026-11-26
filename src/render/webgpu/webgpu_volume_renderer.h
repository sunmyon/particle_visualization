#pragma once

#include "platform/webgpu_context.h"
#include "render/volume_uniform.h"
#include <optional>

class WebGPUVolumeRenderer {
public:
  explicit WebGPUVolumeRenderer(WebGPUContext& context) : context_(context) {}
  void draw(const RenderFrameState& frame, const RenderSceneData& scene, WGPUBuffer palette,
            glm::uvec2 colormap);
  void clear();
  RenderBackendVolumeStats stats(int sampleStep);
  const RenderBackendTimingInfo& timing() const { return timing_; }

private:
  using Pipeline = WebGPUHandle<WGPURenderPipeline, wgpuRenderPipelineRelease>;
  struct Uniform {
    VolumeUniform ray;
    glm::vec4 viewport;
  };
  void initPipeline();
  void uploadTree(const AdaptiveVolumeTree& tree, WGPUBuffer palette);
  void resizeCache(int width, int height);
  void rayPass(WGPUCommandEncoder encoder, WGPUTextureView view, WGPURenderPipeline pipeline,
               WGPUBindGroup group);
  WebGPUContext& context_;
  Pipeline direct_, cachedRay_, composite_, statsRay_;
  WebGPUBindGroup group_, statsGroup_, compositeGroup_;
  WebGPUBuffer uniforms_, statsUniforms_;
  WebGPUView cacheView_;
  std::optional<Uniform> cached_, lastDraw_;
  int cacheWidth_ = 0, cacheHeight_ = 0;
  RenderBackendTimingInfo timing_;
  RenderSceneVersion version_ = 0;
  size_t nodeCount_ = 0;
};
