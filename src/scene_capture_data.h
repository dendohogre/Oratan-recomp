#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace oratan::scene_capture {

struct Vertex {
  std::array<float, 3> position, normal;
};
struct Corner {
  uint16_t vertex;
  int16_t u, v;
};
struct Strip {
  std::vector<Corner> corners;
  uint32_t diffuse;
};
struct Mesh {
  std::vector<Vertex> vertices;
  std::vector<Strip> strips;
  uint64_t texture{};
};
struct Texture {
  uint32_t width{}, height{}, format{};
  std::vector<uint8_t> pixels;
  std::vector<uint32_t> palette;
};
struct Scene {
  std::vector<Mesh> meshes;
  std::map<uint64_t, Texture> textures;
  uint32_t tick{}, skipped_meshes{}, missing_textures{};
};
std::filesystem::path WriteScene(const Scene& scene, const std::filesystem::path& folder);
}  // namespace oratan::scene_capture
