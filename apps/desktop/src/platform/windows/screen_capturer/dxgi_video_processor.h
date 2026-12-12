#pragma once
#include <atomic>
#include <cstring>
#include <memory>
#include <new>
#include <d3d10.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <minirtc.h>

namespace crossdesk {
namespace dxgi_video {
using Microsoft::WRL::ComPtr;

// Each output has its own immutable texture. MFT samples retain the COM
// object independently of the transport's native frame references.
struct Frame {
  std::atomic<unsigned> refs{1};
  ComPtr<ID3D11Texture2D> texture;
  MiniRtcNativeVideoFrame desc{};
  static void Release(void* p) {
    auto* f = static_cast<Frame*>(p);
    if (--f->refs == 0) delete f;
  }
  static int Copy(void* p, uint8_t* dst, size_t size) {
    auto& t = static_cast<Frame*>(p)->texture;
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    if (!dst || size < size_t(d.Width)*d.Height*3/2) return -1;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    t->GetDevice(&dev);
    dev->GetImmediateContext(&ctx);
    d.BindFlags = d.MiscFlags = 0;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> stage;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &stage))) return -1;
    ctx->CopyResource(stage.Get(), t.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return -1;
    for (UINT i=0; i<d.Height*3/2; ++i)
      std::memcpy(dst + size_t(i)*d.Width,
                  static_cast<uint8_t*>(mapped.pData) + size_t(i)*mapped.RowPitch, d.Width);
    ctx->Unmap(stage.Get(), 0);
    return 0;
  }
  void Describe(UINT width, UINT height) {
    desc.struct_size = sizeof(desc);
    desc.width = width;
    desc.height = height;
    desc.type = MiniRtcNativeVideoFrameD3D11Nv12;
    desc.payload.d3d11_nv12 = texture.Get();
    desc.owner = this;
    desc.retain = [](void* p) { ++static_cast<Frame*>(p)->refs; };
    desc.release = Release;
    desc.copy_to_nv12 = Copy;
  }
};
struct Drop { void operator()(Frame* f) const { Frame::Release(f); } };
using Owned = std::unique_ptr<Frame, Drop>;

class Converter {
  ComPtr<ID3D11VideoDevice> video_;
  ComPtr<ID3D11VideoContext> context_;
  ComPtr<ID3D11VideoProcessorEnumerator> modes_;
  ComPtr<ID3D11VideoProcessor> processor_;
  ComPtr<ID3D11Texture2D> input_;
  ComPtr<ID3D11VideoProcessorInputView> view_;
  bool disabled_ = false;
  bool Init(ID3D11Device* device, ID3D11DeviceContext* ctx, D3D11_TEXTURE2D_DESC src) {
    ComPtr<ID3D10Multithread> guard;
    if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&guard))) ||
        FAILED(device->QueryInterface(IID_PPV_ARGS(&video_))) ||
        FAILED(ctx->QueryInterface(IID_PPV_ARGS(&context_)))) return false;
    guard->SetMultithreadProtected(TRUE);
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC spec{};
    spec.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    spec.InputWidth = spec.OutputWidth = src.Width;
    spec.InputHeight = spec.OutputHeight = src.Height;
    spec.InputFrameRate = spec.OutputFrameRate = DXGI_RATIONAL{90,1};
    spec.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    if (FAILED(video_->CreateVideoProcessorEnumerator(&spec, &modes_)) ||
        FAILED(video_->CreateVideoProcessor(modes_.Get(), 0, &processor_))) return false;
    UINT flags = 0;
    if (FAILED(modes_->CheckVideoProcessorFormat(DXGI_FORMAT_NV12,&flags)) ||
        !(flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) return false;
    src.BindFlags = D3D11_BIND_RENDER_TARGET;
    src.Usage = D3D11_USAGE_DEFAULT;
    src.CPUAccessFlags = src.MiscFlags = 0;
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC in{};
    in.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    if (FAILED(device->CreateTexture2D(&src, nullptr, &input_)) ||
        FAILED(video_->CreateVideoProcessorInputView(input_.Get(), modes_.Get(), &in, &view_))) return false;
    auto* vp = processor_.Get();
    context_->VideoProcessorSetStreamAutoProcessingMode(vp,0,FALSE);
    context_->VideoProcessorSetStreamFrameFormat(vp,0,D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgb{}, yuv{};
    rgb.RGB_Range = 0; // full-range desktop
    yuv.YCbCr_Matrix = 0; // limited BT.601, same as ARGBToNV12
    yuv.Nominal_Range = 1;
    context_->VideoProcessorSetStreamColorSpace(vp,0,&rgb);
    context_->VideoProcessorSetOutputColorSpace(vp,&yuv);
    return true;
  }
 public:
  void Restore(ID3D11DeviceContext* ctx, ID3D11Texture2D* staging) {
    ctx->CopyResource(staging, input_.Get());
  }
  Owned Convert(ID3D11Device* device, ID3D11DeviceContext* ctx, ID3D11Texture2D* src,
                D3D11_TEXTURE2D_DESC d) {
    if (disabled_ || (d.Width | d.Height) & 1u || d.Format != DXGI_FORMAT_B8G8R8A8_UNORM)
      return {};
    disabled_ = true;  // a failed capability check is sticky for this duplication
    if (!processor_ && !Init(device,ctx,d)) return {};
    Owned f(new(std::nothrow) Frame);
    if (!f) return {};
    d.Format = DXGI_FORMAT_NV12;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.CPUAccessFlags = d.MiscFlags = 0;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(device->CreateTexture2D(&d,nullptr,&f->texture))) return {};
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC out{};
    out.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorOutputView> dest;
    if (FAILED(video_->CreateVideoProcessorOutputView(f->texture.Get(),modes_.Get(),&out,&dest))) return {};
    ctx->CopyResource(input_.Get(),src);
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = view_.Get();
    if (FAILED(context_->VideoProcessorBlt(processor_.Get(),dest.Get(),0,1,&stream))) return {};
    f->Describe(d.Width,d.Height);
    disabled_ = false;
    return f;
  }
};
} // namespace dxgi_video
} // namespace crossdesk
