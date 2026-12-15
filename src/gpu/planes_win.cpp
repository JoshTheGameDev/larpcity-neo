#include "larp/gpu/planes.h"

#include <windows.h>
#include <d3d12.h>

#include <atomic>
#include <bit>
#include <cmath>
#include <format>
#include <limits>
#include <mutex>
#include <vector>

#include "env_win.h"
#include "larp/core/log.h"
#include "larp/core/switch.h"
#include "larp/gpu/dxgi.h"
#include "larp/gpu/hdr.h"
#include "larp/gpu/present_hooks.h"
#include "larp/gpu/root.h"

namespace larp::gpu::planes {

namespace {

constexpr std::string_view kModule = "larp_gpu::planes";

constexpr std::string_view kSource =
#include "planes_source.inc"
    ;

// The live exposure offset in EV, as f32 bits.
std::atomic<u32> g_exposure_ev{0};

// Views of planes, in a heap of ours used as a ring: a view lasts until its
// list has run, and a present records one for each plane it draws.
constexpr u32 kViews = 64;

struct Made {
  u32 format;
  bool blend;
  ID3D12PipelineState* pipeline;  // null: the host refused
};

// What the planes are drawn with: the heap of their views, the root
// signature, and a pipeline for each back buffer format, blending or not.
struct Pass {
  ID3D12DescriptorHeap* views = nullptr;
  usize cpu = 0;
  u64 gpu = 0;
  u32 step = 0;
  std::atomic<u32> next{0};
  ID3D12RootSignature* root = nullptr;
  std::mutex lock;
  std::vector<Made> made;

  HRESULT init(ID3D12Device* device) {
    const D3D12_DESCRIPTOR_HEAP_TYPE kind = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {1, &range};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {0, 0, 3};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.MaxLOD = std::numeric_limits<f32>::max();
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = 2;
    desc.pParameters = params;
    desc.NumStaticSamplers = 1;
    desc.pStaticSamplers = &sampler;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    // The host's D3D12SerializeRootSignature (root.h).
    ID3DBlob* blob = nullptr;
    HRESULT hr = root::serialize(reinterpret_cast<const root::Desc*>(&desc), D3D_ROOT_SIGNATURE_VERSION_1,
                                 reinterpret_cast<void**>(&blob), nullptr);
    if (FAILED(hr)) return hr;
    if (blob == nullptr) return E_FAIL;
    hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
    blob->Release();
    if (FAILED(hr)) return hr;
    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.Type = kind;
    heap.NumDescriptors = kViews;
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&views));
    if (FAILED(hr)) return hr;
    cpu = views->GetCPUDescriptorHandleForHeapStart().ptr;
    gpu = views->GetGPUDescriptorHandleForHeapStart().ptr;
    step = device->GetDescriptorHandleIncrementSize(kind);
    return S_OK;
  }

  HRESULT make(ID3D12Device* device, u32 format, bool blend, ID3D12PipelineState** out) const {
    const auto compile = present::present_hooks().host_compile;
    if (compile == nullptr) return E_NOTIMPL;
    const auto vs = compile(kSource, "corner", "vs_5_1");
    if (!vs) return E_FAIL;
    const auto ps = compile(kSource, "texel", "ps_5_1");
    if (!ps) return E_FAIL;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root;
    desc.VS = {vs->data(), vs->size()};
    desc.PS = {ps->data(), ps->size()};
    D3D12_RENDER_TARGET_BLEND_DESC& target = desc.BlendState.RenderTarget[0];
    target.BlendEnable = blend ? TRUE : FALSE;
    target.SrcBlend = D3D12_BLEND_ONE;
    target.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    target.BlendOp = D3D12_BLEND_OP_ADD;
    target.SrcBlendAlpha = D3D12_BLEND_ONE;
    target.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    target.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    target.LogicOp = D3D12_LOGIC_OP_NOOP;
    target.RenderTargetWriteMask = static_cast<UINT8>(D3D12_COLOR_WRITE_ENABLE_ALL);
    desc.SampleMask = ~0u;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = static_cast<DXGI_FORMAT>(format);
    desc.SampleDesc = {1, 0};
    return device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(out));
  }

  // The pipeline that draws into a target of `format`, blending over it or
  // not (borrowed; null: refused).
  ID3D12PipelineState* pipeline(ID3D12Device* device, u32 format, bool blend) {
    const std::lock_guard guard(lock);
    for (const Made& m : made)
      if (m.format == format && m.blend == blend) return m.pipeline;
    ID3D12PipelineState* pipeline = nullptr;
    const HRESULT hr = make(device, format, blend, &pipeline);
    if (FAILED(hr)) {
      pipeline = nullptr;
      log_text(Level::Warn, kModule,
               std::format("present planes: no pipeline to draw one, it is not shown error={:#010x} format={} blend={}",
                           static_cast<u32>(hr), format, blend));
    }
    made.push_back({format, blend, pipeline});
    return pipeline;
  }
};

Pass* pass(ID3D12Device* device) {
  static Pass the_pass;
  static const bool ok = [&] {
    const HRESULT hr = the_pass.init(device);
    if (FAILED(hr))
      log_text(Level::Warn, kModule,
               std::format("present planes: nothing to draw them with, only the first is shown, if it has the window's "
                           "size error={:#010x}",
                           static_cast<u32>(hr)));
    return SUCCEEDED(hr);
  }();
  return ok ? &the_pass : nullptr;
}

}  // namespace

void ask_exposure(f64 ev) noexcept { g_exposure_ev.store(std::bit_cast<u32>(detail::exposure_of(ev)), std::memory_order_relaxed); }

f32 exposure_ev() noexcept { return std::bit_cast<f32>(g_exposure_ev.load(std::memory_order_relaxed)); }

bool exposure_active() noexcept { return std::fabs(exposure_ev()) > 1e-4f; }

std::string exposure_status() {
  const f32 ev = exposure_ev();
  if (std::fabs(ev) <= 1e-4f) return {};
  const auto figures = detail::exposure_figures(ev);
  const std::string_view args[] = {figures[0], figures[1]};
  return present::format_template(present::text("status.exposure_active", "Active: {0} EV ({1}x linear brightness)."),
                                  args);
}

std::optional<Viewport> aspect_viewport(std::array<u32, 2> buf) {
  static const bool stretch = [] {
    const auto v = env::var(L"LARP_STRETCH");
    return v && switches::detail::trimmed(*v) == "1";
  }();
  if (stretch) return std::nullopt;
  const auto shown = present::present_hooks().host_shown_client_size;
  if (shown == nullptr) return std::nullopt;
  const auto win = shown();
  if (!win) return std::nullopt;
  return detail::aspect_viewport_for(buf, *win);
}

bool record(ID3D12Device* device, ID3D12GraphicsCommandList* list, ID3D12Resource* back, std::array<u32, 2> size,
            u32 format, ID3D12Resource* plane, u32 viewed, bool blend, bool ui_capture) {
  Pass* const p = pass(device);
  if (p == nullptr) return false;
  ID3D12PipelineState* const pipeline = p->pipeline(device, format, blend);
  if (pipeline == nullptr) return false;
  const present::PresentHooks hooks = present::present_hooks();
  const u32 slot = p->next.fetch_add(1, std::memory_order_relaxed) % kViews;
  D3D12_SHADER_RESOURCE_VIEW_DESC view{};
  view.Format = static_cast<DXGI_FORMAT>(viewed);
  view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  view.Texture2D.MostDetailedMip = 0;
  view.Texture2D.MipLevels = 1;
  const D3D12_CPU_DESCRIPTOR_HANDLE cpu{p->cpu + usize{slot * p->step}};
  const D3D12_GPU_DESCRIPTOR_HANDLE gpu{p->gpu + u64{slot * p->step}};
  const D3D12_CPU_DESCRIPTOR_HANDLE target{hooks.host_rtv != nullptr ? hooks.host_rtv(0, back) : 0};
  device->CreateShaderResourceView(plane, &view, cpu);
  if (hooks.shows_wrote != nullptr) hooks.shows_wrote(cpu.ptr, plane, "as a pass's view of a plane");
  list->SetDescriptorHeaps(1, &p->views);
  list->SetGraphicsRootSignature(p->root);
  list->SetPipelineState(pipeline);
  list->SetGraphicsRootDescriptorTable(0, gpu);
  const auto native = dxgi::native_output();
  const bool native_output = blend && native && native->first == size[0] && native->second == size[1];
  std::optional<u32> layout_format;
  u64 source_width = 0;
  u32 source_height = 0;
  if (native_output) {
    const D3D12_RESOURCE_DESC source = plane->GetDesc();
    source_width = source.Width;
    source_height = source.Height;
    if (hud_layout::active()) layout_format = static_cast<u32>(source.Format);
  }
  const detail::Drawn d =
      detail::drawn(size, blend, hdr::hdr_active(), exposure_ev(), hdr::paper_white(), aspect_viewport(size),
                    native_output, source_width, source_height, layout_format, ui_capture);
  list->SetGraphicsRoot32BitConstants(1, 3, d.constants.data(), 0);
  if (d.clear) {
    const FLOAT black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    list->ClearRenderTargetView(target, black, 0, nullptr);
  }
  list->OMSetRenderTargets(1, &target, FALSE, nullptr);
  const D3D12_VIEWPORT vp{d.viewport.top_left_x, d.viewport.top_left_y, d.viewport.width,
                          d.viewport.height,     d.viewport.min_depth,  d.viewport.max_depth};
  list->RSSetViewports(1, &vp);
  const D3D12_RECT scissor{0, 0, static_cast<LONG>(size[0]), static_cast<LONG>(size[1])};
  list->RSSetScissorRects(1, &scissor);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  list->DrawInstanced(3, 1, 0, 0);
  return true;
}

namespace detail {

std::string_view source() noexcept { return kSource; }

f32 exposure_of(f64 ev) noexcept {
  if (!std::isfinite(ev)) return 0.0f;
  // (ev as f32).clamp(-2.0, 2.0), with nothing out of f32's range converted.
  if (ev >= 2.0) return 2.0f;
  if (ev <= -2.0) return -2.0f;
  return static_cast<f32>(ev);
}

std::array<std::string, 2> exposure_figures(f32 ev) {
  return {std::format("{:+.2f}", ev), std::format("{:.2f}", std::exp2(ev))};
}

std::optional<Viewport> aspect_viewport_for(std::array<u32, 2> buf, std::array<u32, 2> win) noexcept {
  if (buf[0] == 0 || buf[1] == 0 || win[0] == 0 || win[1] == 0) return std::nullopt;
  const f32 buf_ar = static_cast<f32>(buf[0]) / static_cast<f32>(buf[1]);
  const f32 win_ar = static_cast<f32>(win[0]) / static_cast<f32>(win[1]);
  if (std::fabs(win_ar - buf_ar) / buf_ar < 0.01f) return std::nullopt;
  const f32 bw = static_cast<f32>(buf[0]);
  const f32 bh = static_cast<f32>(buf[1]);
  if (win_ar < buf_ar) {
    // A taller display (1920x1200): bars above and below.
    const f32 h = bh * (win_ar / buf_ar);
    return Viewport{0.0f, (bh - h) * 0.5f, bw, h, 0.0f, 1.0f};
  }
  // A wider display (3440x1440, 5120x1440): bars left and right.
  const f32 w = bw * (buf_ar / win_ar);
  return Viewport{(bw - w) * 0.5f, 0.0f, w, bh, 0.0f, 1.0f};
}

Drawn drawn(std::array<u32, 2> size, bool blend, bool hdr, f32 exposure, f32 paper_white, std::optional<Viewport> window,
            bool native_output, u64 source_width, u32 source_height, std::optional<u32> layout_format,
            bool ui_capture) noexcept {
  Drawn d;
  // exp2 in double, rounded once: the float overload is not correctly rounded on every
  // C runtime, and refdiff gpu-planes records the result's exact bits.
  const f32 exposure_mul = blend ? 1.0f : static_cast<f32>(std::exp2(static_cast<f64>(exposure)));
  const u32 flags = (hdr && blend ? 2u : hdr ? 1u : 0u) | (ui_capture ? 4u : 0u);
  d.constants = {std::bit_cast<u32>(exposure_mul), std::bit_cast<u32>(paper_white), flags};
  Viewport vp =
      window.value_or(Viewport{0.0f, 0.0f, static_cast<f32>(size[0]), static_cast<f32>(size[1]), 0.0f, 1.0f});
  const bool draw_layout = layout_format && hud_layout::draw_target(source_width, source_height, *layout_format);
  if (blend && native_output && !draw_layout && source_height > 0 && source_width * 9 == u64{source_height} * 16) {
    const f32 width = vp.width * (static_cast<f32>(size[1]) * 16.0f / 9.0f) / static_cast<f32>(size[0]);
    vp.top_left_x += (vp.width - width) * 0.5f;
    vp.width = width;
  }
  d.viewport = vp;
  d.clear = !blend && window.has_value();
  return d;
}

}  // namespace detail

}  // namespace larp::gpu::planes
