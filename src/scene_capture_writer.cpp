#include <fmt/format.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <set>
#include <stdexcept>

#include "scene_capture_data.h"

namespace oratan::scene_capture {
namespace fs = std::filesystem;
namespace {
std::ofstream Output(const fs::path& path) {
  std::ofstream out;
  out.exceptions(std::ios::failbit | std::ios::badbit);
  out.open(path, std::ios::binary);
  return out;
}

// Top-left-origin TGA stores BGRA. Blender reads these directly alongside OBJ.
std::array<uint8_t, 4> Pixel(const Texture& img, size_t i) {
  if (!img.palette.empty()) {
    const uint8_t index = img.pixels[i];
    const uint32_t c = img.palette[img.palette.size() == 16 ? (index & 15) : index];
    return {uint8_t(c), uint8_t(c >> 8), uint8_t(c >> 16), uint8_t(c >> 24)};
  }
  const uint16_t v = uint16_t(img.pixels[2 * i] << 8 | img.pixels[2 * i + 1]);
  auto five = [](unsigned v) { return uint8_t((v & 31) * 255 / 31); };
  if (img.format == 4) return {five(v), uint8_t(((v >> 5) & 63) * 255 / 63), five(v >> 11), 255};
  if (img.format == 3) return {five(v), five(v >> 5), five(v >> 10), uint8_t(v & 0x8000 ? 255 : 0)};
  return {uint8_t((v & 15) * 17), uint8_t(((v >> 4) & 15) * 17), uint8_t(((v >> 8) & 15) * 17),
          uint8_t((v >> 12) * 17)};
}

void Tga(const fs::path& path, unsigned width, unsigned height, bool gray, const uint8_t* data,
         size_t size) {
  uint8_t header[18]{};
  header[2] = gray ? 3 : 2;
  header[12] = uint8_t(width);
  header[13] = uint8_t(width >> 8);
  header[14] = uint8_t(height);
  header[15] = uint8_t(height >> 8);
  header[16] = gray ? 8 : 32;
  header[17] = gray ? 0x20 : 0x28;
  auto out = Output(path);
  out.write(reinterpret_cast<const char*>(header), sizeof(header));
  out.write(reinterpret_cast<const char*>(data), size);
  out.close();
}

void WriteTexture(const Texture& img, const fs::path& dir, const std::string& name,
                  std::ostream& mtl) {
  const size_t size = size_t(img.width) * img.height;
  std::vector<std::array<uint8_t, 4>> pixels(size);
  for (size_t i = 0; i < size; ++i) pixels[i] = Pixel(img, i);
  Tga(dir / (name + ".tga"), img.width, img.height, false, pixels.front().data(), size * 4);
  mtl << "newmtl " << name << "\nKd 1 1 1\nKs 0 0 0\nillum 1\nmap_Kd " << name << ".tga\n";
  if (std::any_of(pixels.begin(), pixels.end(), [](auto p) { return p[3] != 255; })) {
    std::vector<uint8_t> alpha;
    alpha.reserve(size);
    for (auto p : pixels) alpha.push_back(p[3]);
    Tga(dir / (name + "_alpha.tga"), img.width, img.height, true, alpha.data(), size);
    mtl << "map_d " << name << "_alpha.tga\n";
  }
  mtl << '\n';
}

float Facing(const Vertex& a, const Vertex& b, const Vertex& c) {
  const auto& p = a.position;
  const auto& q = b.position;
  const auto& r = c.position;
  const float x = (q[1] - p[1]) * (r[2] - p[2]) - (q[2] - p[2]) * (r[1] - p[1]);
  const float y = (q[2] - p[2]) * (r[0] - p[0]) - (q[0] - p[0]) * (r[2] - p[2]);
  const float z = (q[0] - p[0]) * (r[1] - p[1]) - (q[1] - p[1]) * (r[0] - p[0]);
  return x * (a.normal[0] + b.normal[0] + c.normal[0]) +
         y * (a.normal[1] + b.normal[1] + c.normal[1]) +
         z * (a.normal[2] + b.normal[2] + c.normal[2]);
}

void WriteFiles(const Scene& scene, const fs::path& dir) {
  auto obj = Output(dir / "scene.obj");
  auto mtl = Output(dir / "scene.mtl");
  obj << "# Virtual-On battle snapshot, meters, Y up\nmtllib scene.mtl\n";
  size_t vertex_base = 1, uv_base = 1, mesh_number = 0;
  std::map<uint64_t, std::string> materials;
  for (const auto& [key, image] : scene.textures) {
    if (image.pixels.empty()) continue;
    auto name = fmt::format("texture_{:03}", materials.size() + 1);
    WriteTexture(image, dir, name, mtl);
    materials.emplace(key, std::move(name));
  }
  std::set<uint32_t> colors;
  for (const auto& mesh : scene.meshes) {
    fmt::memory_buffer buf;
    auto dst = std::back_inserter(buf);
    fmt::format_to(dst, "o part_{:04}\n", ++mesh_number);
    for (const auto& v : mesh.vertices) {
      fmt::format_to(dst, "v {:.8g} {:.8g} {:.8g}\nvn {:.7g} {:.7g} {:.7g}\n", v.position[0],
                     v.position[1], v.position[2], v.normal[0], v.normal[1], v.normal[2]);
    }
    const Texture* image = mesh.texture ? &scene.textures.at(mesh.texture) : nullptr;
    if (image) fmt::format_to(dst, "usemtl {}\n", materials.at(mesh.texture));
    for (const auto& strip : mesh.strips) {
      if (!image) {
        const auto c = strip.diffuse;
        fmt::format_to(dst, "usemtl color_{:08x}\n", c);
        if (colors.insert(c).second)
          mtl << fmt::format("newmtl color_{:08x}\nKd {:.4f} {:.4f} {:.4f}\nd {:.4f}\nillum 1\n\n",
                             c, ((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f,
                             (c & 255) / 255.f, (c >> 24) / 255.f);
      }
      for (auto corner : strip.corners) {
        fmt::format_to(dst, "vt {:.8g} {:.8g}\n", float(corner.u) / (image ? image->width : 1),
                       1.f - float(corner.v) / (image ? image->height : 1));
      }
      for (size_t i = 2; i < strip.corners.size(); ++i) {
        std::array<size_t, 3> tri{i - 2, i - 1, i};
        if (i & 1) std::swap(tri[0], tri[1]);
        auto a = strip.corners[tri[0]].vertex, b = strip.corners[tri[1]].vertex,
             c = strip.corners[tri[2]].vertex;
        if (a == b || b == c || c == a) continue;
        if (Facing(mesh.vertices[a], mesh.vertices[b], mesh.vertices[c]) <= 0)
          std::swap(tri[0], tri[1]);
        fmt::format_to(dst, "f");
        for (auto j : tri) {
          const auto vi = vertex_base + strip.corners[j].vertex;
          fmt::format_to(dst, " {}/{}/{}", vi, uv_base + j, vi);
        }
        fmt::format_to(dst, "\n");
      }
      uv_base += strip.corners.size();
    }
    obj.write(buf.data(), buf.size());
    vertex_base += mesh.vertices.size();
  }
  mtl.close();
  obj.close();
}
}  // namespace

fs::path WriteScene(const Scene& scene, const fs::path& folder) {
  fs::create_directories(folder);
  SYSTEMTIME now;
  GetLocalTime(&now);
  auto name =
      fmt::format("battle-{:04}{:02}{:02}-{:02}{:02}{:02}-{:03}-{}", now.wYear, now.wMonth,
                  now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds, scene.tick);
  // Reserve a unique working directory. Publish the OBJ and all its relative
  // texture paths together, only after every file has closed successfully.
  fs::path dest, temp;
  for (unsigned attempt = 0;; ++attempt) {
    auto stem = attempt ? fmt::format("{}-{}", name, attempt) : name;
    dest = folder / stem;
    temp = folder / (stem + ".partial");
    if (!fs::exists(dest) && fs::create_directory(temp)) break;
  }
  try {
    WriteFiles(scene, temp);
    fs::rename(temp, dest);
  } catch (...) {
    std::error_code ignored;
    fs::remove_all(temp, ignored);
    throw;
  }
  return dest / "scene.obj";
}
}  // namespace oratan::scene_capture
