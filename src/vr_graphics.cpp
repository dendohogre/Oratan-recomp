#include "vr_graphics.h"

#include <d3dcompiler.h>
#include <stdexcept>
#include <fmt/format.h>

namespace oratan::vr {

void CheckHR(HRESULT result, const char* operation) {
  if (FAILED(result))
    throw std::runtime_error(fmt::format("{} failed ({:08X})", operation, uint32_t(result)));
}

void FrameBlitter::Init(ID3D12Device* device, ID3D12CommandQueue* queue) {
  IUnknown* queues[] = {queue};
  CheckHR(D3D11On12CreateDevice(device, 0, nullptr, 0, queues, 1, 0, &device_, &context_, nullptr),
          "D3D11On12CreateDevice");
  CheckHR(device_.As(&interop_), "Query D3D11On12");
  // ReXGlue produces display-encoded RGB10. OpenXR compositors interpret
  // color in linear space; an sRGB RTV will apply the output encoding for us.
  static constexpr char shader[] = R"(
Texture2D picture : register(t0);
SamplerState linearSampler : register(s0);
struct Vertex { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
Vertex vs(uint id : SV_VertexID) {
  Vertex v;
  v.uv = float2((id << 1) & 2, id & 2);
  v.pos = float4(v.uv * float2(2, -2) + float2(-1, 1), 0, 1);
  return v;
}
float4 ps(Vertex v) : SV_Target {
  float3 c = picture.Sample(linearSampler, v.uv).rgb;
  return float4(lerp(c / 12.92, pow((c + 0.055) / 1.055, 2.4), step(0.04045, c)), 1);
})";
  auto compile = [](const char* entry, const char* profile) {
    Com<ID3DBlob> code, errors;
    CheckHR(D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, entry, profile,
                       D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors),
            entry);
    return code;
  };
  auto vs = compile("vs", "vs_5_0"), ps = compile("ps", "ps_5_0");
  CheckHR(
      device_->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vertex_),
      "VR vertex shader");
  CheckHR(device_->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &pixel_),
          "VR pixel shader");
  D3D11_SAMPLER_DESC sampler{};
  sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler.MaxLOD = D3D11_FLOAT32_MAX;
  sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
  CheckHR(device_->CreateSamplerState(&sampler, &sampler_), "VR sampler");
  D3D11_RASTERIZER_DESC raster{};
  raster.FillMode = D3D11_FILL_SOLID;
  raster.CullMode = D3D11_CULL_NONE;
  raster.DepthClipEnable = true;
  CheckHR(device_->CreateRasterizerState(&raster, &raster_), "VR rasterizer");
}

void FrameBlitter::Capture(ID3D12Resource* source, D3D12_RESOURCE_STATES state, unsigned slot) {
  const auto desc = source->GetDesc();
  auto& image = images_.at(slot);
  if (!image.texture || image.width != desc.Width || image.height != desc.Height ||
      image.format != desc.Format) {
    image = {};
    D3D11_TEXTURE2D_DESC output{};
    output.Width = UINT(desc.Width);
    output.Height = desc.Height;
    output.ArraySize = output.MipLevels = output.SampleDesc.Count = 1;
    output.Format = desc.Format;
    output.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    CheckHR(device_->CreateTexture2D(&output, nullptr, &image.texture), "VR frame texture");
    CheckHR(device_->CreateShaderResourceView(image.texture.Get(), nullptr, &image.view),
            "VR frame SRV");
    image.width = output.Width;
    image.height = output.Height;
    image.format = output.Format;
  }
  WrappedSource* found = nullptr;
  for (auto& item : sources_)
    if (item.original.Get() == source && item.state == state)
      found = &item;
  if (!found) {
    found = &sources_[next_source_++ % sources_.size()];
    *found = {};
    D3D11_RESOURCE_FLAGS flags{};
    CheckHR(interop_->CreateWrappedResource(source, &flags, state, state,
                                            IID_PPV_ARGS(&found->wrapped)),
            "Wrap game frame");
    found->original = source;
    found->state = state;
  }
  auto* wrapped = found->wrapped.Get();
  interop_->AcquireWrappedResources(&wrapped, 1);
  context_->CopyResource(image.texture.Get(), wrapped);
  interop_->ReleaseWrappedResources(&wrapped, 1);
  context_->Flush();
}

FrameBlitter::Target FrameBlitter::WrapTarget(ID3D12Resource* source, DXGI_FORMAT format) {
  Target target;
  D3D11_RESOURCE_FLAGS flags{};
  flags.BindFlags = D3D11_BIND_RENDER_TARGET;
  CheckHR(interop_->CreateWrappedResource(source, &flags, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          IID_PPV_ARGS(&target.texture)),
          "Wrap XR image");
  D3D11_RENDER_TARGET_VIEW_DESC view{};
  view.Format = format;
  view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
  CheckHR(device_->CreateRenderTargetView(target.texture.Get(), &view, &target.view),
          "XR image RTV");
  return target;
}

void FrameBlitter::Draw(const Target& target, unsigned slot, uint32_t width, uint32_t height) {
  auto* texture = target.texture.Get();
  interop_->AcquireWrappedResources(&texture, 1);
  context_->OMSetRenderTargets(1, target.view.GetAddressOf(), nullptr);
  D3D11_VIEWPORT vp{0, 0, float(width), float(height), 0, 1};
  context_->RSSetViewports(1, &vp);
  context_->RSSetState(raster_.Get());
  context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  context_->VSSetShader(vertex_.Get(), nullptr, 0);
  context_->PSSetShader(pixel_.Get(), nullptr, 0);
  context_->PSSetSamplers(0, 1, sampler_.GetAddressOf());
  context_->PSSetShaderResources(0, 1, images_[slot].view.GetAddressOf());
  context_->Draw(3, 0);
  context_->OMSetRenderTargets(0, nullptr, nullptr);
  ID3D11ShaderResourceView* none = nullptr;
  context_->PSSetShaderResources(0, 1, &none);
  interop_->ReleaseWrappedResources(&texture, 1);
  context_->Flush();
}

float FrameBlitter::Aspect(unsigned slot) const {
  return float(images_[slot].width) / float(images_[slot].height);
}

}  // namespace oratan::vr
