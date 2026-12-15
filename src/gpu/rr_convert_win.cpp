#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <expected>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include "larp/core/log.h"
#include "larp/gpu/barriers.h"
#include "larp/gpu/host.h"
#include "larp/gpu/host_list.h"
#include "larp/gpu/rr.h"

namespace larp::gpu::rr::detail {
namespace {

constexpr const char* kModule = "larp_gpu::rr";
constexpr f32 kNov = 0.5f;
constexpr f32 kUnwritten = 0.5f;
constexpr DXGI_FORMAT kGuideFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_FORMAT kHitFormat = DXGI_FORMAT_R16_FLOAT;
constexpr DXGI_FORMAT kReactiveFormat = DXGI_FORMAT_R8_UNORM;
constexpr DXGI_FORMAT kSpecMvFormat = DXGI_FORMAT_R16G16_FLOAT;
constexpr u32 kGroup = 8;
constexpr usize kPreTransPoolSize = 4;
constexpr u32 kViewsPerPass = 15;
constexpr u32 kViewRingSlots = 16;

constexpr std::string_view kHlslSource = R"hlsl(
#define RS "RootConstants(num32BitConstants=40, b0), DescriptorTable(SRV(t0, numDescriptors=9), UAV(u0, numDescriptors=6))"
cbuffer Constants : register(b0) {
    uint width;
    uint height;
    float nov;
    uint flags;
    float2 mv_scale;
    float2 inv_mv_scale;
    float near_p;
    float far_p;
    float scale_x;
    float scale_y;
    float3 right;
    float _pad0;
    float3 up;
    float _pad1;
    float3 back;
    float _pad2;
    float4 prev_m0;
    float4 prev_m1;
    float4 prev_m2;
    float4 prev_m3;
};
Texture2D<float4> albedo_in : register(t0);
Texture2D<float4> normals_in : register(t1);
Texture2D<float4> rough_in : register(t2);
Texture2D<float4> specular_in : register(t3);
Texture2D<float4> hit_in : register(t4);
Texture2D<float4> color_in : register(t5);
Texture2D<float> depth_in : register(t6);
Texture2D<float2> mv_in : register(t7);
Texture2D<float4> pre_trans_in : register(t8);
RWTexture2D<float4> albedo_out : register(u0);
RWTexture2D<float4> specular_out : register(u1);
RWTexture2D<float4> normals_out : register(u2);
RWTexture2D<float> hit_out : register(u3);
RWTexture2D<unorm float> reactive_out : register(u4);
RWTexture2D<float2> spec_mv_out : register(u5);

float3 oct24(float3 gba) {
    uint3 b = (uint3)round(saturate(gba) * 255.0);
    uint p = b.x | (b.y << 8) | (b.z << 16);
    float2 e = float2((float)(p & 0xfff), (float)((p >> 12) & 0xfff)) / 2047.5 - 1.0;
    float3 n = float3(e, 1.0 - abs(e.x) - abs(e.y));
    float t = saturate(-n.z);
    n.x -= n.x >= 0.0 ? t : -t;
    n.y -= n.y >= 0.0 ? t : -t;
    return n;
}

float3 EnvBRDFApprox2(float3 SpecularColor, float alpha, float NoV) {
    NoV = saturate(abs(NoV));
    float4 X;
    X.x = 1.f;
    X.y = NoV;
    X.z = NoV * NoV;
    X.w = NoV * X.z;
    float4 Y;
    Y.x = 1.f;
    Y.y = alpha;
    Y.z = alpha * alpha;
    Y.w = alpha * Y.z;
    float2x2 M1 = float2x2(0.99044f, -1.28514f, 1.29678f, -0.755907f);
    float3x3 M2 = float3x3(1.f, 2.92338f, 59.4188f, 20.3225f, -27.0302f, 222.592f, 121.563f, 626.13f, 316.627f);
    float2x2 M3 = float2x2(0.0365463f, 3.32707f, 9.0632f, -9.04756f);
    float3x3 M4 = float3x3(1.f, 3.59685f, -1.36772f, 9.04401f, -16.3174f, 9.22949f, 5.56589f, 19.7886f, -20.2123f);
    float bias = dot(mul(M1, X.xy), Y.xy) * rcp(dot(mul(M2, X.xyw), Y.xyw));
    float scale = dot(mul(M3, X.xy), Y.xy) * rcp(dot(mul(M4, X.xzw), Y.xyw));
    bias *= saturate(SpecularColor.g * 50);
    return mad(SpecularColor, max(0, scale), max(0, bias));
}

[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) {
        return;
    }
    float raw_hit_abs = 0.0;
    float hit_distance = 0.0;
    if ((flags & 1u) != 0u) {
        uint2 hit_size;
        hit_in.GetDimensions(hit_size.x, hit_size.y);
        if (hit_size.x > 0u && hit_size.y > 0u) {
            if (hit_size.x < width || hit_size.y < height) {
                float2 uv = ((float2)id.xy + 0.5) / float2((float)width, (float)height);
                float2 f = uv * (float2)hit_size - 0.5;
                int2 p0 = (int2)floor(f);
                float2 frac_f = saturate(f - (float2)p0);
                int2 max_p = (int2)hit_size - 1;
                int2 c00 = clamp(p0, int2(0, 0), max_p);
                int2 c10 = clamp(p0 + int2(1, 0), int2(0, 0), max_p);
                int2 c01 = clamp(p0 + int2(0, 1), int2(0, 0), max_p);
                int2 c11 = clamp(p0 + int2(1, 1), int2(0, 0), max_p);
                float s00 = hit_in[uint2((uint)c00.x, (uint)c00.y)].x;
                float s10 = hit_in[uint2((uint)c10.x, (uint)c10.y)].x;
                float s01 = hit_in[uint2((uint)c01.x, (uint)c01.y)].x;
                float s11 = hit_in[uint2((uint)c11.x, (uint)c11.y)].x;
                float w00 = (1.0 - frac_f.x) * (1.0 - frac_f.y);
                float w10 = frac_f.x * (1.0 - frac_f.y);
                float w01 = (1.0 - frac_f.x) * frac_f.y;
                float w11 = frac_f.x * frac_f.y;
                float sum_raw = 0.0;
                float sum_clamped = 0.0;
                float sum_w = 0.0;
                if (isfinite(s00) && abs(s00) > 0.0) {
                    float a = abs(s00);
                    sum_raw += a * w00;
                    sum_clamped += clamp(a, 0.0, 64.0) * w00;
                    sum_w += w00;
                }
                if (isfinite(s10) && abs(s10) > 0.0) {
                    float a = abs(s10);
                    sum_raw += a * w10;
                    sum_clamped += clamp(a, 0.0, 64.0) * w10;
                    sum_w += w10;
                }
                if (isfinite(s01) && abs(s01) > 0.0) {
                    float a = abs(s01);
                    sum_raw += a * w01;
                    sum_clamped += clamp(a, 0.0, 64.0) * w01;
                    sum_w += w01;
                }
                if (isfinite(s11) && abs(s11) > 0.0) {
                    float a = abs(s11);
                    sum_raw += a * w11;
                    sum_clamped += clamp(a, 0.0, 64.0) * w11;
                    sum_w += w11;
                }
                if (sum_w > 1e-6) {
                    raw_hit_abs = sum_raw / sum_w;
                    hit_distance = clamp(sum_clamped / sum_w, 0.0, 64.0);
                }
            } else {
                uint2 hc = min(id.xy * hit_size / uint2(width, height), hit_size - 1);
                float raw_hit = hit_in[hc].x;
                if (isfinite(raw_hit)) {
                    raw_hit_abs = abs(raw_hit);
                    hit_distance = clamp(raw_hit_abs, 0.0, 64.0);
                }
            }
        }
    }
    hit_out[id.xy] = hit_distance;
    if ((flags & 2u) != 0u) {
        float3 c = color_in[id.xy].rgb;
        float3 safe = all(isfinite(c)) ? max(c, 0.0) : float3(0.0, 0.0, 0.0);
        float luma = dot(safe, float3(0.2126, 0.7152, 0.0722));
        float react = saturate((luma - 4.0) / 12.0) * 0.85;
        if ((flags & 4u) != 0u) {
            float3 b = pre_trans_in[id.xy].rgb;
            float3 b_safe = all(isfinite(b)) ? max(b, 0.0) : float3(0.0, 0.0, 0.0);
            float3 diff = abs(safe - b_safe);
            float peak_diff = max(diff.x, max(diff.y, diff.z));
            float peak_col = max(max(safe.x, max(safe.y, safe.z)), max(b_safe.x, max(b_safe.y, b_safe.z)));
            float trans_react = saturate((peak_diff / (peak_col + 0.05) - 0.03) * 1.6);
            react = max(react, trans_react);
        }
        reactive_out[id.xy] = react;
    }
    float2 surf_mv_raw = ((flags & 8u) != 0u) ? mv_in[id.xy] : float2(0.0, 0.0);
    float4 normal_texel = normals_in[id.xy];
    float3 albedo = albedo_in[id.xy].rgb;
    float3 specular = specular_in[id.xy].rgb;
    if (!any(normal_texel.rgb) && !any(albedo) && !any(specular)) {
        albedo_out[id.xy] = float4(UNWRITTEN, UNWRITTEN, UNWRITTEN, 1.0);
        specular_out[id.xy] = float4(0.0, 0.0, 0.0, 1.0);
        normals_out[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
        spec_mv_out[id.xy] = surf_mv_raw;
        return;
    }
#if OCT24
    float3 n = oct24(normal_texel.gba);
#else
    float3 n = normal_texel.rgb;
#endif
    float length_squared = dot(n, n);
    n = length_squared > 1e-12 ? n * rsqrt(length_squared) : float3(0.0, 0.0, 1.0);
    float roughness = saturate(rough_in[id.xy][ROUGH_CHANNEL]);
#if GLOSS
    roughness = 1.0 - roughness;
#endif
#if SPECULAR == 2
    float3 x2 = specular * specular;
    specular = x2 * (2.0 - x2);
#endif
    float n_dot_v = nov;
    float3 ray_unnorm = float3(0.0, 0.0, -1.0);
    float3 ray_dir = float3(0.0, 0.0, -1.0);
    if ((flags & 16u) != 0u) {
        float2 ndc = float2(((float)id.x + 0.5) / width * 2.0 - 1.0, 1.0 - ((float)id.y + 0.5) / height * 2.0);
        ray_unnorm = ndc.x / scale_x * right + ndc.y / scale_y * up - back;
        ray_dir = normalize(ray_unnorm);
        n_dot_v = dot(n, -ray_dir);
    }
#if SPECULAR != 0
    specular = EnvBRDFApprox2(specular, roughness * roughness, n_dot_v);
#endif
    float2 spec_mv_raw = surf_mv_raw;
    if ((flags & 8u) != 0u && (flags & 16u) != 0u && (flags & 64u) != 0u &&
        raw_hit_abs > 0.001 && roughness < 0.55) {
        float d_hw = depth_in[id.xy];
        float rz = ((flags & 32u) != 0u) ? d_hw : (1.0 - d_hw);
        if (rz > 1e-6 && isfinite(rz)) {
            float z_lin = (near_p * far_p) / (near_p + rz * (far_p - near_p));
            float3 rel_pos = z_lin * ray_unnorm;
            float4 prev_surf_clip = rel_pos.x * prev_m0 + rel_pos.y * prev_m1 + rel_pos.z * prev_m2 + prev_m3;
            float4 prev_virt_clip;
            if (raw_hit_abs >= 9000.0) {
                prev_virt_clip = ray_dir.x * prev_m0 + ray_dir.y * prev_m1 + ray_dir.z * prev_m2;
            } else {
                float3 rel_virt = rel_pos + ray_dir * hit_distance;
                prev_virt_clip = rel_virt.x * prev_m0 + rel_virt.y * prev_m1 + rel_virt.z * prev_m2 + prev_m3;
            }
            if (prev_surf_clip.w > 1e-4 && prev_virt_clip.w > 1e-4) {
                float2 prev_surf_ndc = prev_surf_clip.xy / prev_surf_clip.w;
                float2 prev_surf_px = float2(
                    (prev_surf_ndc.x * 0.5 + 0.5) * (float)width,
                    (0.5 - prev_surf_ndc.y * 0.5) * (float)height
                );
                float2 prev_virt_ndc = prev_virt_clip.xy / prev_virt_clip.w;
                float2 prev_virt_px = float2(
                    (prev_virt_ndc.x * 0.5 + 0.5) * (float)width,
                    (0.5 - prev_virt_ndc.y * 0.5) * (float)height
                );
                float2 surf_mv_px = surf_mv_raw * mv_scale;
                float2 parallax_px = prev_virt_px - prev_surf_px;
                float max_delta = (float)width * 0.35;
                if (all(isfinite(parallax_px)) && dot(parallax_px, parallax_px) <= max_delta * max_delta) {
                    float spec_w = saturate((0.55 - roughness) / 0.25);
                    spec_mv_raw = (surf_mv_px + parallax_px * spec_w) * inv_mv_scale;
                }
            }
        }
    }
    albedo_out[id.xy] = float4(albedo, 1.0);
    specular_out[id.xy] = float4(specular, 1.0);
    normals_out[id.xy] = float4(n, roughness);
    spec_mv_out[id.xy] = spec_mv_raw;
}
)hlsl";

using CompileFn = HRESULT(WINAPI*)(const void* data, SIZE_T size, const char* name, const void* defines, void* include,
                                   const char* entry, const char* target, UINT flags1, UINT flags2, ID3DBlob** code,
                                   ID3DBlob** errors);

CompileFn compiler() noexcept {
  static const CompileFn fn = []() noexcept -> CompileFn {
    const HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
    return m != nullptr ? reinterpret_cast<CompileFn>(reinterpret_cast<void*>(GetProcAddress(m, "D3DCompile")))
                        : nullptr;
  }();
  return fn;
}

std::expected<std::vector<u8>, std::string> compile_cs(std::string_view source) {
  const CompileFn fn = compiler();
  if (fn == nullptr) return std::unexpected(std::string("d3dcompiler_47.dll D3DCompile unavailable"));
  ID3DBlob* code = nullptr;
  ID3DBlob* errors = nullptr;
  const HRESULT hr = fn(source.data(), source.size(), "larp_rr_convert", nullptr, nullptr, "main", "cs_5_1", 0, 0,
                        &code, &errors);
  if (FAILED(hr)) {
    std::string msg;
    if (errors != nullptr) {
      msg.assign(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize());
      errors->Release();
    }
    if (code != nullptr) code->Release();
    return std::unexpected(std::format("HLSL compile ({:#010x}): {}", static_cast<u32>(hr), msg));
  }
  if (errors != nullptr) errors->Release();
  if (code == nullptr) return std::unexpected(std::string("HLSL compile returned empty blob"));
  const auto* bytes = static_cast<const u8*>(code->GetBufferPointer());
  std::vector<u8> out(bytes, bytes + code->GetBufferSize());
  code->Release();
  return out;
}

struct Made {
  Kinds kinds{};
  ID3D12RootSignature* root = nullptr;
  ID3D12PipelineState* pso = nullptr;
  ID3D12DescriptorHeap* views = nullptr;
  D3D12_CPU_DESCRIPTOR_HANDLE cpu_start{};
  D3D12_GPU_DESCRIPTOR_HANDLE gpu_start{};
  usize view_step = 0;
};

std::atomic<u32> g_view_slot{0};

std::expected<const Made*, std::string> get_made(ID3D12Device* device, Kinds kinds) {
  static std::mutex mu;
  static std::optional<std::expected<Made, std::string>> cached;
  std::lock_guard lock(mu);
  if (!cached) {
    const std::string source = std::format(
        "#define OCT24 {}\n#define ROUGH_CHANNEL {}\n#define GLOSS {}\n#define SPECULAR {}\n#define UNWRITTEN "
        "{:.1f}\n{}",
        kinds.oct24 ? 1u : 0u, kinds.rough_channel, kinds.gloss ? 1u : 0u, kinds.specular, kUnwritten, kHlslSource);
    auto code = compile_cs(source);
    if (!code) {
      LARP_LOG(Warn, kModule, "Ray Reconstruction: conversion pass failed", log_arg("why", code.error()));
      cached = std::unexpected(code.error());
    } else {
      ID3D12RootSignature* root = nullptr;
      HRESULT hr = device->CreateRootSignature(0, code->data(), code->size(), IID_PPV_ARGS(&root));
      if (FAILED(hr) || root == nullptr) {
        const std::string err = std::format("CreateRootSignature ({:#010x})", static_cast<u32>(hr));
        LARP_LOG(Warn, kModule, "Ray Reconstruction: conversion pass failed", log_arg("why", err));
        cached = std::unexpected(err);
      } else {
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root;
        desc.CS = D3D12_SHADER_BYTECODE{code->data(), code->size()};
        ID3D12PipelineState* pso = nullptr;
        hr = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso));
        if (FAILED(hr) || pso == nullptr) {
          root->Release();
          const std::string err = std::format("CreateComputePipelineState ({:#010x})", static_cast<u32>(hr));
          LARP_LOG(Warn, kModule, "Ray Reconstruction: conversion pass failed", log_arg("why", err));
          cached = std::unexpected(err);
        } else {
          D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
          heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
          heap_desc.NumDescriptors = kViewsPerPass * kViewRingSlots;
          heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
          ID3D12DescriptorHeap* views = nullptr;
          hr = device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&views));
          if (FAILED(hr) || views == nullptr) {
            pso->Release();
            root->Release();
            const std::string err = std::format("CreateDescriptorHeap ({:#010x})", static_cast<u32>(hr));
            LARP_LOG(Warn, kModule, "Ray Reconstruction: conversion pass failed", log_arg("why", err));
            cached = std::unexpected(err);
          } else {
            const usize step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            LARP_LOG(Info, kModule, "Ray Reconstruction: G-buffer conversion pass ready");
            cached = Made{
                kinds,
                root,
                pso,
                views,
                views->GetCPUDescriptorHandleForHeapStart(),
                views->GetGPUDescriptorHandleForHeapStart(),
                step,
            };
          }
        }
      }
    }
  }
  if (!*cached) return std::unexpected(cached->error());
  if ((*cached)->kinds != kinds) {
    return std::unexpected(std::string("RR conversion shader compiled for different G-buffer kinds"));
  }
  return &**cached;
}

struct Targets {
  std::array<u32, 2> size{};
  std::array<ID3D12Resource*, 6> textures{};
};

std::mutex g_targets_mu;
std::optional<Targets> g_targets;

struct PreTransPool {
  std::array<u32, 2> size{};
  std::array<ID3D12Resource*, kPreTransPoolSize> textures{};
};

std::mutex g_pre_trans_pool_mu;
std::optional<PreTransPool> g_pre_trans_pool;
std::atomic<u32> g_pre_trans_next{0};

std::expected<ID3D12Resource*, std::string> create_texture(ID3D12Device* device, std::array<u32, 2> size,
                                                           DXGI_FORMAT fmt, bool allow_uav) {
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = size[0];
  desc.Height = size[1];
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.Format = fmt;
  desc.SampleDesc = {1, 0};
  desc.Flags = allow_uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;

  ID3D12Resource* res = nullptr;
  const HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                     D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, nullptr,
                                                     IID_PPV_ARGS(&res));
  if (FAILED(hr) || res == nullptr) {
    return std::unexpected(std::format("CreateCommittedResource ({:#010x})", static_cast<u32>(hr)));
  }
  return res;
}

std::expected<std::array<ID3D12Resource*, 6>, std::string> get_targets(ID3D12Device* device,
                                                                       std::array<u32, 2> size) {
  std::lock_guard lock(g_targets_mu);
  if (g_targets && g_targets->size == size) return g_targets->textures;

  std::array<ID3D12Resource*, 6> made{};
  const std::array<DXGI_FORMAT, 6> fmts = {
      kGuideFormat, kGuideFormat, kGuideFormat, kHitFormat, kReactiveFormat, kSpecMvFormat,
  };
  for (usize i = 0; i < 6; ++i) {
    auto tex = create_texture(device, size, fmts[i], true);
    if (!tex) {
      for (usize j = 0; j < i; ++j) made[j]->Release();
      return std::unexpected(std::format("failed creating {}x{} RR guide textures: {}", size[0], size[1], tex.error()));
    }
    made[i] = *tex;
  }

  if (g_targets) {
    for (ID3D12Resource* old : g_targets->textures) {
      if (old != nullptr) old->Release();
    }
  }
  g_targets = Targets{size, made};
  LARP_LOG(Info, kModule, "Ray Reconstruction: created 3x RGBA16F + R16F + R8_UNORM + RG16F guide textures",
           log_arg("size", std::format("{}x{}", size[0], size[1])));
  return made;
}

ID3D12Resource* acquire_pre_trans_texture(ID3D12Device* device, std::array<u32, 2> size) {
  std::lock_guard lock(g_pre_trans_pool_mu);
  if (!g_pre_trans_pool || g_pre_trans_pool->size != size) {
    std::array<ID3D12Resource*, kPreTransPoolSize> made{};
    for (usize i = 0; i < kPreTransPoolSize; ++i) {
      auto tex = create_texture(device, size, kGuideFormat, false);
      if (!tex) {
        for (usize j = 0; j < i; ++j) made[j]->Release();
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true, std::memory_order_relaxed)) {
          LARP_LOG(Warn, kModule, "Ray Reconstruction: ColorBeforeTransparency allocation failed",
                   log_arg("why", tex.error()));
        }
        return nullptr;
      }
      made[i] = *tex;
    }
    if (g_pre_trans_pool) {
      for (ID3D12Resource* old : g_pre_trans_pool->textures) {
        if (old != nullptr) old->Release();
      }
    }
    g_pre_trans_pool = PreTransPool{size, made};
  }
  const u32 idx = g_pre_trans_next.fetch_add(1, std::memory_order_relaxed) % static_cast<u32>(kPreTransPoolSize);
  ID3D12Resource* const tex = g_pre_trans_pool->textures[idx];
  if (tex != nullptr) tex->AddRef();
  return tex;
}

std::optional<DXGI_FORMAT> depth_srv_format(DXGI_FORMAT fmt) noexcept {
  switch (fmt) {
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM: return DXGI_FORMAT_R16_UNORM;
    default: return std::nullopt;
  }
}

DXGI_FORMAT mv_srv_format(DXGI_FORMAT fmt) noexcept {
  switch (fmt) {
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    default: return fmt;
  }
}

DXGI_FORMAT color_srv_format(DXGI_FORMAT fmt) noexcept {
  switch (fmt) {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return fmt;
  }
}

D3D12_GPU_DESCRIPTOR_HANDLE write_views(ID3D12Device* device, const Made& made, const ConvertParams& params,
                                        std::optional<DXGI_FORMAT> depth_fmt,
                                        const std::array<ID3D12Resource*, 6>& outputs) {
  const u32 slot = g_view_slot.fetch_add(1, std::memory_order_relaxed) % kViewRingSlots;
  const usize base = static_cast<usize>(slot) * kViewsPerPass;
  const auto at = [&](usize i) { return D3D12_CPU_DESCRIPTOR_HANDLE{made.cpu_start.ptr + (base + i) * made.view_step}; };

  const auto make_srv = [](DXGI_FORMAT fmt) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = fmt;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1;
    return d;
  };

  const D3D12_SHADER_RESOURCE_VIEW_DESC null_srv = make_srv(DXGI_FORMAT_R8G8B8A8_UNORM);

  for (usize i = 0; i < 4; ++i) {
    const D3D12_SHADER_RESOURCE_VIEW_DESC d = make_srv(static_cast<DXGI_FORMAT>(convert_view_format(params.inputs[i])));
    device->CreateShaderResourceView(params.inputs[i].texture, &d, at(i));
  }

  if (params.hit != nullptr) {
    const DXGI_FORMAT hit_fmt = params.hit->GetDesc().Format;
    const DXGI_FORMAT hit_srv =
        hit_fmt == DXGI_FORMAT_R32_TYPELESS            ? DXGI_FORMAT_R32_FLOAT
        : hit_fmt == DXGI_FORMAT_R16_TYPELESS          ? DXGI_FORMAT_R16_FLOAT
        : hit_fmt == DXGI_FORMAT_R16G16B16A16_TYPELESS ? DXGI_FORMAT_R16G16B16A16_FLOAT
                                                       : hit_fmt;
    const D3D12_SHADER_RESOURCE_VIEW_DESC d = make_srv(hit_srv);
    device->CreateShaderResourceView(params.hit, &d, at(4));
  } else {
    device->CreateShaderResourceView(nullptr, &null_srv, at(4));
  }

  if (params.color != nullptr) {
    const D3D12_SHADER_RESOURCE_VIEW_DESC d = make_srv(color_srv_format(params.color->GetDesc().Format));
    device->CreateShaderResourceView(params.color, &d, at(5));
  } else {
    device->CreateShaderResourceView(nullptr, &null_srv, at(5));
  }

  if (depth_fmt && params.depth != nullptr) {
    const D3D12_SHADER_RESOURCE_VIEW_DESC d = make_srv(*depth_fmt);
    device->CreateShaderResourceView(params.depth, &d, at(6));
  } else {
    device->CreateShaderResourceView(nullptr, &null_srv, at(6));
  }

  if (params.vectors != nullptr) {
    const D3D12_SHADER_RESOURCE_VIEW_DESC d = make_srv(mv_srv_format(params.vectors->GetDesc().Format));
    device->CreateShaderResourceView(params.vectors, &d, at(7));
  } else {
    device->CreateShaderResourceView(nullptr, &null_srv, at(7));
  }

  if (params.pre_trans != nullptr) {
    const D3D12_SHADER_RESOURCE_VIEW_DESC d = make_srv(kGuideFormat);
    device->CreateShaderResourceView(params.pre_trans, &d, at(8));
  } else {
    device->CreateShaderResourceView(nullptr, &null_srv, at(8));
  }

  constexpr std::array<DXGI_FORMAT, 6> kUavFmts = {
      kGuideFormat, kGuideFormat, kGuideFormat, kHitFormat, kReactiveFormat, kSpecMvFormat,
  };
  for (usize i = 0; i < 6; ++i) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = kUavFmts[i];
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(outputs[i], nullptr, &uav, at(9 + i));
  }
  return D3D12_GPU_DESCRIPTOR_HANDLE{made.gpu_start.ptr + static_cast<u64>(base) * made.view_step};
}

std::array<u32, 40> make_constants(const ConvertParams& params, bool has_depth) noexcept {
  const bool has_camera = params.view && params.view->scale[0] > 0.0f && params.view->scale[1] > 0.0f;
  const bool has_hit = params.hit != nullptr;
  const bool has_reactive = params.want_reactive && params.color != nullptr;
  const bool has_pre_trans = params.pre_trans != nullptr && params.color != nullptr;
  const bool has_spec_mv =
      params.want_spec_mv && has_hit && has_camera && has_depth && params.vectors != nullptr && params.has_prev_clip;

  const u32 flags = (has_hit ? 1u : 0u) | (has_reactive ? 2u : 0u) | (has_pre_trans ? 4u : 0u) |
                    (has_spec_mv ? 8u : 0u) | (has_camera ? 16u : 0u) | (params.depth_inverted ? 32u : 0u) |
                    (has_depth ? 64u : 0u);

  const f32 sx = (std::isfinite(params.mv_scale[0]) && params.mv_scale[0] != 0.0f) ? params.mv_scale[0] : 1.0f;
  const f32 sy = (std::isfinite(params.mv_scale[1]) && params.mv_scale[1] != 0.0f) ? params.mv_scale[1] : 1.0f;
  const f32 p_min = std::min(params.planes[0], params.planes[1]);
  const f32 p_max = std::max(params.planes[0], params.planes[1]);
  const f32 near_p = (std::isfinite(p_min) && p_min > 0.0f) ? p_min : 0.1f;
  const f32 far_p = (std::isfinite(p_max) && p_max > near_p) ? p_max : 10000.0f;

  std::array<u32, 40> words{};
  words[0] = params.render[0];
  words[1] = params.render[1];
  words[2] = std::bit_cast<u32>(kNov);
  words[3] = flags;
  words[4] = std::bit_cast<u32>(sx);
  words[5] = std::bit_cast<u32>(sy);
  words[6] = std::bit_cast<u32>(1.0f / sx);
  words[7] = std::bit_cast<u32>(1.0f / sy);
  words[8] = std::bit_cast<u32>(near_p);
  words[9] = std::bit_cast<u32>(far_p);

  if (has_camera) {
    words[10] = std::bit_cast<u32>(params.view->scale[0]);
    words[11] = std::bit_cast<u32>(params.view->scale[1]);
    for (usize row = 0; row < 3; ++row) {
      words[12 + row * 4] = std::bit_cast<u32>(params.view->view_to_world[row][0]);
      words[13 + row * 4] = std::bit_cast<u32>(params.view->view_to_world[row][1]);
      words[14 + row * 4] = std::bit_cast<u32>(params.view->view_to_world[row][2]);
    }
  } else {
    words[10] = std::bit_cast<u32>(1.0f);
    words[11] = std::bit_cast<u32>(1.0f);
  }

  if (has_spec_mv) {
    for (usize row = 0; row < 4; ++row) {
      for (usize col = 0; col < 4; ++col) {
        words[24 + row * 4 + col] = std::bit_cast<u32>(params.prev_clip[row][col]);
      }
    }
  }
  return words;
}

}  // namespace

u32 resource_format(ID3D12Resource* texture) noexcept {
  if (texture == nullptr) return 0;
  return static_cast<u32>(texture->GetDesc().Format);
}

std::array<u64, 2> resource_size(ID3D12Resource* texture) noexcept {
  if (texture == nullptr) return {0, 0};
  const D3D12_RESOURCE_DESC d = texture->GetDesc();
  return {d.Width, d.Height};
}

u32 convert_view_format(const ConvertInput& input) noexcept {
  const u32 own = resource_format(input.texture);
  return is_typeless(own) ? input.view_format : own;
}

ID3D12Resource* copy_before_transparency(const list::HostList& list, ID3D12Resource* color_tex,
                                         ID3D12Resource* depth_tex, u32 color_layout) {
  if (list.list == nullptr || color_tex == nullptr || depth_tex == nullptr) return nullptr;
  const D3D12_RESOURCE_DESC cd = color_tex->GetDesc();
  const D3D12_RESOURCE_DESC dd = depth_tex->GetDesc();
  if (cd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || cd.Format != kGuideFormat || cd.DepthOrArraySize != 1 ||
      cd.MipLevels != 1 || cd.SampleDesc.Count != 1 || cd.Width == 0 || cd.Height == 0 || cd.Width != dd.Width ||
      cd.Height != dd.Height || cd.Width > 0xFFFF'FFFFull) {
    return nullptr;
  }

  host::Host* const host = host::host();
  if (host == nullptr || host->device == nullptr) return nullptr;

  const std::array<u32, 2> size{static_cast<u32>(cd.Width), cd.Height};
  ID3D12Resource* const snap = acquire_pre_trans_texture(host->device, size);
  if (snap == nullptr) return nullptr;

  D3D12_RESOURCE_BARRIER to_copy{};
  to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  to_copy.Transition.pResource = snap;
  to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
  to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;

  D3D12_RESOURCE_BARRIER to_srv = to_copy;
  to_srv.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
  to_srv.Transition.StateAfter = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;

  const auto [color_to, color_back] =
      barriers::around(color_tex, barriers::kWhole, color_layout, barriers::kAccessCopySource);
  list.list->ResourceBarrier(1, &to_copy);
  barriers::record_textures(list.list, std::span<const barriers::Texture>(&color_to, 1));
  list.list->CopyResource(snap, color_tex);
  barriers::record_textures(list.list, std::span<const barriers::Texture>(&color_back, 1));
  list.list->ResourceBarrier(1, &to_srv);

  list.keep_resource(snap);
  list.keep_resource(color_tex);
  return snap;
}

std::expected<std::array<ID3D12Resource*, 6>, std::string> convert_record(const list::HostList& list,
                                                                          const ConvertParams& params) {
  host::Host* const host = host::host();
  if (host == nullptr || host->device == nullptr) return std::unexpected(std::string("host device unavailable"));

  const auto made = get_made(host->device, params.kinds);
  if (!made) return std::unexpected(made.error());

  const auto outputs = get_targets(host->device, params.render);
  if (!outputs) return std::unexpected(outputs.error());

  const std::optional<DXGI_FORMAT> depth_fmt =
      params.depth != nullptr ? depth_srv_format(params.depth->GetDesc().Format) : std::nullopt;

  const D3D12_GPU_DESCRIPTOR_HANDLE gpu_views = write_views(host->device, **made, params, depth_fmt, *outputs);
  const std::array<u32, 40> words = make_constants(params, depth_fmt.has_value());
  for (ID3D12Resource* tex : *outputs) list.keep_resource(tex);
  list.keep((*made)->views);

  std::array<D3D12_RESOURCE_BARRIER, 6> to_uav{};
  std::array<D3D12_RESOURCE_BARRIER, 6> to_srv{};
  for (usize i = 0; i < 6; ++i) {
    to_uav[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_uav[i].Transition.pResource = (*outputs)[i];
    to_uav[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_uav[i].Transition.StateBefore = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    to_uav[i].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    to_srv[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_srv[i].Transition.pResource = (*outputs)[i];
    to_srv[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_srv[i].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    to_srv[i].Transition.StateAfter = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
  }

  list.list->ResourceBarrier(static_cast<u32>(to_uav.size()), to_uav.data());
  ID3D12DescriptorHeap* heaps[1] = {(*made)->views};
  list.list->SetDescriptorHeaps(1, heaps);
  list.list->SetComputeRootSignature((*made)->root);
  list.list->SetPipelineState((*made)->pso);
  list.list->SetComputeRoot32BitConstants(0, 40, words.data(), 0);
  list.list->SetComputeRootDescriptorTable(1, gpu_views);
  const u32 gx = (params.render[0] + kGroup - 1) / kGroup;
  const u32 gy = (params.render[1] + kGroup - 1) / kGroup;
  list.list->Dispatch(gx, gy, 1);
  list.list->ResourceBarrier(static_cast<u32>(to_srv.size()), to_srv.data());

  return *outputs;
}

void release_resource(ID3D12Resource* res) noexcept {
  if (res != nullptr) res->Release();
}

void release_targets() noexcept {
  std::lock_guard lock(g_targets_mu);
  if (!g_targets) return;
  for (ID3D12Resource* tex : g_targets->textures) {
    if (tex != nullptr) tex->Release();
  }
  g_targets.reset();
}

void release_pre_trans() noexcept {
  std::lock_guard lock(g_pre_trans_pool_mu);
  if (!g_pre_trans_pool) return;
  for (ID3D12Resource* tex : g_pre_trans_pool->textures) {
    if (tex != nullptr) tex->Release();
  }
  g_pre_trans_pool.reset();
}

}  // namespace larp::gpu::rr::detail
