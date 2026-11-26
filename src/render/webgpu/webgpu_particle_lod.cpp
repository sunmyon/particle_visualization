#include "render/webgpu/webgpu_particle_lod.h"
#include "webgpu_shader_source.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>

namespace {
struct Node {
  glm::vec4 sphere;
  uint32_t start, count, childStart, childCount;
};
static_assert(sizeof(RenderParticle) == 24 && sizeof(Node) == 32);
struct ChunkUniform {
  glm::uvec4 firstEnd;
  std::array<glm::uvec4, 3> offsets{};
};
struct Draw {
  uint32_t vertices, instances, firstVertex, firstInstance;
};

WebGPUBindGroup bind(WGPUDevice device, WGPUBindGroupLayout layout,
                     std::initializer_list<std::pair<uint32_t, WGPUBuffer>> buffers)
{
  std::vector<WGPUBindGroupEntry> entries;
  for (const auto& [binding, buffer] : buffers) {
    WGPUBindGroupEntry entry{};
    entry.binding = binding;
    entry.buffer = buffer;
    entry.size = wgpuBufferGetSize(buffer);
    entries.push_back(entry);
  }
  WGPUBindGroupDescriptor desc{};
  desc.layout = layout;
  desc.entryCount = entries.size();
  desc.entries = entries.data();
  return WebGPUBindGroup(wgpuDeviceCreateBindGroup(device, &desc));
}
} // namespace

WebGPUParticleLod::WebGPUParticleLod(WebGPUContext& context, WGPURenderPipeline pipeline)
    : context_(context), renderLayout_(wgpuRenderPipelineGetBindGroupLayout(pipeline, 1))
{
}

void WebGPUParticleLod::initPipelines()
{
  auto module = CreateWebGPUShader(context_.device(), webgpu_shader::particleLod);
  auto create = [&](const char* name) {
    WGPUComputePipelineDescriptor desc{};
    desc.compute.module = module;
    desc.compute.entryPoint = name;
    return wgpuDeviceCreateComputePipeline(context_.device(), &desc);
  };
  counters_.reset(
      context_.makeBuffer(WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst,
                          sizeof(StatsSample::values)));
  classify_.reset(create("classify"));
  schedule_.reset(create("schedule"));
  buildRanges_.reset(create("buildRanges"));
  view_.reset(context_.makeBuffer(WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst, sizeof(View)));
}

bool WebGPUParticleLod::upload(const RenderSceneData& scene)
{
  const auto& tree = scene.particleLodGpu;
  const size_t n = tree.nodeMeta.size();
  const size_t particles = scene.particleLodOrderedParticles.size();
  const auto& limits = context_.limits();
  const uint64_t limit = std::min(limits.maxStorageBufferBindingSize, limits.maxBufferSize);
  if (!tree.valid || !n || !particles || particles > UINT32_MAX || n > limit / sizeof(Node) ||
      n >= 0x80000000u || tree.nodeCenterRadius.size() != n || tree.representativeMeta.size() != n ||
      tree.childA.size() != n || tree.childB.size() != n || tree.representativePosHsml.size() != n ||
      tree.representativeValue.size() != n)
    return false;

  // A range ends at a vertex-storage binding boundary even if the leaf crosses it.
  const size_t perChunk = std::min<uint64_t>(1u << 20, limit / sizeof(RenderParticle));
  if (!perChunk || tree.nodeMeta[0].x != 0 || tree.nodeMeta[0].y != particles)
    return false;
  std::vector<Chunk> chunks((particles - 1) / perChunk + 1);
  std::vector<Node> packed(n);
  std::vector<RenderParticle> reps(n);
  std::vector<uint32_t> order{0};
  order.reserve(n);
  size_t levelEnd = 1, maxFrontier = 1;
  for (size_t i = 0; i < order.size(); ++i) {
    const uint32_t source = order[i];
    const auto meta = tree.nodeMeta[source];
    if (!meta.y || uint64_t(meta.x) + meta.y > particles)
      return false;
    Node& node = packed[i];
    node = {tree.nodeCenterRadius[source], meta.x, meta.y, uint32_t(order.size()), 0};
    for (int child = 0; child < 8; ++child) {
      const int id = child < 4 ? tree.childA[source][child] : tree.childB[source][child - 4];
      if (id < 0)
        continue;
      if (size_t(id) >= n || order.size() >= n)
        return false;
      order.push_back(uint32_t(id));
      ++node.childCount;
    }
    if (i + 1 == levelEnd) {
      ++depthCount_;
      maxFrontier = std::max(maxFrontier, order.size() - levelEnd);
      levelEnd = order.size();
    }
    const auto rep = tree.representativeMeta[source];
    const auto pos = tree.representativePosHsml[source];
    reps[i] = {
        {pos.x, pos.y, pos.z}, uint8_t(rep.x), uint8_t(rep.y), 0, pos.w, tree.representativeValue[source].x};

    // Upper bounds for run descriptors, computed once per tree, independent of the camera.
    ++chunks[node.start / perChunk].capacity[0];
    if (node.childCount)
      continue;
    const size_t end = size_t(node.start) + node.count;
    for (size_t at = node.start; at < end;) {
      auto& capacity = chunks[at / perChunk].capacity;
      const size_t count = std::min(end - at, perChunk - at % perChunk);
      capacity[8] += uint32_t(count / 256);
      const size_t tail = count % 256;
      if (tail) {
        size_t bucket = 0;
        while ((1u << bucket) < tail)
          ++bucket;
        ++capacity[bucket];
      }
      at += count;
    }
  }
  if (order.size() != n)
    return false;
  for (auto& chunk : chunks) {
    uint64_t total = 0;
    for (size_t k = 0; k < bucketCount; ++k) {
      chunk.offset[k] = uint32_t(total);
      total += chunk.capacity[k];
    }
    if (!total || total > limit / sizeof(glm::uvec2))
      return false;
  }

  if (!classify_)
    initPipelines();
  maxLeafCount_ = tree.maxLeafCount;
  auto device = context_.device();
  WebGPUBuffer nodes(context_.makeBuffer(WGPUBufferUsage_Storage, n * sizeof(Node), packed.data()));
  WebGPUBuffer representatives(
      context_.makeBuffer(WGPUBufferUsage_Storage, n * sizeof(RenderParticle), reps.data()));
  auto queue = [&](size_t capacity) {
    return context_.makeBuffer(WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst,
                               (1 + capacity) * sizeof(uint32_t));
  };
  frontier_[0].reset(queue(maxFrontier));
  frontier_[1].reset(queue(maxFrontier));
  accepted_.reset(queue(n));
  dispatchArgs_.reset(context_.makeBuffer(
      WGPUBufferUsage_Indirect | WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst, 3 * sizeof(uint32_t)));
  WebGPUBindLayout classifyLayout(wgpuComputePipelineGetBindGroupLayout(classify_, 0));
  WebGPUBindLayout scheduleLayout(wgpuComputePipelineGetBindGroupLayout(schedule_, 0));
  WebGPUBindLayout rangesLayout(wgpuComputePipelineGetBindGroupLayout(buildRanges_, 0));
  for (int i = 0; i < 2; ++i) {
    frontierGroups_[i] = bind(
        device, classifyLayout,
        {{0, nodes}, {1, frontier_[i]}, {2, frontier_[1 - i]}, {3, accepted_}, {4, view_}, {5, counters_}});
    scheduleGroups_[i] = bind(device, scheduleLayout, {{1, frontier_[i]}, {4, view_}, {6, dispatchArgs_}});
  }
  scheduleRanges_ = bind(device, scheduleLayout, {{1, accepted_}, {4, view_}, {6, dispatchArgs_}});
  for (size_t i = 0; i < chunks.size(); ++i) {
    auto& chunk = chunks[i];
    const size_t first = i * perChunk;
    const size_t count = std::min(perChunk, particles - first);
    WebGPUBuffer ordered(context_.makeBuffer(WGPUBufferUsage_Storage, count * sizeof(RenderParticle),
                                             scene.particleLodOrderedParticles.data() + first));
    ChunkUniform params{};
    params.firstEnd = glm::uvec4(first, first + count, 0, 0);
    std::array<Draw, bucketCount> args{};
    for (size_t k = 0; k < bucketCount; ++k) {
      params.offsets[k / 4][k % 4] = chunk.offset[k];
      args[k].vertices = 6u << k;
      if (chunk.capacity[k])
        ++drawCommands_;
    }
    WebGPUBuffer constants(context_.makeBuffer(WGPUBufferUsage_Uniform, sizeof(params), &params));
    const size_t ranges = size_t(chunk.offset.back()) + chunk.capacity.back();
    chunk.ranges.reset(
        context_.makeBuffer(WGPUBufferUsage_Storage | WGPUBufferUsage_Vertex, ranges * sizeof(glm::uvec2)));
    chunk.args.reset(
        context_.makeBuffer(WGPUBufferUsage_Storage | WGPUBufferUsage_Indirect | WGPUBufferUsage_CopyDst,
                            sizeof(args), args.data()));
    chunk.computeGroup =
        bind(device, rangesLayout,
             {{0, nodes}, {1, accepted_}, {7, constants}, {8, chunk.ranges}, {9, chunk.args}});
    chunk.renderGroup = bind(device, renderLayout_, {{0, ordered}, {1, representatives}});
  }
  chunks_ = std::move(chunks);
  return true;
}

bool WebGPUParticleLod::prepare(const RenderFrameState& frame, const RenderSceneData& scene)
{
  cacheHit_ = false;
  if (!attempted_ || revision_ != scene.particleLodTreeVersion) {
    clear();
    attempted_ = true;
    revision_ = scene.particleLodTreeVersion;
    if (!upload(scene)) {
      std::cerr
          << "WebGPU particle LOD tree is unavailable or exceeds storage limits; drawing full detail.\n";
      return false;
    }
  }
  if (chunks_.empty())
    return false;
  const auto& schedule = frame.runtime.scheduling;
  View view{};
  view.cameraFocal = glm::vec4(frame.camera.cameraPos, frame.matrices.focalPx);
  view.focusThreshold =
      glm::vec4(frame.camera.cameraTarget, std::max(0.05f, schedule.particleLod.screenPixelThreshold));
  const auto rows = glm::transpose(frame.matrices.projection * frame.matrices.view * frame.matrices.model);
  view.planes = {rows[3] + rows[0], rows[3] - rows[0], rows[3] + rows[1], rows[3] - rows[1]};
  for (auto& plane : view.planes)
    plane /= std::max(glm::length(glm::vec3(plane)), 1e-20f);
  view.limits = glm::uvec4(context_.limits().maxComputeWorkgroupsPerDimension, 0, 0, 0);
  const float hz = schedule.particleLod.proxyUpdateRateHz;
  const double elapsed = schedule.currentTimeSeconds - lastUpdate_;
  if (previous_ && (std::memcmp(&view, &*previous_, sizeof(View)) == 0 ||
                    (previous_->focusThreshold.w == view.focusThreshold.w && schedule.interactionActive &&
                     elapsed >= 0 && (hz <= 0 || elapsed < 1.0 / hz)))) {
    cacheHit_ = true;
    return true;
  }
  select(view);
  previous_ = view;
  lastUpdate_ = schedule.currentTimeSeconds;
  return true;
}

void WebGPUParticleLod::select(const View& view)
{
  wgpuQueueWriteBuffer(context_.queue(), view_, 0, &view, sizeof(view));
  const uint32_t root[] = {1, 0}, oneGroup[] = {1, 1, 1};
  wgpuQueueWriteBuffer(context_.queue(), frontier_[0], 0, root, sizeof(root));
  wgpuQueueWriteBuffer(context_.queue(), dispatchArgs_, 0, oneGroup, sizeof(oneGroup));
  std::array<Draw, bucketCount> args{};
  for (size_t k = 0; k < args.size(); ++k)
    args[k].vertices = 6u << k;
  for (const auto& chunk : chunks_)
    wgpuQueueWriteBuffer(context_.queue(), chunk.args, 0, args.data(), sizeof(args));

  WebGPUHandle<WGPUCommandEncoder, wgpuCommandEncoderRelease> encoder(
      wgpuDeviceCreateCommandEncoder(context_.device(), nullptr));
  constexpr auto bytes = sizeof(StatsSample::values);
  wgpuCommandEncoderClearBuffer(encoder, counters_, 0, bytes);
  wgpuCommandEncoderClearBuffer(encoder, accepted_, 0, sizeof(uint32_t));
  auto run = [&](WGPUComputePipeline pipeline, WGPUBindGroup group, bool indirect) {
    WebGPUHandle<WGPUComputePassEncoder, wgpuComputePassEncoderRelease> pass(
        wgpuCommandEncoderBeginComputePass(encoder, nullptr));
    wgpuComputePassEncoderSetPipeline(pass, pipeline);
    wgpuComputePassEncoderSetBindGroup(pass, 0, group, 0, nullptr);
    if (indirect)
      wgpuComputePassEncoderDispatchWorkgroupsIndirect(pass, dispatchArgs_, 0);
    else
      wgpuComputePassEncoderDispatchWorkgroups(pass, 1, 1, 1);
    wgpuComputePassEncoderEnd(pass);
  };
  for (uint32_t depth = 0; depth < depthCount_; ++depth) {
    const uint32_t i = depth % 2;
    wgpuCommandEncoderClearBuffer(encoder, frontier_[1 - i], 0, sizeof(uint32_t));
    run(classify_, frontierGroups_[i], true);
    // Only children of expanded nodes enter the next indirect dispatch.
    if (depth + 1 < depthCount_)
      run(schedule_, scheduleGroups_[1 - i], false);
  }
  run(schedule_, scheduleRanges_, false);
  for (const auto& chunk : chunks_)
    run(buildRanges_, chunk.computeGroup, true);
  // Only diagnostics cross back to the host. Drawing never waits for this map.
  struct Readback {
    WebGPUBuffer buffer;
    std::shared_ptr<StatsSample> sample;
  };
  sample_ = std::make_shared<StatsSample>();
  auto read = std::make_unique<Readback>();
  read->sample = sample_;
  read->buffer.reset(context_.makeBuffer(WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst, bytes));
  wgpuCommandEncoderCopyBufferToBuffer(encoder, counters_, 0, read->buffer, 0, bytes);
  context_.submit(encoder);
  auto buffer = static_cast<WGPUBuffer>(read->buffer);
  wgpuBufferMapAsync(
      buffer, WGPUMapMode_Read, 0, bytes,
      [](WGPUBufferMapAsyncStatus status, void* userdata) {
        std::unique_ptr<Readback> result(static_cast<Readback*>(userdata));
        if (status != WGPUBufferMapAsyncStatus_Success)
          return;
        const auto* data = wgpuBufferGetConstMappedRange(result->buffer, 0, sizeof(StatsSample::values));
        std::memcpy(result->sample->values.data(), data, sizeof(StatsSample::values));
        wgpuBufferUnmap(result->buffer);
        result->sample->ready.store(true, std::memory_order_release);
      },
      read.release());
}

void WebGPUParticleLod::draw(WGPURenderPassEncoder pass) const
{
  for (const auto& chunk : chunks_) {
    wgpuRenderPassEncoderSetBindGroup(pass, 1, chunk.renderGroup, 0, nullptr);
    for (size_t k = 0; k < bucketCount; ++k) {
      if (!chunk.capacity[k])
        continue;
      wgpuRenderPassEncoderSetVertexBuffer(pass, 0, chunk.ranges,
                                           size_t(chunk.offset[k]) * sizeof(glm::uvec2),
                                           size_t(chunk.capacity[k]) * sizeof(glm::uvec2));
      wgpuRenderPassEncoderDrawIndirect(pass, chunk.args, k * sizeof(Draw));
    }
  }
}

void WebGPUParticleLod::reportStats(RenderBackendTimingInfo& timing) const
{
  if (!sample_ || !sample_->ready.load(std::memory_order_acquire))
    return;
  const auto& v = sample_->values;
  timing.particleGpuLodStatsKnown = true;
  timing.particleGpuLodFrustumCulledNodes = v[0];
  timing.particleGpuLodExpandedNodes = v[1];
  timing.particleGpuLodProxyCount = timing.particleGpuLodAcceptedProxyNodes = v[2];
  timing.particleGpuLodLeafRangeCount = timing.particleGpuLodAcceptedLeafRanges = v[3];
  timing.particleGpuLodMergedLeafRangeCount = v[3];
  timing.particleGpuLodLeafParticleCount = v[4];
  timing.particleGpuLodVisitedNodes = uint64_t(v[0]) + v[1] + v[2] + v[3];
  timing.particleGpuLodAppendedChildren = timing.particleGpuLodVisitedNodes - 1;
  timing.particleGpuLodMaxLeafCount = maxLeafCount_;
  timing.particleGpuLodGeneratedDrawCommands = drawCommands_;
}

void WebGPUParticleLod::clear()
{
  chunks_.clear();
  frontierGroups_ = {};
  scheduleGroups_ = {};
  scheduleRanges_.reset();
  frontier_ = {};
  dispatchArgs_.reset();
  accepted_.reset();
  depthCount_ = drawCommands_ = 0;
  sample_.reset();
  previous_.reset();
  attempted_ = false;
  cacheHit_ = false;
}
