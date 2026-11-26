#pragma once

#include "platform/webgpu_context.h"
#include "render/render_system.h"
#include <array>
#include <atomic>
#include <optional>

class WebGPUParticleLod {
public:
  WebGPUParticleLod(WebGPUContext& context, WGPURenderPipeline pipeline);
  bool prepare(const RenderFrameState& frame, const RenderSceneData& scene);
  void draw(WGPURenderPassEncoder pass) const;
  void clear();
  void reportStats(RenderBackendTimingInfo& timing) const;
  bool cacheHit() const { return cacheHit_; }

private:
  struct View {
    glm::vec4 cameraFocal;
    glm::vec4 focusThreshold;
    std::array<glm::vec4, 4> planes;
    glm::uvec4 limits;
  };
  static constexpr size_t bucketCount = 9; // 1, 2, ..., 256 particles per instance
  struct Chunk {
    WebGPUBindGroup computeGroup, renderGroup;
    WebGPUBuffer ranges, args;
    std::array<uint32_t, bucketCount> capacity{}, offset{};
  };
  struct StatsSample {
    std::array<uint32_t, 5> values{};
    std::atomic<bool> ready{false};
  };
  using Pipeline = WebGPUHandle<WGPUComputePipeline, wgpuComputePipelineRelease>;
  bool upload(const RenderSceneData& scene);
  void initPipelines();
  void select(const View& view);
  WebGPUContext& context_;
  WebGPUBindLayout renderLayout_;
  Pipeline classify_, schedule_, buildRanges_;
  WebGPUBuffer view_, counters_, dispatchArgs_, accepted_;
  std::array<WebGPUBuffer, 2> frontier_;
  std::array<WebGPUBindGroup, 2> frontierGroups_, scheduleGroups_;
  WebGPUBindGroup scheduleRanges_;
  std::vector<Chunk> chunks_;
  std::shared_ptr<StatsSample> sample_;
  uint32_t depthCount_ = 0, maxLeafCount_ = 0, drawCommands_ = 0;
  RenderSceneVersion revision_ = 0;
  bool attempted_ = false, cacheHit_ = false;
  std::optional<View> previous_;
  double lastUpdate_ = 0;
};
