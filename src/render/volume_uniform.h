#pragma once

#include "render/colormap_defs.h"
#include "render/render_system.h"
#include <algorithm>
#include <array>

constexpr std::size_t kVolumeTransferGroups = 4;
constexpr std::size_t kVolumeTransferSlots = kVolumeTransferGroups * 4;

struct VolumeUniform {
  glm::mat4 invProjection{1.0f};
  glm::mat4 invView{1.0f};
  glm::vec4 cameraForwardFocal{0.0f, 0.0f, -1.0f, 1.0f};
  glm::vec4 rayParams{2.0f, 1.0f, 0.0f, 1.0e-4f};
  glm::vec4 baseColorAndMode{0.6f, 0.7f, 1.0f, 0.0f};
  glm::vec4 tfRangeScale{1.0e-6f, 1.0f, 1.0f, 0.0f};
  glm::ivec4 tfControl{1, 0, -1, 0};
  glm::ivec4 colorControl{1, 1, 0, 0};
  glm::vec4 opticalParams{0.0f, 1.0f, 1.0f, 0.0f};
  std::array<glm::ivec4, kVolumeTransferGroups> tfType{};
  std::array<glm::ivec4, kVolumeTransferGroups> tfLogDomain{};
  std::array<glm::vec4, kVolumeTransferGroups> tfCenter{};
  std::array<glm::vec4, kVolumeTransferGroups> tfWidth{};
  std::array<glm::vec4, kVolumeTransferGroups> tfAmp{};
};

inline VolumeUniform BuildVolumeUniform(const RenderFrameState& frame, int root, float focalScale = 1.0f,
                                        int debugModeOverride = -1)
{
  const RenderRuntimeState& render = frame.runtime;
  VolumeUniform uniform;
  uniform.invProjection = frame.matrices.invProj;
  uniform.invView = frame.matrices.invView;
  uniform.cameraForwardFocal = glm::vec4(frame.matrices.camForward, frame.matrices.focalPx * focalScale);
  uniform.rayParams = glm::vec4(render.volume.pixelThreshold, render.volume.tauMax, render.volume.stepBias,
                                render.volume.skipEpsilon);
  uniform.baseColorAndMode =
      glm::vec4(render.volume.baseColor, static_cast<float>(std::clamp(render.volume.colorMode, 0, 2)));
  uniform.tfRangeScale = glm::vec4(render.volume.tfValueMin, render.volume.tfValueMax,
                                   render.volume.tfSigmaScale, render.volume.tfMaxSigma);
  uniform.tfControl = glm::ivec4(
      render.volume.tfLogScale ? 1 : 0,
      std::min(static_cast<int>(render.volume.tfComponents.size()), static_cast<int>(kVolumeTransferSlots)),
      root, debugModeOverride >= 0 ? debugModeOverride : render.volume.debugMode);
  uniform.colorControl =
      glm::ivec4(std::clamp(render.volume.colormapIndex, 0, std::max(0, AvailableColormapCount() - 1)),
                 std::max(1, AvailableColormapCount()), 0, 0);
  uniform.opticalParams =
      glm::vec4(static_cast<float>(std::clamp(render.volume.opticalModel, 0, 2)),
                std::max(render.volume.emissionScale, 0.0f), std::max(render.volume.absorptionScale, 0.0f),
                static_cast<float>(std::clamp(render.volume.maxSamplesPerCell, 1, 256)));

  for (std::size_t i = 0; i < kVolumeTransferSlots; ++i) {
    const std::size_t group = i / 4;
    const std::size_t slot = i & 3u;
    if (i < render.volume.tfComponents.size()) {
      const auto& comp = render.volume.tfComponents[i];
      uniform.tfType[group][slot] = comp.type;
      uniform.tfLogDomain[group][slot] = comp.logDomain ? 1 : 0;
      uniform.tfCenter[group][slot] = comp.center;
      uniform.tfWidth[group][slot] = comp.width;
      uniform.tfAmp[group][slot] = comp.amplitude;
    }
  }
  return uniform;
}
