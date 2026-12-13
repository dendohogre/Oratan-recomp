#include "scene_capture.h"

#include <DirectXMath.h>
#include <rex/logging.h>
#include <windows.h>

#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>

#include "game_memory.h"
#include "scene_capture_data.h"
#include "tick_hooks.h"

namespace oratan::scene_capture {
namespace {
using namespace DirectX;
std::atomic<bool> requested{};
std::mutex lifecycle;
bool closing = false;
std::atomic<bool> writing{};
std::thread writer;
std::filesystem::path capture_folder;
std::function<void(std::string)> report;

uint32_t Word(const uint8_t* p) {
  uint32_t n;
  std::memcpy(&n, p, sizeof(n));
  return std::byteswap(n);
}
uint16_t Half(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }
float Float(const uint8_t* p) { return std::bit_cast<float>(Word(p)); }

// Generated effects share the queue with model records. Check each variable-
// length range against committed guest memory before interpreting its layout.
class Reader {
 public:
  explicit Reader(const uint8_t* base) : base_(base) {}
  const uint8_t* Get(uint64_t address, size_t size) {
    if (!address || address >= (1ull << 32) || size > (1ull << 32) - address) return nullptr;
    const auto first = reinterpret_cast<uintptr_t>(base_) + address;
    for (auto pos = first; pos < first + size;) {
      if (pos < begin_ || pos >= end_) {
        MEMORY_BASIC_INFORMATION page{};
        if (!VirtualQuery(reinterpret_cast<const void*>(pos), &page, sizeof(page)) ||
            page.State != MEM_COMMIT || (page.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
          return nullptr;
        begin_ = reinterpret_cast<uintptr_t>(page.BaseAddress);
        end_ = begin_ + page.RegionSize;
      }
      pos = end_;
    }
    return base_ + address;
  }

 private:
  const uint8_t* base_;
  uintptr_t begin_{}, end_{};
};

XMMATRIX Matrix(const game::be<float>* source) {
  XMFLOAT4X4 m;
  for (int i = 0; i < 16; ++i) m.m[i / 4][i % 4] = source[i];
  return XMLoadFloat4x4(&m);
}

std::array<float, 3> Coordinates(FXMVECTOR vector, float scale) {
  return {XMVectorGetX(vector) * scale, XMVectorGetY(vector) * scale,
          -XMVectorGetZ(vector) * scale};
}

std::optional<Mesh> ReadMesh(Reader& mem, const game::DrawRecord& record) {
  const uint64_t part = record.part;
  const auto* header = mem.Get(part, 12);
  if (!header) return {};
  const uint32_t count = Word(header + 8);
  if (!count || count > 65536) return {};
  const bool packed = (Word(header) & 2) != 0;
  const uint32_t stride = packed ? 16 : 24;
  const auto* vertices = mem.Get(part + 12, count * stride + 4);
  if (!vertices) return {};
  const uint32_t strips = Word(vertices + count * stride);
  if (!strips || strips > 65536) return {};

  // Billboards have a draw-time rotation in modelview. Undo the guest's
  // camera and its Z reflection to recover their final world transform.
  auto world = Matrix(record.world);
  if (Word(reinterpret_cast<const uint8_t*>(&record) + 0x138) & 0x30000000) {
    const auto view = Matrix(record.view);
    if (std::abs(XMVectorGetX(XMMatrixDeterminant(view))) > 1e-8f)
      world = Matrix(record.modelview) * XMMatrixScaling(1, 1, -1) * XMMatrixInverse(nullptr, view);
  }
  const float det = XMVectorGetX(XMMatrixDeterminant(world));
  if (!std::isfinite(det)) return {};
  const auto normal_matrix =
      std::abs(det) > 1e-12f ? XMMatrixTranspose(XMMatrixInverse(nullptr, world)) : world;
  Mesh mesh;
  mesh.vertices.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    const auto* v = vertices + i * stride;
    auto pos = XMVector3Transform(XMVectorSet(Float(v), Float(v + 4), Float(v + 8), 1), world);
    XMVECTOR normal;
    if (packed) {
      const auto bits = Word(v + 12);
      auto component = [bits](int shift) {
        const int n = int((bits >> shift) & 1023);
        return float(n >= 512 ? n - 1024 : n);
      };
      normal = XMVectorSet(component(0), component(10), component(20), 0);
    } else {
      normal = XMVectorSet(Float(v + 12), Float(v + 16), Float(v + 20), 0);
    }
    normal = XMVector3Normalize(XMVector3TransformNormal(normal, normal_matrix));
    if (XMVector3IsNaN(pos) || XMVector3IsInfinite(pos)) return {};
    if (XMVector3IsNaN(normal) || XMVector3IsInfinite(normal)) normal = XMVectorZero();
    mesh.vertices.push_back({Coordinates(pos, 0.1f), Coordinates(normal, 1.f)});
  }
  uint64_t next = part + 16 + count * stride;
  mesh.strips.reserve(strips);
  for (uint32_t i = 0; i < strips; ++i) {
    const auto* poly = mem.Get(next, 16);
    if (!poly) return {};
    const uint32_t n = poly[15];
    const auto* data = mem.Get(next + 16, n * 6);
    if (!data) return {};
    next += 16 + ((n * 6 + 3) & ~3u);
    if (n < 3) continue;
    Strip strip{{}, Word(poly + 4)};
    strip.corners.reserve(n);
    for (uint32_t j = 0; j < n; ++j, data += 6) {
      const auto index = Half(data);
      if (index >= count) return {};
      strip.corners.push_back({index, int16_t(Half(data + 2)), int16_t(Half(data + 4))});
    }
    mesh.strips.push_back(std::move(strip));
  }
  if (mesh.strips.empty()) return {};
  return mesh;
}

std::optional<Texture> ReadTexture(Reader& mem, const uint8_t* desc, uint32_t bank) {
  // sub_8219FC58 indexes the guest texture table by its one-based handle.
  // Level zero retains the linear upload, with its own row pitch.
  const uint32_t id = Word(desc + 0x10);
  if (!id || id > 10000) return {};
  const auto* slot = mem.Get(0x82C27FA4ull + (id - 1) * 0x4E8, 0x4E8);
  if (!slot) return {};
  Texture image;
  image.width = Word(slot + 0x448);
  image.height = Word(slot + 0x47C);
  image.format = Word(slot + 0x4B0) & 63;
  const bool indexed = image.format == 2;
  const uint32_t bpp = Word(slot + 0x444), pitch = Word(slot + 0x1B8);
  if (!image.width || !image.height || image.width > 4096 || image.height > 4096 ||
      (indexed ? bpp != 1
               : (bpp != 2 || (image.format != 3 && image.format != 4 && image.format != 15))))
    return {};
  const size_t row_size = image.width * bpp;
  if (row_size > pitch) return {};
  const auto* src = mem.Get(Word(slot + 0x80), uint64_t(pitch) * (image.height - 1) + row_size);
  if (!src) return {};
  image.pixels.resize(row_size * image.height);
  for (unsigned y = 0; y < image.height; ++y)
    std::memcpy(image.pixels.data() + y * row_size, src + uint64_t(y) * pitch, row_size);
  if (indexed) {
    // The renderer rotates three palette buffers. Each bank starts on a
    // 16-color boundary, including the 256-color banks used by the robots.
    const auto* state = mem.Get(0x83822680, 0x6c);
    if (!state) return {};
    const auto page = Word(state + 0x68);
    const auto entries = Word(state + 4);
    const auto first = bank * Word(state + 0xc);
    const auto colors = Word(desc + 0x18) == 0x8064 ? 16u : 256u;
    if (page >= 3 || first > entries || colors > entries - first) return {};
    const auto ptr = Word(state + 0x24 + page * 24);
    const auto* palette = ptr ? mem.Get(uint64_t(ptr) + first * 4, colors * 4) : nullptr;
    if (!palette) return {};
    for (unsigned i = 0; i < colors; ++i) image.palette.push_back(Word(palette + 4 * i));
  }
  return image;
}

Scene Snapshot(const uint8_t* base) {
  Reader mem(base);
  Scene scene;
  scene.tick = GameTick();
  const auto count = game::LoadGuestAddress(base, game::kDrawListCount);
  if (count > 1024) return scene;
  const auto* list = reinterpret_cast<const game::DrawRecord*>(mem.Get(
      game::LoadGuestAddress(base, game::kDrawListPointer), count * sizeof(game::DrawRecord)));
  if (!list) return scene;
  for (unsigned i = 0; i < count; ++i) {
    auto mesh = ReadMesh(mem, list[i]);
    if (!mesh) {
      ++scene.skipped_meshes;
      continue;
    }
    const auto* material = mem.Get(list[i].material, 24);
    const uint32_t tex = material ? Word(material) : 0;
    if (tex) {
      const auto* desc = mem.Get(tex, 0x20);
      if (desc) {
        const auto type = Word(desc + 0x18);
        const uint32_t bank = (type == 0x8064 || type == 0x8065) ? material[14] : 0;
        const uint64_t key = (uint64_t(tex) << 8) | bank;
        if (!scene.textures.contains(key)) {
          auto image = ReadTexture(mem, desc, bank);
          if (!image) ++scene.missing_textures;
          scene.textures.emplace(key, image ? std::move(*image) : Texture{});
        }
        if (!scene.textures.at(key).pixels.empty()) mesh->texture = key;
      }
    }
    scene.meshes.push_back(std::move(*mesh));
  }
  return scene;
}
}  // namespace

void Configure(std::filesystem::path folder, std::function<void(std::string)> notify) {
  capture_folder = std::move(folder);
  report = std::move(notify);
}

void Request() { requested = true; }

void OnPresent(uint8_t* base) {
  if (!requested.exchange(false)) return;
  std::lock_guard lock(lifecycle);
  if (closing) return;
  if (writing) {
    report("Still saving the previous scene");
    return;
  }
  if (writer.joinable()) writer.join();
  const auto* g = game::GetGame(base);
  if (!g || !game::IsFightInProgress(*g, game::CurrentModule(base)) ||
      g->scene_step < game::battle_step::kIntro) {
    report("Scene capture is available during a battle");
    return;
  }
  try {
    auto scene = Snapshot(base);
    if (scene.meshes.empty()) {
      report("No battle geometry to capture yet");
      return;
    }
    writing = true;
    writer = std::thread([scene = std::move(scene)] {
      try {
        auto path = WriteScene(scene, capture_folder);
        REXLOG_INFO(
            "Scene capture saved: {} ({} meshes, {} unsupported records, {} unavailable textures)",
            reinterpret_cast<const char*>(path.u8string().c_str()), scene.meshes.size(),
            scene.skipped_meshes, scene.missing_textures);
        report("Saved capture " + path.parent_path().filename().string());
      } catch (const std::exception& e) {
        REXLOG_ERROR("Scene capture failed: {}", e.what());
        report("Scene capture failed (see game log)");
      }
      writing = false;
    });
  } catch (const std::exception& e) {
    writing = false;
    REXLOG_ERROR("Scene capture failed: {}", e.what());
    report("Scene capture failed (see game log)");
  }
}

void Shutdown() {
  std::lock_guard lock(lifecycle);
  closing = true;
  if (writer.joinable()) writer.join();
}
}  // namespace oratan::scene_capture
