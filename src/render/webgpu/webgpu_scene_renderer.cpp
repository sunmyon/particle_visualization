#include "render/webgpu/webgpu_scene_renderer.h"

#include <algorithm>
#include <limits>
#include <iostream>

namespace {
using namespace scene_geometry;

constexpr char shaderSource[] = R"(
struct Params { mvp: mat4x4f, opacity: f32 }
@group(0) @binding(0) var<uniform> params: Params;
struct Vertex { @builtin(position) pos: vec4f, @location(0) color: vec4f }
fn project(p: vec4f, color: vec3f, alpha: f32) -> Vertex {
  let clip = params.mvp * p;
  return Vertex(vec4f(clip.xy,(clip.z + clip.w)*0.5,clip.w),
                vec4f(color,clamp(alpha * params.opacity,0.0,1.0)));
}
@vertex fn solid(@location(0) p: vec3f, @location(1) a: vec4f, @location(2) b: vec4f,
                 @location(3) c: vec4f, @location(4) d: vec4f,
                 @location(5) color: vec3f, @location(6) alpha: f32) -> Vertex {
  return project(mat4x4f(a,b,c,d)*vec4f(p,1),color,alpha);
}
@vertex fn line(@location(0) p: vec3f, @location(1) c: vec4f) -> Vertex {
  return project(vec4f(p,1),c.rgb,c.a);
}
@fragment fn shade(in: Vertex) -> @location(0) vec4f {
  if (in.color.a <= 0.0) { discard; }
  return in.color;
}
)";
struct LayerUniform {
  glm::mat4 mvp;
  glm::vec4 opacity;
};
} // namespace

void WebGPUSceneRenderer::initPipeline(bool lines)
{
  auto shader = CreateWebGPUShader(context_.device(), shaderSource);
  WGPUVertexAttribute position{WGPUVertexFormat_Float32x3, 0, 0};
  WGPUVertexAttribute lineAttrs[] = {position, {WGPUVertexFormat_Float32x4, offsetof(LineVertex, color), 1}};
  WGPUVertexAttribute instances[] = {{WGPUVertexFormat_Float32x4, 0, 1},
                                     {WGPUVertexFormat_Float32x4, 16, 2},
                                     {WGPUVertexFormat_Float32x4, 32, 3},
                                     {WGPUVertexFormat_Float32x4, 48, 4},
                                     {WGPUVertexFormat_Float32x3, offsetof(InstancedSolidItem, color), 5},
                                     {WGPUVertexFormat_Float32, offsetof(InstancedSolidItem, opacity), 6}};
  WGPUVertexBufferLayout buffers[2]{};
  buffers[0].arrayStride = lines ? sizeof(LineVertex) : sizeof(SolidVertex);
  buffers[0].stepMode = WGPUVertexStepMode_Vertex;
  buffers[0].attributeCount = lines ? 2 : 1;
  buffers[0].attributes = lines ? lineAttrs : &position;
  buffers[1].arrayStride = sizeof(InstancedSolidItem);
  buffers[1].attributeCount = 6;
  buffers[1].attributes = instances;
  buffers[1].stepMode = WGPUVertexStepMode_Instance;
  WGPUBlendState blend{};
  blend.color = {WGPUBlendOperation_Add, WGPUBlendFactor_SrcAlpha, WGPUBlendFactor_OneMinusSrcAlpha};
  blend.alpha = {WGPUBlendOperation_Add, WGPUBlendFactor_One, WGPUBlendFactor_OneMinusSrcAlpha};
  WGPUColorTargetState target{};
  target.format = context_.format();
  target.blend = &blend;
  target.writeMask = WGPUColorWriteMask_All;
  WGPUFragmentState fragment{};
  fragment.module = shader;
  fragment.entryPoint = "shade";
  fragment.targetCount = 1;
  fragment.targets = &target;
  WGPUDepthStencilState depth{};
  depth.format = WGPUTextureFormat_Depth24Plus;
  depth.depthCompare = WGPUCompareFunction_LessEqual;
  depth.stencilFront.compare = depth.stencilBack.compare = WGPUCompareFunction_Always;
  WGPURenderPipelineDescriptor desc{};
  desc.vertex.module = shader;
  desc.vertex.entryPoint = lines ? "line" : "solid";
  desc.vertex.bufferCount = lines ? 1 : 2;
  desc.vertex.buffers = buffers;
  desc.fragment = &fragment;
  desc.depthStencil = &depth;
  desc.primitive.topology = lines ? WGPUPrimitiveTopology_LineList : WGPUPrimitiveTopology_TriangleList;
  desc.multisample.count = 1;
  desc.multisample.mask = UINT32_MAX;
  (lines ? lines_ : solids_).reset(wgpuDeviceCreateRenderPipeline(context_.device(), &desc));
}

void WebGPUSceneRenderer::uploadMesh(Mesh& mesh, const SolidMeshData& data)
{
  mesh.count = 0;
  mesh.vertices.reset();
  mesh.indices.reset();
  if (data.vertices.empty() || data.indices.empty())
    return;
  const auto limit = context_.limits().maxBufferSize;
  if (data.vertices.size() > limit / sizeof(SolidVertex) ||
      data.indices.size() > std::min<uint64_t>(UINT32_MAX, limit / 4)) {
    std::cerr << "WebGPU mesh exceeds device buffer limits.\n";
    return;
  }
  mesh.vertices.reset(context_.makeBuffer(WGPUBufferUsage_Vertex, data.vertices.size() * sizeof(SolidVertex),
                                          data.vertices.data()));
  mesh.indices.reset(
      context_.makeBuffer(WGPUBufferUsage_Index, data.indices.size() * 4, data.indices.data()));
  mesh.count = static_cast<uint32_t>(data.indices.size());
}

void WebGPUSceneRenderer::bind(Layer& layer, WGPURenderPipeline pipeline, const glm::mat4& mvp,
                               float opacity)
{
  if (!layer.group) {
    layer.uniforms.reset(
        context_.makeBuffer(WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst, sizeof(LayerUniform)));
    WebGPUBindLayout layout(wgpuRenderPipelineGetBindGroupLayout(pipeline, 0));
    WGPUBindGroupEntry entry{};
    entry.buffer = layer.uniforms;
    entry.size = sizeof(LayerUniform);
    WGPUBindGroupDescriptor desc{};
    desc.layout = layout;
    desc.entries = &entry;
    desc.entryCount = 1;
    layer.group.reset(wgpuDeviceCreateBindGroup(context_.device(), &desc));
  }
  const LayerUniform uniform{mvp, glm::vec4(std::clamp(opacity, 0.0f, 1.0f), 0, 0, 0)};
  wgpuQueueWriteBuffer(context_.queue(), layer.uniforms, 0, &uniform, sizeof(uniform));
  wgpuRenderPassEncoderSetPipeline(context_.pass(), pipeline);
  wgpuRenderPassEncoderSetBindGroup(context_.pass(), 0, layer.group, 0, nullptr);
}

void WebGPUSceneRenderer::draw(const RenderFrameState& frame, const RenderSceneData& scene)
{
  const auto mvp = frame.matrices.projection * frame.matrices.view;
  auto pass = context_.pass();
  const auto& state = frame.runtime;
  auto upload = [&](Layer& layer, auto& data, RenderSceneVersion version) {
    layer.version = version;
    layer.vertices.reset();
    layer.count = 0;
    if (data.empty())
      return;
    const size_t bytes = data.size() * sizeof(data[0]);
    if (bytes > context_.limits().maxBufferSize || data.size() > UINT32_MAX) {
      std::cerr << "WebGPU geometry layer exceeds device buffer limits.\n";
      return;
    }
    layer.vertices.reset(context_.makeBuffer(WGPUBufferUsage_Vertex, bytes, data.data()));
    layer.count = static_cast<uint32_t>(data.size());
  };
  auto line = [&](size_t i, const RenderLayerState& runtime, RenderSceneVersion version, auto build,
                  bool dirty = false) {
    if (!runtime.show)
      return;
    auto& layer = lineLayers_[i];
    if (layer.version != version || dirty) {
      const auto data = build();
      upload(layer, data, version);
    }
    if (!layer.count)
      return;
    if (!lines_)
      initPipeline(true);
    bind(layer, lines_, mvp, runtime.opacity);
    wgpuRenderPassEncoderSetVertexBuffer(pass, 0, layer.vertices, 0, wgpuBufferGetSize(layer.vertices));
    wgpuRenderPassEncoderDraw(pass, layer.count, 1, 0, 0);
  };
  const auto& velocity = state.velocity;
  line(
      0, velocity, scene.velocityVersion,
      [&] {
        velocityScale_ = velocity.arrowScale;
        velocityLog_ = velocity.useLogScale;
        return BuildVelocityVertices(scene.velocityInstances, velocityScale_, velocityLog_);
      },
      velocity.arrowScale != velocityScale_ || velocity.useLogScale != velocityLog_);

  auto solid = [&](size_t i, const RenderLayerState& runtime, const auto& instances,
                   RenderSceneVersion version, auto buildMesh, bool meshDirty = false) {
    if (!runtime.show)
      return;
    auto& layer = solidLayers_[i];
    if (layer.version != version)
      upload(layer, instances, version);
    if (!layer.count)
      return;
    auto& mesh = meshes_[i];
    if (!mesh.count || meshDirty)
      uploadMesh(mesh, buildMesh());
    if (!mesh.count)
      return;
    if (!solids_)
      initPipeline(false);
    bind(layer, solids_, mvp, runtime.opacity);
    wgpuRenderPassEncoderSetVertexBuffer(pass, 0, mesh.vertices, 0, wgpuBufferGetSize(mesh.vertices));
    wgpuRenderPassEncoderSetVertexBuffer(pass, 1, layer.vertices, 0, wgpuBufferGetSize(layer.vertices));
    wgpuRenderPassEncoderSetIndexBuffer(pass, mesh.indices, WGPUIndexFormat_Uint32, 0,
                                        wgpuBufferGetSize(mesh.indices));
    wgpuRenderPassEncoderDrawIndexed(pass, mesh.count, layer.count, 0, 0, 0);
  };
  solid(0, state.ellipsoids, scene.ellipsoids, scene.ellipsoidsVersion,
        [] { return BuildSphereMeshData(); });
  solid(1, state.disks, scene.disks, scene.disksVersion, [] { return BuildDiskMeshData(); });
  solid(2, state.cubes, scene.cubes, scene.cubesVersion, [] { return BuildCubeMeshData(); });
#ifdef ISO_CONTOUR
  if (state.isocontour.show && !scene.isoContour.inds.empty()) {
    const std::array<InstancedSolidItem, 1> instance{};
    solid(
        3, state.isocontour, instance, scene.isoContourVersion,
        [&] { return BuildIsoContourMeshData(scene.isoContour); }, isoVersion_ != scene.isoContourVersion);
    isoVersion_ = scene.isoContourVersion;
  }
#endif
  line(1, state.cuboids, scene.cuboidsVersion, [&] { return BuildCuboidVertices(scene.cuboids); });
  line(2, state.lines, scene.linesVersion, [&] { return BuildLineVertices(scene.lines); });
  line(3, state.polyhedra, scene.polyhedraVersion, [&] { return BuildPolyhedronVertices(scene.polyhedra); });
}
