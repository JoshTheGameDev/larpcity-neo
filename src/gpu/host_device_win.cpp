// host_device.h's calls to Windows: the windows crate's error texts (FormatMessageW, the thread's error info,
// RoOriginateErrorW) and the real D3D12/DXGI calls of DeviceCalls.
#include "larp/gpu/host_device.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <oaidl.h>
#include <psapi.h>
#include <restrictederrorinfo.h>

#include <chrono>
#include <format>
#include <mutex>

#include "larp/gpu/allocators.h"
#include "larp/gpu/mfg.h"
#include "larp/gpu/perf_flags.h"

namespace larp::gpu::host {

namespace {

// A BSTR's text, made as from_utf16_lossy(wide_trim_end(..)) does.
std::string bstr_text(BSTR text) {
  if (text == nullptr) return {};
  return utf16_lossy_trimmed(std::span<const u16>(reinterpret_cast<const u16*>(text), SysStringLen(text)));
}

// error_info::message: the restricted details, else their fallback (each taken whole, trimmed at the end), else
// IErrorInfo's description.
std::string info_message(IErrorInfo* info) {
  BSTR message = nullptr;
  IRestrictedErrorInfo* restricted = nullptr;
  if (SUCCEEDED(info->QueryInterface(__uuidof(IRestrictedErrorInfo), reinterpret_cast<void**>(&restricted))) &&
      restricted != nullptr) {
    BSTR fallback = nullptr, sid = nullptr;
    HRESULT code = 0;
    (void)restricted->GetErrorDetails(&fallback, &code, &message, &sid);
    if (SysStringLen(message) == 0) {
      SysFreeString(message);
      message = fallback;
    } else {
      SysFreeString(fallback);
    }
    SysFreeString(sid);
    restricted->Release();
  }
  if (SysStringLen(message) == 0) {
    SysFreeString(message);
    message = nullptr;
    (void)info->GetDescription(&message);
  }
  std::string text = bstr_text(message);
  SysFreeString(message);
  return text;
}

using RoOriginate = BOOL(WINAPI*)(HRESULT, UINT, PCWSTR);

void originate(i32 code, std::string_view message) {
  static const RoOriginate ro = [] {
    const HMODULE combase = LoadLibraryExW(L"combase.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return combase == nullptr ? RoOriginate{nullptr}
                              : reinterpret_cast<RoOriginate>(reinterpret_cast<void*>(GetProcAddress(combase, "RoOriginateErrorW")));
  }();
  if (ro == nullptr) return;
  std::wstring wide;
  const int n = MultiByteToWideChar(CP_UTF8, 0, message.data(), static_cast<int>(message.size()), nullptr, 0);
  wide.resize(static_cast<usize>(n));
  MultiByteToWideChar(CP_UTF8, 0, message.data(), static_cast<int>(message.size()), wide.data(), n);
  (void)ro(code, static_cast<UINT>(wide.size()), wide.data());
}

// dxgi.dll's and d3d12.dll's entries, from System32 (the host's, as the other host calls take them).
template <class F>
F system_entry(const wchar_t* dll, const char* name) {
  const HMODULE module = LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  return module == nullptr ? nullptr : reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(module, name)));
}

DeviceMemory real_device_memory() {
  DeviceMemory out;
  using namespace std::chrono;
  out.time_us = static_cast<u64>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());

  // EX2 also on SDK targets that only declare EX. Older runtimes may
  // accept the larger size but fill only the original fields.
  struct Counters {
    PROCESS_MEMORY_COUNTERS_EX process{};
    SIZE_T private_ws = ~SIZE_T{0};
    ULONG64 shared_commit = ~ULONG64{0};
  } counters;
  // psapi.h guards EX2 at a different target level in each Windows SDK; MinGW-w64's has no EX2.
#if defined(NTDDI_WIN10_VB) && defined(WDK_NTDDI_VERSION) && NTDDI_VERSION >= WDK_NTDDI_VERSION && !defined(__MINGW32__)
  static_assert(sizeof(Counters) == sizeof(PROCESS_MEMORY_COUNTERS_EX2));
  static_assert(offsetof(Counters, private_ws) == offsetof(PROCESS_MEMORY_COUNTERS_EX2, PrivateWorkingSetSize));
  static_assert(offsetof(Counters, shared_commit) == offsetof(PROCESS_MEMORY_COUNTERS_EX2, SharedCommitUsage));
#endif
  const auto sample = [&](DWORD size) {
    counters.process.cb = size;
    auto* out_counters = reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters);
    return K32GetProcessMemoryInfo(GetCurrentProcess(), out_counters, size) != 0;
  };
  const bool extended = sample(sizeof counters);
  if (extended || sample(sizeof counters.process)) {
    out.working_set = counters.process.WorkingSetSize;
    out.private_bytes = counters.process.PrivateUsage;
    if (extended && counters.private_ws != 0 && counters.private_ws != ~SIZE_T{0}) {
      out.private_working_set = counters.private_ws;
      if (counters.shared_commit != ~ULONG64{0}) out.shared_commit = counters.shared_commit;
    }
  }

  PERFORMANCE_INFORMATION info{};
  info.cb = sizeof info;
  if (K32GetPerformanceInfo(&info, sizeof info) && info.PageSize != 0) {
    const auto bytes = [&](u64 pages) -> std::optional<u64> {
      if (pages > ~u64{0} / info.PageSize) return std::nullopt;
      return pages * info.PageSize;
    };
    out.available = bytes(info.PhysicalAvailable);
    if (info.CommitLimit != 0) {
      out.commit_total = bytes(info.CommitTotal);
      out.commit_limit = bytes(info.CommitLimit);
    }
  }
  return out;
}

void* real_factory6() {
  using Create = HRESULT(WINAPI*)(UINT, REFIID, void**);
  static const Create create = system_entry<Create>(L"dxgi.dll", "CreateDXGIFactory2");
  IDXGIFactory6* factory = nullptr;
  const HRESULT hr = create == nullptr ? HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND)
                                       : create(0, __uuidof(IDXGIFactory6), reinterpret_cast<void**>(&factory));
  if (FAILED(hr)) {
    (void)error_from_thread(hr);
    return nullptr;
  }
  return factory;
}

void* real_enum_adapter(void* factory, u32 idx, i32 preference) {
  IDXGIAdapter1* adapter = nullptr;
  const HRESULT hr = static_cast<IDXGIFactory6*>(factory)->EnumAdapterByGpuPreference(
      idx, static_cast<DXGI_GPU_PREFERENCE>(preference), __uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&adapter));
  if (FAILED(hr)) {
    (void)error_from_thread(hr);
    return nullptr;
  }
  return adapter;
}

bool real_adapter_desc(void* adapter, AdapterInfo* out) {
  DXGI_ADAPTER_DESC1 d{};
  const HRESULT hr = static_cast<IDXGIAdapter1*>(adapter)->GetDesc1(&d);
  if (FAILED(hr)) {
    (void)error_from_thread(hr);
    return false;
  }
  for (usize i = 0; i < out->description.size(); ++i) out->description[i] = static_cast<u16>(d.Description[i]);
  out->vendor = d.VendorId;
  out->dedicated = d.DedicatedVideoMemory;
  out->luid = Luid{d.AdapterLuid.LowPart, d.AdapterLuid.HighPart};
  out->flags = d.Flags;
  return true;
}

void maybe_enable_experimental_features() {
  static std::once_flag once;
  std::call_once(once, [] {
    wchar_t value[16]{};
    const DWORD n = GetEnvironmentVariableW(L"LARP_AGILITY_EXPERIMENTAL", value, 16);
    if (n == 0 || n >= 16) return;
    std::string utf8(n, '\0');
    for (DWORD i = 0; i < n; ++i) utf8[i] = value[i] < 0x80 ? static_cast<char>(value[i]) : '?';
    if (!perf_flags::opted_in(utf8)) return;
#ifdef DIRECT3D_PREVIEW_BUILD
    using EnableFn = HRESULT(WINAPI*)(UINT, const IID*, void*, UINT*);
    static const EnableFn enable =
        system_entry<EnableFn>(L"d3d12.dll", "D3D12EnableExperimentalFeatures");
    if (enable == nullptr) {
      log_text(Level::Warn, "larp_gpu::host",
               "agility experimental features: D3D12EnableExperimentalFeatures not found in d3d12.dll");
      return;
    }
    const IID features[] = {D3D12ExperimentalShaderModels, D3D12RaytracingPreview};
    const HRESULT hr = enable(static_cast<UINT>(std::size(features)), features, nullptr, nullptr);
    log_text(SUCCEEDED(hr) ? Level::Info : Level::Warn, "larp_gpu::host",
             std::format("agility experimental features (LARP_AGILITY_EXPERIMENTAL=1): hr={}",
                         hresult_text(static_cast<i32>(hr))));
    if (FAILED(hr)) {
      const std::pair<const char*, IID> single[] = {
          {"D3D12ExperimentalShaderModels", D3D12ExperimentalShaderModels},
          {"D3D12RaytracingPreview", D3D12RaytracingPreview},
      };
      for (const auto& [label, guid] : single) {
        const HRESULT single_hr = enable(1, &guid, nullptr, nullptr);
        log_text(SUCCEEDED(single_hr) ? Level::Info : Level::Warn, "larp_gpu::host",
                 std::format("agility experimental feature {}: hr={}", label,
                             hresult_text(static_cast<i32>(single_hr))));
      }
    }
#else
    log_text(Level::Warn, "larp_gpu::host",
             "agility experimental features: built without preview SDK headers");
#endif
  });
}

i32 real_create_device(void* adapter, u32 level, ID3D12Device** device) {
  maybe_enable_experimental_features();
  static const PFN_D3D12_CREATE_DEVICE create = system_entry<PFN_D3D12_CREATE_DEVICE>(L"d3d12.dll", "D3D12CreateDevice");
  if (create == nullptr) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
  return create(static_cast<IUnknown*>(adapter), static_cast<D3D_FEATURE_LEVEL>(level), __uuidof(ID3D12Device),
                reinterpret_cast<void**>(device));
}

i32 real_check_feature(ID3D12Device* device, Feature feature, Features* io) {
  switch (feature) {
    case Feature::Options1: {
      D3D12_FEATURE_DATA_D3D12_OPTIONS1 o{};
      const HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o, sizeof o);
      io->wave_min = o.WaveLaneCountMin;
      io->wave_max = o.WaveLaneCountMax;
      return hr;
    }
    case Feature::Options2: {
      D3D12_FEATURE_DATA_D3D12_OPTIONS2 o{};
      const HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &o, sizeof o);
      io->depth_bounds = o.DepthBoundsTestSupported != FALSE;
      return hr;
    }
    case Feature::Options3: {
      D3D12_FEATURE_DATA_D3D12_OPTIONS3 o{};
      const HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &o, sizeof o);
      io->barycentrics = o.BarycentricsSupported != FALSE;
      return hr;
    }
    case Feature::Options7: {
      D3D12_FEATURE_DATA_D3D12_OPTIONS7 o{};
      const HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &o, sizeof o);
      io->mesh_tier = static_cast<i32>(o.MeshShaderTier);
      return hr;
    }
    case Feature::ShaderModel: {
      D3D12_FEATURE_DATA_SHADER_MODEL o{static_cast<D3D_SHADER_MODEL>(io->shader_model)};
      const HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &o, sizeof o);
      io->shader_model = static_cast<i32>(o.HighestShaderModel);
      return hr;
    }
    case Feature::Options5: {
      D3D12_FEATURE_DATA_D3D12_OPTIONS5 o{};
      const HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o, sizeof o);
      io->raytracing_tier = static_cast<i32>(o.RaytracingTier);
      return hr;
    }
    case Feature::Options12: {
      D3D12_FEATURE_DATA_D3D12_OPTIONS12 o{};
      const HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &o, sizeof o);
      io->enhanced_barriers = o.EnhancedBarriersSupported != FALSE;
      io->relaxed_casting = o.RelaxedFormatCastingSupported != FALSE;
      return hr;
    }
    case Feature::UavOfDepthStencil: {
      struct UavOfDepthStencilData {
        BOOL supported = FALSE;
        BOOL d32s8_interleaved = FALSE;
      } o{};
#ifdef DIRECT3D_PREVIEW_BUILD
      D3D12_FEATURE_DATA_D3D12_OPTIONS_PREVIEW preview{};
      HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS_PREVIEW, &preview, sizeof preview);
      if (SUCCEEDED(hr)) {
        io->depth_stencil_uav = preview.UAVOfDepthStencilSupported != FALSE;
        io->d32s8_interleaved = preview.D32S8Interleaved != FALSE;
        return hr;
      }
      hr = device->CheckFeatureSupport(static_cast<D3D12_FEATURE>(81), &o, sizeof o);
      if (SUCCEEDED(hr)) {
        io->depth_stencil_uav = o.supported != FALSE;
        io->d32s8_interleaved = o.d32s8_interleaved != FALSE;
      }
      return hr;
#else
      const HRESULT hr = device->CheckFeatureSupport(static_cast<D3D12_FEATURE>(81), &o, sizeof o);
      if (SUCCEEDED(hr)) {
        io->depth_stencil_uav = o.supported != FALSE;
        io->d32s8_interleaved = o.d32s8_interleaved != FALSE;
      }
      return hr;
#endif
    }
  }
  return E_INVALIDARG;
}

i32 real_device10(ID3D12Device* device, ID3D12Device10** out) {
  return device->QueryInterface(__uuidof(ID3D12Device10), reinterpret_cast<void**>(out));
}

i32 real_closed_list(ID3D12Device* device, void** list) {
  auto made = allocators::closed_list(allocators::kDirect, device);
  if (!made) return made.error();
  *list = *made;
  return S_OK;
}

i32 real_list7(void* list) {
  ID3D12GraphicsCommandList7* l7 = nullptr;
  const HRESULT hr = static_cast<ID3D12GraphicsCommandList*>(list)->QueryInterface(
      __uuidof(ID3D12GraphicsCommandList7), reinterpret_cast<void**>(&l7));
  if (l7 != nullptr) l7->Release();
  return hr;
}

Luid real_adapter_luid(ID3D12Device* device) {
  const LUID l = device->GetAdapterLuid();
  return Luid{l.LowPart, l.HighPart};
}

void real_release(void* object) { static_cast<IUnknown*>(object)->Release(); }

void real_set_device_adapter(Luid luid) { mfg::set_device_adapter(luid.low, luid.high); }

i32 real_removed_reason(ID3D12Device* device) { return device->GetDeviceRemovedReason(); }

}  // namespace

WinError error_from_thread(i32 code) {
  WinError e = error_from_hresult(code);
  IErrorInfo* info = nullptr;
  if (GetErrorInfo(0, &info) == S_OK && info != nullptr) {
    e.info = info_message(info);
    info->Release();
  }
  return e;
}

WinError error_new(i32 code, std::string_view message) {
  if (message.empty()) return error_from_hresult(code);
  originate(code, message);
  return error_from_thread(code);
}

std::string system_message(i32 code) {
  DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
  u32 id = static_cast<u32>(code);
  HMODULE module = nullptr;
  if ((id & 0x1000'0000u) == 0x1000'0000u) {
    id ^= 0x1000'0000u;
    flags |= FORMAT_MESSAGE_FROM_HMODULE;
    module = LoadLibraryExA("ntdll.dll", nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
  }
  wchar_t* text = nullptr;
  const DWORD size = FormatMessageW(flags, module, id, 0, reinterpret_cast<wchar_t*>(&text), 0, nullptr);
  std::string message;
  if (text != nullptr && size > 0) message = utf16_lossy_trimmed(std::span<const u16>(reinterpret_cast<const u16*>(text), size));
  if (text != nullptr) HeapFree(GetProcessHeap(), 0, text);
  return message;
}

DeviceCalls real_device_calls() noexcept {
  DeviceCalls c;
  c.factory6 = real_factory6;
  c.enum_adapter = real_enum_adapter;
  c.adapter_desc = real_adapter_desc;
  c.create_device = real_create_device;
  c.check_feature = real_check_feature;
  c.device10 = real_device10;
  c.closed_list = real_closed_list;
  c.list7 = real_list7;
  c.adapter_luid = real_adapter_luid;
  c.release = real_release;
  c.set_device_adapter = real_set_device_adapter;
  c.removed_reason = real_removed_reason;
  const DWORD last_error = GetLastError();
  wchar_t trace[2]{};
  if (GetEnvironmentVariableW(L"LARP_DEVICE_MEMORY_TRACE", trace, 2) == 1 && trace[0] == L'1')
    c.device_memory = real_device_memory;
  SetLastError(last_error);
  return c;
}

namespace {
std::mutex g_caps_mu;
AgilityPreviewCaps g_cached_caps{};
}  // namespace

AgilityPreviewCaps probe_agility_caps(ID3D12Device* device) {
  AgilityPreviewCaps caps{};
  if (const HMODULE exe = GetModuleHandleW(nullptr)) {
    if (const auto* ver = reinterpret_cast<const UINT*>(GetProcAddress(exe, "D3D12SDKVersion"))) {
      caps.sdk_version = *ver;
    }
  }
  if (device == nullptr) return caps;

  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS opts{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof opts))) {
      caps.resource_binding_tier = static_cast<u32>(opts.ResourceBindingTier);
    }
  }
  {
    struct AsyncData {
      u32 impl = 0;
    } async{};
    if (SUCCEEDED(device->CheckFeatureSupport(static_cast<D3D12_FEATURE>(63), &async, sizeof async))) {
      caps.async_commands_impl = async.impl;
    }
  }
  {
    struct FenceBarriersData {
      UINT node_index = 0;
      D3D12_COMMAND_LIST_TYPE list_type = D3D12_COMMAND_LIST_TYPE_COPY;
      u32 tier = 0;
      u32 flags = 0;
    } fb{};
    if (SUCCEEDED(device->CheckFeatureSupport(static_cast<D3D12_FEATURE>(59), &fb, sizeof fb))) {
      caps.fence_barriers_tier = fb.tier;
    } else {
      fb = {};
      fb.list_type = D3D12_COMMAND_LIST_TYPE_DIRECT;
      if (SUCCEEDED(device->CheckFeatureSupport(static_cast<D3D12_FEATURE>(59), &fb, sizeof fb))) {
        caps.fence_barriers_tier = fb.tier;
      }
    }
  }
  {
    constexpr u32 kModels[] = {0x6A, 0x69, 0x68, 0x67, 0x66, 0x65, 0x60};
    for (const u32 sm : kModels) {
      D3D12_FEATURE_DATA_SHADER_MODEL data{static_cast<D3D_SHADER_MODEL>(sm)};
      if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &data, sizeof data))) {
        caps.highest_shader_model = static_cast<u32>(data.HighestShaderModel);
        break;
      }
    }
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts5, sizeof opts5))) {
      caps.raytracing_tier = static_cast<u32>(opts5.RaytracingTier);
    }
  }
  {
    Features f{};
    if (real_check_feature(device, Feature::UavOfDepthStencil, &f) >= 0) {
      caps.depth_stencil_uav = f.depth_stencil_uav;
    }
  }
  {
    i32 opts22[4] = {};
    if (SUCCEEDED(device->CheckFeatureSupport(static_cast<D3D12_FEATURE>(65), opts22, sizeof opts22))) {
      caps.ser_reorders = opts22[0] != 0;
      caps.byte_offset_views = opts22[1] != 0;
    }
  }
  bool rt2_supported = false;
#ifdef DIRECT3D_PREVIEW_BUILD
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS_RAYTRACING2 rt2{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS_RAYTRACING2, &rt2, sizeof rt2))) {
      rt2_supported = rt2.ClustersAndPTLASSupported != FALSE;
    }
  }
#endif
  bool has_gpu_copy_desc = false;
  bool has_rt2_list = false;
  if (auto list = allocators::closed_list(allocators::kDirect, device); list && *list != nullptr) {
#ifdef __ID3D12CommandListGpuCopyDescriptors_INTERFACE_DEFINED__
    ID3D12CommandListGpuCopyDescriptors* copy_desc = nullptr;
    if (SUCCEEDED((*list)->QueryInterface(__uuidof(ID3D12CommandListGpuCopyDescriptors),
                                          reinterpret_cast<void**>(&copy_desc))) &&
        copy_desc != nullptr) {
      has_gpu_copy_desc = true;
      copy_desc->Release();
    }
#endif
#ifdef __ID3D12CommandListRaytracing2_INTERFACE_DEFINED__
    ID3D12CommandListRaytracing2* rt2_list = nullptr;
    if (SUCCEEDED((*list)->QueryInterface(__uuidof(ID3D12CommandListRaytracing2),
                                          reinterpret_cast<void**>(&rt2_list))) &&
        rt2_list != nullptr) {
      has_rt2_list = true;
      rt2_list->Release();
    }
#endif
    (*list)->Release();
  }
  caps.gpu_copy_descriptors = caps.resource_binding_tier >= 4 && has_gpu_copy_desc;
  caps.indirect_rtas = rt2_supported && has_rt2_list;

  {
    const std::lock_guard lock(g_caps_mu);
    g_cached_caps = caps;
  }
  return caps;
}

AgilityPreviewCaps cached_agility_caps() noexcept {
  const std::lock_guard lock(g_caps_mu);
  return g_cached_caps;
}

void log_agility_caps(const AgilityPreviewCaps& caps) {
  log_text(Level::Info, "larp_gpu::host",
           std::format("agility caps: sdk_version={} resource_binding_tier={} async_commands_impl={} "
                       "fence_barriers_tier={} highest_shader_model=0x{:x} raytracing_tier={} "
                       "depth_stencil_uav={} ser_reorders={} byte_offset_views={} "
                       "gpu_copy_descriptors={} indirect_rtas={}",
                       caps.sdk_version, caps.resource_binding_tier, caps.async_commands_impl,
                       caps.fence_barriers_tier, caps.highest_shader_model, caps.raytracing_tier,
                       caps.depth_stencil_uav, caps.ser_reorders, caps.byte_offset_views,
                       caps.gpu_copy_descriptors, caps.indirect_rtas));
}

}  // namespace larp::gpu::host
