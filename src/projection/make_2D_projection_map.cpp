#include "image/image_canvas.h"
#include "image/image_io.h"

#include "data/simulation_dataset.h"
#include "data/simulation_block.h"
#include "render/scene_objects.h"

#include <chrono>
#include <fstream>
#include <filesystem>
#include <sstream>

#include "image/rgb_image.h"
#include "render/colormap_defs.h"
#include "projection/make_2D_projection_map.h"
#include "projection/projection_map_params.h"
#include "projection/projection_geometry.h"
#include "projection/projection_map_context.h"
#include "projection/stellar_luminosity.h"
#include "projection/opengl_projection_backend.h"
#include "projection/vulkan_projection_backend.h"
#ifdef PARTICLE_VIS_ENABLE_WEBGPU_BACKEND
#include "projection/webgpu_projection_backend.h"
#endif
#ifdef PARTICLE_VIS_ENABLE_METAL_BACKEND
#include "projection/metal_projection_backend.h"
#endif

#include <algorithm>
#include <cmath>
#include <cfloat>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <iostream>
#include <limits>

#include <nanoflann.hpp>

#ifdef _OPENMP
#include <omp.h>
#endif

namespace{
  // Data container used by nanoflann.
  struct VoronoiParticleCloud {
    std::vector<ProjectionParticleSample> particles;
  
    // kd-tree interface.
    inline size_t kdtree_get_point_count() const { return particles.size(); }
  
    // Return coordinate dim for the requested particle index.
    inline float kdtree_get_pt(const size_t idx, const size_t dim) const {
      return particles[idx].pos[dim];
    }
  
    // Bounding boxes are omitted.
    template <class BBOX>
    bool kdtree_get_bbox(BBOX & /*bb*/) const { return false; }
  };

  // kd-tree type for 3D searches.
  typedef nanoflann::KDTreeSingleIndexAdaptor<
    nanoflann::L2_Simple_Adaptor<float, VoronoiParticleCloud>,
    VoronoiParticleCloud,
    3 /* dim */
    > KDTreeVoronoi;
}

namespace fs = std::filesystem;

ProjectionMapGenerator::ProjectionMapGenerator() = default;
ProjectionMapGenerator::~ProjectionMapGenerator() = default;
#ifdef PARTICLE_VIS_ENABLE_WEBGPU_BACKEND
void ProjectionMapGenerator::setWebGPUContext(WebGPUContext* context)
{
  webgpuProjection_ = std::make_unique<WebGPUProjection>(context);
}
#endif

namespace {
inline void HashCombine(std::size_t& seed, std::size_t value)
{
  seed ^= value + 0x9e3779b97f4a7c15ull + (seed << 6u) + (seed >> 2u);
}

inline void HashFloat(std::size_t& seed, float value)
{
  static_assert(sizeof(float) == sizeof(std::uint32_t));
  std::uint32_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  HashCombine(seed, static_cast<std::size_t>(bits));
}

double ProjectionPdfTextWidthEstimate(const std::string& text, double size)
{
  double units = 0.0;
  for (unsigned char c : text) {
    if (c >= '0' && c <= '9') {
      units += 0.56;
    } else if (c == '.' || c == ',' || c == ':' || c == ';') {
      units += 0.28;
    } else if (c == '-' || c == '+') {
      units += 0.34;
    } else if (c == ' ' || c == '\t') {
      units += 0.28;
    } else if (c >= 'A' && c <= 'Z') {
      units += 0.66;
    } else if (c == 'm' || c == 'w' || c == 'M' || c == 'W') {
      units += 0.78;
    } else if (c == 'i' || c == 'l' || c == 'I') {
      units += 0.25;
    } else {
      units += 0.50;
    }
  }
  return units * size;
}

std::vector<double> ProjectionPdfGenerateTicks(double minVal,
                                               double maxVal,
                                               int desired)
{
  std::vector<double> ticks;
  if (!(maxVal > minVal) || desired <= 0) return ticks;
  const double range = maxVal - minVal;
  const double roughStep = range / static_cast<double>(desired);
  const double exponent = std::floor(std::log10(roughStep));
  const double fraction = roughStep / std::pow(10.0, exponent);
  double niceStep = 10.0;
  if (fraction < 1.5) {
    niceStep = 1.0;
  } else if (fraction < 3.0) {
    niceStep = 2.0;
  } else if (fraction < 7.0) {
    niceStep = 5.0;
  }
  const double step = niceStep * std::pow(10.0, exponent);
  const double first = std::floor(minVal / step) * step;
  const double last = std::ceil(maxVal / step) * step;
  for (double v = first; v <= last + 0.5 * step; v += step) {
    ticks.push_back(v);
  }
  if (ticks.empty()) {
    ticks.push_back(minVal);
    ticks.push_back(maxVal);
  }
  return ticks;
}

std::vector<std::string> ProjectionPdfFormatTickLabels(
  const std::vector<double>& ticks,
  double minVal,
  double maxVal,
  bool inset)
{
  const std::vector<const char*> formats = inset
    ? std::vector<const char*>{"%.2g", "%.3g", "%.4g", "%.5g", "%.6g"}
    : std::vector<const char*>{"%.1f", "%.2f", "%.3g", "%.4g", "%.5g"};
  std::vector<std::string> labels(ticks.size());
  for (const char* format : formats) {
    for (std::size_t i = 0; i < ticks.size(); ++i) {
      char buf[64];
      std::snprintf(buf, sizeof(buf), format, ticks[i]);
      labels[i] = buf;
    }
    bool uniqueVisibleLabels = true;
    for (std::size_t i = 0; i < ticks.size() && uniqueVisibleLabels; ++i) {
      if (ticks[i] < minVal || ticks[i] > maxVal) continue;
      for (std::size_t j = i + 1; j < ticks.size(); ++j) {
        if (ticks[j] < minVal || ticks[j] > maxVal) continue;
        if (labels[i] == labels[j]) {
          uniqueVisibleLabels = false;
          break;
        }
      }
    }
    if (uniqueVisibleLabels) break;
  }
  return labels;
}

void ProjectionEstimatePdfPanelLayout(ProjectionMapRenderInfo& info)
{
  const ProjectionMapParams& params = info.params;
  const ProjectionColorBarPlacement placement = params.colorBarPlacement;
  if (placement == ProjectionColorBarPlacement::Off) {
    info.pageWidth = info.plotWidth;
    info.pageHeight = info.plotHeight;
    info.plotOffsetX = 0;
    info.plotOffsetY = 0;
    return;
  }
  const bool inset =
    placement == ProjectionColorBarPlacement::InsetVertical ||
    placement == ProjectionColorBarPlacement::InsetHorizontal ||
    placement == ProjectionColorBarPlacement::Custom;
  const bool showLegend = !inset;
  const int tickFontSize = info.pdfTickFontSize > 0.0f
    ? std::max(1, static_cast<int>(std::lround(info.pdfTickFontSize)))
    : std::max(1, static_cast<int>((inset ? 0.055f : 0.08f) *
                                   static_cast<float>(info.plotHeight)));
  const int labelFontSize = info.pdfLabelFontSize > 0.0f
    ? std::max(1, static_cast<int>(std::lround(info.pdfLabelFontSize)))
    : std::max(1, static_cast<int>(0.10f *
                                   static_cast<float>(info.plotHeight)));
  const std::vector<double> ticks =
    ProjectionPdfGenerateTicks(info.colorMinVal,
                               info.colorMaxVal,
                               inset ? 3 : 5);
  const std::vector<std::string> tickLabels =
    ProjectionPdfFormatTickLabels(ticks,
                                  info.colorMinVal,
                                  info.colorMaxVal,
                                  inset);
  double maxTickW = 0.0;
  for (std::size_t i = 0; i < ticks.size(); ++i) {
    if (ticks[i] < info.colorMinVal || ticks[i] > info.colorMaxVal) continue;
    maxTickW = std::max(
      maxTickW,
      ProjectionPdfTextWidthEstimate(tickLabels[i], tickFontSize));
  }
  const int padding = 4;
  const int ticksWidth = static_cast<int>(std::ceil(maxTickW)) + 2 * padding;
  const int ticksHeight = tickFontSize + 2 * padding;
  const int labelWidth = showLegend ? labelFontSize + 2 * padding : 0;
  const int labelHeight = showLegend ? labelFontSize + 2 * padding : 0;
  const int barThickness =
    std::max(4, static_cast<int>(0.07f * info.plotWidth));

  info.pageWidth = info.plotWidth;
  info.pageHeight = info.plotHeight;
  info.plotOffsetX = 0;
  info.plotOffsetY = 0;
  if (placement == ProjectionColorBarPlacement::Left) {
    info.pageWidth = labelWidth + ticksWidth + barThickness + info.plotWidth;
    info.plotOffsetX = labelWidth + ticksWidth + barThickness;
  } else if (placement == ProjectionColorBarPlacement::Top) {
    info.pageHeight = labelHeight + ticksHeight + barThickness + info.plotHeight;
    info.plotOffsetY = labelHeight + ticksHeight + barThickness;
  } else if (placement == ProjectionColorBarPlacement::Bottom) {
    info.pageHeight = info.plotHeight + barThickness + ticksHeight + labelHeight;
  } else if (!inset) {
    info.pageWidth = info.plotWidth + barThickness + ticksWidth + labelWidth;
  }
}

double EvaluateProjectionTfComponent(
  const ProjectionTransferFunctionComponent& c,
  double value)
{
  if (!std::isfinite(value)) {
    return 0.0;
  }

  const double width = std::max<double>(std::abs(c.width), 1.0e-12);
  const double amp = std::max<double>(c.amplitude, 0.0);
  if (amp <= 0.0) {
    return 0.0;
  }

  if (c.type == 0 && c.logDomain) {
    if (value <= 0.0 || c.center <= 0.0) {
      return 0.0;
    }
    const double x = std::log10(value);
    const double center = std::log10(std::max<double>(c.center, 1.0e-30));
    const double q = (x - center) / width;
    return amp * std::exp(-0.5 * q * q);
  }

  const double q = std::abs(value - static_cast<double>(c.center));
  if (c.type == 0) {
    const double u = q / width;
    return amp * std::exp(-0.5 * u * u);
  }
  if (c.type == 1) {
    return q <= width ? amp : 0.0;
  }
  if (c.type == 2) {
    return q <= width ? amp * (1.0 - q / width) : 0.0;
  }
  return 0.0;
}

double EvaluateProjectionTf(const ProjectionMapParams& params, double value)
{
  double sigma = 0.0;
  for (const ProjectionTransferFunctionComponent& c :
       params.voronoiTfComponents) {
    sigma += EvaluateProjectionTfComponent(c, value);
  }
  return std::max(sigma, 0.0);
}

ProjectionParticleSample MakeProjectionParticleSample(const SimulationBlock& block,
                                                      size_t index,
                                                      const SimulationElement& p)
{
  ProjectionParticleSample sample{};
  sample.pos[0] = p.position[0];
  sample.pos[1] = p.position[1];
  sample.pos[2] = p.position[2];
  sample.mass = block.getQuantityOr(index, QuantityId::Mass);
  sample.density = block.getQuantityOr(index, QuantityId::Density);
  sample.hsml = block.getQuantityOr(index, QuantityId::Hsml);
  return sample;
}
} // namespace

RgbImage ProjectionMapGenerator::makeDensityMapImage(SimulationDataset& particles,
						     const UnitSystem& units,
						     ProjectionMapParams& params,
						     ProjectionMapContext& ctx,
                         bool drawAnnotations,
                         ProjectionMapRenderInfo* renderInfo)
{
  ProjectionEnsureLayoutInitialized(params);
  if (params.multiPanelEnabled && params.dataSource == DataSource::Gas) {
    return makeMultiPanelDensityMapImage(particles,
                                         units,
                                         params,
                                         ctx,
                                         drawAnnotations,
                                         renderInfo);
  }

  ProjectionMapParams panelParams = params;
  panelParams.multiPanelEnabled = false;
  const int blockIndex = std::clamp(panelParams.activeViewBlockIndex,
                                    0,
                                    panelParams.viewBlockCount - 1);
  const ProjectionViewBlockSpec block =
    ProjectionResolveViewBlock(panelParams, blockIndex);
  ProjectionApplyViewBlockToParams(panelParams, block);
  ProjectionApplyPanelToParams(panelParams, panelParams.panels[0], block);
  ProjectionMapContext panelCtx =
    BuildProjectionMapContext(panelParams,
                              ctx.time);
  return makeSingleDensityMapImage(particles,
                                   units,
                                   panelParams,
                                   panelCtx,
                                   drawAnnotations,
                                   renderInfo);
}

RgbImage ProjectionMapGenerator::makeSingleDensityMapImage(SimulationDataset& particles,
							   const UnitSystem& units,
							   ProjectionMapParams& params,
							   ProjectionMapContext& ctx,
                           bool drawAnnotations,
                           ProjectionMapRenderInfo* renderInfo)
{
  std::vector<SimulationElement>& originalParticles = particles.simulationBlock.particles;
  
  if(params.flagSpecifyZoomRegionByMass){
    //construct xmin, xmax, center here
    double xmax_zoom[3] = {-1.e30, -1.e30, -1.e30};
    double xmin_zoom[3] = {1.e30, 1.e30, 1.e30};
    double xsum_zoom[3] = {0., 0., 0.,};
    double weight = 0.;
    
    int count = 0;
    for (size_t ipart = 0; ipart < originalParticles.size(); ++ipart) {
      const auto& p = originalParticles[ipart];
      if(p.type != ctx.selectedType)
	continue;

      const float mass =
        particles.simulationBlock.getQuantityOr(ipart, QuantityId::Mass);
      if(mass > params.criticalGasMassForZoomRegion)
	continue;
      
      const glm::vec3 pos(p.position[0], p.position[1], p.position[2]);
      for(int k=0;k<3;k++){
	if(pos[k] < xmin_zoom[k])
	  xmin_zoom[k] = pos[k];

	if(pos[k] > xmax_zoom[k])
	  xmax_zoom[k] = pos[k];

	xsum_zoom[k] += mass * pos[k];
      }

      weight += mass;
      count++;
    }

    if(count > 0 && weight > 0.0){
      for(int k=0;k<3;k++)
	xsum_zoom[k] /= weight;

      printf("xmin_zoom=%g %g %g max=%g %g %g mean=%g %g %g\n"
	     , xmin_zoom[0], xmin_zoom[1], xmin_zoom[2]
	     , xmax_zoom[0], xmax_zoom[1], xmax_zoom[2]
	     , xsum_zoom[0], xsum_zoom[1], xsum_zoom[2]
	     );
      
      ctx.center.x = xsum_zoom[0];
      ctx.center.y = xsum_zoom[1];
      ctx.center.z = xsum_zoom[2];
      if (params.lenZoomRegion > 0.0f) {
        params.xlen[0] = params.lenZoomRegion;
        params.xlen[1] = params.lenZoomRegion;
        params.xlen[2] = params.lenZoomRegion;
      }
    }else
      printf("no particles have been found...\n");
  }

  float xmin[3], xmin_cut[3], xmax_cut[3];
  xmin[0] = ctx.center.x - 0.5 * params.xlen[0];
  xmin[1] = ctx.center.y - 0.5 * params.xlen[1];
  xmin[2] = ctx.center.z - 0.5 * params.xlen[2];

  /*we temporally define here, xmin_cut and xmax_cut should be removed... */
  xmin_cut[0] = ctx.center.x - params.xlen[0];
  xmin_cut[1] = ctx.center.y - params.xlen[1];
  xmin_cut[2] = ctx.center.z - params.xlen[2];

  xmax_cut[0] = ctx.center.x + params.xlen[0];
  xmax_cut[1] = ctx.center.y + params.xlen[1];
  xmax_cut[2] = ctx.center.z + params.xlen[2];  
  
  std::vector<ProjectionParticleSample> insideParticles;

  for (int idx = 0; idx < (int)originalParticles.size(); ++idx) {
    const auto& p = originalParticles[idx];
    if (p.type != ctx.selectedType) continue;

    bool inside = false;
    const glm::vec3 pos(p.position[0], p.position[1], p.position[2]);
    glm::vec4 localPos =
      glm::inverse(ctx.cuboidTransform)
      * glm::vec4(pos - ctx.center, 1.0f)
      + glm::vec4(ctx.center.x, ctx.center.y, ctx.center.z, 0.);

    if (localPos.x >= xmin_cut[0] && localPos.x <= xmax_cut[0] &&
	localPos.y >= xmin_cut[1] && localPos.y <= xmax_cut[1] &&
	localPos.z >= xmin_cut[2] && localPos.z <= xmax_cut[2]) {
      inside = true;
    }
    if (!inside) continue;

    ProjectionParticleSample pp =
      MakeProjectionParticleSample(particles.simulationBlock,
                                   static_cast<size_t>(idx),
                                   p);
    
    if (params.dataSource == DataSource::Gas) {
      const QuantityId projectionQuantity =
        (params.flagVoronoi &&
         params.voronoiMode == ProjectionVoronoiMode::OpacityRendering)
          ? params.voronoiOpacityVarGas
          : params.selectedVarGas;
      pp.val = getScalarValue(particles.simulationBlock,
                              p,
                              idx,
                              projectionQuantity,
                              nullptr,
                              nullptr);
      pp.colorVal = getScalarValue(particles.simulationBlock,
                                   p,
                                   idx,
                                   params.selectedVarGas,
                                   nullptr,
                                   nullptr);
      pp.density =
        particles.simulationBlock.getQuantityOr(static_cast<size_t>(idx),
                                                QuantityId::Density);
    }
    
    if (params.dataSource == DataSource::Stars) {
      if (params.starQuantity == StarQuantity::Metallicity) {
	float zmet = 0.0f;
	particles.simulationBlock.getQuantity(static_cast<size_t>(idx),
                                              QuantityId::Metallicity,
                                              zmet);
	pp.val = zmet;
        pp.colorVal = pp.val;
      } else if (params.starQuantity == StarQuantity::Mass) {
	pp.val = pp.mass;
        pp.colorVal = pp.val;
      } else if (params.starQuantity == StarQuantity::Density) {
	pp.val = particles.simulationBlock.getQuantityOr(
          static_cast<size_t>(idx), QuantityId::Density);
        pp.colorVal = pp.val;
      } else if (params.starQuantity == StarQuantity::Flux) {
	pp.val = (float)compute_band_luminosity_Lsun(
          pp.mass * units.mass_msun, params.flux);
        pp.colorVal = pp.val;
      } else {
	pp.val = 1.0f;
        pp.colorVal = pp.val;
      }
    }

    insideParticles.push_back(pp);
  }

  ProjectionMap map = buildProjectionMap(params, ctx);

  using namespace std::chrono;
  auto start = high_resolution_clock::now();

  if (params.dataSource == DataSource::Gas && !insideParticles.empty()) {
    bool projectedOnGpu = false;
    const char* requested = std::getenv("PARTICLE_VIS_PROJECTION_BACKEND");
    std::string requestedBackend = requested ? requested : "auto";
    if (requestedBackend == "auto") {
      if (const char* renderer = std::getenv("PARTICLE_VIS_RENDER_BACKEND"); renderer && *renderer) {
        requestedBackend = renderer;
      }
    }
    std::transform(requestedBackend.begin(), requestedBackend.end(), requestedBackend.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const bool useWebGPU = requestedBackend == "webgpu" || requestedBackend == "wgpu";
    if (params.useGpuProjection) {
      ProjectionGpuMapInput input;
      input.width = map.npixel_x;
      input.height = map.npixel_y;
      input.depth = map.npixel_z;
      input.dx = map.dx;
      input.dy = map.dy;
      input.dz = map.dz;
      input.xminLocal[0] = map.xmin[0];
      input.xminLocal[1] = map.xmin[1];
      input.xminLocal[2] = map.xmin[2];
      input.center = map.center;
      input.uAxis = map.uAxis;
      input.vAxis = map.vAxis;
      input.densityWeight = map.flagDensityWeight;
      input.renderColor[0] = params.voronoiRenderColor[0];
      input.renderColor[1] = params.voronoiRenderColor[1];
      input.renderColor[2] = params.voronoiRenderColor[2];
      input.colorLogScale = params.flagLogScale;
      input.colorMapSize = ctx.colorMapSize;
      input.colorMap.assign(ctx.colorMap,
                            ctx.colorMap + static_cast<size_t>(ctx.colorMapSize) * 3);
      for (const ProjectionTransferFunctionComponent& src :
           params.voronoiTfComponents) {
        if (input.transferComponents.size() >=
            static_cast<std::size_t>(kProjectionGpuMaxTfComponents)) {
          break;
        }
        ProjectionGpuTransferComponent dst;
        dst.type = src.type;
        dst.center = src.center;
        dst.width = src.width;
        dst.amplitude = src.amplitude;
        dst.logDomain = src.logDomain;
        input.transferComponents.push_back(dst);
      }
      input.particles.reserve(insideParticles.size());
      double pxMin = std::numeric_limits<double>::max();
      double pxMax = -std::numeric_limits<double>::max();
      double pyMin = std::numeric_limits<double>::max();
      double pyMax = -std::numeric_limits<double>::max();
      double radiusPixMin = std::numeric_limits<double>::max();
      double radiusPixMax = 0.0;
      double radiusPixSum = 0.0;
      size_t positiveRadiusCount = 0;
      size_t projectedInsideCount = 0;
      double weightNormMin = std::numeric_limits<double>::max();
      double weightNormMax = 0.0;
      size_t finiteWeightNormCount = 0;
      size_t nonfiniteInputCount = 0;
      double valueMin = std::numeric_limits<double>::max();
      double valueMax = -std::numeric_limits<double>::max();
      double colorValueMin = std::numeric_limits<double>::max();
      double colorValueMax = -std::numeric_limits<double>::max();
      size_t finiteColorValueCount = 0;
      for (const ProjectionParticleSample& p : insideParticles) {
        const glm::vec3 diff =
          glm::vec3(p.pos[0], p.pos[1], p.pos[2]) - map.center;
        const double cx = glm::dot(diff, map.uAxis);
        const double cy = glm::dot(diff, map.vAxis);
        const double cz = glm::dot(diff, map.wAxis);

        ProjectionGpuParticle gp;
        if (params.flagVoronoi) {
          gp.pos[0] = static_cast<float>(cx);
          gp.pos[1] = static_cast<float>(cy);
          gp.pos[2] = static_cast<float>(cz);
        } else {
          gp.pos[0] = p.pos[0];
          gp.pos[1] = p.pos[1];
          gp.pos[2] = p.pos[2];
        }
        gp.val = p.val;
        gp.colorVal = p.colorVal;
        gp.density = p.density;
        gp.mass = p.mass;
        gp.hsml = p.hsml;
        input.particles.push_back(gp);

        const double px = (cx - input.xminLocal[0]) / input.dx;
        const double py = (cy - input.xminLocal[1]) / input.dy;
        pxMin = std::min(pxMin, px);
        pxMax = std::max(pxMax, px);
        pyMin = std::min(pyMin, py);
        pyMax = std::max(pyMax, py);
        const double radiusPix = p.hsml / std::max<double>(input.dx, 1.0e-30);
        if (radiusPix > 0.0) {
          radiusPixMin = std::min(radiusPixMin, radiusPix);
          radiusPixMax = std::max(radiusPixMax, radiusPix);
          radiusPixSum += radiusPix;
          ++positiveRadiusCount;
        }
        if (px + radiusPix >= 0.0 && px - radiusPix <= input.width &&
            py + radiusPix >= 0.0 && py - radiusPix <= input.height) {
          ++projectedInsideCount;
        }

        const double hsml3 =
          static_cast<double>(p.hsml) * p.hsml * p.hsml;
        const double density = std::max<double>(p.density, 1.0e-30);
        const double weightNorm =
          static_cast<double>(p.mass) / std::max(hsml3 * density, 1.0e-30);
        if (std::isfinite(weightNorm) && weightNorm > 0.0 &&
            std::isfinite(p.val) && std::isfinite(p.hsml) &&
            std::isfinite(p.density) && std::isfinite(p.mass)) {
          weightNormMin = std::min(weightNormMin, weightNorm);
          weightNormMax = std::max(weightNormMax, weightNorm);
          valueMin = std::min<double>(valueMin, p.val);
          valueMax = std::max<double>(valueMax, p.val);
          ++finiteWeightNormCount;
        } else {
          ++nonfiniteInputCount;
        }
        if (std::isfinite(p.colorVal)) {
          double colorValue = p.colorVal;
          if (params.flagLogScale) {
            if (colorValue <= 0.0) {
              continue;
            }
            colorValue = std::log10(colorValue);
          }
          colorValueMin = std::min<double>(colorValueMin, colorValue);
          colorValueMax = std::max<double>(colorValueMax, colorValue);
          ++finiteColorValueCount;
        }
      }
      if (finiteWeightNormCount > 0) {
        input.valueMin = static_cast<float>(valueMin);
        input.valueMax = static_cast<float>(valueMax);
      }
      if (finiteColorValueCount > 0) {
        input.colorValueMin =
          params.autoRange ? static_cast<float>(colorValueMin)
                           : params.range_min;
        input.colorValueMax =
          params.autoRange ? static_cast<float>(colorValueMax)
                           : params.range_max;
        map.colorMinVal = input.colorValueMin;
        map.colorMaxVal = input.colorValueMax;
      }

      std::cout << "GPU projection input: particles="
                << input.particles.size()
                << " pixels=" << input.width << "x" << input.height
                << " pxRange=[" << pxMin << ", " << pxMax << "]"
                << " pyRange=[" << pyMin << ", " << pyMax << "]"
                << " projectedInside=" << projectedInsideCount
                << " radiusPixRange=["
                << (positiveRadiusCount > 0 ? radiusPixMin : 0.0)
                << ", " << radiusPixMax << "]"
                << " radiusPixMean="
                << (positiveRadiusCount > 0
                      ? radiusPixSum / static_cast<double>(positiveRadiusCount)
                      : 0.0)
                << " weightNormRange=["
                << (finiteWeightNormCount > 0 ? weightNormMin : 0.0)
                << ", " << weightNormMax << "]"
                << " valueRange=["
                << (finiteWeightNormCount > 0 ? valueMin : 0.0)
                << ", " << (finiteWeightNormCount > 0 ? valueMax : 0.0)
                << "]"
                << " finiteWeightNorm=" << finiteWeightNormCount
                << " nonfiniteInput=" << nonfiniteInputCount
                << std::endl;

      ProjectionGpuMapOutput output;
      bool projectionOk = false;
      std::string projectionBackendUsed;
      const auto tryMetalProjection = [&]() {
#ifdef PARTICLE_VIS_ENABLE_METAL_BACKEND
        if (params.flagVoronoi) {
          return false;
        }
        if (RunMetalProjectionMap(input, output)) {
          projectionBackendUsed = "Metal";
          return true;
        }
        return false;
#else
        return false;
#endif
      };
      const auto tryMetalVoronoiProjection = [&]() {
#ifdef PARTICLE_VIS_ENABLE_METAL_BACKEND
        if (!params.flagVoronoi) {
          return false;
        }
        std::size_t cacheKey = 1469598103934665603ull;
        HashCombine(cacheKey, static_cast<std::size_t>(input.width));
        HashCombine(cacheKey, static_cast<std::size_t>(input.height));
        HashCombine(cacheKey, static_cast<std::size_t>(input.depth));
        HashFloat(cacheKey, input.dx);
        HashFloat(cacheKey, input.dy);
        HashFloat(cacheKey, input.dz);
        HashFloat(cacheKey, input.xminLocal[0]);
        HashFloat(cacheKey, input.xminLocal[1]);
        HashFloat(cacheKey, input.xminLocal[2]);
        for (int k = 0; k < 3; ++k) {
          HashFloat(cacheKey, input.uAxis[k]);
          HashFloat(cacheKey, input.vAxis[k]);
          HashFloat(cacheKey, map.wAxis[k]);
        }
        HashCombine(cacheKey, input.particles.size());
        for (const ProjectionGpuParticle& p : input.particles) {
          HashFloat(cacheKey, p.pos[0]);
          HashFloat(cacheKey, p.pos[1]);
          HashFloat(cacheKey, p.pos[2]);
        }

        if (!metalVoronoiCache_.valid ||
            metalVoronoiCache_.key != cacheKey) {
          metalVoronoiCache_.valid = false;
          metalVoronoiCache_.key = cacheKey;
          projectionOk =
            BuildMetalVoronoiLabelGrid(input, metalVoronoiCache_.grid);
          metalVoronoiCache_.valid = projectionOk;
        } else {
          std::cout << "Metal Voronoi label cache hit: grid="
                    << metalVoronoiCache_.grid.width << "x"
                    << metalVoronoiCache_.grid.height << "x"
                    << metalVoronoiCache_.grid.depth << std::endl;
          projectionOk = true;
        }
        if (projectionOk) {
          projectionOk =
            (params.voronoiMode == ProjectionVoronoiMode::OpacityRendering)
              ? RenderMetalVoronoiLabelGrid(input,
                                            metalVoronoiCache_.grid,
                                            output)
              : IntegrateMetalVoronoiLabelGrid(input,
                                               metalVoronoiCache_.grid,
                                               output);
          if (projectionOk) {
            output.elapsedMs += metalVoronoiCache_.grid.elapsedMs;
          }
        }
        if (projectionOk) {
          projectionBackendUsed = "Metal";
        }
        return projectionOk;
#else
        return false;
#endif
      };
      const auto tryVulkanProjection = [&]() {
#ifdef PARTICLE_VIS_ENABLE_VULKAN_BACKEND
        bool ok = false;
        if (params.flagVoronoi) {
          std::size_t cacheKey = 1469598103934665603ull;
          HashCombine(cacheKey, static_cast<std::size_t>(input.width));
          HashCombine(cacheKey, static_cast<std::size_t>(input.height));
          HashCombine(cacheKey, static_cast<std::size_t>(input.depth));
          HashFloat(cacheKey, input.dx);
          HashFloat(cacheKey, input.dy);
          HashFloat(cacheKey, input.dz);
          HashFloat(cacheKey, input.xminLocal[0]);
          HashFloat(cacheKey, input.xminLocal[1]);
          HashFloat(cacheKey, input.xminLocal[2]);
          for (int k = 0; k < 3; ++k) {
            HashFloat(cacheKey, input.uAxis[k]);
            HashFloat(cacheKey, input.vAxis[k]);
            HashFloat(cacheKey, map.wAxis[k]);
          }
          HashCombine(cacheKey, input.particles.size());
          for (const ProjectionGpuParticle& p : input.particles) {
            HashFloat(cacheKey, p.pos[0]);
            HashFloat(cacheKey, p.pos[1]);
            HashFloat(cacheKey, p.pos[2]);
          }

          if (!vulkanVoronoiCache_.valid ||
              vulkanVoronoiCache_.key != cacheKey) {
            vulkanVoronoiCache_.valid = false;
            vulkanVoronoiCache_.key = cacheKey;
            ok = BuildVulkanVoronoiLabelGrid(input, vulkanVoronoiCache_.grid);
            vulkanVoronoiCache_.valid = ok;
          } else {
            std::cout << "Vulkan Voronoi label cache hit: grid="
                      << vulkanVoronoiCache_.grid.width << "x"
                      << vulkanVoronoiCache_.grid.height << "x"
                      << vulkanVoronoiCache_.grid.depth << std::endl;
            ok = true;
          }
          if (ok) {
            ok = (params.voronoiMode == ProjectionVoronoiMode::OpacityRendering)
                   ? RenderVulkanVoronoiLabelGrid(input,
                                                  vulkanVoronoiCache_.grid,
                                                  output)
                   : IntegrateVulkanVoronoiLabelGrid(input,
                                                     vulkanVoronoiCache_.grid,
                                                     output);
            if (ok) {
              output.elapsedMs += vulkanVoronoiCache_.grid.elapsedMs;
            }
          }
        } else {
          ok = RunVulkanProjectionMap(input, output);
        }
        if (ok) {
          projectionBackendUsed = "Vulkan";
        }
        return ok;
#else
        return false;
#endif
      };
      const auto tryOpenGLProjection = [&]() {
        if (params.flagVoronoi &&
            params.voronoiMode == ProjectionVoronoiMode::OpacityRendering) {
          return false;
        }
        const bool ok = params.flagVoronoi
                          ? RunOpenGLVoronoiProjectionMap(input, output)
                          : RunOpenGLProjectionMap(input, output);
        if (ok) {
          projectionBackendUsed = "OpenGL";
        }
        return ok;
      };

      const auto tryWebGPUProjection = [&]() {
#ifdef PARTICLE_VIS_ENABLE_WEBGPU_BACKEND
        if (!webgpuProjection_) setWebGPUContext(nullptr);
        projectionBackendUsed = "WebGPU";
        return webgpuProjection_->run(input, params.flagVoronoi,
          params.flagVoronoi && params.voronoiMode == ProjectionVoronoiMode::OpacityRendering, output);
#else
        return false;
#endif
      };
      if (useWebGPU) {
        projectionOk = tryWebGPUProjection();
      } else if (requestedBackend == "metal" || requestedBackend == "mtl") {
        projectionOk = params.flagVoronoi ? tryMetalVoronoiProjection()
                                          : tryMetalProjection();
      } else if (requestedBackend == "vulkan" || requestedBackend == "vk") {
        projectionOk = tryVulkanProjection();
      } else if (requestedBackend == "opengl" || requestedBackend == "gl") {
        projectionOk = tryOpenGLProjection();
      } else {
        projectionOk = params.flagVoronoi ? tryMetalVoronoiProjection()
                                          : tryMetalProjection();
        if (!projectionOk) {
          projectionOk = tryVulkanProjection();
        }
        if (!projectionOk) {
          projectionOk = tryWebGPUProjection();
        }
        if (!projectionOk) {
          projectionOk = tryOpenGLProjection();
        }
      }
      if (projectionOk) {
        if (params.flagVoronoi &&
            params.voronoiMode == ProjectionVoronoiMode::OpacityRendering &&
            output.rgb.size() >= map.values.size() * 3) {
          map.image.assign(map.values.size() * 3, 0);
          for (size_t i = 0; i < map.values.size(); ++i) {
            const float alpha =
              (i < output.weights.size()) ? output.weights[i] : 0.0f;
            const float background = params.whiteBackground
              ? std::clamp(1.0f - alpha, 0.0f, 1.0f)
              : 0.0f;
            map.weights[i] = alpha;
            map.values[i] = alpha;
            map.image[i * 3 + 0] = static_cast<unsigned char>(
              std::clamp(output.rgb[i * 3 + 0] + background, 0.0f, 1.0f) *
              255.0f);
            map.image[i * 3 + 1] = static_cast<unsigned char>(
              std::clamp(output.rgb[i * 3 + 1] + background, 0.0f, 1.0f) *
              255.0f);
            map.image[i * 3 + 2] = static_cast<unsigned char>(
              std::clamp(output.rgb[i * 3 + 2] + background, 0.0f, 1.0f) *
              255.0f);
          }
        } else {
          for (size_t i = 0; i < map.values.size(); ++i) {
            const double weight = output.weights[i];
            map.weights[i] = weight;
            map.values[i] = weight > 0.0 ? output.values[i] / weight : 0.0;
          }
        }
        std::cout << projectionBackendUsed << " "
                  << (params.flagVoronoi ? "Voronoi " : "")
                  << "projection elapsed time: "
                  << output.elapsedMs * 1.0e-3 << " sec\n";
        projectedOnGpu = true;
      } else {
        std::cerr << "GPU projection failed; falling back to CPU projection."
                  << std::endl;
      }
    }
    if (!projectedOnGpu) {
      if (params.flagVoronoi) createVoronoiSliceMap(map, insideParticles, params, ctx);
      else             createProjectionMap(map, insideParticles);
    }
  } else if (params.dataSource == DataSource::Gas) {
    std::cerr << "No gas particles inside the projection region; "
              << "writing a blank projection map." << std::endl;
  }
  else if (params.dataSource == DataSource::Stars) {
    bool normalize = (params.starQuantity != StarQuantity::Flux);
    createStarMap(map, insideParticles, params.psf_sigma_pix, normalize);
  }

  auto end = high_resolution_clock::now();
  std::cout << "Elapsed time: " << duration_cast<duration<double>>(end - start).count() << " sec\n";

  return composeProjectionMapImage(map,
                                   params,
                                   ctx,
                                   particles.simulationBlock,
                                   units,
                                   drawAnnotations,
                                   renderInfo);
}

RgbImage ProjectionMapGenerator::makeMultiPanelDensityMapImage(SimulationDataset& particles,
							       const UnitSystem& units,
							       ProjectionMapParams& params,
							       ProjectionMapContext& ctx,
                         bool drawAnnotations,
                         ProjectionMapRenderInfo* renderInfo)
{
  ProjectionEnsureLayoutInitialized(params);
  const int rows = std::clamp(params.multiPanelRows, 1, 3);
  const int cols = std::clamp(params.multiPanelCols, 1, 6);
  const int panelCount = std::min(rows * cols, kProjectionMaxPanels);

  std::vector<RgbImage> panelImages;
  panelImages.resize(static_cast<size_t>(panelCount));
  std::vector<ProjectionMapRenderInfo> panelInfos;
  panelInfos.resize(static_cast<size_t>(panelCount));

  int panelWidth = 0;
  int panelHeight = 0;

  for (int blockIndex = 0; blockIndex < params.viewBlockCount; ++blockIndex) {
    const ProjectionViewBlockSpec block =
      ProjectionResolveViewBlock(params, blockIndex);
    for (int i = 0; i < panelCount; ++i) {
      const ProjectionPanelSpec& panelSpec = params.panels[i];
      if (panelSpec.viewBlockIndex != blockIndex) {
        continue;
      }

      ProjectionMapParams panelParams = params;
      panelParams.multiPanelEnabled = false;
      panelParams.panels[0] = panelSpec;
      ProjectionApplyViewBlockToParams(panelParams, block);
      ProjectionApplyPanelToParams(panelParams, panelSpec, block);

      ProjectionMapContext panelCtx =
        BuildProjectionMapContext(panelParams,
                                  ctx.time);
      ProjectionMapRenderInfo panelInfo;
      RgbImage panel =
        makeSingleDensityMapImage(particles,
                                  units,
                                  panelParams,
                                  panelCtx,
                                  drawAnnotations,
                                  drawAnnotations ? nullptr : &panelInfo);
      if (!panel.valid()) {
        return {};
      }

      if (!drawAnnotations && panelInfo.valid) {
        panelInfo.params = panelParams;
        panelInfo.ctx = panelCtx;
        ProjectionEstimatePdfPanelLayout(panelInfo);
        panelWidth = std::max(panelWidth, panelInfo.pageWidth);
        panelHeight = std::max(panelHeight, panelInfo.pageHeight);
      } else {
        panelWidth = std::max(panelWidth, panel.width);
        panelHeight = std::max(panelHeight, panel.height);
      }
      panelImages[static_cast<size_t>(i)] = std::move(panel);
      panelInfos[static_cast<size_t>(i)] = std::move(panelInfo);
    }
  }

  std::vector<unsigned char> tiledRgb;
  tiledRgb.resize(static_cast<size_t>(panelWidth) * panelHeight * rows * cols * 3,
                  params.whiteBackground ? 255 : 0);
  ImageCanvas canvas{tiledRgb, panelWidth * cols, panelHeight * rows};

  for (int i = 0; i < panelCount; ++i) {
    if (!panelImages[static_cast<size_t>(i)].valid()) {
      return {};
    }
    const int col = i % cols;
    const int row = i / cols;
    int dstX = col * panelWidth;
    int dstY = row * panelHeight;
    if (!drawAnnotations && panelInfos[static_cast<size_t>(i)].valid) {
      ProjectionMapRenderInfo& panelInfo = panelInfos[static_cast<size_t>(i)];
      panelInfo.tileOffsetX = dstX;
      panelInfo.tileOffsetY = dstY;
      dstX += panelInfo.plotOffsetX;
      dstY += panelInfo.plotOffsetY;
    }
    canvas.copyRgbImage(panelImages[static_cast<size_t>(i)].rgb,
                        panelImages[static_cast<size_t>(i)].width,
                        panelImages[static_cast<size_t>(i)].height,
                        dstX,
                        dstY);
  }

  if (!drawAnnotations && renderInfo) {
    renderInfo->valid = true;
    renderInfo->plotWidth = panelWidth * cols;
    renderInfo->plotHeight = panelHeight * rows;
    renderInfo->pageWidth = panelWidth * cols;
    renderInfo->pageHeight = panelHeight * rows;
    renderInfo->params = params;
    renderInfo->ctx = ctx;
    renderInfo->panels.clear();
    renderInfo->panels.reserve(static_cast<size_t>(panelCount));
    for (int i = 0; i < panelCount; ++i) {
      if (panelInfos[static_cast<size_t>(i)].valid) {
        renderInfo->panels.push_back(panelInfos[static_cast<size_t>(i)]);
      }
    }
  }

  return ToRgbImage(canvas);
}

ProjectionMapGenerator::ProjectionMap
ProjectionMapGenerator::buildProjectionMap(const ProjectionMapParams& params,
                                           const ProjectionMapContext& ctx) const
{
  ProjectionMap map;
  map.flagDensityWeight = params.flagDensityWeight;
  map.flagLogScale = params.flagLogScale;

  glm::vec3 axisX = glm::normalize(ctx.cuboidTransform * glm::vec3(1, 0, 0));
  glm::vec3 axisY = glm::normalize(ctx.cuboidTransform * glm::vec3(0, 1, 0));
  glm::vec3 axisZ = glm::normalize(ctx.cuboidTransform * glm::vec3(0, 0, 1));
  glm::vec3 axes[3] = {axisX, axisY, axisZ};
  const int viewAxis = std::clamp(params.selectedAxis, 0, 2);
  const int upAxis = std::clamp(params.upAxis, 0, 2);
  const float viewSign = params.projectionSign < 0 ? -1.0f : 1.0f;
  const float upSign = params.upSign < 0 ? -1.0f : 1.0f;

  map.wAxis = glm::normalize(viewSign * axes[viewAxis]);
  glm::vec3 upHint = upSign * axes[upAxis];
  glm::vec3 vAxis = upHint - glm::dot(upHint, map.wAxis) * map.wAxis;
  if (glm::dot(vAxis, vAxis) < 1.0e-8f) {
    for (int candidate = 0; candidate < 3; ++candidate) {
      if (candidate == viewAxis) continue;
      upHint = axes[candidate];
      vAxis = upHint - glm::dot(upHint, map.wAxis) * map.wAxis;
      if (glm::dot(vAxis, vAxis) >= 1.0e-8f) break;
    }
  }
  map.vAxis = glm::normalize(vAxis);
  map.uAxis = glm::normalize(glm::cross(map.vAxis, map.wAxis));

  const auto dominantAxisIndex = [&](const glm::vec3& direction) {
    int best = 0;
    float bestDot = -1.0f;
    for (int k = 0; k < 3; ++k) {
      const float d = std::abs(glm::dot(direction, axes[k]));
      if (d > bestDot) {
        bestDot = d;
        best = k;
      }
    }
    return best;
  };
  const int uLenAxis = dominantAxisIndex(map.uAxis);
  const int vLenAxis = dominantAxisIndex(map.vAxis);
  const int wLenAxis = dominantAxisIndex(map.wAxis);
  map.xlen[0] = params.xlen[uLenAxis];
  map.xlen[1] = params.xlen[vLenAxis];
  map.xlen[2] = params.xlen[wLenAxis];
  map.xmin[0] = -0.5f * map.xlen[0];
  map.xmin[1] = -0.5f * map.xlen[1];
  map.xmin[2] = -0.5f * map.xlen[2];

  map.npixel = params.npixel;
  map.cell_size =
    std::max(map.xlen[0], map.xlen[1]) / static_cast<float>(params.npixel);
  map.dx = map.cell_size;
  map.dy = map.cell_size;

  map.npixel_x = std::max(1, static_cast<int>(map.xlen[0] / map.cell_size));
  map.npixel_y = std::max(1, static_cast<int>(map.xlen[1] / map.cell_size));
  map.values.resize(map.npixel_x * map.npixel_y, 0.0f);
  map.weights.resize(map.npixel_x * map.npixel_y, 0.0f);

  if (params.flagVoronoi) {
    map.npixel_z = params.step_z;
    if (params.step_z % 2 == 0) map.npixel_z = params.step_z - 1;

    map.dz = 0.0f;
    if (params.step_z > 1) {
      map.dz = map.xlen[2] / static_cast<float>(map.npixel_z);
    }
  }

  map.center = ctx.center;
  return map;
}

void ProjectionMapGenerator::populatePdfAnnotationFontSizes(
  ProjectionMapRenderInfo& info,
  const ProjectionMapParams& params,
  int plotHeight) const
{
  const ProjectionColorBarPlacement placement = params.colorBarPlacement;
  const bool inset =
    placement == ProjectionColorBarPlacement::InsetVertical ||
    placement == ProjectionColorBarPlacement::InsetHorizontal ||
    placement == ProjectionColorBarPlacement::Custom;
  const int tickPixelSize =
    std::max(1, static_cast<int>((inset ? 0.055f : 0.08f) *
                                 static_cast<float>(plotHeight)));
  const int labelPixelSize =
    std::max(1, static_cast<int>(0.10f * static_cast<float>(plotHeight)));

  const auto effectiveHeight = [this](const char* sample, int pixelSize) {
    const TextBBox bbox =
      fontRenderer_.measureTextBBox(sample, static_cast<float>(pixelSize));
    return bbox.height > 0 ? static_cast<float>(bbox.height)
                           : static_cast<float>(pixelSize);
  };

  info.pdfTickFontSize =
    effectiveHeight("-0123456789.eE+", tickPixelSize);
  info.pdfLabelFontSize =
    effectiveHeight("Ag0123456789.eE+-", labelPixelSize);
}

RgbImage ProjectionMapGenerator::composeProjectionMapImage(
  ProjectionMap& map,
  const ProjectionMapParams& params,
  const ProjectionMapContext& ctx,
  const SimulationBlock& block,
  const UnitSystem& units,
  bool drawAnnotations,
  ProjectionMapRenderInfo* renderInfo)
{
  if (params.flagVoronoi &&
      params.voronoiMode == ProjectionVoronoiMode::OpacityRendering &&
      !map.image.empty()) {
    map.minVal = *std::min_element(map.values.begin(), map.values.end());
    map.maxVal = *std::max_element(map.values.begin(), map.values.end());
    if (map.maxVal <= map.minVal) {
      map.maxVal = map.minVal + 1.0e-6f;
    }

    int colorBarWidth = static_cast<int>(0.07f * map.npixel_x);
    ImageCanvas canvas{map.image, map.npixel_x, map.npixel_y};
    if (drawAnnotations) {
      overlayStarParticles(canvas, map, params, ctx, block, units);
    }
    overlayVectorField(canvas, map, params, block);

    if (renderInfo) {
      renderInfo->valid = true;
      renderInfo->plotWidth = map.npixel_x;
      renderInfo->plotHeight = map.npixel_y;
      renderInfo->pageWidth = map.npixel_x;
      renderInfo->pageHeight = map.npixel_y;
      renderInfo->plotOffsetX = 0;
      renderInfo->plotOffsetY = 0;
      renderInfo->cellSize = map.cell_size;
      populatePdfAnnotationFontSizes(*renderInfo, params, map.npixel_y);
      renderInfo->colorMinVal = map.colorMinVal;
      renderInfo->colorMaxVal = map.colorMaxVal;
      renderInfo->colorBarLabel = QuantityLabel(params.selectedVarGas);
      renderInfo->params = params;
      renderInfo->ctx = ctx;
      renderInfo->starOverlaySamples =
        collectStarOverlaySamples(map, params, ctx, block, units);
      renderInfo->panels.clear();
    }

    if (drawAnnotations) {
      addColorBarToMap(canvas,
                       map.cell_size,
                       map.colorMinVal,
                       map.colorMaxVal,
                       colorBarWidth,
                       ctx.colorMap,
                       ctx.colorMapSize,
                       QuantityLabel(params.selectedVarGas),
                       params,
                       ctx);
    }

    return ToRgbImage(canvas);
  }

  const bool useContributionMask =
    params.dataSource == DataSource::Stars &&
    map.weights.size() == map.values.size();
  const auto hasContribution = [&](size_t i) {
    return !useContributionMask ||
           (std::isfinite(map.weights[i]) && map.weights[i] > 0.0f);
  };

  float minVal = FLT_MAX;
  for (size_t i = 0; i < map.values.size(); ++i) {
    if (!hasContribution(i)) continue;
    const float val = map.values[i];
    if (val < minVal && val > 0.0f) minVal = val;
  }

  if (map.flagLogScale) {
    if (minVal != FLT_MAX) {
      for (size_t i = 0; i < map.values.size(); i++) {
        if (!hasContribution(i)) continue;
        if (map.values[i] > 0.0f)
          map.values[i] = log10(map.values[i]);
        else
          map.values[i] = log10(minVal) - 1.0f;
      }
    } else {
      printf("minus quantity appears. we will use linear scale.\n");
    }
  }

  if (useContributionMask) {
    map.minVal = FLT_MAX;
    map.maxVal = -FLT_MAX;
    for (size_t i = 0; i < map.values.size(); ++i) {
      if (!hasContribution(i) || !std::isfinite(map.values[i])) continue;
      const float value = static_cast<float>(map.values[i]);
      map.minVal = std::min(map.minVal, value);
      map.maxVal = std::max(map.maxVal, value);
    }
    if (map.minVal == FLT_MAX) {
      map.minVal = 0.0f;
      map.maxVal = 1.0f;
    }
  } else {
    map.minVal = *std::min_element(map.values.begin(), map.values.end());
    map.maxVal = *std::max_element(map.values.begin(), map.values.end());
  }

  float rangeMin = params.autoRange
    ? map.minVal - (useContributionMask ? 1.0f : 0.0f)
    : params.range_min;
  float rangeMax = params.autoRange ? map.maxVal : params.range_max;
  if (rangeMax <= rangeMin) {
    const float delta = std::max(std::abs(rangeMin) * 1.0e-6f, 1.0e-6f);
    if (params.autoRange) {
      rangeMax = rangeMin;
      rangeMin -= delta;
    } else {
      rangeMax = rangeMin + delta;
    }
  }

  for (int i = 0; i < map.npixel_x * map.npixel_y; i++) {
    float norm = 0.0f;
    if (hasContribution(static_cast<size_t>(i))) {
      norm = (map.values[i] - rangeMin) /
             (rangeMax - rangeMin + 1.e-6f);
    }
    float rF, gF, bF;
    colormapLookup(norm, rF, gF, bF, ctx.colorMap, ctx.colorMapSize);
    unsigned char rC = (unsigned char)(rF * 255);
    unsigned char gC = (unsigned char)(gF * 255);
    unsigned char bC = (unsigned char)(bF * 255);

    map.image.push_back(rC);
    map.image.push_back(gC);
    map.image.push_back(bC);
  }

  int colorBarWidth = static_cast<int>(0.07f * map.npixel_x);
  ImageCanvas canvas{map.image, map.npixel_x, map.npixel_y};
  if (drawAnnotations) {
    overlayStarParticles(canvas, map, params, ctx, block, units);
  }
  overlayVectorField(canvas, map, params, block);

  if (renderInfo) {
    renderInfo->valid = true;
    renderInfo->plotWidth = map.npixel_x;
    renderInfo->plotHeight = map.npixel_y;
    renderInfo->pageWidth = map.npixel_x;
    renderInfo->pageHeight = map.npixel_y;
    renderInfo->plotOffsetX = 0;
    renderInfo->plotOffsetY = 0;
    renderInfo->cellSize = map.cell_size;
    populatePdfAnnotationFontSizes(*renderInfo, params, map.npixel_y);
    renderInfo->colorMinVal = rangeMin;
    renderInfo->colorMaxVal = rangeMax;
    renderInfo->colorBarLabel = params.var;
    renderInfo->params = params;
    renderInfo->ctx = ctx;
    renderInfo->starOverlaySamples =
      collectStarOverlaySamples(map, params, ctx, block, units);
    renderInfo->panels.clear();
  }

  if (drawAnnotations) {
    addColorBarToMap(canvas,
                     map.cell_size,
                     rangeMin,
                     rangeMax,
                     colorBarWidth,
                     ctx.colorMap,
                     ctx.colorMapSize,
                     params.var.c_str(),
                     params,
                     ctx);
  }

  return ToRgbImage(canvas);
}

  // Compute the eight cuboid vertices in local coordinates and transform them to world coordinates.
std::vector<glm::vec3> ProjectionMapGenerator::computeCuboidVertices(float *xmin, float *xmax, glm::vec3 center, glm::quat cuboidTransform)
{
  // Compute the local AABB center and half extents.
  float hx = (xmax[0] - xmin[0]) * 0.5f;
  float hy = (xmax[1] - xmin[1]) * 0.5f;
  float hz = (xmax[2] - xmin[2]) * 0.5f;
    
  std::vector<glm::vec3> local = {
    {  - hx, - hy, - hz },
    {  + hx, - hy, - hz },
    {  + hx, + hy, - hz },
    {  - hx, + hy, - hz },
    {  - hx, - hy, + hz },
    {  + hx, - hy, + hz },
    {  + hx, + hy, + hz },
    {  - hx, + hy, + hz }
    };
  
  glm::mat4 modelMat = glm::translate(glm::mat4(1.f), center)
    * glm::mat4_cast(cuboidTransform);
    
  std::vector<glm::vec3> world;
  for (const auto &v : local) {
    glm::vec4 wpos = modelMat * glm::vec4(v, 1.0f);
    world.push_back(glm::vec3(wpos));
  }
  return world;
}
  
float ProjectionMapGenerator::kernel(float u) {
  if(u  < 0.5)
    return 1.- 6.*u*u + 6.*u*u*u;
  else if(u < 1.)
    return 2. * pow(1.-u, 3.);
  else
    return 0.;
}
  
void ProjectionMapGenerator::createProjectionMap(ProjectionMap &map, const std::vector<ProjectionParticleSample>& particles)
{
  float xmin_local[3];
  xmin_local[0] = map.xmin[0];
  xmin_local[1] = map.xmin[1];
  xmin_local[2] = map.xmin[2];

  for (const auto& p : particles) {    
    float hsml = p.hsml;
    if (hsml <= 0.0f || !std::isfinite(hsml) ||
        !std::isfinite(p.mass) || !std::isfinite(p.density) ||
        !std::isfinite(p.val)) {
      continue;
    }
    const float splatRadius =
      std::max(hsml,
               0.5001f * std::sqrt(map.dx * map.dx + map.dy * map.dy));
    float splatRadius2 = splatRadius * splatRadius;

    glm::vec3 diff = glm::vec3(p.pos[0], p.pos[1], p.pos[2]) - map.center;
    float cx = glm::dot(diff, map.uAxis);
    float cy = glm::dot(diff, map.vAxis);
      
    // Candidate y range as row indices.
    int j_min = std::max(0, static_cast<int>(std::floor((cy - splatRadius - xmin_local[1]) / map.dy)));
    int j_max = std::min(map.npixel_y - 1, static_cast<int>(std::ceil((cy + splatRadius - xmin_local[1]) / map.dy)) - 1);
      
    for (int j = j_min; j <= j_max; j++) {
      float cell_y = xmin_local[1] + (j + 0.5f) * map.dy;
      float dy_val = cell_y - cy;
      float dy_val2 = dy_val * dy_val;

      if(splatRadius2 < dy_val2)
	continue;	
      
      float horiz = std::sqrt(splatRadius2 - dy_val2);
      
      float x_lower = cx - horiz;
      float x_upper = cx + horiz;
        
      int i_min = std::max(0, static_cast<int>(std::floor((x_lower - xmin_local[0]) / map.dx)));
      int i_max = std::min(map.npixel_x - 1, static_cast<int>(std::ceil((x_upper - xmin_local[0]) / map.dx)) - 1);
        
      for (int i = i_min; i <= i_max; i++) {
	float cell_x = xmin_local[0] + (i + 0.5f) * map.dx;
	float dx_val = cell_x - cx;
	float dx_val2 = dx_val * dx_val;
	
	float dist = std::sqrt(dx_val2 + dy_val2);

	if (dist <= splatRadius) {
	  float u = dist / splatRadius;
	  float weight = kernel(u);	  	  
	  float w_j = p.mass / splatRadius / splatRadius2 /
                      std::max(p.density, 1.0e-30f);
	  weight *= w_j;

	  if(map.flagDensityWeight == true)
	    weight *= p.density;	    
	  
	  float property = p.val;
	  map.values[j * map.npixel_x + i] += property * weight;
	  map.weights[j * map.npixel_x + i] += weight;
	}
      }
    }
  }

  for (size_t i = 0; i < map.values.size(); i++){
    if(map.weights[i])
      map.values[i] /= map.weights[i];       
  }
}


void ProjectionMapGenerator::createVoronoiSliceMap(
  ProjectionMap& map,
  const std::vector<ProjectionParticleSample>& particles,
  const ProjectionMapParams& params,
  const ProjectionMapContext& ctx)
{  
  std::size_t cacheKey = 1099511628211ull;
  HashCombine(cacheKey, static_cast<std::size_t>(map.npixel_x));
  HashCombine(cacheKey, static_cast<std::size_t>(map.npixel_y));
  HashCombine(cacheKey, static_cast<std::size_t>(map.npixel_z));
  HashFloat(cacheKey, map.dx);
  HashFloat(cacheKey, map.dy);
  HashFloat(cacheKey, map.dz);
  HashFloat(cacheKey, map.xmin[0]);
  HashFloat(cacheKey, map.xmin[1]);
  HashFloat(cacheKey, map.xmin[2]);
  for (int k = 0; k < 3; ++k) {
    HashFloat(cacheKey, map.uAxis[k]);
    HashFloat(cacheKey, map.vAxis[k]);
    HashFloat(cacheKey, map.wAxis[k]);
  }
  HashCombine(cacheKey, particles.size());
  for (const ProjectionParticleSample& p : particles) {
    glm::vec3 diff = glm::vec3(p.pos[0], p.pos[1], p.pos[2]) - map.center;
    HashFloat(cacheKey, glm::dot(diff, map.uAxis));
    HashFloat(cacheKey, glm::dot(diff, map.vAxis));
    HashFloat(cacheKey, glm::dot(diff, map.wAxis));
  }

  if (!cpuVoronoiCache_.valid || cpuVoronoiCache_.key != cacheKey) {
    cpuVoronoiCache_.grid = buildCpuVoronoiLabelGrid(map, particles);
    cpuVoronoiCache_.key = cacheKey;
    cpuVoronoiCache_.valid = !cpuVoronoiCache_.grid.labels.empty();
  } else {
    std::cout << "CPU Voronoi label cache hit: grid="
              << cpuVoronoiCache_.grid.width << "x"
              << cpuVoronoiCache_.grid.height << "x"
              << cpuVoronoiCache_.grid.depth << std::endl;
  }

  if (cpuVoronoiCache_.valid &&
      params.voronoiMode == ProjectionVoronoiMode::OpacityRendering) {
    renderCpuVoronoiLabelGrid(map, particles, cpuVoronoiCache_.grid, params, ctx);
  } else if (cpuVoronoiCache_.valid) {
    integrateCpuVoronoiLabelGrid(map, particles, cpuVoronoiCache_.grid);
  }
}

ProjectionMapGenerator::VoronoiLabelGrid
ProjectionMapGenerator::buildCpuVoronoiLabelGrid(
  const ProjectionMap& map,
  const std::vector<ProjectionParticleSample>& particles)
{
  std::vector<ProjectionParticleSample> filtered;
  for (size_t i=0;i<particles.size();i++)
    {
      const ProjectionParticleSample& p = particles[i];
      ProjectionParticleSample sp;
      
      glm::vec3 diff = glm::vec3(p.pos[0], p.pos[1], p.pos[2]) - map.center;
      sp.pos[0] = glm::dot(diff, map.uAxis);
      sp.pos[1] = glm::dot(diff, map.vAxis);
      sp.pos[2] = glm::dot(diff, map.wAxis);      

      sp.val = p.val;
      sp.colorVal = p.colorVal;
      sp.density = p.density;
      sp.hsml = p.hsml;
      sp.mass = p.mass;
      
      filtered.push_back(sp);      
    }

  VoronoiLabelGrid grid;
  grid.width = map.npixel_x;
  grid.height = map.npixel_y;
  grid.depth = map.npixel_z;

  if (filtered.empty()) {
    return grid;
  }

  grid.labels.assign(static_cast<size_t>(grid.width) *
                       static_cast<size_t>(grid.height) *
                       static_cast<size_t>(grid.depth),
                     -1);

  float xmin_local[3];
  xmin_local[0] = map.xmin[0];
  xmin_local[1] = map.xmin[1];
  xmin_local[2] = map.xmin[2];

  // Copy into the data container. References or pointers could be used later if needed.
  VoronoiParticleCloud cloud;
  cloud.particles = filtered;
  
  // Build the kd-tree.
  KDTreeVoronoi kdTree(3, cloud, nanoflann::KDTreeSingleIndexAdaptorParams(10 /* max leaf */));
  kdTree.buildIndex();

  nanoflann::SearchParameters params;  

#ifdef _OPENMP
  int numProcs = omp_get_num_procs();
  // Use that number as the OpenMP thread count.
  omp_set_num_threads(numProcs);
  std::cout << "Using " << numProcs << " threads." << std::endl;
#endif

#pragma omp parallel for collapse(2)
  for (int j = 0; j < map.npixel_y; j++){
    for (int i = 0; i < map.npixel_x; i++){
      float yj = xmin_local[1] + (j + 0.5) * map.dy;
      float xi = xmin_local[0] + (i + 0.5) * map.dx;


      for (int k = 0; k < map.npixel_z; k++){      
	float zk = xmin_local[2] + k * map.dz;
	  
	float out_dist;
	KDTreeVoronoi::IndexType ret_index;
	
	float query_pt[3] = {xi, yj, zk};
	size_t num_results = kdTree.knnSearch(query_pt, 1, &ret_index, &out_dist);
	
	if(num_results == 0){
	  printf("no neighbours found. why this happen?\n");
	  continue;
	}
        const size_t idx =
          static_cast<size_t>(k) * static_cast<size_t>(map.npixel_x) *
            static_cast<size_t>(map.npixel_y) +
          static_cast<size_t>(j) * static_cast<size_t>(map.npixel_x) +
          static_cast<size_t>(i);
        grid.labels[idx] = static_cast<int>(ret_index);
      }
    }
  }

  std::cout << "CPU Voronoi label grid built: grid="
            << grid.width << "x" << grid.height << "x" << grid.depth
            << " particles=" << filtered.size() << std::endl;
  return grid;
}

void ProjectionMapGenerator::integrateCpuVoronoiLabelGrid(
  ProjectionMap& map,
  const std::vector<ProjectionParticleSample>& particles,
  const VoronoiLabelGrid& grid)
{
  std::vector<ProjectionParticleSample> filtered;
  filtered.reserve(particles.size());
  for (const ProjectionParticleSample& p : particles) {
    ProjectionParticleSample sp;
    glm::vec3 diff = glm::vec3(p.pos[0], p.pos[1], p.pos[2]) - map.center;
    sp.pos[0] = glm::dot(diff, map.uAxis);
    sp.pos[1] = glm::dot(diff, map.vAxis);
    sp.pos[2] = glm::dot(diff, map.wAxis);
    sp.val = p.val;
    sp.density = p.density;
    sp.hsml = p.hsml;
    sp.mass = p.mass;
    filtered.push_back(sp);
  }

#pragma omp parallel for collapse(2)
  for (int j = 0; j < map.npixel_y; j++) {
    for (int i = 0; i < map.npixel_x; i++) {
      double value = 0.0;
      double weightSum = 0.0;
      for (int k = 0; k < map.npixel_z; k++) {
        const size_t labelIdx =
          static_cast<size_t>(k) * static_cast<size_t>(map.npixel_x) *
            static_cast<size_t>(map.npixel_y) +
          static_cast<size_t>(j) * static_cast<size_t>(map.npixel_x) +
          static_cast<size_t>(i);
        const int label = grid.labels[labelIdx];
        if (label < 0 ||
            static_cast<size_t>(label) >= filtered.size()) {
          continue;
        }
        const ProjectionParticleSample& p = filtered[static_cast<size_t>(label)];
        double weight = 1.0;
        if (map.flagDensityWeight == true)
          weight *= p.density;
        if (!(weight > 0.0) || !std::isfinite(weight) ||
            !std::isfinite(static_cast<double>(p.val))) {
          continue;
        }
        value += p.val * weight;
        weightSum += weight;
      }
      const size_t outIdx =
        static_cast<size_t>(j) * static_cast<size_t>(map.npixel_x) +
        static_cast<size_t>(i);
      map.values[outIdx] += value;
      map.weights[outIdx] += weightSum;
    }
  }

  for (size_t i = 0; i < map.values.size(); i++){
    if(map.weights[i])
      map.values[i] /= map.weights[i];       
  }
}

void ProjectionMapGenerator::renderCpuVoronoiLabelGrid(
  ProjectionMap& map,
  const std::vector<ProjectionParticleSample>& particles,
  const VoronoiLabelGrid& grid,
  const ProjectionMapParams& params,
  const ProjectionMapContext& ctx)
{
  std::vector<ProjectionParticleSample> filtered;
  filtered.reserve(particles.size());
  for (const ProjectionParticleSample& p : particles) {
    ProjectionParticleSample sp;
    glm::vec3 diff = glm::vec3(p.pos[0], p.pos[1], p.pos[2]) - map.center;
    sp.pos[0] = glm::dot(diff, map.uAxis);
    sp.pos[1] = glm::dot(diff, map.vAxis);
    sp.pos[2] = glm::dot(diff, map.wAxis);
    sp.val = p.val;
    sp.colorVal = p.colorVal;
    sp.density = p.density;
    sp.hsml = p.hsml;
    sp.mass = p.mass;
    filtered.push_back(sp);
  }

  map.image.assign(static_cast<size_t>(map.npixel_x) *
                     static_cast<size_t>(map.npixel_y) * 3,
                   0);
  std::fill(map.values.begin(), map.values.end(), 0.0);
  std::fill(map.weights.begin(), map.weights.end(), 0.0);

  const double dz = std::max<double>(std::abs(map.dz), 1.0e-30);
  double colorMin = std::numeric_limits<double>::max();
  double colorMax = -std::numeric_limits<double>::max();
  for (const ProjectionParticleSample& p : filtered) {
    double value = p.colorVal;
    if (!std::isfinite(value)) continue;
    if (params.flagLogScale) {
      if (value <= 0.0) continue;
      value = std::log10(value);
    }
    colorMin = std::min(colorMin, value);
    colorMax = std::max(colorMax, value);
  }
  if (!params.autoRange) {
    colorMin = params.range_min;
    colorMax = params.range_max;
  }
  if (!(colorMax > colorMin)) {
    colorMax = colorMin + 1.0e-6;
  }
  map.colorMinVal = static_cast<float>(colorMin);
  map.colorMaxVal = static_cast<float>(colorMax);

#pragma omp parallel for collapse(2)
  for (int j = 0; j < map.npixel_y; j++) {
    for (int i = 0; i < map.npixel_x; i++) {
      double accumR = 0.0;
      double accumG = 0.0;
      double accumB = 0.0;
      double accumA = 0.0;

      for (int k = 0; k < map.npixel_z && accumA < 0.999; k++) {
        const size_t labelIdx =
          static_cast<size_t>(k) * static_cast<size_t>(map.npixel_x) *
            static_cast<size_t>(map.npixel_y) +
          static_cast<size_t>(j) * static_cast<size_t>(map.npixel_x) +
          static_cast<size_t>(i);
        const int label = grid.labels[labelIdx];
        if (label < 0 ||
            static_cast<size_t>(label) >= filtered.size()) {
          continue;
        }

        const ProjectionParticleSample& p = filtered[static_cast<size_t>(label)];
        const double sigma = EvaluateProjectionTf(params,
                                                  static_cast<double>(p.val));
        if (!(sigma > 0.0) || !std::isfinite(sigma)) {
          continue;
        }

        const double alpha =
          std::clamp(1.0 - std::exp(-sigma * dz), 0.0, 1.0);
        double colorValue = p.colorVal;
        if (params.flagLogScale && colorValue > 0.0) {
          colorValue = std::log10(colorValue);
        }
        const float colorT = static_cast<float>(
          std::clamp((colorValue - colorMin) / (colorMax - colorMin),
                     0.0,
                     1.0));
        float colorR = 0.0f;
        float colorG = 0.0f;
        float colorB = 0.0f;
        colormapLookup(colorT,
                       colorR,
                       colorG,
                       colorB,
                       ctx.colorMap,
                       ctx.colorMapSize);
        const double trans = 1.0 - accumA;
        accumR += trans * alpha * colorR;
        accumG += trans * alpha * colorG;
        accumB += trans * alpha * colorB;
        accumA += trans * alpha;
      }

      const size_t outIdx =
        static_cast<size_t>(j) * static_cast<size_t>(map.npixel_x) +
        static_cast<size_t>(i);
      map.values[outIdx] = accumA;
      map.weights[outIdx] = accumA;
      const size_t rgbIdx = outIdx * 3;
      const double background = params.whiteBackground
        ? std::clamp(1.0 - accumA, 0.0, 1.0)
        : 0.0;
      map.image[rgbIdx + 0] =
        static_cast<unsigned char>(
          std::clamp(accumR + background, 0.0, 1.0) * 255.0);
      map.image[rgbIdx + 1] =
        static_cast<unsigned char>(
          std::clamp(accumG + background, 0.0, 1.0) * 255.0);
      map.image[rgbIdx + 2] =
        static_cast<unsigned char>(
          std::clamp(accumB + background, 0.0, 1.0) * 255.0);
    }
  }
}


static inline double gaussian2d_weight(double r2, double sigma2, double pixel_area)
{
  const double norm = 1.0 / (2.0 * M_PI * sigma2);
  return norm * std::exp(-0.5 * r2 / sigma2) * pixel_area;
}

void ProjectionMapGenerator::createStarMap(ProjectionMap &map,
                                           const std::vector<ProjectionParticleSample>& particles,
                                           float sigma_pix,
                                           bool normalize)
{
  // map.xmin is the projection-plane lower corner relative to map.center.
  float xmin_local[3];
  xmin_local[0] = map.xmin[0];
  xmin_local[1] = map.xmin[1];
  xmin_local[2] = map.xmin[2];

  // Convert sigma from pixels to length units
  const float sigma_len_min = 0.5f * map.dx; // avoid too sharp kernels
  float sigma_len = std::max(sigma_pix * map.dx, sigma_len_min);
  const float sigma2 = sigma_len * sigma_len;

  // cutoff radius
  const float rcut  = 4.0f * sigma_len;
  const float rcut2 = rcut * rcut;

  const double pixel_area = (double)map.dx * (double)map.dy;

  // If user set sigma_pix very small, fall back to nearest-pixel deposit
  const bool point_deposit = (sigma_pix <= 0.0f);

  for (const auto& p : particles) {

    // 2D coordinates in the projection plane
    glm::vec3 diff = glm::vec3(p.pos[0], p.pos[1], p.pos[2]) - map.center;
    float cx = glm::dot(diff, map.uAxis);
    float cy = glm::dot(diff, map.vAxis);

    const float val = p.val;
    printf("val=%g cx=%g cy=%g\n", val, cx, cy);
	
    
    if (!std::isfinite(val)) continue;

    if (point_deposit) {
      // nearest pixel deposit
      int i = (int)std::floor((cx - xmin_local[0]) / map.dx);
      int j = (int)std::floor((cy - xmin_local[1]) / map.dy);
      if (i < 0 || i >= map.npixel_x || j < 0 || j >= map.npixel_y) continue;

      const int idx = j * map.npixel_x + i;
      map.values[idx] += val;
      map.weights[idx] += 1.0f;
      continue;
    }

    // y pixel range within rcut
    int j_min = std::max(0, (int)std::floor((cy - rcut - xmin_local[1]) / map.dy));
    int j_max = std::min(map.npixel_y - 1, (int)std::ceil ((cy + rcut - xmin_local[1]) / map.dy) - 1);

    printf("j_min=%d %d\n", j_min, j_max);
    
    for (int j = j_min; j <= j_max; j++) {
      float cell_y = xmin_local[1] + (j + 0.5f) * map.dy;
      float dy = cell_y - cy;
      float dy2 = dy * dy;
      if (dy2 > rcut2) continue;

      // x range from circle cutoff
      float horiz = std::sqrt(std::max(0.0f, rcut2 - dy2));
      float x_lower = cx - horiz;
      float x_upper = cx + horiz;

      int i_min = std::max(0, (int)std::floor((x_lower - xmin_local[0]) / map.dx));
      int i_max = std::min(map.npixel_x - 1, (int)std::ceil ((x_upper - xmin_local[0]) / map.dx) - 1);

      for (int i = i_min; i <= i_max; i++) {
        float cell_x = xmin_local[0] + (i + 0.5f) * map.dx;
        float dx = cell_x - cx;
        float r2 = dx*dx + dy2;
        if (r2 > rcut2) continue;

        const double w = gaussian2d_weight((double)r2, (double)sigma2, pixel_area);
        const int idx = j * map.npixel_x + i;

        map.values[idx] += (float)(val * w);
        map.weights[idx] += (float)w;
      }
    }
  }

  if (normalize) {
    for (size_t i = 0; i < map.values.size(); i++){
      if (map.weights[i] > 0.0f) map.values[i] /= map.weights[i];
    }
  }
}

void ProjectionMapGenerator::overlayVectorField(ImageCanvas& canvas,
                                                const ProjectionMap& map,
                                                const ProjectionMapParams& params,
                                                const SimulationBlock& block)
{
  const ProjectionPanelSpec& panel = params.panels[0];
  if (panel.vectorOverlayIndex <= 0 ||
      panel.vectorOverlayIndex > params.vectorOverlayCount ||
      panel.vectorOverlayIndex > kProjectionMaxVectorOverlays) {
    return;
  }
  const ProjectionVectorOverlaySpec& overlay =
    params.vectorOverlays[static_cast<size_t>(panel.vectorOverlayIndex - 1)];

  if (overlay.vectorField == ProjectionVectorField::MagneticField &&
      !block.hasSoAAs(soa_views::Bfield)) {
    return;
  }

  const int gridSize = std::clamp(overlay.vectorGridSize, 4, 256);
  const int gridX = gridSize;
  const int gridY = gridSize;
  const int ncell = gridX * gridY;

  std::vector<double> sumU(static_cast<size_t>(ncell), 0.0);
  std::vector<double> sumV(static_cast<size_t>(ncell), 0.0);
  std::vector<double> weightSum(static_cast<size_t>(ncell), 0.0);

  for (size_t ipart = 0; ipart < block.particles.size(); ++ipart) {
    const SimulationElement& p = block.particles[ipart];
    if (p.type != static_cast<uint8_t>(params.selectedType)) continue;

    const glm::vec3 pos(p.position[0], p.position[1], p.position[2]);
    const glm::vec3 rad = pos - map.center;
    const float u = glm::dot(rad, map.uAxis);
    const float v = glm::dot(rad, map.vAxis);
    const float w = glm::dot(rad, map.wAxis);
    if (std::abs(u) > 0.5f * map.xlen[0] ||
        std::abs(v) > 0.5f * map.xlen[1] ||
        std::abs(w) > 0.5f * map.xlen[2]) {
      continue;
    }

    float vec3[3] = {0.0f, 0.0f, 0.0f};
    if (overlay.vectorField == ProjectionVectorField::Velocity) {
      if (!block.getVector(ipart, VectorId::Vel, vec3)) continue;
    } else if (!block.getVector(ipart, VectorId::Bfield, vec3)) {
      continue;
    }

    const glm::vec3 vec(vec3[0], vec3[1], vec3[2]);
    const float vu = glm::dot(vec, map.uAxis);
    const float vv = glm::dot(vec, map.vAxis);
    if (!std::isfinite(vu) || !std::isfinite(vv)) continue;

    const float halfX = std::max(0.5f * map.xlen[0], 1.0e-30f);
    const float halfY = std::max(0.5f * map.xlen[1], 1.0e-30f);
    const int ix = static_cast<int>(((u / halfX) + 1.0f) * 0.5f * gridX);
    const int iy = static_cast<int>(((v / halfY) + 1.0f) * 0.5f * gridY);
    if (ix < 0 || ix >= gridX || iy < 0 || iy >= gridY) continue;

    const int idx = iy * gridX + ix;
    const float mass = block.getQuantityOr(ipart, QuantityId::Mass);
    const double weight =
      (overlay.vectorField == ProjectionVectorField::Velocity &&
       std::isfinite(mass) && mass > 0.0f)
        ? static_cast<double>(mass)
        : 1.0;
    sumU[static_cast<size_t>(idx)] += weight * static_cast<double>(vu);
    sumV[static_cast<size_t>(idx)] += weight * static_cast<double>(vv);
    weightSum[static_cast<size_t>(idx)] += weight;
  }

  std::vector<float> avgU(static_cast<size_t>(ncell), 0.0f);
  std::vector<float> avgV(static_cast<size_t>(ncell), 0.0f);
  float autoMinMagnitude = std::numeric_limits<float>::max();
  float autoMaxMagnitude = 0.0f;
  bool hasMagnitude = false;
  for (int i = 0; i < ncell; ++i) {
    const double weight = weightSum[static_cast<size_t>(i)];
    if (weight <= 0.0) continue;
    const float u = static_cast<float>(sumU[static_cast<size_t>(i)] / weight);
    const float v = static_cast<float>(sumV[static_cast<size_t>(i)] / weight);
    const float mag = std::sqrt(u * u + v * v);
    if (mag <= 0.0f || !std::isfinite(mag)) {
      continue;
    }
    avgU[static_cast<size_t>(i)] = u;
    avgV[static_cast<size_t>(i)] = v;
    autoMinMagnitude = std::min(autoMinMagnitude, mag);
    autoMaxMagnitude = std::max(autoMaxMagnitude, mag);
    hasMagnitude = true;
  }
  if (!hasMagnitude) return;
  const float rangeMin =
    overlay.autoMagnitudeRange
      ? autoMinMagnitude
      : overlay.vectorMinMagnitude;
  float rangeMax =
    overlay.autoMagnitudeRange
      ? autoMaxMagnitude
      : overlay.vectorMaxMagnitude;
  if (rangeMax <= 0.0f) return;
  if (rangeMax <= rangeMin) {
    rangeMax = rangeMin + std::max(std::abs(rangeMin) * 1.0e-6f, 1.0e-30f);
  }

  const float alpha = std::clamp(overlay.vectorOpacity, 0.0f, 1.0f);
  const float minLength = std::max(overlay.vectorMinLengthPx, 0.0f);
  const float maxLength = std::max(overlay.vectorMaxLengthPx, minLength);
  const ColormapDef* vectorColormaps = AvailableColormaps();
  const int vectorColormapCount = AvailableColormapCount();
  const int vectorColormapIndex =
    std::clamp(overlay.vectorColormapIndex, 0, vectorColormapCount - 1);

  auto colorForMagnitude =
    [&](float mag, unsigned char& r, unsigned char& g, unsigned char& b) {
      if (overlay.vectorColorByMagnitude) {
        float t = 0.0f;
        if (overlay.vectorColorScaleMode ==
            ProjectionVectorColorScaleMode::Log) {
          const float safeMin = std::max(rangeMin, 0.0f);
          const float safeMag = std::max(mag, safeMin);
          t = std::log1p(9.0f * (safeMag - safeMin) /
                         std::max(rangeMax - safeMin, 1.0e-30f)) /
              std::log(10.0f);
        } else {
          t = (mag - rangeMin) / (rangeMax - rangeMin);
        }
        t = std::clamp(t, 0.0f, 1.0f);
        float rf = 1.0f, gf = 1.0f, bf = 1.0f;
        colormapLookup(t,
                       rf,
                       gf,
                       bf,
                       vectorColormaps[vectorColormapIndex].data,
                       vectorColormaps[vectorColormapIndex].count);
        r = static_cast<unsigned char>(std::clamp(rf, 0.0f, 1.0f) * 255.0f);
        g = static_cast<unsigned char>(std::clamp(gf, 0.0f, 1.0f) * 255.0f);
        b = static_cast<unsigned char>(std::clamp(bf, 0.0f, 1.0f) * 255.0f);
      } else {
        r = static_cast<unsigned char>(
          std::clamp(overlay.vectorColor[0], 0.0f, 1.0f) * 255.0f);
        g = static_cast<unsigned char>(
          std::clamp(overlay.vectorColor[1], 0.0f, 1.0f) * 255.0f);
        b = static_cast<unsigned char>(
          std::clamp(overlay.vectorColor[2], 0.0f, 1.0f) * 255.0f);
      }
    };

  auto normalizedMagnitudeFactor = [&](float mag) {
    if (overlay.vectorScaleMode == ProjectionVectorScaleMode::Linear) {
      return (mag - rangeMin) / (rangeMax - rangeMin);
    }
    if (overlay.vectorScaleMode == ProjectionVectorScaleMode::Log) {
      const float safeMin = std::max(rangeMin, 0.0f);
      const float safeMag = std::max(mag, safeMin);
      return std::log1p(9.0f * (safeMag - safeMin) /
                        std::max(rangeMax - safeMin, 1.0e-30f)) /
             std::log(10.0f);
    }
    return 1.0f;
  };

  if (overlay.vectorMode == ProjectionVectorOverlayMode::Arrows) {
    for (int iy = 0; iy < gridY; ++iy) {
      for (int ix = 0; ix < gridX; ++ix) {
        const int idx = iy * gridX + ix;
        const float u = avgU[static_cast<size_t>(idx)];
        const float v = avgV[static_cast<size_t>(idx)];
        const float mag = std::sqrt(u * u + v * v);
        if (mag <= 0.0f) continue;

        const float t = std::clamp(normalizedMagnitudeFactor(mag), 0.0f, 1.0f);
        const float length =
          (overlay.vectorScaleMode == ProjectionVectorScaleMode::Normalized)
            ? maxLength
            : minLength + (maxLength - minLength) * t;
        if (length <= 0.5f) continue;

        unsigned char r = 255, g = 255, b = 255;
        colorForMagnitude(mag, r, g, b);
        const float dirX = u / mag;
        const float dirY = v / mag;
        const float cx = (static_cast<float>(ix) + 0.5f) *
                         static_cast<float>(map.npixel_x) / gridX;
        const float cy = (static_cast<float>(iy) + 0.5f) *
                         static_cast<float>(map.npixel_y) / gridY;
        const float x0 = cx - 0.5f * length * dirX;
        const float y0 = cy - 0.5f * length * dirY;
        const float x1 = cx + 0.5f * length * dirX;
        const float y1 = cy + 0.5f * length * dirY;

        canvas.drawLine(static_cast<int>(std::round(x0)),
                        static_cast<int>(std::round(y0)),
                        static_cast<int>(std::round(x1)),
                        static_cast<int>(std::round(y1)),
                        r,
                        g,
                        b,
                        alpha);

        const float headLen = std::max(3.0f, 0.28f * length);
        const float headWidth = 0.55f * headLen;
        const float px = -dirY;
        const float py = dirX;
        const float bx = x1 - headLen * dirX;
        const float by = y1 - headLen * dirY;
        canvas.drawLine(static_cast<int>(std::round(x1)),
                        static_cast<int>(std::round(y1)),
                        static_cast<int>(std::round(bx + headWidth * px)),
                        static_cast<int>(std::round(by + headWidth * py)),
                        r,
                        g,
                        b,
                        alpha);
        canvas.drawLine(static_cast<int>(std::round(x1)),
                        static_cast<int>(std::round(y1)),
                        static_cast<int>(std::round(bx - headWidth * px)),
                        static_cast<int>(std::round(by - headWidth * py)),
                        r,
                        g,
                        b,
                        alpha);
      }
    }
    return;
  }

  auto sampleField = [&](float x, float y, float& outU, float& outV, float& outMag) {
    if (x < 0.0f || x >= static_cast<float>(map.npixel_x) ||
        y < 0.0f || y >= static_cast<float>(map.npixel_y)) {
      return false;
    }
    const float gx = x / std::max(1.0f, static_cast<float>(map.npixel_x)) *
                     gridX - 0.5f;
    const float gy = y / std::max(1.0f, static_cast<float>(map.npixel_y)) *
                     gridY - 0.5f;
    const int x0 = static_cast<int>(std::floor(gx));
    const int y0 = static_cast<int>(std::floor(gy));
    const float tx = gx - x0;
    const float ty = gy - y0;
    if (x0 < 0 || y0 < 0 || x0 + 1 >= gridX || y0 + 1 >= gridY) {
      return false;
    }
    auto sample = [&](const std::vector<float>& data, int ix, int iy) {
      return data[static_cast<size_t>(iy * gridX + ix)];
    };
    const float u00 = sample(avgU, x0, y0);
    const float u10 = sample(avgU, x0 + 1, y0);
    const float u01 = sample(avgU, x0, y0 + 1);
    const float u11 = sample(avgU, x0 + 1, y0 + 1);
    const float v00 = sample(avgV, x0, y0);
    const float v10 = sample(avgV, x0 + 1, y0);
    const float v01 = sample(avgV, x0, y0 + 1);
    const float v11 = sample(avgV, x0 + 1, y0 + 1);
    outU = (1.0f - ty) * ((1.0f - tx) * u00 + tx * u10) +
           ty * ((1.0f - tx) * u01 + tx * u11);
    outV = (1.0f - ty) * ((1.0f - tx) * v00 + tx * v10) +
           ty * ((1.0f - tx) * v01 + tx * v11);
    outMag = std::sqrt(outU * outU + outV * outV);
    return std::isfinite(outMag) && outMag > 0.0f;
  };

  const int maskSize = std::clamp(overlay.streamlineMaskSize, 8, 512);
  const int maskX = maskSize;
  const int maskY = maskSize;
  std::vector<unsigned char> occupied(static_cast<size_t>(maskX * maskY), 0);
  auto maskIndex = [&](float x, float y, int& outIdx) {
    const int mx = static_cast<int>(x / std::max(1.0f, static_cast<float>(map.npixel_x)) * maskX);
    const int my = static_cast<int>(y / std::max(1.0f, static_cast<float>(map.npixel_y)) * maskY);
    if (mx < 0 || mx >= maskX || my < 0 || my >= maskY) return false;
    outIdx = my * maskX + mx;
    return true;
  };

  const float stepPx = std::max(overlay.streamlineStepPx, 0.1f);
  const int maxSteps = std::max(overlay.streamlineMaxSteps, 1);
  for (int sy = 0; sy < maskY; ++sy) {
    for (int sx = 0; sx < maskX; ++sx) {
      const int startMask = sy * maskX + sx;
      if (occupied[static_cast<size_t>(startMask)] != 0) continue;
      const float seedX = (static_cast<float>(sx) + 0.5f) *
                          static_cast<float>(map.npixel_x) / maskX;
      const float seedY = (static_cast<float>(sy) + 0.5f) *
                          static_cast<float>(map.npixel_y) / maskY;
      float seedU = 0.0f, seedV = 0.0f, seedMag = 0.0f;
      if (!sampleField(seedX, seedY, seedU, seedV, seedMag)) continue;

      occupied[static_cast<size_t>(startMask)] = 1;
      for (int directionSign : {-1, 1}) {
        float x = seedX;
        float y = seedY;
        for (int step = 0; step < maxSteps; ++step) {
          float fu = 0.0f, fv = 0.0f, mag = 0.0f;
          if (!sampleField(x, y, fu, fv, mag)) break;
          const float invMag = 1.0f / std::max(mag, 1.0e-30f);
          const float nx = directionSign * fu * invMag;
          const float ny = directionSign * fv * invMag;
          const float nextX = x + stepPx * nx;
          const float nextY = y + stepPx * ny;
          int nextMask = 0;
          if (!maskIndex(nextX, nextY, nextMask)) break;
          if (occupied[static_cast<size_t>(nextMask)] != 0 &&
              nextMask != startMask) {
            break;
          }
          unsigned char r = 255, g = 255, b = 255;
          colorForMagnitude(mag, r, g, b);
          canvas.drawLine(static_cast<int>(std::round(x)),
                          static_cast<int>(std::round(y)),
                          static_cast<int>(std::round(nextX)),
                          static_cast<int>(std::round(nextY)),
                          r,
                          g,
                          b,
                          alpha);
          occupied[static_cast<size_t>(nextMask)] = 1;
          x = nextX;
          y = nextY;
        }
      }
    }
  }
}

namespace {
bool ProjectionParticleTypeEnabled(const ProjectionStarOverlaySpec& overlay,
                                   const SimulationBlock& block,
                                   const SimulationElement& p,
                                   size_t index)
{
  const int type = static_cast<int>(p.type);
  const float mass = block.getQuantityOr(index, QuantityId::Mass);
  return type >= 0 &&
         type < 6 &&
         overlay.typeEnabled[type] &&
         std::isfinite(mass) &&
         mass >= overlay.minMass &&
         (!overlay.useMaxMass || mass <= overlay.maxMass);
}

float ProjectionParticleOverlayScalarValue(const ProjectionStarOverlaySpec& overlay,
                                           const SimulationBlock& block,
                                           const UnitSystem& units,
                                           const ProjectionMapParams& params,
                                           size_t index,
                                           ProjectionParticleOverlayScalar scalar)
{
  switch (scalar) {
  case ProjectionParticleOverlayScalar::Mass:
    return block.getQuantityOr(index, QuantityId::Mass);
  case ProjectionParticleOverlayScalar::Luminosity:
    return static_cast<float>(
      compute_band_luminosity_Lsun(
        block.getQuantityOr(index, QuantityId::Mass) * units.mass_msun,
        params.flux));
  case ProjectionParticleOverlayScalar::Density:
    return block.getQuantityOr(index, QuantityId::Density);
  case ProjectionParticleOverlayScalar::Metallicity: {
    float zmet = 0.0f;
    block.getQuantity(index, QuantityId::Metallicity, zmet);
    return zmet;
  }
  case ProjectionParticleOverlayScalar::Temperature:
    return block.getQuantityOr(index, QuantityId::Temperature);
  case ProjectionParticleOverlayScalar::Fixed:
  default:
    (void)overlay;
    return 1.0f;
  }
}

float ProjectionNormalizeOverlayValue(float value,
                                      float minValue,
                                      float maxValue,
                                      bool logScale)
{
  if (!std::isfinite(value)) {
    return 0.0f;
  }
  if (logScale) {
    if (value <= 0.0f || minValue <= 0.0f || maxValue <= minValue) {
      return 0.0f;
    }
    value = std::log10(value);
    minValue = std::log10(minValue);
    maxValue = std::log10(maxValue);
  }
  if (maxValue <= minValue) {
    return 1.0f;
  }
  return std::clamp((value - minValue) / (maxValue - minValue), 0.0f, 1.0f);
}

float ProjectionApplySizeScale(float t,
                               ProjectionParticleSizeScale scale)
{
  t = std::clamp(t, 0.0f, 1.0f);
  switch (scale) {
  case ProjectionParticleSizeScale::Sqrt:
    return std::sqrt(t);
  case ProjectionParticleSizeScale::Saturating:
    return (1.0f - std::exp(-4.0f * t)) / (1.0f - std::exp(-4.0f));
  case ProjectionParticleSizeScale::Linear:
  case ProjectionParticleSizeScale::Log:
  case ProjectionParticleSizeScale::Fixed:
  default:
    return t;
  }
}

void ProjectionAutoScalarRange(const ProjectionStarOverlaySpec& overlay,
                               const SimulationBlock& block,
                               const UnitSystem& units,
                               const ProjectionMapParams& params,
                               const ProjectionMapContext& ctx,
                               ProjectionParticleOverlayScalar scalar,
                               float& outMin,
                               float& outMax)
{
  outMin = std::numeric_limits<float>::max();
  outMax = std::numeric_limits<float>::lowest();
  for (size_t i = 0; i < block.particles.size(); ++i) {
    const SimulationElement& p = block.particles[i];
    if (!ProjectionParticleTypeEnabled(overlay, block, p, i)) continue;
    if (params.dataSource == DataSource::Stars &&
        p.type == ctx.selectedType) {
      continue;
    }
    const float value =
      ProjectionParticleOverlayScalarValue(overlay, block, units, params, i, scalar);
    if (!std::isfinite(value)) continue;
    outMin = std::min(outMin, value);
    outMax = std::max(outMax, value);
  }
  if (outMin == std::numeric_limits<float>::max() || outMax <= outMin) {
    outMin = 0.0f;
    outMax = 1.0f;
  }
}
}

std::vector<ProjectionMapRenderInfo::StarOverlaySample>
ProjectionMapGenerator::collectStarOverlaySamples(
  const ProjectionMap& map,
  const ProjectionMapParams& params,
  const ProjectionMapContext& ctx,
  const SimulationBlock& block,
  const UnitSystem& units)
{
  std::vector<ProjectionMapRenderInfo::StarOverlaySample> samples;
  const ProjectionPanelSpec& panel = params.panels[0];
  if (panel.starOverlayIndex <= 0 ||
      panel.starOverlayIndex > params.starOverlayCount ||
      panel.starOverlayIndex > kProjectionMaxStarOverlays) {
    return samples;
  }
  const ProjectionStarOverlaySpec& overlay =
    params.starOverlays[static_cast<size_t>(panel.starOverlayIndex - 1)];

  float sizeMin = overlay.sizeValueMin;
  float sizeMax = overlay.sizeValueMax;
  if (overlay.autoSizeRange &&
      overlay.sizeScale != ProjectionParticleSizeScale::Fixed &&
      overlay.sizeScalar != ProjectionParticleOverlayScalar::Fixed) {
    ProjectionAutoScalarRange(overlay,
                              block,
                              units,
                              params,
                              ctx,
                              overlay.sizeScalar,
                              sizeMin,
                              sizeMax);
  }

  float colorMin = overlay.colorValueMin;
  float colorMax = overlay.colorValueMax;
  if (overlay.autoColorRange &&
      overlay.colorScalar != ProjectionParticleOverlayScalar::Fixed) {
    ProjectionAutoScalarRange(overlay,
                              block,
                              units,
                              params,
                              ctx,
                              overlay.colorScalar,
                              colorMin,
                              colorMax);
  }

  const ColormapDef* colormaps = AvailableColormaps();
  const int colormapCount = AvailableColormapCount();
  const int colormapIndex =
    std::clamp(overlay.colorColormapIndex, 0, colormapCount - 1);

  for (size_t i = 0; i < block.particles.size(); ++i) {
    const SimulationElement& p = block.particles[i];
    if (!ProjectionParticleTypeEnabled(overlay, block, p, i)) continue;
    if (params.dataSource == DataSource::Stars && p.type == ctx.selectedType) {
      continue;
    }

    float sizeT = 1.0f;
    if (overlay.sizeScale != ProjectionParticleSizeScale::Fixed &&
        overlay.sizeScalar != ProjectionParticleOverlayScalar::Fixed) {
      const float value =
        ProjectionParticleOverlayScalarValue(overlay,
                                             block,
                                             units,
                                             params,
                                             i,
                                             overlay.sizeScalar);
      const bool logSize =
        overlay.sizeScale == ProjectionParticleSizeScale::Log;
      sizeT = ProjectionNormalizeOverlayValue(value, sizeMin, sizeMax, logSize);
      sizeT = ProjectionApplySizeScale(sizeT, overlay.sizeScale);
      if (overlay.sizeBins > 1) {
        const float bins = static_cast<float>(overlay.sizeBins - 1);
        sizeT = std::round(sizeT * bins) / bins;
      }
    }
    const float pointSize =
      overlay.minSizePx + (overlay.maxSizePx - overlay.minSizePx) * sizeT;

    float r = std::clamp(overlay.color[0], 0.0f, 1.0f);
    float g = std::clamp(overlay.color[1], 0.0f, 1.0f);
    float b = std::clamp(overlay.color[2], 0.0f, 1.0f);
    if (overlay.colorScalar != ProjectionParticleOverlayScalar::Fixed &&
        colormapCount > 0) {
      const float value =
        ProjectionParticleOverlayScalarValue(overlay,
                                             block,
                                             units,
                                             params,
                                             i,
                                             overlay.colorScalar);
      const float colorT =
        ProjectionNormalizeOverlayValue(value,
                                        colorMin,
                                        colorMax,
                                        overlay.colorLogScale);
      colormapLookup(colorT,
                     r,
                     g,
                     b,
                     colormaps[colormapIndex].data,
                     colormaps[colormapIndex].count);
    }

    glm::vec3 rad =
      glm::vec3(p.position[0], p.position[1], p.position[2]) - map.center;
    const float u = glm::dot(rad, map.uAxis);
    const float v = glm::dot(rad, map.vAxis);

    ProjectionMapRenderInfo::StarOverlaySample sample;
    sample.x =
      (u / (map.xlen[0] * 0.5f) + 1.0f) * 0.5f * map.npixel_x;
    sample.y =
      (v / (map.xlen[1] * 0.5f) + 1.0f) * 0.5f * map.npixel_y;
    sample.sizePx = pointSize;
    sample.r = r;
    sample.g = g;
    sample.b = b;
    sample.alpha = std::clamp(overlay.opacity, 0.0f, 1.0f);
    sample.symbol = overlay.symbol;
    samples.push_back(sample);
  }

  return samples;
}

void ProjectionMapGenerator::overlayStarParticles(ImageCanvas& canvas,
						  const ProjectionMap& map,
						  const ProjectionMapParams& params,
						  const ProjectionMapContext& ctx,
						  const SimulationBlock& block,
						  const UnitSystem& units)
{

  const ProjectionPanelSpec& panel = params.panels[0];
  if (panel.starOverlayIndex <= 0 ||
      panel.starOverlayIndex > params.starOverlayCount ||
      panel.starOverlayIndex > kProjectionMaxStarOverlays) {
    return;
  }
  const ProjectionStarOverlaySpec& overlay =
    params.starOverlays[static_cast<size_t>(panel.starOverlayIndex - 1)];

  float sizeMin = overlay.sizeValueMin;
  float sizeMax = overlay.sizeValueMax;
  if (overlay.autoSizeRange &&
      overlay.sizeScale != ProjectionParticleSizeScale::Fixed &&
      overlay.sizeScalar != ProjectionParticleOverlayScalar::Fixed) {
    ProjectionAutoScalarRange(overlay,
                              block,
                              units,
                              params,
                              ctx,
                              overlay.sizeScalar,
                              sizeMin,
                              sizeMax);
  }

  float colorMin = overlay.colorValueMin;
  float colorMax = overlay.colorValueMax;
  if (overlay.autoColorRange &&
      overlay.colorScalar != ProjectionParticleOverlayScalar::Fixed) {
    ProjectionAutoScalarRange(overlay,
                              block,
                              units,
                              params,
                              ctx,
                              overlay.colorScalar,
                              colorMin,
                              colorMax);
  }

  const ColormapDef* colormaps = AvailableColormaps();
  const int colormapCount = AvailableColormapCount();
  const int colormapIndex =
    std::clamp(overlay.colorColormapIndex, 0, colormapCount - 1);

  for (size_t i = 0; i < block.particles.size(); ++i) {
    const SimulationElement& p = block.particles[i];
    if (!ProjectionParticleTypeEnabled(overlay, block, p, i)) continue;
    if (params.dataSource == DataSource::Stars && p.type == ctx.selectedType) {
      continue;
    }

    float sizeT = 1.0f;
    if (overlay.sizeScale != ProjectionParticleSizeScale::Fixed &&
        overlay.sizeScalar != ProjectionParticleOverlayScalar::Fixed) {
      const float value =
        ProjectionParticleOverlayScalarValue(overlay,
                                             block,
                                             units,
                                             params,
                                             i,
                                             overlay.sizeScalar);
      const bool logSize =
        overlay.sizeScale == ProjectionParticleSizeScale::Log;
      sizeT = ProjectionNormalizeOverlayValue(value, sizeMin, sizeMax, logSize);
      sizeT = ProjectionApplySizeScale(sizeT, overlay.sizeScale);
      if (overlay.sizeBins > 1) {
        const float bins = static_cast<float>(overlay.sizeBins - 1);
        sizeT = std::round(sizeT * bins) / bins;
      }
    }
    const float pointSize =
      overlay.minSizePx + (overlay.maxSizePx - overlay.minSizePx) * sizeT;

    float r = std::clamp(overlay.color[0], 0.0f, 1.0f);
    float g = std::clamp(overlay.color[1], 0.0f, 1.0f);
    float b = std::clamp(overlay.color[2], 0.0f, 1.0f);
    if (overlay.colorScalar != ProjectionParticleOverlayScalar::Fixed &&
        colormapCount > 0) {
      const float value =
        ProjectionParticleOverlayScalarValue(overlay,
                                             block,
                                             units,
                                             params,
                                             i,
                                             overlay.colorScalar);
      const float colorT =
        ProjectionNormalizeOverlayValue(value,
                                        colorMin,
                                        colorMax,
                                        overlay.colorLogScale);
      colormapLookup(colorT,
                     r,
                     g,
                     b,
                     colormaps[colormapIndex].data,
                     colormaps[colormapIndex].count);
    }
    const float a = std::clamp(overlay.opacity, 0.0f, 1.0f);

    unsigned char ur = static_cast<unsigned char>(r * 255);
    unsigned char ug = static_cast<unsigned char>(g * 255);
    unsigned char ub = static_cast<unsigned char>(b * 255);
      
    // Project the 3D position to image coordinates using the same method as createProjectionMap().
    glm::vec3 rad =
      glm::vec3(p.position[0], p.position[1], p.position[2]) - map.center;
    float u = glm::dot(rad, map.uAxis);  // Component along the image X axis.
    float v = glm::dot(rad, map.vAxis);  // Component along the image Y axis.
    int px = static_cast<int>((u / (map.xlen[0] * 0.5f) + 1.0f) * 0.5f * map.npixel_x);
    int py = static_cast<int>((v / (map.xlen[1] * 0.5f) + 1.0f) * 0.5f * map.npixel_y);
      
    const float radius = std::max(pointSize * 0.5f, 0.5f);
    const int iradius = std::max(1, static_cast<int>(std::round(radius)));
    const int thickness =
      std::max(1, static_cast<int>(std::round(radius * 0.35f)));
    if (overlay.symbol == ProjectionParticleSymbol::Asterisk) {
      canvas.drawAsterisk(px,
                          py,
                          iradius,
                          ur,
                          ug,
                          ub,
                          a);
    } else if (overlay.symbol == ProjectionParticleSymbol::FilledCircle) {
      canvas.drawFilledCircle(px, py, radius, ur, ug, ub, a);
    } else if (overlay.symbol == ProjectionParticleSymbol::Ring) {
      canvas.drawCircleOutline(px,
                               py,
                               radius,
                               std::max(1.0f, radius * 0.35f),
                               ur,
                               ug,
                               ub,
                               a);
    } else if (overlay.symbol == ProjectionParticleSymbol::Star) {
      canvas.drawFivePointStar(px, py, radius, ur, ug, ub, a);
    } else if (overlay.symbol == ProjectionParticleSymbol::Plus) {
      canvas.drawPlus(px, py, iradius, thickness, ur, ug, ub, a);
    } else if (overlay.symbol == ProjectionParticleSymbol::Cross) {
      canvas.drawCross(px, py, iradius, thickness, ur, ug, ub, a);
    } else if (overlay.symbol == ProjectionParticleSymbol::Diamond) {
      canvas.drawDiamond(px, py, iradius, ur, ug, ub, a);
    } else if (overlay.symbol == ProjectionParticleSymbol::Square) {
      canvas.drawSquare(px, py, iradius, ur, ug, ub, a);
    } else if (overlay.symbol == ProjectionParticleSymbol::FiveSpokeStar) {
      canvas.drawFiveSpokeStar(px,
                               py,
                               iradius,
                               thickness,
                               ur,
                               ug,
                               ub,
                               a);
    } else {
      canvas.drawSoftCircle(px, py, radius, ur, ug, ub, a);
    }
  }
}

  // --------------------------------------------------------
  // colormapLookup:
  //   Interpolate RGB from the colormap for t in [0, 1].
  // --------------------------------------------------------
void ProjectionMapGenerator::colormapLookup(float t, float& r, float& g, float& b, const float *colorMap, int countColorMap)
{
  t = std::max(0.f, std::min(t, 1.f));
  float pos = t * (countColorMap - 1);
  int idx = (int)pos;
  float frac = pos - idx;
  if (idx >= countColorMap - 1) {
    idx = countColorMap - 2;
    frac = 1.0f;
  }
  int base = idx * 3;
  int base2 = (idx + 1) * 3;
  float r1 = colorMap[base + 0];
  float g1 = colorMap[base + 1];
  float b1 = colorMap[base + 2];
  float r2 = colorMap[base2 + 0];
  float g2 = colorMap[base2 + 1];
  float b2 = colorMap[base2 + 2];
  r = r1 + (r2 - r1) * frac;
  g = g1 + (g2 - g1) * frac;
  b = b1 + (b2 - b1) * frac;
}

std::vector<double> generate_ticks(double min, double max, int n_desired) {
  double range = max - min;
  double roughStep = range / n_desired;
  double exponent = floor(log10(roughStep));
  double fraction = roughStep / pow(10, exponent);
  double niceStep;
    
  if (fraction < 1.5)
    niceStep = 1;
  else if (fraction < 3)
    niceStep = 2;
  else if (fraction < 7)
    niceStep = 5;
  else
    niceStep = 10;
    
  double step = niceStep * pow(10, exponent);
    
  double tick_min = floor(min / step) * step;
  double tick_max = ceil(max / step) * step;

  std::vector<double> ticks;
    
  printf("Ticks: ");
  for (double tick = tick_min; tick <= tick_max; tick += step) {
    ticks.push_back(tick);
  }

  return ticks;
}

void ProjectionMapGenerator::addColorBarToMap(ImageCanvas& canvas,
					      double cell_size,
					      float minVal,
					      float maxVal,
					      int colorBarWidth,
					      const float *colormap,
					      int countcolormap,
					      const char *barLabel,
					      const ProjectionMapParams& params,
					      const ProjectionMapContext& ctx)
{
  const int plotW = canvas.width();
  const int plotH = canvas.height();
  const unsigned char backgroundValue = params.whiteBackground ? 255 : 0;
  const unsigned char foregroundValue = params.whiteBackground ? 0 : 255;
  const ProjectionColorBarPlacement placement = params.colorBarPlacement;
  const bool drawColorBar =
    placement != ProjectionColorBarPlacement::Off;
  const bool customPlacement =
    placement == ProjectionColorBarPlacement::Custom;
  const bool insetVerticalPreset =
    placement == ProjectionColorBarPlacement::InsetVertical;
  const bool insetHorizontalPreset =
    placement == ProjectionColorBarPlacement::InsetHorizontal;
  const bool inset =
    insetVerticalPreset || insetHorizontalPreset || customPlacement;
  const bool horizontal =
    placement == ProjectionColorBarPlacement::Top ||
    placement == ProjectionColorBarPlacement::Bottom ||
    insetHorizontalPreset ||
    (customPlacement && params.colorBarCustomHorizontal);
  const bool showLegend = !inset;
  const std::vector<const char*> tickFormats = inset
    ? std::vector<const char*>{"%.2g", "%.3g", "%.4g", "%.5g", "%.6g"}
    : std::vector<const char*>{"%.1f", "%.2f", "%.3g", "%.4g", "%.5g"};

  // Draw ticks and labels on the colorbar.
  int nTicks = inset ? 3 : 5;
  std::vector<double> ticks = generate_ticks(minVal, maxVal, nTicks);
  nTicks = ticks.size();
  std::vector<std::string> tickLabels(static_cast<size_t>(nTicks));
  for (const char* format : tickFormats) {
    for (int i = 0; i < nTicks; ++i) {
      char buf[64];
      std::snprintf(buf, sizeof(buf), format, ticks[i]);
      tickLabels[static_cast<size_t>(i)] = buf;
    }
    bool uniqueVisibleLabels = true;
    for (int i = 0; i < nTicks && uniqueVisibleLabels; ++i) {
      if (ticks[i] < minVal || ticks[i] > maxVal) continue;
      for (int j = i + 1; j < nTicks; ++j) {
        if (ticks[j] < minVal || ticks[j] > maxVal) continue;
        if (tickLabels[static_cast<size_t>(i)] ==
            tickLabels[static_cast<size_t>(j)]) {
          uniqueVisibleLabels = false;
          break;
        }
      }
    }
    if (uniqueVisibleLabels) break;
  }
    
  const float tickFontScale = inset ? 0.055f : 0.08f;
  const int charPixelSize = std::max(1, static_cast<int>(tickFontScale * plotH));
  const int charPixelSizeLabel = std::max(1, static_cast<int>(0.10f * plotH));

  float maxTicksWidth = 0.0f;
  float maxTicksHeight = 0.0f;
  float minTickTextY = 0.0f;
  float maxTickTextY = 0.0f;
  bool hasTickTextBBox = false;
  for (int i = 0; i < nTicks; ++i) {
    const char* labelStr = tickLabels[static_cast<size_t>(i)].c_str();
    
    const float w =
      fontRenderer_.measureTextAdvance(labelStr,
				       static_cast<float>(charPixelSize));
    const TextBBox bbox =
      fontRenderer_.measureTextBBox(labelStr,
				    static_cast<float>(charPixelSize));
    
    maxTicksWidth = std::max(maxTicksWidth, w);
    maxTicksHeight = std::max(maxTicksHeight, static_cast<float>(bbox.height));
    if (!hasTickTextBBox) {
      minTickTextY = bbox.minY;
      maxTickTextY = bbox.maxY;
      hasTickTextBBox = true;
    } else {
      minTickTextY = std::min(minTickTextY, bbox.minY);
      maxTickTextY = std::max(maxTickTextY, bbox.maxY);
    }
  }
  
  // Add padding.
  const int padding = 4;
  const int ticksWidth = static_cast<int>(ceil(maxTicksWidth)) + 2 * padding;
  const float tickTextHeight = hasTickTextBBox
    ? maxTickTextY - minTickTextY
    : maxTicksHeight;
  const int ticksHeight = static_cast<int>(ceil(tickTextHeight)) + 2 * padding;
  const int labelWidth = showLegend ? charPixelSizeLabel + 2 * padding : 0;
  const int labelHeight = showLegend ? charPixelSizeLabel + 2 * padding : 0;
  const int barThickness = std::max(4, colorBarWidth);
  const float denom = std::max(maxVal - minVal, 1.0e-30f);

  int plotX0 = 0;
  int plotY0 = 0;
  int outW = plotW;
  int outH = plotH;
  int barX0 = 0;
  int barY0 = 0;
  int barW = barThickness;
  int barH = plotH;
  int tickLabelX = 0;
  int tickLabelY = 0;
  int titleX = 0;
  int titleY = 0;
  int insetBgX0 = 0;
  int insetBgY0 = 0;
  int insetBgX1 = 0;
  int insetBgY1 = 0;
  const int insetTextGap = std::max(2, padding);

  if (!drawColorBar) {
    outW = plotW;
    outH = plotH;
  } else if (placement == ProjectionColorBarPlacement::Left) {
    outW = labelWidth + ticksWidth + barThickness + plotW;
    plotX0 = labelWidth + ticksWidth + barThickness;
    barX0 = labelWidth + ticksWidth;
    tickLabelX = labelWidth + ticksWidth / 2;
    titleX = labelWidth / 2;
    titleY = plotH / 2;
    canvas.resizeKeepContentAt(outW,
                               outH,
                               plotX0,
                               plotY0,
                               backgroundValue);
  } else if (placement == ProjectionColorBarPlacement::Top) {
    outH = labelHeight + ticksHeight + barThickness + plotH;
    plotY0 = labelHeight + ticksHeight + barThickness;
    barX0 = 0;
    barY0 = labelHeight + ticksHeight;
    barW = plotW;
    barH = barThickness;
    tickLabelY = static_cast<int>(std::lround(barY0 - padding -
                                              maxTickTextY));
    titleX = plotW / 2;
    titleY = labelHeight / 2;
    canvas.resizeKeepContentAt(outW,
                               outH,
                               plotX0,
                               plotY0,
                               backgroundValue);
  } else if (placement == ProjectionColorBarPlacement::Bottom) {
    outH = plotH + barThickness + ticksHeight + labelHeight;
    barX0 = 0;
    barY0 = plotH;
    barW = plotW;
    barH = barThickness;
    tickLabelY = static_cast<int>(std::lround(barY0 + barH + padding -
                                              minTickTextY));
    titleX = plotW / 2;
    titleY = barY0 + barH + ticksHeight + labelHeight / 2;
    canvas.resizeKeepContentAt(outW,
                               outH,
                               plotX0,
                               plotY0,
                               backgroundValue);
  } else if (inset) {
    const float insetX = customPlacement ? params.colorBarInsetX
                                         : (horizontal ? 0.0f : 1.0f);
    const float insetY = customPlacement ? params.colorBarInsetY
                                         : (horizontal ? 1.0f : 0.0f);
    const float insetLength = customPlacement ? params.colorBarInsetLength
                                              : 0.34f;
    const float insetThickness =
      customPlacement ? params.colorBarInsetThickness : 0.035f;
    int totalW = 0;
    int totalH = 0;
    if (horizontal) {
      barW =
        std::max(20,
                 static_cast<int>(std::lround(insetLength *
                                              static_cast<float>(plotW))));
      barH =
        std::max(4,
                 static_cast<int>(std::lround(insetThickness *
                                              static_cast<float>(plotH))));
      barW = std::min(barW, plotW);
      totalW = barW + ticksWidth;
      totalH = barH + ticksHeight + labelHeight;
      const int maxX = std::max(0, plotW - totalW - padding);
      const int maxY = std::max(0, plotH - totalH - padding);
      const int contentX0 = padding +
        static_cast<int>(std::lround(insetX * static_cast<float>(maxX)));
      barX0 = contentX0 + ticksWidth / 2;
      barY0 = padding +
        static_cast<int>(std::lround(insetY * static_cast<float>(maxY)));
      tickLabelY =
        static_cast<int>(std::lround(barY0 + barH + insetTextGap -
                                     minTickTextY));
      titleX = barX0 + barW / 2;
      titleY = barY0 + barH + ticksHeight + labelHeight / 2;
    } else {
      barH =
        std::max(20,
                 static_cast<int>(std::lround(insetLength *
                                              static_cast<float>(plotH))));
      barW =
        std::max(4,
                 static_cast<int>(std::lround(insetThickness *
                                              static_cast<float>(plotW))));
      barH = std::min(barH, plotH);
      totalW = barW + ticksWidth + labelWidth;
      totalH = barH;
      const int maxX = std::max(0, plotW - totalW - padding);
      const int maxY = std::max(0, plotH - totalH - padding);
      barX0 = padding +
        static_cast<int>(std::lround(insetX * static_cast<float>(maxX)));
      barY0 = padding +
        static_cast<int>(std::lround(insetY * static_cast<float>(maxY)));
      tickLabelX = barX0 + barW + ticksWidth / 2;
      titleX = barX0 + barW + ticksWidth + labelWidth / 2;
      titleY = barY0 + barH / 2;
    }
  } else {
    outW = plotW + barThickness + ticksWidth + labelWidth;
    barX0 = plotW;
    barW = barThickness;
    tickLabelX = barX0 + barW + ticksWidth / 2;
    titleX = barX0 + barW + ticksWidth + labelWidth / 2;
    titleY = plotH / 2;
    canvas.resizeKeepContentAt(outW,
                               outH,
                               plotX0,
                               plotY0,
                               backgroundValue);
  }

  if (drawColorBar && inset) {
    insetBgX0 = barX0;
    insetBgY0 = barY0;
    insetBgX1 = barX0 + barW;
    insetBgY1 = barY0 + barH;
    for (int i = 0; i < nTicks; ++i) {
      if (ticks[i] < minVal || ticks[i] > maxVal)
        continue;

      const TextBBox bbox =
        fontRenderer_.measureTextBBox(tickLabels[static_cast<size_t>(i)].c_str(),
                                      static_cast<float>(charPixelSize));
      const float frac = static_cast<float>((ticks[i] - minVal) / denom);
      if (horizontal) {
        const int tickX = barX0 + static_cast<int>(frac * (barW - 1));
        const float originX =
          static_cast<float>(tickX) - 0.5f * (bbox.minX + bbox.maxX);
        insetBgX0 = std::min(insetBgX0,
                             static_cast<int>(std::floor(originX + bbox.minX)));
        insetBgX1 = std::max(insetBgX1,
                             static_cast<int>(std::ceil(originX + bbox.maxX)));
        insetBgY0 = std::min(insetBgY0,
                             static_cast<int>(std::floor(tickLabelY + bbox.minY)));
        insetBgY1 = std::max(insetBgY1,
                             static_cast<int>(std::ceil(tickLabelY + bbox.maxY)));
      } else {
        const int tickY = barY0 +
          static_cast<int>((1.0f - frac) * (barH - 1));
        const float originX =
          static_cast<float>(tickLabelX) -
          0.5f * (bbox.minX + bbox.maxX);
        insetBgX0 = std::min(insetBgX0,
                             static_cast<int>(std::floor(originX + bbox.minX)));
        insetBgX1 = std::max(insetBgX1,
                             static_cast<int>(std::ceil(originX + bbox.maxX)));
        insetBgY0 = std::min(insetBgY0,
                             static_cast<int>(std::floor(tickY + bbox.minY)));
        insetBgY1 = std::max(insetBgY1,
                             static_cast<int>(std::ceil(tickY + bbox.maxY)));
      }
    }
    const int bgPad = 2;
    canvas.blendRect(insetBgX0 - bgPad,
                     insetBgY0 - bgPad,
                     insetBgX1 + bgPad,
                     insetBgY1 + bgPad,
                     backgroundValue,
                     backgroundValue,
                     backgroundValue,
                     0.55f);
  }

  if (drawColorBar && horizontal) {
    for (int px = 0; px < barW; ++px) {
      const float t = barW > 1 ? static_cast<float>(px) / static_cast<float>(barW - 1)
                               : 0.0f;
      float rF, gF, bF;
      colormapLookup(t, rF, gF, bF, colormap, countcolormap);
      const unsigned char rC = static_cast<unsigned char>(rF * 255);
      const unsigned char gC = static_cast<unsigned char>(gF * 255);
      const unsigned char bC = static_cast<unsigned char>(bF * 255);
      for (int py = 0; py < barH; ++py) {
        canvas.setPixel(barX0 + px, barY0 + py, rC, gC, bC);
      }
    }
  } else if (drawColorBar) {
    for (int py = 0; py < barH; py++) {
      const float t = barH > 1 ? 1.0f - static_cast<float>(py) /
                                      static_cast<float>(barH - 1)
                                : 0.0f;
      float rF, gF, bF;
      colormapLookup(t, rF, gF, bF, colormap, countcolormap);
      const unsigned char rC = static_cast<unsigned char>(rF * 255);
      const unsigned char gC = static_cast<unsigned char>(gF * 255);
      const unsigned char bC = static_cast<unsigned char>(bF * 255);

      for (int px = 0; px < barW; px++) {
        canvas.setPixel(barX0 + px, barY0 + py, rC, gC, bC);
      }
    }
  }

  if (drawColorBar) {
    for (int i = 0; i < nTicks; i++) {
      if (ticks[i] < minVal || ticks[i] > maxVal)
        continue;

      const float frac = static_cast<float>((ticks[i] - minVal) / denom);
      if (horizontal) {
        const int tickX = barX0 + static_cast<int>(frac * (barW - 1));
        if (placement == ProjectionColorBarPlacement::Top) {
          canvas.drawVerticalLine(tickX,
                                  barY0,
                                  barY0 + std::min(10, barH),
                                  foregroundValue,
                                  foregroundValue,
                                  foregroundValue);
        } else {
          canvas.drawVerticalLine(tickX,
                                  barY0 + std::max(0, barH - 10),
                                  barY0 + barH,
                                  foregroundValue,
                                  foregroundValue,
                                  foregroundValue);
        }
        fontRenderer_.drawTextCenteredBaseline(
          canvas,
          tickX,
          tickLabelY,
          tickLabels[static_cast<size_t>(i)].c_str(),
          static_cast<float>(charPixelSize),
          foregroundValue,
          foregroundValue,
          foregroundValue);
      } else {
        const int tickY = barY0 + static_cast<int>((1.0f - frac) * (barH - 1));
        if (placement == ProjectionColorBarPlacement::Left) {
          canvas.drawHorizontalLine(barX0,
                                    barX0 + std::min(10, barW),
                                    tickY,
                                    foregroundValue,
                                    foregroundValue,
                                    foregroundValue);
        } else {
          canvas.drawHorizontalLine(barX0 + std::max(0, barW - 10),
                                    barX0 + barW,
                                    tickY,
                                    foregroundValue,
                                    foregroundValue,
                                    foregroundValue);
        }
        fontRenderer_.drawTextCenteredBaseline(
          canvas,
          tickLabelX,
          tickY,
          tickLabels[static_cast<size_t>(i)].c_str(),
          static_cast<float>(charPixelSize),
          foregroundValue,
          foregroundValue,
          foregroundValue);
      }
    }
  }

  if (drawColorBar && showLegend && horizontal) {
    fontRenderer_.drawTextCenteredBaseline(canvas,
					   titleX,
					   titleY,
					   barLabel,
					   static_cast<float>(charPixelSizeLabel),
					   foregroundValue,
					   foregroundValue,
					   foregroundValue);
  } else if (drawColorBar && showLegend) {
    fontRenderer_.drawTextRotated90Centered(canvas,
					    titleX,
					    titleY,
					    barLabel,
					    static_cast<float>(charPixelSizeLabel),
					    foregroundValue,
					    foregroundValue,
					    foregroundValue);
  }

  if(params.flagTimeLabel){
    char timeStr[64];
    double t = ctx.time * params.factorShownTimeInUnitTime;
    if(params.flagUseRedshift)
      t = 1./ctx.time - 1.;
    
    snprintf(timeStr, sizeof(timeStr), params.timeFormatBuf, t);

    const TextBBox bbox =
      fontRenderer_.measureTextBBox(timeStr,
				    static_cast<float>(charPixelSizeLabel));
    
    int textW = bbox.width;
    int textH = bbox.height;
    float min_y = bbox.minY;
    
    // Choose the desired top-left text position.
    const int timeOffsetX = params.flagAdjustTimeLabelPosition
      ? static_cast<int>(std::lround(params.timeLabelOffsetX))
      : 0;
    const int timeOffsetY = params.flagAdjustTimeLabelPosition
      ? static_cast<int>(std::lround(params.timeLabelOffsetY))
      : 0;
    int baseX = plotX0 + 10 + timeOffsetX;
    int baseY = plotY0 + 10 + timeOffsetY;

    // Fill the padded text background with translucent black.
    int padding = 4;
    int x0 = baseX - padding;           // Top-left X.
    int y0 = baseY - padding;           // Top-left Y.
    int x1 = baseX + textW + padding;   // Bottom-right X.
    int y1 = baseY + textH + padding;   // Bottom-right Y.

    canvas.blendRect(x0,
                     y0,
                     x1,
                     y1,
                     backgroundValue,
                     backgroundValue,
                     backgroundValue,
                     0.5f);

    // Draw the text. The renderer treats (pos_x, pos_y) as a centered position,
    // so place the center so the text's top-left corner lands at (baseX, baseY).
    fontRenderer_.drawValueCenteredBaseline(canvas,
					    baseX + textW / 2,
					    static_cast<int>(baseY - min_y),
					    t,
					    static_cast<float>(charPixelSizeLabel),
					    params.timeFormatBuf,
					    foregroundValue,
					    foregroundValue,
					    foregroundValue);
  }


  // draw spatial scale
  if(params.flagPlaceScale)
    {
      double scaleBarLength = static_cast<double>(params.scaleBarLength);

      int scaleBarLengthPixels = static_cast<int>(scaleBarLength / cell_size);
	
      const int scaleOffsetX = params.flagAdjustScaleBarPosition
        ? static_cast<int>(std::lround(params.scaleBarOffsetX))
        : 0;
      const int scaleOffsetY = params.flagAdjustScaleBarPosition
        ? static_cast<int>(std::lround(params.scaleBarOffsetY))
        : 0;
      int arrowCenterX = plotX0 + plotW / 2 + scaleOffsetX;
      int arrowStartX = arrowCenterX - scaleBarLengthPixels / 2;
      int arrowEndX = arrowStartX + scaleBarLengthPixels;
      
      int arrowStartY = plotY0 + plotH - 30 + scaleOffsetY;
      const int scaleBarThickness =
        std::clamp(params.scaleBarThickness, 1, 64);
      const int scaleBarY0 = arrowStartY - (scaleBarThickness - 1) / 2;
      const int scaleBarY1 = scaleBarY0 + scaleBarThickness;

      const TextBBox scaleLabelBBox =
        fontRenderer_.measureTextBBox(params.arrowLabelStr,
                                      static_cast<float>(charPixelSizeLabel));
      const float scaleLabelOriginX =
        static_cast<float>(arrowCenterX) -
        0.5f * (scaleLabelBBox.minX + scaleLabelBBox.maxX);
      const int scaleLabelBaselineY = scaleBarY0 - 10;
      const int overlayX0 = std::min(
        arrowStartX,
        static_cast<int>(std::floor(scaleLabelOriginX +
                                    scaleLabelBBox.minX)));
      const int overlayX1 = std::max(
        arrowEndX + 1,
        static_cast<int>(std::ceil(scaleLabelOriginX +
                                   scaleLabelBBox.maxX)));
      const int overlayY0 = std::min(
        scaleBarY0,
        static_cast<int>(std::floor(scaleLabelBaselineY +
                                    scaleLabelBBox.minY)));
      const int overlayY1 = std::max(
        scaleBarY1,
        static_cast<int>(std::ceil(scaleLabelBaselineY +
                                   scaleLabelBBox.maxY)));
      const int overlayPadding = 4;
      canvas.blendRect(overlayX0 - overlayPadding,
                       overlayY0 - overlayPadding,
                       overlayX1 + overlayPadding,
                       overlayY1 + overlayPadding,
                       backgroundValue,
                       backgroundValue,
                       backgroundValue,
                       0.5f);

      canvas.fillRect(arrowStartX,
                      scaleBarY0,
                      arrowEndX + 1,
                      scaleBarY1,
                      foregroundValue,
                      foregroundValue,
                      foregroundValue);
      fontRenderer_.drawTextCenteredBaseline(canvas,
					     arrowCenterX,
					     scaleLabelBaselineY,
					     params.arrowLabelStr,
					     static_cast<float>(charPixelSizeLabel),
					     foregroundValue,
					     foregroundValue,
					     foregroundValue);
    }
}

int ProjectionMapGenerator::getFontCount() const
{
  return fontRenderer_.fontCount();
}

const std::string& ProjectionMapGenerator::getFontPath(int index) const
{
  return fontRenderer_.fontPath(index);
}

bool ProjectionMapGenerator::selectFontFileByIndex(int index)
{
  return fontRenderer_.loadFontByIndex(index);
}
