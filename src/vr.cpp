#include "vr.h"
#include "vr_graphics.h"
#include "game_memory.h"

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D12
#include <openxr/openxr_platform.h>
#include <DirectXMath.h>
#include <dxgi1_2.h>
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <mutex>
#include <thread>
#include <vector>

REXCVAR_DEFINE_BOOL(openxr, false, "Oratan/VR",
                    "Use an OpenXR headset and the existing Xbox controls");
REXCVAR_DEFINE_BOOL(vr_stereo_preview, false, "Oratan/VR",
                    "Preview the two battle eyes side by side on a monitor");
REXCVAR_DEFINE_DOUBLE(vr_units_per_meter, 10.0, "Oratan/VR", "Guest world units per tracked meter")
    .range(0.1, 1000.0);

REXCVAR_DEFINE_DOUBLE(vr_render_scale, 0.65, "Oratan/VR",
                      "Headset image size relative to runtime recommendation")
    .range(0.35, 1.0);

namespace oratan::vr {
namespace {
using namespace DirectX;
using Pair = std::array<XrView, 2>;
constexpr XrPosef identity{{0, 0, 0, 1}, {0, 0, 0}};
constexpr unsigned menu_slot = 4;
constexpr int32_t first_tag = 16;
constexpr XrViewConfigurationType stereo = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;

void Check(XrResult r, const char* operation) {
  if (XR_FAILED(r))
    throw std::runtime_error(fmt::format("{} failed (OpenXR {})", operation, int(r)));
}
struct Sample {
  Pair views{};
  uint64_t space_epoch = 0;
  int32_t tag = -1;
};
struct Chain {
  XrSwapchain handle{};
  uint32_t width = 0, height = 0;
  std::vector<FrameBlitter::Target> targets;
  XrSwapchainSubImage Image() const {
    return {handle, {{0, 0}, {int32_t(width), int32_t(height)}}, 0};
  }
};
struct Headset {
  XrInstance instance{};
  XrSystemId system{};
  XrGraphicsRequirementsD3D12KHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR};
  XrSession session{};
  XrSpace local{}, head{}, app{};
  std::array<Chain, 3> chains{};  // Two eye targets and one menu target.
  XrEnvironmentBlendMode blend = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
  std::atomic<bool> enabled{}, stop{}, recenter{true};
  std::thread thread;
  // Guards the shared pose snapshots, D3D11 immediate context and frame slots.
  std::mutex mutex;
  bool accepting = false, located = false, has_image = false, panel = true;
  Sample latest{}, displayed{};
  std::array<Sample, 32> pending{};
  int32_t sequence = 0, left_tag = -1;
  unsigned active_pair = 0;
  uint64_t pairs = 0, submitted = 0;
  FrameBlitter blit;
};
Headset headset;
bool preview = false;
thread_local Sample drawing{};
thread_local int eye = -1;
thread_local float overlay_depth = 30.f;
thread_local XMFLOAT4X4 eye_view{};
// Inward-facing unit normals for left, right, bottom and top, in eye space.
thread_local XMVECTOR eye_planes[4];
thread_local float original_fx = 1.784f, original_fy = 3.172f;
thread_local float original_z = -1.f, original_near = -0.5f;

void CreateSpace(XrReferenceSpaceType type, XrPosef pose, XrSpace& out) {
  XrReferenceSpaceCreateInfo info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  info.referenceSpaceType = type;
  info.poseInReferenceSpace = pose;
  Check(xrCreateReferenceSpace(headset.session, &info, &out), "Create reference space");
}
void InitSession(ID3D12Device* device, ID3D12CommandQueue* queue) {
  const auto luid = device->GetAdapterLuid();
  if (std::memcmp(&luid, &headset.requirements.adapterLuid, sizeof(luid)))
    throw std::runtime_error("Headset and game are on different GPUs");
  auto required = headset.requirements.minFeatureLevel;
  D3D12_FEATURE_DATA_FEATURE_LEVELS levels{1, &required, {}};
  CheckHR(device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof(levels)),
          "Headset GPU feature level");
  if (levels.MaxSupportedFeatureLevel < required)
    throw std::runtime_error("GPU feature level below headset requirement");
  XrGraphicsBindingD3D12KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
  binding.device = device;
  binding.queue = queue;
  XrSessionCreateInfo create{XR_TYPE_SESSION_CREATE_INFO, &binding};
  create.systemId = headset.system;
  Check(xrCreateSession(headset.instance, &create, &headset.session), "Create headset session");
  CreateSpace(XR_REFERENCE_SPACE_TYPE_LOCAL, identity, headset.local);
  CreateSpace(XR_REFERENCE_SPACE_TYPE_VIEW, identity, headset.head);
  CreateSpace(XR_REFERENCE_SPACE_TYPE_LOCAL, identity, headset.app);
  headset.blit.Init(device, queue);
  uint32_t count{};
  Check(xrEnumerateViewConfigurationViews(headset.instance, headset.system, stereo, 0, &count,
                                          nullptr),
        "Count views");
  if (count != 2)
    throw std::runtime_error("Headset requires a different view configuration");
  std::array<XrViewConfigurationView, 2> config{};
  for (auto& v : config)
    v.type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
  Check(xrEnumerateViewConfigurationViews(headset.instance, headset.system, stereo, 2, &count,
                                          config.data()),
        "View sizes");
  Check(xrEnumerateSwapchainFormats(headset.session, 0, &count, nullptr), "Count formats");
  std::vector<int64_t> formats(count);
  Check(xrEnumerateSwapchainFormats(headset.session, count, &count, formats.data()),
        "Enumerate formats");
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  for (auto f : {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
                 DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM}) {
    if (std::find(formats.begin(), formats.end(), f) != formats.end()) {
      format = f;
      break;
    }
  }
  if (format == DXGI_FORMAT_UNKNOWN)
    throw std::runtime_error("No compatible headset color format");
  for (unsigned i = 0; i < headset.chains.size(); ++i) {
    auto& chain = headset.chains[i];
    const double scale = REXCVAR_GET(vr_render_scale);
    chain.width =
        i < 2 ? std::max(1u, uint32_t(std::lround(scale * config[i].recommendedImageRectWidth)))
              : 1280;
    chain.height =
        i < 2 ? std::max(1u, uint32_t(std::lround(scale * config[i].recommendedImageRectHeight)))
              : 720;
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.width = chain.width;
    info.height = chain.height;
    info.format = format;
    info.arraySize = info.faceCount = info.mipCount = info.sampleCount = 1;
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    Check(xrCreateSwapchain(headset.session, &info, &chain.handle), "Create headset images");
    Check(xrEnumerateSwapchainImages(chain.handle, 0, &count, nullptr), "Count headset images");
    std::vector<XrSwapchainImageD3D12KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    Check(xrEnumerateSwapchainImages(chain.handle, count, &count,
                                     reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data())),
          "Get headset images");
    for (auto& image : images)
      chain.targets.push_back(headset.blit.WrapTarget(image.texture, format));
  }
  REXLOG_INFO("OpenXR: eye images {}x{} / {}x{}", headset.chains[0].width, headset.chains[0].height,
              headset.chains[1].width, headset.chains[1].height);
}

void ResetOrigin(XrTime time) {
  XrSpaceLocation center{XR_TYPE_SPACE_LOCATION};
  Check(xrLocateSpace(headset.head, headset.local, time, &center), "Locate seated origin");
  constexpr auto valid =
      XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
  if ((center.locationFlags & valid) != valid)
    return;
  auto pose = center.pose;
  const auto& q = pose.orientation;
  const float yaw = std::atan2(2 * (q.x * q.z + q.w * q.y), 1 - 2 * (q.x * q.x + q.y * q.y));
  pose.orientation = {0, std::sin(yaw / 2), 0, std::cos(yaw / 2)};
  XrSpace replacement{};
  CreateSpace(XR_REFERENCE_SPACE_TYPE_LOCAL, pose, replacement);
  xrDestroySpace(headset.app);
  headset.app = replacement;
  std::lock_guard guard(headset.mutex);
  ++headset.latest.space_epoch;
  headset.located = headset.has_image = false;
  headset.left_tag = -1;
  headset.recenter = false;
  REXLOG_INFO("OpenXR: recentered seated view");
}

void Frame() {
  XrFrameState frame{XR_TYPE_FRAME_STATE};
  XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
  Check(xrWaitFrame(headset.session, &wait, &frame), "Wait for headset frame");
  XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
  Check(xrBeginFrame(headset.session, &begin), "Begin headset frame");
  XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
  std::array<XrCompositionLayerProjectionView, 2> eyes{};
  XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
  const XrCompositionLayerBaseHeader* layer = nullptr;
  static uint64_t waits = 0;
  ++waits;
  if (waits == 1 || waits % 900 == 0)
    REXLOG_INFO("OpenXR: runtime frame {}, shouldRender={}", waits, frame.shouldRender);
  if (frame.shouldRender) {
    if (headset.recenter)
      ResetOrigin(frame.predictedDisplayTime);
    XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
    locate.viewConfigurationType = stereo;
    locate.displayTime = frame.predictedDisplayTime;
    locate.space = headset.app;
    Pair views{};
    for (auto& v : views)
      v.type = XR_TYPE_VIEW;
    XrViewState state{XR_TYPE_VIEW_STATE};
    uint32_t n{};
    Check(xrLocateViews(headset.session, &locate, &state, 2, &n, views.data()),
          "Locate headset eyes");
    constexpr auto valid = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
    bool show, panel;
    {
      std::lock_guard guard(headset.mutex);
      headset.located = n == 2 && (state.viewStateFlags & valid) == valid && !headset.recenter;
      headset.latest.views = views;
      panel = headset.panel;
      show = headset.has_image && (panel || headset.located);
      if (waits == 1 || waits % 900 == 0)
        REXLOG_INFO("OpenXR: view flags {:#x}, recenter={}, captured={}", state.viewStateFlags,
                    headset.recenter.load(), headset.has_image);
    }
    if (show) {
      // Never hold the game-frame lock while waiting on the compositor.
      unsigned first = panel ? 2 : 0, last = panel ? 3 : 2;
      uint32_t index[3]{};
      for (unsigned c = first; c < last; ++c) {
        XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        Check(xrAcquireSwapchainImage(headset.chains[c].handle, &acquire, &index[c]),
              "Acquire headset image");
        XrSwapchainImageWaitInfo image_wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        image_wait.timeout = XR_INFINITE_DURATION;
        Check(xrWaitSwapchainImage(headset.chains[c].handle, &image_wait),
              "Wait for headset image");
      }
      {
        std::lock_guard guard(headset.mutex);
        if (headset.has_image && headset.panel == panel) {
          for (unsigned c = first; c < last; ++c) {
            auto& chain = headset.chains[c];
            headset.blit.Draw(chain.targets[index[c]],
                              panel ? menu_slot : headset.active_pair * 2 + c, chain.width,
                              chain.height);
          }
          if (panel) {
            quad.space = headset.app;
            quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            quad.pose = identity;
            quad.pose.position.z = -1.8f;
            quad.size = {2.3f, 2.3f / headset.blit.Aspect(menu_slot)};
            quad.subImage = headset.chains[2].Image();
            layer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad);
          } else {
            for (unsigned c = 0; c < 2; ++c) {
              eyes[c] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
              eyes[c].pose = headset.displayed.views[c].pose;
              eyes[c].fov = headset.displayed.views[c].fov;
              eyes[c].subImage = headset.chains[c].Image();
            }
            projection.space = headset.app;
            projection.viewCount = 2;
            projection.views = eyes.data();
            layer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
          }
        }
      }
      XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
      for (unsigned c = first; c < last; ++c)
        Check(xrReleaseSwapchainImage(headset.chains[c].handle, &release), "Release headset image");
    }
  } else {
    std::lock_guard guard(headset.mutex);
    headset.located = false;
  }
  XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
  end.displayTime = frame.predictedDisplayTime;
  end.environmentBlendMode = headset.blend;
  end.layerCount = layer ? 1 : 0;
  end.layers = layer ? &layer : nullptr;
  Check(xrEndFrame(headset.session, &end), "Submit headset frame");
  if (layer) {
    std::lock_guard guard(headset.mutex);
    if (++headset.submitted == 1 || headset.submitted % 600 == 0)
      REXLOG_INFO(
          "OpenXR: {} headset frames submitted, {} stereo pairs captured, refresh period {:.2f} ms",
          headset.submitted, headset.pairs, double(frame.predictedDisplayPeriod) * 1e-6);
  }
}

void Run(Com<ID3D12Device> device, Com<ID3D12CommandQueue> queue) {
  try {
    InitSession(device.Get(), queue.Get());
    bool running = false;
    while (!headset.stop) {
      XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
      XrResult polled;
      while ((polled = xrPollEvent(headset.instance, &event)) == XR_SUCCESS) {
        if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING)
          headset.stop = true;
        if (event.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING)
          headset.recenter = true;
        if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
          auto state = reinterpret_cast<const XrEventDataSessionStateChanged&>(event).state;
          REXLOG_INFO("OpenXR: session state {}", int(state));
          if (state == XR_SESSION_STATE_READY) {
            XrSessionBeginInfo start{XR_TYPE_SESSION_BEGIN_INFO};
            start.primaryViewConfigurationType = stereo;
            Check(xrBeginSession(headset.session, &start), "Start headset session");
            running = true;
            std::lock_guard guard(headset.mutex);
            headset.accepting = true;
          } else if (state == XR_SESSION_STATE_STOPPING) {
            {
              std::lock_guard guard(headset.mutex);
              headset.accepting = headset.has_image = headset.located = false;
              headset.left_tag = -1;
              ++headset.latest.space_epoch;
            }
            Check(xrEndSession(headset.session), "End headset session");
            running = false;
            headset.recenter = true;
          } else if (state == XR_SESSION_STATE_EXITING || state == XR_SESSION_STATE_LOSS_PENDING)
            headset.stop = true;
        }
        event = {XR_TYPE_EVENT_DATA_BUFFER};
      }
      Check(polled, "Poll headset events");
      if (headset.stop)
        break;
      if (running)
        Frame();
      else
        std::this_thread::sleep_for(std::chrono::milliseconds(12));
    }
  } catch (const std::exception& e) {
    REXLOG_ERROR("OpenXR: {}", e.what());
  }
  std::lock_guard guard(headset.mutex);
  headset.accepting = headset.located = headset.has_image = false;
  headset.enabled = false;
  for (auto& c : headset.chains)
    c.targets.clear();
  headset.blit = {};
  for (auto& c : headset.chains)
    if (c.handle)
      xrDestroySwapchain(c.handle);
  for (auto space : {headset.app, headset.head, headset.local})
    if (space)
      xrDestroySpace(space);
  if (headset.session)
    xrDestroySession(headset.session);
}

}  // namespace

void Configure() {
  preview = REXCVAR_GET(vr_stereo_preview) && !REXCVAR_GET(openxr);
  if (!REXCVAR_GET(openxr))
    return;
  try {
    if (!LoadLibraryExW(L"openxr_loader.dll", nullptr,
                        LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32))
      throw std::runtime_error("openxr_loader.dll is missing from the game folder");
    XrInstanceCreateInfo info{XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy_s(info.applicationInfo.applicationName, "Virtual-On Oratorio Tangram");
    strcpy_s(info.applicationInfo.engineName, "ReXGlue");
    info.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    const char* ext = XR_KHR_D3D12_ENABLE_EXTENSION_NAME;
    info.enabledExtensionCount = 1;
    info.enabledExtensionNames = &ext;
    Check(xrCreateInstance(&info, &headset.instance), "Start OpenXR runtime");
    XrSystemGetInfo sys{XR_TYPE_SYSTEM_GET_INFO};
    sys.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    Check(xrGetSystem(headset.instance, &sys, &headset.system), "Find connected headset");
    PFN_xrGetD3D12GraphicsRequirementsKHR req{};
    Check(xrGetInstanceProcAddr(headset.instance, "xrGetD3D12GraphicsRequirementsKHR",
                                reinterpret_cast<PFN_xrVoidFunction*>(&req)),
          "Find D3D12 extension");
    Check(req(headset.instance, headset.system, &headset.requirements),
          "Read headset GPU requirements");
    Com<IDXGIFactory1> factory;
    CheckHR(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Enumerate GPUs");
    for (UINT i = 0;; ++i) {
      Com<IDXGIAdapter1> adapter;
      CheckHR(factory->EnumAdapters1(i, &adapter), "Find headset GPU");
      DXGI_ADAPTER_DESC1 desc{};
      CheckHR(adapter->GetDesc1(&desc), "Read GPU LUID");
      if (!std::memcmp(&desc.AdapterLuid, &headset.requirements.adapterLuid, sizeof(LUID))) {
        rex::cvar::SetFlagByName("d3d12_adapter", std::to_string(i));
        break;
      }
    }
    headset.enabled = true;
    REXLOG_INFO("OpenXR: using the headset GPU, F8 to recenter");
  } catch (const std::exception& e) {
    REXLOG_ERROR("OpenXR: {}. Continuing on the monitor.", e.what());
    if (headset.instance) {
      xrDestroyInstance(headset.instance);
      headset.instance = {};
    }
  }
}

void Shutdown() {
  // Serialize worker creation with shutdown before joining outside the lock.
  {
    std::lock_guard guard(headset.mutex);
    headset.enabled = false;
    headset.stop = true;
  }
  if (headset.thread.joinable())
    headset.thread.join();
  if (headset.instance) {
    xrDestroyInstance(headset.instance);
    headset.instance = {};
  }
}

void Recenter() {
  headset.recenter = true;
}
bool Requested() {
  return headset.enabled || preview;
}

bool BeginBattle(float target_depth) {
  const float nearest = 2.f * float(REXCVAR_GET(vr_units_per_meter));
  overlay_depth = std::isfinite(target_depth) ? std::max(nearest, target_depth) : nearest;
  if (preview) {
    for (int i = 0; i < 2; ++i) {
      auto& view = drawing.views[i];
      view = {XR_TYPE_VIEW};
      view.pose = identity;
      view.pose.position.x = i ? 0.032f : -0.032f;
      view.fov = {-0.78f, 0.78f, 0.78f, -0.78f};
    }
    return true;
  }
  if (!headset.enabled)
    return false;
  std::lock_guard guard(headset.mutex);
  if (!headset.accepting || !headset.located)
    return false;
  drawing = headset.latest;
  // Positive swap tags above the split-screen slot range identify a particular
  // simulation frame and eye. A lost swap cannot match a later frame's eye.
  if (headset.sequence >= 0x3ffff000)
    headset.sequence = 0;
  drawing.tag = first_tag + 2 * headset.sequence++;
  headset.pending[(drawing.tag / 2) % headset.pending.size()] = drawing;
  return true;
}
void SelectEye(int i) {
  eye = i;
  const auto& pose = drawing.views[i].pose;
  const auto& q = pose.orientation;
  const auto& pos = pose.position;
  const float scale = float(REXCVAR_GET(vr_units_per_meter));
  XMStoreFloat4x4(&eye_view, XMMatrixTranslation(-pos.x * scale, -pos.y * scale, -pos.z * scale) *
                                 XMMatrixRotationQuaternion(
                                     XMQuaternionConjugate(XMVectorSet(q.x, q.y, q.z, q.w))));
  const auto& fov = drawing.views[i].fov;
  eye_planes[0] = XMVectorSet(std::cos(fov.angleLeft), 0, std::sin(fov.angleLeft), 0);
  eye_planes[1] = XMVectorSet(-std::cos(fov.angleRight), 0, -std::sin(fov.angleRight), 0);
  eye_planes[2] = XMVectorSet(0, std::cos(fov.angleDown), std::sin(fov.angleDown), 0);
  eye_planes[3] = XMVectorSet(0, -std::cos(fov.angleUp), -std::sin(fov.angleUp), 0);
}
void EndBattle() {
  eye = -1;
}
int32_t SwapTag() {
  return eye < 0 ? -1 : preview ? eye : drawing.tag + eye;
}

extern "C" __declspec(dllexport) void OratanOpenXRFrame(ID3D12Device* device,
                                                        ID3D12CommandQueue* queue,
                                                        ID3D12Resource* source,
                                                        D3D12_RESOURCE_STATES state, int32_t tag) {
  if (!headset.enabled)
    return;
  std::lock_guard guard(headset.mutex);
  if (!headset.enabled)
    return;
  try {
    if (!headset.thread.joinable())
      headset.thread = std::thread(Run, Com<ID3D12Device>(device), Com<ID3D12CommandQueue>(queue));
    if (!headset.accepting)
      return;
    if (tag < first_tag) {
      headset.blit.Capture(source, state, menu_slot);
      headset.panel = headset.has_image = true;
      headset.left_tag = -1;
      return;
    }
    const int32_t ticket = tag & ~1;
    const auto& sample = headset.pending[(ticket / 2) % headset.pending.size()];
    if (sample.tag != ticket || sample.space_epoch != headset.latest.space_epoch)
      return;
    const unsigned next = 1 - headset.active_pair;
    if (!(tag & 1)) {
      headset.blit.Capture(source, state, next * 2);
      headset.left_tag = ticket;
    } else if (headset.left_tag == ticket) {
      headset.blit.Capture(source, state, next * 2 + 1);
      if (!headset.pairs++)
        REXLOG_INFO(
            "OpenXR: first matched battle pair, tracking separation {:.1f} mm",
            1000.f *
                XMVectorGetX(XMVector3Length(XMVectorSubtract(
                    XMVectorSet(sample.views[0].pose.position.x, sample.views[0].pose.position.y,
                                sample.views[0].pose.position.z, 0),
                    XMVectorSet(sample.views[1].pose.position.x, sample.views[1].pose.position.y,
                                sample.views[1].pose.position.z, 0)))));
      headset.displayed = sample;
      headset.active_pair = next;
      headset.has_image = true;
      headset.panel = false;
      headset.left_tag = -1;
    }
  } catch (const std::exception& e) {
    REXLOG_ERROR("OpenXR: frame capture failed: {}", e.what());
    headset.stop = true;
    headset.enabled = false;
  }
}

// The battle draw list tests each mesh's bounding sphere before binding its
// material. Use the same tracked eye and FOV here as in the shader below.
REX_EXTERN(__imp__sub_8213C828);
REX_HOOK_RAW(sub_8213C828) {
  if (eye < 0) {
    __imp__sub_8213C828(ctx, base);
    return;
  }
  // The guest first takes this center through the pass's 3x4 camera matrix
  // (sub_8213C728, dot products with three consecutive float4 rows).
  constexpr uint32_t frustum_state = 0x829BE890;
  const auto* frustum = game::GuestPtr<game::be<float>>(base, frustum_state);
  const auto* sphere = game::GuestPtr<game::BeVec3>(base, ctx.r3.u32);
  const XMVECTOR point = XMVectorSet(sphere->x, sphere->y, sphere->z, 1);
  auto camera_coordinate = [&](int axis) {
    const auto* row = frustum + 16 + 4 * axis;
    return XMVectorGetX(XMVector4Dot(point, XMVectorSet(row[0], row[1], row[2], row[3])));
  };
  const auto center = XMVector3TransformCoord(
      XMVectorSet(camera_coordinate(0), camera_coordinate(1), camera_coordinate(2), 1),
      XMLoadFloat4x4(&eye_view));
  const float radius = static_cast<float>(ctx.f1.f64);
  const float depth = -XMVectorGetZ(center);
  bool visible = depth + radius >= float(frustum[12]) && depth - radius <= float(frustum[13]);
  for (const auto& normal : eye_planes)
    visible &= XMVectorGetX(XMVector3Dot(normal, center)) >= -radius;
  ctx.r3.u64 = visible;
}

namespace {
using GuestMatrix = std::array<game::be<float>, 16>;

XMMATRIX LoadMatrix(const GuestMatrix& src) {
  XMFLOAT4X4 data;
  for (int i = 0; i < 16; ++i)
    data.m[i / 4][i % 4] = src[i];
  return XMLoadFloat4x4(&data);
}

void StoreMatrix(GuestMatrix& dest, FXMMATRIX matrix) {
  XMFLOAT4X4 data;
  XMStoreFloat4x4(&data, matrix);
  for (int i = 0; i < 16; ++i)
    dest[i] = data.m[i / 4][i % 4];
}
}  // namespace

// Materials can read the model-view (c40-c43) separately from the combined
// transform (c36-c39), for example when shading by camera-space depth.
REX_EXTERN(__imp__sub_8219B2F8);
REX_HOOK_RAW(sub_8219B2F8) {
  if (eye < 0) {
    __imp__sub_8219B2F8(ctx, base);
    return;
  }
  constexpr uint32_t projection_pointer = 0x82B03FD8;
  const auto address = game::LoadGuestAddress(base, projection_pointer);
  auto& p = *game::GuestPtr<GuestMatrix>(base, address);
  const bool world =
      address && p[11] == -1.f && p[15] == 0.f && p[0] > 0.f && p[5] > 0.f && p[14] < 0.f;
  // The 720p HUD material uses a pixel-space perspective with Y down.
  // Bloom, tone mapping and the final scene blit use an orthographic matrix.
  const bool hud = address && p[11] == -1.f && p[15] > 0.f && p[0] > 0.f && p[5] < 0.f;
  if (!world && !hud) {
    __imp__sub_8219B2F8(ctx, base);
    return;
  }
  if (world) {
    original_fx = p[0];
    original_fy = p[5];
    original_z = p[10];
    original_near = p[14];
  }
  const auto& fov = drawing.views[eye].fov;
  const float l = std::tan(fov.angleLeft), r = std::tan(fov.angleRight);
  const float b = std::tan(fov.angleDown), t = std::tan(fov.angleUp);
  XMMATRIX projection(2 / (r - l), 0, 0, 0, 0, 2 / (t - b), 0, 0, (r + l) / (r - l),
                      (t + b) / (t - b), original_z, -1, 0, 0, original_near, 0);
  const auto saved_projection = p;
  if (world) {
    const auto view_address = game::LoadGuestAddress(base, 0x82B03FC4);
    auto& modelview = *game::GuestPtr<GuestMatrix>(base, view_address);
    const auto saved_view = modelview;
    StoreMatrix(modelview, LoadMatrix(saved_view) * XMLoadFloat4x4(&eye_view));
    StoreMatrix(p, projection);
    __imp__sub_8219B2F8(ctx, base);
    modelview = saved_view;
  } else {
    // Reconstruct the original aim ray at the target's camera-space depth.
    // This locates both the sight and the status display in the same world
    // direction as on the original screen, even when the player looks away.
    const float d = overlay_depth;
    const XMMATRIX plane(d / original_fx, 0, 0, 0, 0, d / original_fy, 0, 0, 0, 0, 0, 0, 0, 0, -d,
                         1);
    StoreMatrix(p, LoadMatrix(saved_projection) * plane * XMLoadFloat4x4(&eye_view) * projection);
    __imp__sub_8219B2F8(ctx, base);
  }
  p = saved_projection;
}
}  // namespace oratan::vr
