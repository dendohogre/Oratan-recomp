#pragma once

#include <d3d11on12.h>
#include <wrl/client.h>
#include <array>

namespace oratan::vr {

template <class T>
using Com = Microsoft::WRL::ComPtr<T>;
void CheckHR(HRESULT result, const char* operation);

// Called on the game's graphics thread and the XR frame thread under one lock.
// All source reads and headset writes are submitted on ReXGlue's direct queue.
class FrameBlitter {
 public:
  void Init(ID3D12Device* device, ID3D12CommandQueue* queue);
  void Capture(ID3D12Resource* source, D3D12_RESOURCE_STATES state, unsigned slot);
  struct Target {
    Com<ID3D11Resource> texture;
    Com<ID3D11RenderTargetView> view;
  };
  Target WrapTarget(ID3D12Resource* source, DXGI_FORMAT format);
  void Draw(const Target& target, unsigned slot, uint32_t width, uint32_t height);
  float Aspect(unsigned slot) const;

 private:
  Com<ID3D11Device> device_;
  Com<ID3D11DeviceContext> context_;
  Com<ID3D11On12Device> interop_;
  Com<ID3D11VertexShader> vertex_;
  Com<ID3D11PixelShader> pixel_;
  Com<ID3D11SamplerState> sampler_;
  Com<ID3D11RasterizerState> raster_;
  struct Image {
    Com<ID3D11Texture2D> texture;
    Com<ID3D11ShaderResourceView> view;
    UINT width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  };
  std::array<Image, 5> images_;  // Two alternating stereo pairs and the menu.
  struct WrappedSource {
    Com<ID3D12Resource> original;
    Com<ID3D11Resource> wrapped;
    D3D12_RESOURCE_STATES state{};
  };
  std::array<WrappedSource, 4> sources_;
  unsigned next_source_ = 0;
};
}  // namespace oratan::vr
