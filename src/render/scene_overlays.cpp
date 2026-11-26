#include "render/scene_overlays.h"
#include "render/colormap_defs.h"
#include "render/render_system.h"
#include <imgui.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

namespace {
float Lerp(float a, float b, float t)
{
  return a + (b - a) * t;
}

std::array<unsigned char, 4> SampleColormap(const ColormapDef& def, float t)
{
  if (!def.data || def.count <= 0) {
    return {255, 255, 255, 255};
  }
  if (def.count == 1) {
    return {
      static_cast<unsigned char>(std::clamp(def.data[0], 0.0f, 1.0f) * 255.0f),
      static_cast<unsigned char>(std::clamp(def.data[1], 0.0f, 1.0f) * 255.0f),
      static_cast<unsigned char>(std::clamp(def.data[2], 0.0f, 1.0f) * 255.0f),
      255
    };
  }

  const float x = std::clamp(t, 0.0f, 1.0f) * static_cast<float>(def.count - 1);
  const int i0 = std::clamp(static_cast<int>(x), 0, def.count - 1);
  const int i1 = std::min(i0 + 1, def.count - 1);
  const float f = x - static_cast<float>(i0);
  std::array<unsigned char, 4> rgba{};
  for (int c = 0; c < 3; ++c) {
    const float v0 = def.data[i0 * 3 + c];
    const float v1 = def.data[i1 * 3 + c];
    rgba[c] = static_cast<unsigned char>(
      std::clamp(Lerp(v0, v1, f), 0.0f, 1.0f) * 255.0f);
  }
  rgba[3] = 255;
  return rgba;
}

ImU32 SampleColormapColorU32(int colormapIndex, float t)
{
  const ColormapDef* defs = AvailableColormaps();
  const int count = AvailableColormapCount();
  if (!defs || count <= 0) {
    return IM_COL32(255, 255, 255, 255);
  }
  const int index = std::clamp(colormapIndex, 0, count - 1);
  const std::array<unsigned char, 4> rgba = SampleColormap(defs[index], t);
  return IM_COL32(rgba[0], rgba[1], rgba[2], rgba[3]);
}

struct ColorbarLayoutPixels {
  float left = 0.0f;
  float right = 0.0f;
  float top = 0.0f;
  float bottom = 0.0f;
  float offsetX = 0.0f;
  float offsetY = 0.0f;
};

ColorbarLayoutPixels ComputeColorbarLayoutPixels(
  const RenderFrameState& frame)
{
  const auto& settings = frame.runtime.colorbar.layout;
  const float width = static_cast<float>(frame.viewport.width);
  const float height = static_cast<float>(frame.viewport.height);

  ColorbarLayoutPixels layout;
  layout.left = width - settings.width - settings.margin;
  layout.right = width - settings.margin;
  layout.bottom = height - settings.margin;
  layout.top = height - settings.height - settings.margin;
  layout.offsetX = static_cast<float>(frame.viewport.x);
  layout.offsetY = static_cast<float>(frame.viewport.y);
  return layout;
}

ImVec2 PhysicalToImGui(float x, float y)
{
  const ImGuiIO& io = ImGui::GetIO();
  const float scaleX = io.DisplayFramebufferScale.x > 0.0f
                         ? io.DisplayFramebufferScale.x
                         : 1.0f;
  const float scaleY = io.DisplayFramebufferScale.y > 0.0f
                         ? io.DisplayFramebufferScale.y
                         : 1.0f;
  return ImVec2(x / scaleX, y / scaleY);
}

ImVec2 PhysicalToImGui(float x, float y, const ColorbarLayoutPixels& layout)
{
  return PhysicalToImGui(x + layout.offsetX, y + layout.offsetY);
}

glm::vec3 SafeNormalize(const glm::vec3& v, const glm::vec3& fallback)
{
  const float len2 = glm::dot(v, v);
  if (len2 <= 1.0e-20f) {
    return fallback;
  }
  return v / std::sqrt(len2);
}

bool ProjectWorldToImGui(const RenderFrameState& frame,
                         const glm::vec3& pos,
                         ImVec2& out)
{
  if (!frame.valid || frame.viewport.width <= 0 || frame.viewport.height <= 0) {
    return false;
  }

  const glm::mat4 mvp =
    frame.matrices.projection * frame.matrices.view * frame.matrices.model;
  const glm::vec4 clip = mvp * glm::vec4(pos, 1.0f);
  if (clip.w <= 1.0e-8f) {
    return false;
  }

  const glm::vec3 ndc = glm::vec3(clip) / clip.w;
  if (ndc.z < -1.0f || ndc.z > 1.0f) {
    return false;
  }

  const float x =
    static_cast<float>(frame.viewport.x) +
    (ndc.x * 0.5f + 0.5f) * static_cast<float>(frame.viewport.width);
  const float y =
    static_cast<float>(frame.viewport.y) +
    (1.0f - (ndc.y * 0.5f + 0.5f)) *
      static_cast<float>(frame.viewport.height);
  out = PhysicalToImGui(x, y);
  return true;
}

void DrawProjectedWorldLine(ImDrawList& drawList,
                            const RenderFrameState& frame,
                            const glm::vec3& a,
                            const glm::vec3& b,
                            ImU32 color,
                            float thickness)
{
  ImVec2 p0;
  ImVec2 p1;
  if (ProjectWorldToImGui(frame, a, p0) &&
      ProjectWorldToImGui(frame, b, p1)) {
    drawList.AddLine(p0, p1, color, thickness);
  }
}

void DrawCrossGizmoOverlay(ImDrawList& drawList,
                           const RenderFrameState& frame)
{
  const auto& cross = frame.runtime.crossGizmo;
  if (!cross.show) {
    return;
  }

  const glm::vec3 forward =
    SafeNormalize(frame.camera.cameraTarget - frame.camera.cameraPos,
                  glm::vec3(0.0f, 0.0f, -1.0f));
  const glm::vec3 right =
    SafeNormalize(glm::cross(forward, frame.camera.cameraUp),
                  glm::vec3(1.0f, 0.0f, 0.0f));
  const glm::vec3 up =
    SafeNormalize(glm::cross(right, forward),
                  glm::vec3(0.0f, 1.0f, 0.0f));

  const glm::vec3 center = frame.camera.cameraTarget;
  const float size = std::max(cross.size, 0.0f);
  constexpr float kCrossThickness = 2.0f;
  const ImU32 white = IM_COL32(255, 255, 255, 235);
  DrawProjectedWorldLine(drawList,
                         frame,
                         center - (right + up) * size,
                         center + (right + up) * size,
                         white,
                         kCrossThickness);
  DrawProjectedWorldLine(drawList,
                         frame,
                         center - (right - up) * size,
                         center + (right - up) * size,
                         white,
                         kCrossThickness);
  DrawProjectedWorldLine(drawList,
                         frame,
                         center - up * size,
                         center + up * size,
                         white,
                         kCrossThickness);
}

void DrawCoordAxesOverlay(ImDrawList& drawList,
                          const RenderFrameState& frame)
{
  if (!frame.runtime.coordAxes.show || frame.viewport.width <= 0 ||
      frame.viewport.height <= 0) {
    return;
  }

  const float axisLength =
    0.085f * static_cast<float>(std::min(frame.viewport.width,
                                         frame.viewport.height));
  const float originX =
    static_cast<float>(frame.viewport.x) +
    static_cast<float>(frame.viewport.width) * 0.90f;
  const float originY =
    static_cast<float>(frame.viewport.y) +
    static_cast<float>(frame.viewport.height) * 0.84f;
  const ImVec2 origin = PhysicalToImGui(originX, originY);
  const glm::mat3 viewRot(frame.matrices.view);

  auto drawAxis = [&](const glm::vec3& axis,
                      ImU32 color,
                      const char* label) {
    const glm::vec3 rotated = viewRot * axis;
    const ImVec2 end = PhysicalToImGui(originX + rotated.x * axisLength,
                                       originY - rotated.y * axisLength);
    drawList.AddLine(origin, end, color, 3.0f);
    drawList.AddText(ImVec2(end.x + 4.0f, end.y + 4.0f), color, label);
  };

  drawAxis(glm::vec3(1.0f, 0.0f, 0.0f), IM_COL32(255, 80, 80, 240), "X");
  drawAxis(glm::vec3(0.0f, 1.0f, 0.0f), IM_COL32(80, 255, 80, 240), "Y");
  drawAxis(glm::vec3(0.0f, 0.0f, 1.0f), IM_COL32(240, 240, 255, 240), "Z");
}

void DrawGizmoOverlays(const RenderFrameState& frame)
{
  if (!frame.valid) {
    return;
  }
  ImDrawList* drawList = ImGui::GetBackgroundDrawList();
  if (!drawList) {
    return;
  }
  DrawCrossGizmoOverlay(*drawList, frame);
  DrawCoordAxesOverlay(*drawList, frame);
}

void DrawColorbarOverlay(const RenderFrameState& frame)
{
  if (!frame.valid || !frame.runtime.colorbar.show) {
    return;
  }
  const int particleType =
    std::clamp(frame.runtime.colorbar.sourceParticleType,
               0,
               kNumParticleTypes - 1);
  const auto& visual = frame.particleVisual.types[particleType];
  const ColorbarLayoutPixels layout = ComputeColorbarLayoutPixels(frame);
  if (layout.right <= layout.left || layout.bottom <= layout.top) {
    return;
  }

  ImDrawList* drawList = ImGui::GetBackgroundDrawList();
  if (!drawList) {
    return;
  }

  constexpr int kSegments = 96;
  for (int i = 0; i < kSegments; ++i) {
    const float t0 = static_cast<float>(i) / static_cast<float>(kSegments);
    const float t1 = static_cast<float>(i + 1) / static_cast<float>(kSegments);
    const float x0 = layout.left + t0 * (layout.right - layout.left);
    const float x1 = layout.left + t1 * (layout.right - layout.left);
    const ImVec2 p0 = PhysicalToImGui(x0, layout.top, layout);
    const ImVec2 p1 = PhysicalToImGui(x1, layout.bottom, layout);
    const ImU32 c0 = SampleColormapColorU32(visual.colormapIndex, t0);
    const ImU32 c1 = SampleColormapColorU32(visual.colormapIndex, t1);
    drawList->AddRectFilledMultiColor(p0, p1, c0, c1, c1, c0);
  }

  const ImVec2 borderMin = PhysicalToImGui(layout.left, layout.top, layout);
  const ImVec2 borderMax = PhysicalToImGui(layout.right, layout.bottom, layout);
  drawList->AddRect(borderMin, borderMax, IM_COL32(255, 255, 255, 220));

  const int numTicks = std::max(frame.runtime.colorbar.numTicks, 2);
  for (int i = 0; i < numTicks; ++i) {
    const float t = static_cast<float>(i) / static_cast<float>(numTicks - 1);
    const float x = layout.left + t * (layout.right - layout.left);
    const float value = visual.colorMin + t * (visual.colorMax - visual.colorMin);
    const ImVec2 tick0 = PhysicalToImGui(x, layout.bottom, layout);
    const ImVec2 tick1 = PhysicalToImGui(x, layout.bottom + 4.0f, layout);
    drawList->AddLine(tick0, tick1, IM_COL32(255, 255, 255, 220));

    char label[32];
    std::snprintf(label, sizeof(label), "%.2f", value);
    ImVec2 textPos = PhysicalToImGui(x, layout.bottom + 7.0f, layout);
    textPos.x = std::floor(textPos.x + 0.5f);
    textPos.y = std::floor(textPos.y + 0.5f);
    drawList->AddText(textPos, IM_COL32(255, 255, 255, 255), label);
  }
}

} // namespace

void DrawParticleSceneOverlays(const RenderFrameState& frame)
{
  frame.overlay.particleLabels.draw(frame.matrices.view,
                                    frame.matrices.projection,
                                    frame.viewport);
  frame.overlay.scaleGuideLabels.draw(frame.camera,
                                      frame.matrices.view,
                                      frame.matrices.projection,
                                      frame.viewport);
  DrawColorbarOverlay(frame);
  DrawGizmoOverlays(frame);
}
