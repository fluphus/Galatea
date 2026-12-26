#pragma once

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <mutex>

#include "app/cursor_shape.h"

namespace wlp::app::cursor_detail {

// During a fast sweep a game can draw its cursor far behind every predicted
// location. Only when local evidence runs out, ask our own GPU whether the
// learned shape still occurs in the retained game texture. No screen capture,
// full-frame transfer, or wait for the GPU. Only a four-byte flag is mapped.
class CursorPresence {
 public:
  void Initialize(ID3D11DeviceContext* context) {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    ready_ = device && Prepare(device.Get());
  }

  bool Submit(ID3D11DeviceContext* context, ID3D11ShaderResourceView* view, SIZE size, const Edges& shape) {
    if (!ready_ || !view) return false;
    if (!uploaded_) {
      if (shape.Count() < 66) return false;
      const auto signature = Signature(shape);
      context->UpdateSubresource(taps_.Get(), 0, nullptr, signature.data(), 0, 0);
      uploaded_ = true;
    }

    // Galatea owns this immediate context. Its downscaler uses VS/PS, not CS.
    const UINT zero[4]{};
    context->ClearUnorderedAccessViewUint(flag_view_.Get(), zero);
    context->CSSetShader(program_.Get(), nullptr, 0);
    context->CSSetConstantBuffers(0, 1, taps_.GetAddressOf());
    context->CSSetShaderResources(0, 1, &view);
    context->CSSetUnorderedAccessViews(0, 1, flag_view_.GetAddressOf(), nullptr);
    context->Dispatch((size.cx + 15) / 16, (size.cy + 15) / 16, 1);
    ID3D11Buffer* no_buffer{};
    ID3D11ShaderResourceView* no_frame{};
    ID3D11UnorderedAccessView* no_output{};
    context->CSSetUnorderedAccessViews(0, 1, &no_output, nullptr);
    context->CSSetShaderResources(0, 1, &no_frame);
    context->CSSetConstantBuffers(0, 1, &no_buffer);
    context->CSSetShader(nullptr, nullptr, 0);
    context->CopyResource(readback_.Get(), flag_.Get());
    return true;
  }

  std::optional<bool> Read(ID3D11DeviceContext* context) const {
    D3D11_MAPPED_SUBRESOURCE data{};
    if (FAILED(context->Map(readback_.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &data)))
      return std::nullopt;
    const bool found = *static_cast<const UINT*>(data.pData) != 0;
    context->Unmap(readback_.Get(), 0);
    return found;
  }

 private:
  // Evenly sample the signed contours across all four planes. Interleave
  // them so that the inexpensive first four probes cover different edges.
  struct Tap {
    int x, y, dx, dy;
  };
  static constexpr int kTaps = 96;
  static std::array<Tap, kTaps> Signature(const Edges& shape) {
    std::array<Tap, kTaps> out{};
    const int count = shape.Count();
    int edge = 0, next = 0;
    for (int p = 0; p < 4; ++p)
      for (int y = 0; y < Edges::extent; ++y)
        for (auto row = shape.bits[p][y]; row; row &= row - 1) {
          const int sign = p % 2 ? 1 : -1;
          while (next < kTaps && edge == (2 * next + 1) * count / (2 * kTaps)) {
            out[(next * 37) % kTaps] = {std::countr_zero(row) - Edges::hotspot, y - Edges::hotspot,
                                        p < 2 ? sign : 0, p >= 2 ? sign : 0};
            ++next;
          }
          ++edge;
        }
    return out;
  }

  static ID3DBlob* CompiledShader() {
    static std::mutex mutex;
    static Microsoft::WRL::ComPtr<ID3DBlob> cached;
    static bool attempted = false;
    const std::lock_guard lock(mutex);
    if (!attempted) {
      attempted = true;
      static constexpr char source[] = R"hlsl(
      Texture2D<float4> frame : register(t0);
      RWBuffer<uint> found : register(u0);
      cbuffer Shape : register(b0) { int4 taps[96]; };
      int agrees(int2 p, int4 t) {
        float3 a = frame.Load(int3(p+t.xy+t.zw,0)).rgb;
        float3 b = frame.Load(int3(p+t.xy-t.zw,0)).rgb;
        float d = dot(a-b,float3(0.25,0.5,0.25));
        return d >= 0.22 ? 1 : (d <= -0.22 ? -1 : 0);
      }
      [numthreads(16,16,1)]
      void main(uint3 id : SV_DispatchThreadID) {
        uint w, h;
        frame.GetDimensions(w,h);
        if (id.x >= w || id.y >= h || found[0] != 0) return;
        int2 p = int2(id.xy);
        // Discount the opposite edge too. Across a whole frame dense
        // uncorrelated noise can otherwise yield an accidental match.
        int score = 0;
        [unroll] for (int i=0;i<4;++i) score += agrees(p,taps[i]);
        if (score<1) return;
        [loop] for (int j=4;j<96;++j) {
          score += agrees(p,taps[j]);
          if ((j==11 && score<3) || (j==23 && score<8) || (j==47 && score<18)) return;
        }
        if (score>=51) InterlockedOr(found[0],1);
      }
    )hlsl";
      (void)::D3DCompile(source, sizeof(source) - 1, "cursor_presence", nullptr, nullptr, "main",
                         "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cached, nullptr);
    }
    return cached.Get();
  }

  bool Prepare(ID3D11Device* device) {
    if (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) return false;
    ID3DBlob* code = CompiledShader();
    if (!code || FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(),
                                                    nullptr, &program_)))
      return false;

    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth = kTaps * sizeof(Tap);
    buffer.Usage = D3D11_USAGE_DEFAULT;
    buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(device->CreateBuffer(&buffer, nullptr, &taps_))) return false;
    buffer.ByteWidth = sizeof(UINT);
    buffer.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(device->CreateBuffer(&buffer, nullptr, &flag_))) return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC output{};
    output.Format = DXGI_FORMAT_R32_UINT;
    output.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    output.Buffer.NumElements = 1;
    if (FAILED(device->CreateUnorderedAccessView(flag_.Get(), &output, &flag_view_))) return false;
    buffer.Usage = D3D11_USAGE_STAGING;
    buffer.BindFlags = 0;
    buffer.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    return SUCCEEDED(device->CreateBuffer(&buffer, nullptr, &readback_));
  }

  bool uploaded_ = false, ready_ = false;
  Microsoft::WRL::ComPtr<ID3D11ComputeShader> program_;
  Microsoft::WRL::ComPtr<ID3D11Buffer> taps_, flag_, readback_;
  Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> flag_view_;
};

}  // namespace wlp::app::cursor_detail
