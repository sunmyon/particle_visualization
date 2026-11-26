#include "projection/webgpu_projection_backend.h"
#include "projection/projection_gpu_layout.h"
#include "webgpu_shader_source.h"

#include <chrono>
#include <cstring>
#include <iostream>

namespace {
using namespace projection_gpu;

size_t labelKey(const ProjectionGpuMapInput& input)
{
  size_t key = 1469598103934665603ull;
  auto add = [&](uint32_t v) {
    key ^= v;
    key *= 1099511628211ull;
  };
  auto addFloat = [&](float value) {
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    add(bits);
  };
  add(input.width);
  add(input.height);
  add(input.depth);
  addFloat(input.dx);
  addFloat(input.dy);
  addFloat(input.dz);
  for (float v : input.xminLocal)
    addFloat(v);
  add(static_cast<uint32_t>(input.particles.size()));
  // Voronoi particles are already expressed in the projection basis.
  for (const auto& p : input.particles)
    for (float v : p.pos)
      addFloat(v);
  return key;
}

// Contiguous tile lists keep the pixel gather proportional to local
// particle coverage. Use the same projected centers for binning and shading.
bool buildSphTiles(const ProjectionGpuMapInput& input, std::vector<PackedParticle>& particles,
                   size_t maxBytes, std::vector<uint32_t>& offsets, std::vector<uint32_t>& indices)
{
  constexpr int tileSize = 8;
  const size_t nx = (size_t(input.width) + tileSize - 1) / tileSize;
  const size_t ny = (size_t(input.height) + tileSize - 1) / tileSize;
  if (nx * ny + 1 > maxBytes / sizeof(uint32_t))
    return false;
  offsets.assign(nx * ny + 1, 0);
  const float minRadius = 0.5001f * glm::length(glm::vec2(input.dx, input.dy));
  for (auto& p : particles) {
    const glm::vec3 diff = glm::vec3(p.posVal[0], p.posVal[1], p.posVal[2]) - input.center;
    p.posVal[0] = glm::dot(diff, input.uAxis);
    p.posVal[1] = glm::dot(diff, input.vAxis);
  }
  auto visit = [&](const PackedParticle& p, auto record) {
    const float h = p.densityMassHsmlPad[2];
    if (!(h > 0) || !std::isfinite(h) || !std::isfinite(p.posVal[0]) || !std::isfinite(p.posVal[1]) ||
        !std::isfinite(p.posVal[3]) || !std::isfinite(p.densityMassHsmlPad[0]) ||
        !std::isfinite(p.densityMassHsmlPad[1]))
      return;
    const float radius = std::max(h, minRadius);
    auto bounds = [&](int axis, float spacing, int n) {
      const double pos = double(p.posVal[axis]) - input.xminLocal[axis];
      const int lo = int(std::clamp(std::floor((pos - radius) / spacing), 0.0, double(n)));
      const int hi = int(std::clamp(std::ceil((pos + radius) / spacing), 0.0, double(n)));
      return std::pair<size_t, size_t>{size_t(lo) / tileSize, (size_t(hi) + tileSize - 1) / tileSize};
    };
    const auto x = bounds(0, input.dx, input.width), y = bounds(1, input.dy, input.height);
    for (size_t j = y.first; j < y.second; ++j)
      for (size_t i = x.first; i < x.second; ++i)
        record(j * nx + i);
  };
  for (const auto& p : particles)
    visit(p, [&](size_t tile) { ++offsets[tile + 1]; });
  uint64_t total = 0;
  for (auto& count : offsets) {
    total += count;
    if (total > std::min<uint64_t>(UINT32_MAX, maxBytes / 4))
      return false;
    count = static_cast<uint32_t>(total);
  }
  indices.resize(std::max<uint64_t>(1, total)); // WebGPU buffer bindings must be nonempty.
  auto cursor = offsets;
  for (uint32_t i = 0; i < particles.size(); ++i)
    visit(particles[i], [&](size_t tile) { indices[cursor[tile]++] = i; });
  return true;
}

} // namespace

WGPUComputePipeline WebGPUProjection::pipeline(Kernel kernel)
{
  if (!pipelines_[kernel]) {
    constexpr const char* sources[] = {webgpu_shader::sph, webgpu_shader::flood, webgpu_shader::integrate,
                                       webgpu_shader::opacity};
    auto shader = kernel == Sph
                      ? CreateWebGPUShader(context_->device(), sources[kernel])
                      : CreateWebGPUGlslShader(context_->device(), sources[kernel], WGPUShaderStage_Compute);
    WGPUComputePipelineDescriptor desc{};
    desc.compute.module = shader;
    desc.compute.entryPoint = "main";
    pipelines_[kernel].reset(wgpuDeviceCreateComputePipeline(context_->device(), &desc));
  }
  return pipelines_[kernel];
}

bool WebGPUProjection::dispatch(Kernel kernel, size_t count, std::initializer_list<WGPUBuffer> buffers)
{
  const uint32_t groups = static_cast<uint32_t>((count + 255) / 256);
  const uint32_t x = std::min(groups, context_->limits().maxComputeWorkgroupsPerDimension);
  const uint32_t y = (groups + x - 1) / x;
  if (y > context_->limits().maxComputeWorkgroupsPerDimension)
    return false;
  const auto compute = pipeline(kernel);
  WebGPUBindLayout layout(wgpuComputePipelineGetBindGroupLayout(compute, 0));
  std::vector<WGPUBindGroupEntry> entries;
  for (WGPUBuffer buffer : buffers) {
    WGPUBindGroupEntry entry{};
    entry.binding = static_cast<uint32_t>(entries.size());
    entry.buffer = buffer;
    entry.size = wgpuBufferGetSize(buffer);
    entries.push_back(entry);
  }
  WGPUBindGroupDescriptor desc{};
  desc.layout = layout;
  desc.entryCount = entries.size();
  desc.entries = entries.data();
  WebGPUBindGroup group(wgpuDeviceCreateBindGroup(context_->device(), &desc));
  WebGPUHandle<WGPUCommandEncoder, wgpuCommandEncoderRelease> encoder(
      wgpuDeviceCreateCommandEncoder(context_->device(), nullptr));
  WebGPUHandle<WGPUComputePassEncoder, wgpuComputePassEncoderRelease> pass(
      wgpuCommandEncoderBeginComputePass(encoder, nullptr));
  wgpuComputePassEncoderSetPipeline(pass, compute);
  wgpuComputePassEncoderSetBindGroup(pass, 0, group, 0, nullptr);
  wgpuComputePassEncoderDispatchWorkgroups(pass, x, y, 1);
  wgpuComputePassEncoderEnd(pass);
  context_->submit(encoder);
  return true;
}

bool WebGPUProjection::prepareLabels(const ProjectionGpuMapInput& input, size_t voxels, WGPUBuffer particles,
                                     WGPUBuffer uniforms)
{
  const auto key = labelKey(input);
  if (labels_ && labelKey_ == key)
    return true;
  labels_.reset();
  auto seeds = BuildSeedLabels(input, voxels);
  if (std::none_of(seeds.begin(), seeds.end(), [](int v) { return v >= 0; }))
    return false;
  const size_t bytes = voxels * sizeof(int32_t);
  WebGPUBuffer a(context_->makeBuffer(WGPUBufferUsage_Storage, bytes, seeds.data()));
  WebGPUBuffer b(context_->makeBuffer(WGPUBufferUsage_Storage, bytes));
  auto* current = &a;
  auto* next = &b;
  for (auto step : JumpFloodSteps(input)) {
    StepUniform uniform{};
    uniform.stepSize = step;
    WebGPUBuffer stepBuffer(context_->makeBuffer(WGPUBufferUsage_Storage, sizeof(uniform), &uniform));
    if (!dispatch(Flood, voxels, {particles, uniforms, *current, *next, stepBuffer}))
      return false;
    std::swap(current, next);
  }
  wgpuBufferReference(*current);
  labels_.reset(*current);
  labelKey_ = key;
  return true;
}

bool WebGPUProjection::read(WGPUBuffer buffer, std::vector<float>& values, size_t count)
{
  const size_t bytes = count * sizeof(float);
  WebGPUBuffer staging(context_->makeBuffer(WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst, bytes));
  WebGPUHandle<WGPUCommandEncoder, wgpuCommandEncoderRelease> encoder(
      wgpuDeviceCreateCommandEncoder(context_->device(), nullptr));
  wgpuCommandEncoderCopyBufferToBuffer(encoder, buffer, 0, staging, 0, bytes);
  context_->submit(encoder);
  bool mapped = false;
  wgpuBufferMapAsync(
      staging, WGPUMapMode_Read, 0, bytes,
      [](WGPUBufferMapAsyncStatus status, void* result) {
        *static_cast<bool*>(result) = status == WGPUBufferMapAsyncStatus_Success;
      },
      &mapped);
  wgpuDevicePoll(context_->device(), true, nullptr);
  if (!mapped)
    return false;
  const auto* data = static_cast<const float*>(wgpuBufferGetConstMappedRange(staging, 0, bytes));
  values.assign(data, data + count);
  wgpuBufferUnmap(staging);
  return true;
}

bool WebGPUProjection::run(const ProjectionGpuMapInput& input, bool voronoi, bool opacity,
                           ProjectionGpuMapOutput& output)
{
  output = {};
  if (input.width <= 0 || input.height <= 0 || !(input.dx > 0 && input.dy > 0) || input.particles.empty() ||
      (voronoi && (input.depth <= 0 || !(input.dz > 0))))
    return false;
  if (!std::isfinite(input.dx) || !std::isfinite(input.dy) || (voronoi && !std::isfinite(input.dz)) ||
      std::any_of(std::begin(input.xminLocal), std::end(input.xminLocal),
                  [](float x) { return !std::isfinite(x); }))
    return false;
  if (!context_) {
    owned_ = std::make_unique<WebGPUContext>();
    if (!owned_->initHeadless(1, 1))
      return false;
    context_ = owned_.get();
  }
  const auto start = std::chrono::steady_clock::now();
  const uint64_t pixels = uint64_t(input.width) * input.height;
  const uint64_t maxBytes =
      std::min(context_->limits().maxStorageBufferBindingSize, context_->limits().maxBufferSize);
  const size_t channels = opacity ? 3u : 1u;
  if (input.particles.size() > maxBytes / sizeof(PackedParticle) || input.particles.size() > INT32_MAX ||
      pixels > UINT32_MAX / channels || pixels > maxBytes / (channels * sizeof(float)) ||
      (voronoi && pixels > std::min<uint64_t>(UINT32_MAX, maxBytes / 4) / input.depth)) {
    std::cerr << "WebGPU projection exceeds the device storage limits.\n";
    return false;
  }
  if (opacity && (!voronoi || input.transferComponents.empty() || input.colorMapSize < 1 ||
                  size_t(input.colorMapSize) > std::min<uint64_t>(input.colorMap.size() / 3, maxBytes / 12)))
    return false;

  auto packed = PackParticles(input);
  std::vector<uint32_t> offsets, indices;
  if (!voronoi && !buildSphTiles(input, packed, maxBytes, offsets, indices))
    return false;
  WebGPUBuffer particles(
      context_->makeBuffer(WGPUBufferUsage_Storage, packed.size() * sizeof(PackedParticle), packed.data()));
  constexpr auto resultUsage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc;
  WebGPUBuffer values(context_->makeBuffer(resultUsage, pixels * channels * sizeof(float)));
  WebGPUBuffer weights(context_->makeBuffer(resultUsage, pixels * sizeof(float)));
  bool ok = false;
  if (!voronoi) {
    const auto params = BuildProjectionUniforms(input);
    WebGPUBuffer uniforms(context_->makeBuffer(WGPUBufferUsage_Uniform, sizeof(params), &params));
    WebGPUBuffer tiles(context_->makeBuffer(WGPUBufferUsage_Storage, offsets.size() * 4, offsets.data()));
    WebGPUBuffer members(context_->makeBuffer(WGPUBufferUsage_Storage, indices.size() * 4, indices.data()));
    ok = dispatch(Sph, pixels, {particles, uniforms, values, weights, tiles, members});
  } else {
    const auto params = BuildUniforms(input);
    WebGPUBuffer uniforms(context_->makeBuffer(WGPUBufferUsage_Uniform, sizeof(params), &params));
    if (!prepareLabels(input, pixels * input.depth, particles, uniforms))
      return false;
    if (opacity) {
      std::vector<PackedTransferComponent> tf(params.tfCount);
      for (size_t i = 0; i < tf.size(); ++i) {
        const auto& src = input.transferComponents[i];
        tf[i].type = std::clamp(src.type, 0, 2);
        tf[i].center = src.center;
        tf[i].width = src.width;
        tf[i].amplitude = src.amplitude;
        tf[i].logDomain = src.logDomain;
      }
      WebGPUBuffer transfer(
          context_->makeBuffer(WGPUBufferUsage_Storage, tf.size() * sizeof(tf[0]), tf.data()));
      WebGPUBuffer colors(context_->makeBuffer(WGPUBufferUsage_Storage, size_t(input.colorMapSize) * 12,
                                               input.colorMap.data()));
      ok = dispatch(Opacity, pixels, {particles, uniforms, labels_, values, weights, transfer, colors});
    } else {
      ok = dispatch(Integrate, pixels, {particles, uniforms, labels_, values, weights});
    }
  }
  ProjectionGpuMapOutput result;
  if (!ok || !read(values, opacity ? result.rgb : result.values, channels * pixels) ||
      !read(weights, result.weights, pixels))
    return false;
  result.elapsedMs =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  output = std::move(result);
  return true;
}
