#pragma once

#include "platform/webgpu_context.h"
#include "render/scene_geometry.h"
#include "render/render_system.h"

class WebGPUSceneRenderer {
public:
  explicit WebGPUSceneRenderer(WebGPUContext& context) : context_(context) {}
  void draw(const RenderFrameState& frame, const RenderSceneData& scene);

private:
  struct Layer {
    WebGPUBuffer vertices;
    WebGPUBuffer uniforms;
    WebGPUBindGroup group;
    RenderSceneVersion version = 0;
    uint32_t count = 0;
  };
  struct Mesh {
    WebGPUBuffer vertices;
    WebGPUBuffer indices;
    uint32_t count = 0;
  };
  using Pipeline = WebGPUHandle<WGPURenderPipeline, wgpuRenderPipelineRelease>;
  void initPipeline(bool lines);
  void uploadMesh(Mesh& mesh, const scene_geometry::SolidMeshData& data);
  void bind(Layer& layer, WGPURenderPipeline pipeline, const glm::mat4& mvp, float opacity);
  WebGPUContext& context_;
  Pipeline solids_, lines_;
  std::array<Mesh, 4> meshes_;
  std::array<Layer, 4> solidLayers_, lineLayers_;
  RenderSceneVersion isoVersion_ = 0;
  float velocityScale_ = 0;
  bool velocityLog_ = false;
};
