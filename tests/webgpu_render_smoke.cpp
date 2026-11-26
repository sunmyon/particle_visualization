#include "platform/webgpu_context.h"
#include "platform/window_backend.h"
#include "render/render_system.h"
#include "projection/webgpu_projection_backend.h"
#ifdef PARTICLE_VIS_TEST_METAL_PROJECTION
#include "projection/metal_projection_backend.h"
#endif
#include <cmath>
#include <cstdlib>

#include "image/rgb_image.h"
#include "projection/projection_map_ui_state.h"
#include <imgui.h>
#include <imgui_impl_wgpu.h>
#include <iostream>

namespace {

RenderedFrame draw(WebGPUContext& context, RenderBackend& renderer, const RenderSceneData& scene,
                   RenderFrameState& frame, int width, int height, bool preview = false)
{
  if (!context.beginFrame(width, height))
    return {};
  ImGui::GetIO().DisplaySize = ImVec2(float(width), float(height));
  ImGui_ImplWGPU_NewFrame();
  ImGui::NewFrame();
  frame.viewport.width = frame.viewport.framebufferWidth = width;
  frame.viewport.height = frame.viewport.framebufferHeight = height;
  renderer.render(frame, scene);
  if (preview) {
    const auto image = renderer.makeProjectionPreviewUIState();
    if (image.valid)
      ImGui::GetForegroundDrawList()->AddImage(reinterpret_cast<ImTextureID>(image.textureId), ImVec2(0, 0),
                                               ImVec2(width, height));
  }
  ImGui::Render();
  ImGui_ImplWGPU_RenderDrawData(ImGui::GetDrawData(), context.pass());
  auto result = context.readDefaultFramebuffer(width, height);
  context.present({});
  return result;
}

bool hasColor(const RenderedFrame& frame, int x, int y, int red, int blue)
{
  if (!frame.valid() || x >= frame.width || y >= frame.height)
    return false;
  const auto* pixel = frame.pixels.data() + 4 * (size_t(y) * frame.width + x);
  const bool ok = std::abs(int(pixel[0]) - red) <= 1 && pixel[1] == 0 &&
                  std::abs(int(pixel[2]) - blue) <= 1 && pixel[3] == 255;
  if (!ok)
    std::cerr << "Pixel (" << x << "," << y << ") RGBA " << +pixel[0] << "," << +pixel[1] << "," << +pixel[2]
              << "," << +pixel[3] << " expected " << red << ",0," << blue << ",255\n";
  return ok;
}

bool particleLodMatches(WebGPUContext& context)
{
  auto backend = CreateWebGPURenderBackend(context);
  backend->init();
  RenderFrameState frame;
  frame.valid = true;
  frame.runtime.crossGizmo.show = frame.runtime.coordAxes.show = frame.runtime.colorbar.show = false;
  auto& schedule = frame.runtime.scheduling;
  schedule.cacheParticleFrames = false;
  schedule.particleLod.minNodeParticles = 2;
  frame.matrices.focalPx = 96;
  frame.camera.cameraPos = {-0.55f, 0, 0.25f};
  frame.camera.cameraTarget = {0, 0, 0};
  frame.particleVisual.types[0].pointSize = 3;
  RenderSceneData scene;
  for (float x : {-0.75f, -0.35f, 0.35f, 0.75f}) {
    RenderParticle p{};
    p.pos[0] = x;
    p.val_show = 1;
    scene.particles.push_back(p);
  }
  scene.particles.front().flag_stress = 1;
  scene.stressParticles = {scene.particles.front()};
  auto rebuild = [&] {
    BuildParticleLodTree(scene.particles, schedule.particleLod, scene.particleLod);
    BuildParticleLodGpuTree(scene.particleLod, scene.particleLodGpu);
    BuildParticleLodOrderedParticles(scene.particles, scene.particleLod, scene.particleLodOrderedParticles);
    ++scene.particleLodTreeVersion;
    ++scene.particleLodVersion;
    ++scene.particlesVersion;
  };
  rebuild();
  auto render = [&] { return draw(context, *backend, scene, frame, 81, 41); };
  auto pixel = [](float x) { return int((x + 1.0f) * 0.5f * 81); };
  auto highlighted = [&](const RenderedFrame& image, float x) {
    return image.valid() && image.pixels[(20 * 81 + pixel(x)) * 4 + 1] > 190;
  };
  const auto full = render();
  bool ok = full.valid() && highlighted(full, -0.75f);
  schedule.particleLod.mode = ParticleLodMode::Always;
  schedule.particleLod.screenPixelThreshold = 0.05f;
  if (!backend->capabilities().particleGpuLod) {
    // With the global CPU override the normal CPU proxy is still honored.
    scene.particleLodProxy = {scene.particles.back()};
    const auto image = render();
    ok &= hasColor(image, pixel(-0.35f), 20, 0, 0) && hasColor(image, pixel(0.75f), 20, 128, 0);
    ok &= !backend->queryTimingInfo().particleGpuLodActive && std::getenv("PARTICLE_VIS_GPU_PARTICLE_LOD") &&
          std::string(std::getenv("PARTICLE_VIS_GPU_PARTICLE_LOD")) == "0";
  } else {
    // No CPU proxy exists. A fine threshold draws both leaves in full.
    const auto fine = render();
    ok &= fine.pixels == full.pixels && backend->queryTimingInfo().particleGpuLodUpdated;
    const auto leafStats = backend->queryTimingInfo();
    ok &= leafStats.particleGpuLodStatsKnown && leafStats.particleGpuLodLeafParticleCount == 4 &&
          leafStats.particleGpuLodAcceptedLeafRanges == 2 && leafStats.particleGpuLodVisitedNodes == 3;
    render();
    ok &= backend->queryTimingInfo().particleGpuLodCacheHit;

    // Metal's projected-radius thresholds select the farther leaf's representative.
    schedule.particleLod.screenPixelThreshold = 55;
    const auto mixed = render();
    ok &= highlighted(mixed, -0.75f) && hasColor(mixed, pixel(-0.35f), 20, 128, 0) &&
          hasColor(mixed, pixel(0.55f), 20, 128, 0) && hasColor(mixed, pixel(0.75f), 20, 0, 0);
    const auto mixedStats = backend->queryTimingInfo();
    ok &= mixedStats.particleGpuLodLeafParticleCount == 2 && mixedStats.particleGpuLodProxyCount == 1;
    schedule.particleLod.screenPixelThreshold = 200;
    const auto coarse = render();
    ok &= backend->queryTimingInfo().particleGpuLodVisitedNodes == 1;
    ok &= highlighted(coarse, 0) && hasColor(coarse, pixel(-0.75f), 20, 0, 0);

    schedule.particleLod.mode = ParticleLodMode::WhileInteracting;
    ok &= render().pixels == full.pixels && !backend->queryTimingInfo().particleGpuLodActive;
    schedule.interactionActive = true;
    schedule.currentTimeSeconds = 1.0;
    frame.matrices.model[3].x = 5; // Cull even the conservative root sphere.
    render();
    const auto culled = backend->queryTimingInfo();
    ok &= culled.particleGpuLodFrustumCulledNodes == 1 && culled.particleGpuLodVisitedNodes == 1;
    frame.matrices.model[3].x = 0;
    schedule.currentTimeSeconds += 0.01;
    const auto throttled = render();
    ok &= backend->queryTimingInfo().particleGpuLodCacheHit && hasColor(throttled, 40, 20, 0, 0);
    schedule.currentTimeSeconds += 1.0;
    ok &= highlighted(render(), 0) && backend->queryTimingInfo().particleGpuLodUpdated;

    // Rebuild at the same camera and time. Refresh immediately and drop stale highlights.
    for (auto& p : scene.particles) {
      p.pos[1] = 0.5f;
      p.flag_stress = 0;
    }
    scene.stressParticles.clear();
    ++scene.stressParticlesVersion;
    rebuild();
    const auto moved = render();
    ok &= backend->queryTimingInfo().particleGpuLodUpdated && hasColor(moved, 40, 20, 0, 0) &&
          hasColor(moved, 40, 10, 128, 0);

    // Expand a frontier larger than one workgroup and compare every pixel.
    schedule.interactionActive = false;
    frame.particleVisual.types[0].pointSize = 1; // Disjoint pixels avoid depth ties.
    schedule.particleLod.minNodeParticles = 1;
    schedule.particleLod.screenPixelThreshold = 0.05f;
    scene.particles.clear();
    RenderParticle p{};
    p.val_show = 1;
    for (int y = 0; y < 16; ++y) {
      for (int x = 0; x < 16; ++x) {
        p.pos[0] = (x - 7.5f) / 9;
        p.pos[1] = (y - 7.5f) / 9;
        scene.particles.push_back(p);
      }
    }
    rebuild();
    const auto grid = render();
    schedule.particleLod.mode = ParticleLodMode::Always;
    const auto selectedGrid = render();
    if (!grid.valid() || selectedGrid.pixels != grid.pixels) {
      std::cerr << "GPU LOD grid differs from full detail.\n";
      ok = false;
    }
    const auto gridStats = backend->queryTimingInfo();
    if (gridStats.particleGpuLodVisitedNodes != scene.particleLod.nodes.size() ||
        gridStats.particleGpuLodLeafParticleCount != scene.particles.size()) {
      std::cerr << "GPU LOD grid selected " << gridStats.particleGpuLodLeafParticleCount << " particles in "
                << gridStats.particleGpuLodVisitedNodes << " visited nodes.\n";
      ok = false;
    }

    // One leaf spans two storage bindings and ends with a partially filled run.
    // Mark the first and last particles so a missing chunk is visible in the image.
    constexpr uint32_t count = (1u << 20) + 259;
    schedule.particleLod.minNodeParticles = count;
    p.pos[0] = 3;
    p.pos[1] = 0;
    scene.particles.assign(count, p);
    scene.particles.front().pos[0] = -0.75f;
    scene.particles.back().pos[0] = 0.75f;
    rebuild();
    const auto large = render();
    const auto largeStats = backend->queryTimingInfo();
    ok &= hasColor(large, pixel(-0.75f), 20, 128, 0) && hasColor(large, pixel(0.75f), 20, 128, 0) &&
          largeStats.particleGpuLodAcceptedLeafRanges == 1 &&
          largeStats.particleGpuLodLeafParticleCount == count;
  }
  backend->destroy();
  return ok;
}

bool projectionsMatch(WebGPUContext& context)
{
  WebGPUProjection projection(&context);
  ProjectionGpuMapInput in;
  in.width = 7;
  in.height = 5;
  in.depth = 3;
  in.dx = in.dy = in.dz = 1;
  ProjectionGpuParticle a{};
  a.pos[0] = 1.5f;
  a.pos[1] = 2.5f;
  a.pos[2] = 1;
  a.val = 2;
  a.density = 3;
  a.hsml = 1;
  a.mass = 2;
  a.colorVal = 1;
  auto b = a;
  b.pos[0] = 4.5f;
  b.val = 4;
  b.density = 5;
  b.colorVal = 10;
  in.particles = {a, b};
  in.densityWeight = true;
  in.transferComponents.push_back({1, 3, 2, 0.5f, false});
  in.colorMap = {1, 0, 0, 0, 0, 1};
  in.colorMapSize = 2;
  in.colorValueMax = 1;
  auto close = [](float a, float b) { return std::abs(a - b) <= 1e-4f * (1 + std::abs(b)); };
  for (int mode = 0; mode < 3; ++mode) {
    ProjectionGpuMapOutput out;
    if (!projection.run(in, mode != 0, mode == 2, out))
      return false;
    const size_t left = 2 * in.width + 1, right = left + 3;
    if (mode == 0 && (!close(out.values[left], 4) || !close(out.weights[left], 2)))
      return false;
    if (mode == 1 && (!close(out.values[left], 18) || !close(out.values[right], 60)))
      return false;
    const float alpha = 1 - std::exp(-1.5f);
    if (mode == 2 && (!close(out.rgb[3 * left], alpha) || !close(out.rgb[3 * right + 2], alpha) ||
                      !close(out.weights[left], alpha)))
      return false;
#ifdef PARTICLE_VIS_TEST_METAL_PROJECTION
    ProjectionGpuMapOutput metal;
    ProjectionGpuLabelGrid grid;
    bool computed = mode == 0 ? RunMetalProjectionMap(in, metal)
                              : BuildMetalVoronoiLabelGrid(in, grid) &&
                                    (mode == 1 ? IntegrateMetalVoronoiLabelGrid(in, grid, metal)
                                               : RenderMetalVoronoiLabelGrid(in, grid, metal));
    auto same = [&](const auto& first, const auto& second) {
      return first.size() == second.size() && std::equal(first.begin(), first.end(), second.begin(), close);
    };
    if (!computed || !same(out.values, metal.values) || !same(out.weights, metal.weights) ||
        !same(out.rgb, metal.rgb))
      return false;
#endif
  }
  // Reuse the grid with new values, then move sites to invalidate it.
  in.particles[0].val = -2;
  ProjectionGpuMapOutput out;
  if (!projection.run(in, true, false, out) || !close(out.values[15], -18))
    return false;
  std::swap(in.particles[0].pos[0], in.particles[1].pos[0]);
  if (!projection.run(in, true, false, out) || !close(out.values[15], 60))
    return false;

  // Check overlaps across an 8-pixel tile boundary, using a shifted, rotated basis.
  in.width = 19;
  in.center = {2, -3, 0};
  in.uAxis = {0, 1, 0};
  in.vAxis = {-1, 0, 0};
  in.particles[0].pos[0] = in.particles[1].pos[0] = -0.5f;
  in.particles[0].pos[1] = in.particles[1].pos[1] = 5.5f;
  in.particles[0].hsml = in.particles[1].hsml = 2.0f;
  in.densityWeight = false;
  if (!projection.run(in, false, false, out))
    return false;
  const float centerWeight = (2.0f / 3 + 2.0f / 5) / 8;
  const float centerValue = (-4.0f / 3 + 8.0f / 5) / 8;
  for (int x = 7; x <= 9; ++x) {
    const size_t pixel = 2 * in.width + x;
    const float kernel = x == 8 ? 1.0f : 0.25f;
    if (!close(out.values[pixel], centerValue * kernel) || !close(out.weights[pixel], centerWeight * kernel))
      return false;
  }
  return true;
}

} // namespace

int main()
{
  WebGPUContext context;
  if (!context.initHeadless(65, 33))
    return 77;
  ImGui::CreateContext();
  ImGui::GetIO().IniFilename = nullptr;
  ImGui_ImplWGPU_InitInfo info;
  info.Device = context.device();
  info.RenderTargetFormat = context.format();
  info.DepthStencilFormat = WGPUTextureFormat_Depth24Plus;
  if (!ImGui_ImplWGPU_Init(&info))
    return 1;
  auto backend = CreateWebGPURenderBackend(context);
  backend->init();

  RenderFrameState frame;
  frame.valid = true;
  frame.runtime.crossGizmo.show = frame.runtime.coordAxes.show = frame.runtime.colorbar.show = false;
  frame.particleVisual.types[0].pointSize = 9;
  frame.particleVisual.types[1].pointSize = 9;
  // With identity matrices the red particle lies in the top half, in front
  // of the blue one, and crosses the OpenGL-to-WebGPU depth convention.
  RenderParticle front{}, back{};
  front.pos[1] = back.pos[1] = 0.5f;
  front.pos[2] = -0.5f;
  front.val_show = 1;
  back.type = 1;
  back.pos[2] = 0.5f;
  RenderSceneData scene;
  scene.particles = {front, back};
  const auto both = draw(context, *backend, scene, frame, 65, 33);
  bool ok = hasColor(both, 32, 8, 128, 0) && hasColor(both, 32, 24, 0, 0);

  const auto cached = draw(context, *backend, scene, frame, 65, 33);
  ok &= cached.pixels == both.pixels && backend->queryTimingInfo().particleDrawCacheHit;
  scene.stressParticles = {front};
  ++scene.stressParticlesVersion;
  const auto highlight = draw(context, *backend, scene, frame, 65, 33);
  if (!highlight.valid())
    return 1;
  const auto* highlighted = highlight.pixels.data() + 4 * (8 * 65 + 32);
  ok &= highlighted[0] > 230 && highlighted[1] > 190 && highlighted[2] < 60;
  scene.stressParticles.clear();
  ++scene.stressParticlesVersion;

  frame.particleVisual.types[0].hideParticles = true;
  const auto hidden = draw(context, *backend, scene, frame, 67, 37);
  ok &= hasColor(hidden, 33, 9, 0, 128);

  scene.particles.clear();
  ++scene.particlesVersion;
  const auto empty = draw(context, *backend, scene, frame, 67, 37);
  ok &= hasColor(empty, 33, 9, 0, 0);
#ifdef VOLUME_RENDERING
  frame.runtime.scheduling.cacheVolumeFrames = false;
  frame.runtime.volume.show = true;
  frame.runtime.volume.tfLogScale = false;
  frame.runtime.volume.baseColor = {1, 0, 0};
  frame.runtime.volume.tfSigmaScale = frame.runtime.volume.tfMaxSigma = 1;
  frame.runtime.volume.tfComponents = {{1, 1, 1, 1, false}};
  AdaptiveVolumeTreeNode node;
  node.boundsMin = {-0.75f, -0.75f, -2};
  node.boundsMax = {0.75f, 0.75f, -1};
  node.cornerSigma.fill(1);
  scene.volume.root = 0;
  scene.volume.nodes = {node};
  // Central ray traverses one unit of material at unit extinction.
  const auto volume = draw(context, *backend, scene, frame, 67, 37);
  ok &= hasColor(volume, 33, 18, int(std::round(255 * (1 - std::exp(-1.0)))), 0);
  ok &= hasColor(volume, 0, 0, 0, 0);
  frame.runtime.scheduling.cacheVolumeFrames = true;
  frame.runtime.scheduling.volumeFrameCacheScale = 0.5f;
  draw(context, *backend, scene, frame, 67, 37);
  ok &= backend->queryTimingInfo().volumeCacheUpdated;
  const auto reused = draw(context, *backend, scene, frame, 67, 37);
  ok &= backend->queryTimingInfo().volumeCacheHit && hasColor(reused, 33, 18, 161, 0);
  frame.runtime.volume.baseColor = {0, 0, 1};
  auto near = node, far = node;
  near.boundsMin.z = far.boundsMax.z = -1.5f;
  far.cornerSigma.fill(3); // Outside the transfer function.
  scene.volume.nodes = {node, near, far};
  scene.volume.nodes.front().child[0] = 2;
  scene.volume.nodes.front().child[4] = 1;
  ++scene.volumeVersion;
  frame.runtime.volume.pixelThreshold = 0;
  const auto layered = draw(context, *backend, scene, frame, 67, 37);
  ok &= hasColor(layered, 33, 18, 0, 100) && backend->queryTimingInfo().volumeCacheUpdated;
  const auto stats = backend->queryVolumeStats(2);
  ok &= stats.known && stats.width == 33 && stats.height == 18 && stats.childHits > 0 &&
        stats.leafStops == stats.childHits;
  frame.runtime.scheduling.cacheVolumeFrames = false;
  frame.runtime.volume.opticalModel = 1;
  frame.runtime.volume.emissionScale = 0.5f;
  ok &= hasColor(draw(context, *backend, scene, frame, 67, 37), 33, 18, 0, 64);
  frame.runtime.volume.opticalModel = 2;
  frame.runtime.volume.absorptionScale = 2;
  frame.runtime.volume.stepBias = 0.25f;
  // Two emitting samples of length 1/4, with attenuation before the second.
  ok &= hasColor(draw(context, *backend, scene, frame, 67, 37), 33, 18, 0,
                 int(std::round(255 * 0.125 * (1 + std::exp(-0.5)))));
  frame.runtime.volume.show = false;
#endif
  scene.cubes.emplace_back();
  scene.cubes.front().color = {0, 0, 1};
  frame.runtime.cubes.show = true;
  scene.lines.push_back({{{-0.75f, 0, 0}, {0.75f, 0, 0}}, {1, 0, 0}});
  frame.runtime.lines.show = true;
  const auto geometry = draw(context, *backend, scene, frame, 67, 37);
  ok &= hasColor(geometry, 33, 20, 0, 255) && hasColor(geometry, 33, 18, 255, 0);
  RgbImage image{3, 5, 1, std::vector<uint8_t>(3 * 5 * 3, 0)};
  for (size_t i = 0; i < image.rgb.size(); i += 3)
    image.rgb[i] = 255;
  backend->updateProjectionPreview(image);
  ok &= hasColor(draw(context, *backend, scene, frame, 67, 37, true), 33, 18, 255, 0);
  image = {5, 3, 2, std::vector<uint8_t>(5 * 3 * 3, 0)};
  for (size_t i = 2; i < image.rgb.size(); i += 3)
    image.rgb[i] = 255;
  backend->updateProjectionPreview(image);
  ok &= hasColor(draw(context, *backend, scene, frame, 67, 37, true), 33, 18, 0, 255);
  backend->updateProjectionPreview({});
  ok &= !backend->makeProjectionPreviewUIState().valid;
  ok &= particleLodMatches(context);
  ok &= projectionsMatch(context);
  backend->destroy();
  ImGui_ImplWGPU_Shutdown();
  ImGui::DestroyContext();
  context.destroy();
  if (!ok)
    std::cerr << "WebGPU render or projection result mismatch.\n";
  return ok ? 0 : 1;
}
