#pragma once

#include "platform/webgpu_context.h"
#include "projection/projection_gpu_backend.h"
#include <array>
#include <memory>

// The jump-flood result depends only on the grid and particle positions.
// Keep labels on the device across changes to quantities and transfer functions.
class WebGPUProjection {
public:
  explicit WebGPUProjection(WebGPUContext* context = nullptr) : context_(context) {}
  bool run(const ProjectionGpuMapInput& input, bool voronoi, bool opacity, ProjectionGpuMapOutput& output);

private:
  enum Kernel { Sph, Flood, Integrate, Opacity, KernelCount };
  using Pipeline = WebGPUHandle<WGPUComputePipeline, wgpuComputePipelineRelease>;
  WGPUComputePipeline pipeline(Kernel kernel);
  bool dispatch(Kernel kernel, size_t count, std::initializer_list<WGPUBuffer> buffers);
  bool prepareLabels(const ProjectionGpuMapInput& input, size_t voxels, WGPUBuffer particles,
                     WGPUBuffer uniforms);
  bool read(WGPUBuffer buffer, std::vector<float>& values, size_t count);

  std::unique_ptr<WebGPUContext> owned_;
  WebGPUContext* context_;
  std::array<Pipeline, KernelCount> pipelines_;
  WebGPUBuffer labels_;
  size_t labelKey_ = 0;
};
