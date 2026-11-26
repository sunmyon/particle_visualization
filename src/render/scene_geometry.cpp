#include "render/scene_geometry.h"
#include <glm/gtc/constants.hpp>
#include <cmath>

namespace scene_geometry {
SolidMeshData BuildCubeMeshData()
{
  SolidMeshData mesh;
  const SolidVertex vertices[] = {
      {{-0.5f, -0.5f, -0.5f}}, {{0.5f, -0.5f, -0.5f}}, {{0.5f, 0.5f, -0.5f}}, {{-0.5f, 0.5f, -0.5f}},
      {{-0.5f, -0.5f, 0.5f}},  {{0.5f, -0.5f, 0.5f}},  {{0.5f, 0.5f, 0.5f}},  {{-0.5f, 0.5f, 0.5f}},
  };
  const std::uint32_t indices[] = {
      0, 1, 2, 2, 3, 0, 4, 5, 6, 6, 7, 4, 4, 0, 3, 3, 7, 4,
      1, 5, 6, 6, 2, 1, 4, 5, 1, 1, 0, 4, 3, 2, 6, 6, 7, 3,
  };
  mesh.vertices.assign(std::begin(vertices), std::end(vertices));
  mesh.indices.assign(std::begin(indices), std::end(indices));
  return mesh;
}

SolidMeshData BuildSphereMeshData(int stacks, int slices)
{
  SolidMeshData mesh;
  for (int i = 0; i <= stacks; ++i) {
    const float v = static_cast<float>(i) / static_cast<float>(stacks);
    const float phi = glm::pi<float>() * (v - 0.5f);
    const float z = std::sin(phi);
    const float r = std::cos(phi);
    for (int j = 0; j <= slices; ++j) {
      const float u = static_cast<float>(j) / static_cast<float>(slices);
      const float theta = 2.0f * glm::pi<float>() * u;
      mesh.vertices.push_back({{r * std::cos(theta), r * std::sin(theta), z}});
    }
  }

  for (int i = 0; i < stacks; ++i) {
    for (int j = 0; j < slices; ++j) {
      const std::uint32_t a = static_cast<std::uint32_t>(i * (slices + 1) + j);
      const std::uint32_t b = static_cast<std::uint32_t>((i + 1) * (slices + 1) + j);
      mesh.indices.insert(mesh.indices.end(), {a, b, b + 1u, a, b + 1u, a + 1u});
    }
  }
  return mesh;
}

SolidMeshData BuildDiskMeshData(int slices)
{
  SolidMeshData mesh;
  mesh.vertices.push_back({{0.0f, 0.5f, 0.0f}});
  mesh.vertices.push_back({{0.0f, -0.5f, 0.0f}});

  for (int i = 0; i <= slices; ++i) {
    const float th = 2.0f * glm::pi<float>() * static_cast<float>(i) / static_cast<float>(slices);
    const float x = std::cos(th);
    const float z = std::sin(th);
    mesh.vertices.push_back({{x, 0.5f, z}});
    mesh.vertices.push_back({{x, -0.5f, z}});
  }

  for (int i = 0; i < slices; ++i) {
    const std::uint32_t ii = static_cast<std::uint32_t>(i);
    mesh.indices.insert(mesh.indices.end(), {0u, 2u + ii * 2u, 2u + (ii + 1u) * 2u});
    mesh.indices.insert(mesh.indices.end(), {1u, 3u + (ii + 1u) * 2u, 3u + ii * 2u});
  }
  for (int i = 0; i < slices; ++i) {
    const std::uint32_t a = 2u + static_cast<std::uint32_t>(i) * 2u;
    const std::uint32_t b = a + 1u;
    const std::uint32_t c = 2u + static_cast<std::uint32_t>(i + 1) * 2u;
    const std::uint32_t d = c + 1u;
    mesh.indices.insert(mesh.indices.end(), {a, b, c, c, b, d});
  }
  return mesh;
}

#ifdef ISO_CONTOUR
SolidMeshData BuildIsoContourMeshData(const IsoContourRenderData& data)
{
  SolidMeshData mesh;
  mesh.vertices.reserve(data.verts.size() / 3u);
  for (std::size_t i = 0; i + 2 < data.verts.size(); i += 3) {
    mesh.vertices.push_back({{data.verts[i + 0], data.verts[i + 1], data.verts[i + 2]}});
  }
  mesh.indices.reserve(data.inds.size());
  for (unsigned index : data.inds) {
    mesh.indices.push_back(static_cast<std::uint32_t>(index));
  }
  return mesh;
}
#endif

const std::vector<std::pair<int, int>>& AllCuboidEdges()
{
  static const std::vector<std::pair<int, int>> edges = {
      {0, 1}, {1, 2}, {2, 3}, {3, 0}, {4, 5}, {5, 6}, {6, 7}, {7, 4}, {0, 4}, {1, 5}, {2, 6}, {3, 7},
  };
  return edges;
}

const std::vector<std::pair<int, int>>& SelectedCuboidAxisEdges(CuboidAxis axis)
{
  static const std::vector<std::pair<int, int>> xEdges = {
      {0, 1},
      {3, 2},
      {4, 5},
      {7, 6},
  };
  static const std::vector<std::pair<int, int>> yEdges = {
      {1, 2},
      {0, 3},
      {5, 6},
      {4, 7},
  };
  static const std::vector<std::pair<int, int>> zEdges = {
      {0, 4},
      {1, 5},
      {2, 6},
      {3, 7},
  };

  switch (axis) {
  case CuboidAxis::X:
    return xEdges;
  case CuboidAxis::Y:
    return yEdges;
  case CuboidAxis::Z:
    return zEdges;
  }
  return zEdges;
}

void AppendLinePair(std::vector<LineVertex>& out, const glm::vec3& a, const glm::vec3& b,
                    const glm::vec4& color)
{
  out.push_back({a, color});
  out.push_back({b, color});
}

void AppendCuboidEdges(std::vector<LineVertex>& out, const CuboidObject& cuboid,
                       const std::vector<std::pair<int, int>>& edges, const glm::vec4& color)
{
  const std::array<glm::vec3, 8> corners = computeCuboidCorners(cuboid);
  for (const auto& edge : edges) {
    AppendLinePair(out, corners[edge.first], corners[edge.second], color);
  }
}

std::vector<LineVertex> BuildLineVertices(const std::vector<LineRenderItem>& lines)
{
  std::vector<LineVertex> vertices;
  for (const LineRenderItem& item : lines) {
    const glm::vec4 color(item.color, item.opacity);
    if (item.mode == LinePrimitiveMode::List) {
      for (std::size_t i = 1; i < item.points.size(); i += 2) {
        AppendLinePair(vertices, item.points[i - 1], item.points[i], color);
      }
    } else {
      for (std::size_t i = 1; i < item.points.size(); ++i) {
        AppendLinePair(vertices, item.points[i - 1], item.points[i], color);
      }
    }
  }
  return vertices;
}

std::vector<LineVertex> BuildCuboidVertices(const std::vector<CuboidRenderItem>& cuboids)
{
  std::vector<LineVertex> vertices;
  for (const CuboidRenderItem& item : cuboids) {
    AppendCuboidEdges(vertices, item.cuboid, AllCuboidEdges(), item.cuboid.edgeColor);
    if (item.showHighlight) {
      AppendCuboidEdges(vertices, item.cuboid, SelectedCuboidAxisEdges(item.selectedAxis),
                        item.highlightColor);
    }
  }
  return vertices;
}

std::vector<LineVertex> BuildPolyhedronVertices(const std::vector<PolyhedronRenderItem>& polyhedra)
{
  std::vector<LineVertex> vertices;
  for (const PolyhedronRenderItem& item : polyhedra) {
    const glm::vec4 color(item.color, item.opacity);
    for (std::size_t i = 1; i < item.vertices.size(); i += 2) {
      AppendLinePair(vertices, item.vertices[i - 1], item.vertices[i], color);
    }
  }
  return vertices;
}

std::vector<LineVertex> BuildVelocityVertices(const std::vector<float>& instances, float scaleFactor,
                                              bool useLogScale)
{
  std::vector<LineVertex> vertices;
  vertices.reserve((instances.size() / 6u) * 6u);
  const glm::vec4 color(1.0f, 0.0f, 0.0f, 1.0f);
  for (std::size_t i = 0; i + 5 < instances.size(); i += 6) {
    const glm::vec3 pos(instances[i + 0], instances[i + 1], instances[i + 2]);
    const glm::vec3 vel(instances[i + 3], instances[i + 4], instances[i + 5]);
    const float speed = glm::length(vel);
    if (speed <= 1.0e-6f) {
      continue;
    }

    const float magnitude = useLogScale ? std::log(speed + 1.0f) : speed;
    const float length = magnitude * scaleFactor;
    if (length <= 0.0f) {
      continue;
    }

    const glm::vec3 dir = vel / speed;
    const glm::vec3 ref =
        std::abs(dir.z) < 0.95f ? glm::vec3(0.0f, 0.0f, 1.0f) : glm::vec3(0.0f, 1.0f, 0.0f);
    const glm::vec3 side = glm::normalize(glm::cross(ref, dir));
    const glm::vec3 tip = pos + dir * length;
    const glm::vec3 neck = pos + dir * (0.82f * length);
    const glm::vec3 headOffset = side * (0.08f * length);
    AppendLinePair(vertices, pos, tip, color);
    AppendLinePair(vertices, tip, neck + headOffset, color);
    AppendLinePair(vertices, tip, neck - headOffset, color);
  }
  return vertices;
}

} // namespace scene_geometry
