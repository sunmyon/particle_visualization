#pragma once

#include "projection/projection_gpu_backend.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace projection_gpu {
struct PackedParticle {
  float posVal[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  float densityMassHsmlPad[4] = {0.0f, 0.0f, 0.0f, 0.0f};
};

struct VoronoiUniforms {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t depth = 0;
  std::uint32_t particleCount = 0;
  float dx = 0.0f;
  float dy = 0.0f;
  float dz = 0.0f;
  float xminX = 0.0f;
  float xminY = 0.0f;
  float xminZ = 0.0f;
  std::uint32_t densityWeight = 0;
  std::uint32_t pad0 = 0;
  float renderColor[4] = {0.35f, 1.0f, 0.8f, 0.0f};
  std::uint32_t tfCount = 0;
  std::uint32_t colorMapSize = 0;
  std::uint32_t colorLogScale = 0;
  std::uint32_t pad1 = 0;
  float colorValueMin = 0.0f;
  float colorValueMax = 1.0f;
  float pad2[2] = {0.0f, 0.0f};
};

struct PackedTransferComponent {
  std::uint32_t type = 0;
  float center = 1.0f;
  float width = 1.0f;
  float amplitude = 0.0f;
  std::uint32_t logDomain = 1;
  float pad[3] = {0.0f, 0.0f, 0.0f};
};

struct SphUniforms {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t densityWeight = 0;
  std::uint32_t particleCount = 0;
  float dx = 0.0f;
  float dy = 0.0f;
  float xminX = 0.0f;
  float xminY = 0.0f;
  float center[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  float uAxis[4] = {1.0f, 0.0f, 0.0f, 0.0f};
  float vAxis[4] = {0.0f, 1.0f, 0.0f, 0.0f};
  float valueMin = 0.0f;
  float valueMax = 1.0f;
  float pad0 = 0.0f;
  float pad1 = 0.0f;
};

struct StepUniform {
  std::uint32_t stepSize = 1;
  std::uint32_t pad[3] = {0, 0, 0};
};

inline std::vector<PackedParticle> PackParticles(const ProjectionGpuMapInput& input)
{
  std::vector<PackedParticle> out;
  out.reserve(input.particles.size());
  for (const ProjectionGpuParticle& p : input.particles) {
    PackedParticle vp;
    vp.posVal[0] = p.pos[0];
    vp.posVal[1] = p.pos[1];
    vp.posVal[2] = p.pos[2];
    vp.posVal[3] = p.val;
    vp.densityMassHsmlPad[0] = p.density;
    vp.densityMassHsmlPad[1] = p.mass;
    vp.densityMassHsmlPad[2] = p.hsml;
    vp.densityMassHsmlPad[3] = p.colorVal;
    out.push_back(vp);
  }
  return out;
}

inline VoronoiUniforms BuildUniforms(const ProjectionGpuMapInput& input)
{
  VoronoiUniforms uniforms;
  uniforms.width = static_cast<std::uint32_t>(input.width);
  uniforms.height = static_cast<std::uint32_t>(input.height);
  uniforms.depth = static_cast<std::uint32_t>(input.depth);
  uniforms.particleCount = static_cast<std::uint32_t>(input.particles.size());
  uniforms.dx = input.dx;
  uniforms.dy = input.dy;
  uniforms.dz = input.dz;
  uniforms.xminX = input.xminLocal[0];
  uniforms.xminY = input.xminLocal[1];
  uniforms.xminZ = input.xminLocal[2];
  uniforms.densityWeight = input.densityWeight ? 1u : 0u;
  uniforms.renderColor[0] = input.renderColor[0];
  uniforms.renderColor[1] = input.renderColor[1];
  uniforms.renderColor[2] = input.renderColor[2];
  uniforms.tfCount = static_cast<std::uint32_t>(
      std::min<std::size_t>(input.transferComponents.size(), kProjectionGpuMaxTfComponents));
  uniforms.colorMapSize = static_cast<std::uint32_t>(input.colorMapSize);
  uniforms.colorLogScale = input.colorLogScale ? 1u : 0u;
  uniforms.colorValueMin = input.colorValueMin;
  uniforms.colorValueMax = input.colorValueMax;
  return uniforms;
}

inline SphUniforms BuildProjectionUniforms(const ProjectionGpuMapInput& input)
{
  SphUniforms uniforms;
  uniforms.width = static_cast<std::uint32_t>(input.width);
  uniforms.height = static_cast<std::uint32_t>(input.height);
  uniforms.densityWeight = input.densityWeight ? 1u : 0u;
  uniforms.particleCount = static_cast<std::uint32_t>(input.particles.size());
  uniforms.dx = input.dx;
  uniforms.dy = input.dy;
  uniforms.xminX = input.xminLocal[0];
  uniforms.xminY = input.xminLocal[1];
  uniforms.center[0] = input.center.x;
  uniforms.center[1] = input.center.y;
  uniforms.center[2] = input.center.z;
  uniforms.uAxis[0] = input.uAxis.x;
  uniforms.uAxis[1] = input.uAxis.y;
  uniforms.uAxis[2] = input.uAxis.z;
  uniforms.vAxis[0] = input.vAxis.x;
  uniforms.vAxis[1] = input.vAxis.y;
  uniforms.vAxis[2] = input.vAxis.z;
  uniforms.valueMin = input.valueMin;
  uniforms.valueMax = input.valueMax;
  return uniforms;
}

inline std::vector<std::int32_t> BuildSeedLabels(const ProjectionGpuMapInput& input, size_t voxelCount)
{
  std::vector<std::int32_t> seedLabels(voxelCount, -1);
  std::vector<float> seedDist2(voxelCount, std::numeric_limits<float>::infinity());
  const auto voxelIndex = [width = input.width, height = input.height](int i, int j, int k) {
    return static_cast<std::size_t>(k) * static_cast<std::size_t>(width) * static_cast<std::size_t>(height) +
           static_cast<std::size_t>(j) * static_cast<std::size_t>(width) + static_cast<std::size_t>(i);
  };

  for (std::size_t particleIndex = 0; particleIndex < input.particles.size(); ++particleIndex) {
    const ProjectionGpuParticle& p = input.particles[particleIndex];
    const int i =
        static_cast<int>(std::lround((p.pos[0] - (input.xminLocal[0] + 0.5f * input.dx)) / input.dx));
    const int j =
        static_cast<int>(std::lround((p.pos[1] - (input.xminLocal[1] + 0.5f * input.dy)) / input.dy));
    const int k = static_cast<int>(std::lround((p.pos[2] - input.xminLocal[2]) / input.dz));
    if (i < 0 || i >= input.width || j < 0 || j >= input.height || k < 0 || k >= input.depth) {
      continue;
    }
    const float cx = input.xminLocal[0] + (static_cast<float>(i) + 0.5f) * input.dx;
    const float cy = input.xminLocal[1] + (static_cast<float>(j) + 0.5f) * input.dy;
    const float cz = input.xminLocal[2] + static_cast<float>(k) * input.dz;
    const float dx = p.pos[0] - cx;
    const float dy = p.pos[1] - cy;
    const float dz = p.pos[2] - cz;
    const float dist2 = dx * dx + dy * dy + dz * dz;
    const std::size_t idx = voxelIndex(i, j, k);
    if (dist2 < seedDist2[idx]) {
      seedDist2[idx] = dist2;
      seedLabels[idx] = static_cast<std::int32_t>(particleIndex);
    }
  }

  return seedLabels;
}
inline std::vector<std::uint32_t> JumpFloodSteps(const ProjectionGpuMapInput& input)
{
  int maxDim = std::max(input.width, std::max(input.height, input.depth));
  std::uint32_t step = 1u;
  while (step < static_cast<std::uint32_t>((maxDim + 1) / 2)) {
    step <<= 1u;
  }
  std::vector<std::uint32_t> steps;
  for (; step >= 1u; step >>= 1u) {
    steps.push_back(step);
    if (step == 1u) {
      break;
    }
  }
  steps.push_back(1u);
  steps.push_back(1u);

  return steps;
}

} // namespace projection_gpu
