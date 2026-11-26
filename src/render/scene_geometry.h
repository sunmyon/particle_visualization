#pragma once

#include "render/render_resources.h"

namespace scene_geometry {
struct SolidVertex {
  glm::vec3 pos{0.0f};
};

struct LineVertex {
  glm::vec3 pos{0.0f};
  glm::vec4 color{1.0f};
};

struct SolidMeshData {
  std::vector<SolidVertex> vertices;
  std::vector<std::uint32_t> indices;
};

SolidMeshData BuildCubeMeshData();
SolidMeshData BuildSphereMeshData(int stacks = 32, int slices = 64);
SolidMeshData BuildDiskMeshData(int slices = 64);
#ifdef ISO_CONTOUR
SolidMeshData BuildIsoContourMeshData(const IsoContourRenderData& data);
#endif
std::vector<LineVertex> BuildLineVertices(const std::vector<LineRenderItem>& lines);
std::vector<LineVertex> BuildCuboidVertices(const std::vector<CuboidRenderItem>& cuboids);
std::vector<LineVertex> BuildPolyhedronVertices(const std::vector<PolyhedronRenderItem>& polyhedra);
std::vector<LineVertex> BuildVelocityVertices(const std::vector<float>& instances, float scaleFactor,
                                              bool logScale);
} // namespace scene_geometry
