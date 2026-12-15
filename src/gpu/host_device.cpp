// host.rs's host device: the choice of the adapter, what the device must have, the features asked of it
// (host.rs 2550-2594, 3243-3362, 7738-7803), and the windows crate's Error as it says itself. The calls to
// D3D12/DXGI are `DeviceCalls` (host_device_win.cpp).
#include "larp/gpu/host_device.h"

#include <atomic>
#include <format>
#include <utility>

namespace larp::gpu::host {

namespace {

std::atomic<const DeviceCalls*> g_calls{nullptr};

void say(Level level, std::string_view text) {
  if (auto log = device_calls().log) {
    log(level, text);
  } else {
    log_text(level, "larp_gpu::host", text);
  }
}

// Times are between samples, including any intervening work and logging.
// Adapter numbers start at one. Zero is the factory or default device.
class DeviceTrace {
 public:
  explicit DeviceTrace(const DeviceCalls& calls) : calls_(calls) {}

  void mark(std::string_view phase, u32 adapter = 0) {
    if (calls_.device_memory == nullptr) return;
    const DeviceMemory m = calls_.device_memory();
    const u64 elapsed = previous_ && *previous_ <= m.time_us ? m.time_us - *previous_ : 0;
    previous_ = m.time_us;
    std::optional<u64> headroom;
    if (m.commit_limit && m.commit_total)
      headroom = *m.commit_limit > *m.commit_total ? *m.commit_limit - *m.commit_total : 0;
    // -1 marks a missing counter. Zero is measured (possibly less than one MiB).
    const auto mib = [](std::optional<u64> bytes) -> i64 { return bytes ? static_cast<i64>(*bytes >> 20) : -1; };
    char buffer[512];
    const auto line = std::format_to_n(
        buffer, sizeof buffer,
        "device memory: phase={} adapter={} interval_us={} working_set_mib={} private_mib={} private_ws_mib={} "
        "shared_commit_mib={} available_mib={} system_commit_mib={} system_limit_mib={} headroom_mib={}",
        phase, adapter, elapsed, mib(m.working_set), mib(m.private_bytes), mib(m.private_working_set),
        mib(m.shared_commit), mib(m.available), mib(m.commit_total), mib(m.commit_limit), mib(headroom));
    say(Level::Info, std::string_view(buffer, line.out));
  }

 private:
  const DeviceCalls& calls_;
  std::optional<u64> previous_;
};

void release(void* object) {
  if (object != nullptr && device_calls().release != nullptr) device_calls().release(object);
}

void push_utf8(std::string& out, u32 c) {
  if (c < 0x80) {
    out.push_back(static_cast<char>(c));
  } else if (c < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (c >> 6)));
    out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
  } else if (c < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (c >> 12)));
    out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (c >> 18)));
    out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
  }
}

// The adapter's name as create_host_device says it: its description through its first terminator, or
// "adapter #idx".
std::string adapter_name(const std::optional<AdapterInfo>& desc, u32 idx) {
  if (!desc) return std::format("adapter #{}", idx);
  usize end = 0;
  while (end < desc->description.size() && desc->description[end] != 0) ++end;
  return utf16_lossy(std::span<const u16>(desc->description.data(), end));
}

}  // namespace

const DeviceCalls& device_calls() noexcept {
  const DeviceCalls* calls = g_calls.load(std::memory_order_acquire);
  if (calls == nullptr) {
    // The real calls, made once (leaked like the hook tables).
    static const DeviceCalls* const real = new DeviceCalls(real_device_calls());
    return *real;
  }
  return *calls;
}

void set_device_calls(const DeviceCalls& calls) noexcept {
  DeviceCalls merged = real_device_calls();
  auto take = [](auto& into, auto from) {
    if (from != nullptr) into = from;
  };
  take(merged.factory6, calls.factory6);
  take(merged.enum_adapter, calls.enum_adapter);
  take(merged.adapter_desc, calls.adapter_desc);
  take(merged.create_device, calls.create_device);
  take(merged.check_feature, calls.check_feature);
  take(merged.device10, calls.device10);
  take(merged.closed_list, calls.closed_list);
  take(merged.list7, calls.list7);
  take(merged.adapter_luid, calls.adapter_luid);
  take(merged.release, calls.release);
  take(merged.set_device_adapter, calls.set_device_adapter);
  take(merged.removed_reason, calls.removed_reason);
  take(merged.log, calls.log);
  merged.device_memory = calls.device_memory;  // no live measurements in stand-ins
  g_calls.store(new DeviceCalls(merged), std::memory_order_release);
}

// ---- the windows crate's Error ----

WinError error_empty() noexcept { return WinError{}; }

WinError error_from_hresult(i32 code) noexcept { return WinError{code == 0 ? kEmptyError : code, std::nullopt}; }

std::string hresult_text(i32 code) { return std::format("{:#010X}", static_cast<u32>(code)).replace(0, 2, "0x"); }

std::string error_text(const WinError& e) {
  const std::string message = e.info ? *e.info : system_message(e.code());
  if (message.empty()) return hresult_text(e.code());
  return std::format("{} ({})", message, hresult_text(e.code()));
}

std::string utf16_lossy(std::span<const u16> wide) {
  std::string out;
  out.reserve(wide.size());
  for (usize i = 0; i < wide.size(); ++i) {
    const u32 u = wide[i];
    if (u >= 0xD800 && u < 0xDC00 && i + 1 < wide.size() && wide[i + 1] >= 0xDC00 && wide[i + 1] < 0xE000) {
      push_utf8(out, 0x10000 + ((u - 0xD800) << 10) + (wide[i + 1] - 0xDC00u));
      ++i;
    } else if (u >= 0xD800 && u < 0xE000) {
      push_utf8(out, 0xFFFD);
    } else {
      push_utf8(out, u);
    }
  }
  return out;
}

std::string utf16_lossy_trimmed(std::span<const u16> wide) {
  usize n = wide.size();
  while (n > 0 && (wide[n - 1] == 32 || (wide[n - 1] >= 9 && wide[n - 1] <= 13))) --n;
  return utf16_lossy(wide.first(n));
}

// ---- the device ----

std::optional<bool> barycentrics_supported(ID3D12Device* device) {
  Features options;
  const i32 asked = device_calls().check_feature(device, Feature::Options3, &options);
  if (asked < 0) {
    (void)error_from_thread(asked);
    return std::nullopt;
  }
  return options.barycentrics;
}

std::optional<bool> mesh_shaders_supported(ID3D12Device* device) {
  Features options;
  if (const i32 hr = device_calls().check_feature(device, Feature::Options7, &options); hr < 0) {
    (void)error_from_thread(hr);
    return std::nullopt;
  }
  if (options.mesh_tier == kMeshTierNone) return false;
  Features model;
  model.shader_model = kShaderModel66;
  const i32 asked = device_calls().check_feature(device, Feature::ShaderModel, &model);
  if (asked < 0) {
    (void)error_from_thread(asked);
    return std::nullopt;
  }
  return model.shader_model >= kShaderModel66;
}

bool mesh_shaders_of(ID3D12Device* device) {
  const bool mesh = mesh_shaders_supported(device).value_or(false);
  say(Level::Info, std::format("host device: mesh shaders supported={}", mesh));
  return mesh;
}

Casting format_casting_of(ID3D12Device* device) {
  Features options;
  const i32 asked = device_calls().check_feature(device, Feature::Options12, &options);
  if (asked < 0) (void)error_from_thread(asked);
  const bool relaxed = asked >= 0 && options.relaxed_casting;
  ID3D12Device10* d10 = nullptr;
  if (const i32 hr = device_calls().device10(device, &d10); hr < 0) {
    (void)error_from_thread(hr);
    d10 = nullptr;
  }
  const bool device10 = d10 != nullptr;
  if (!relaxed) {
    release(d10);
    d10 = nullptr;
  }
  return Casting{d10, relaxed, device10};
}

ID3D12Device10* device10_of(ID3D12Device* device) {
  ID3D12Device10* d10 = nullptr;
  if (const i32 hr = device_calls().device10(device, &d10); hr < 0) {
    (void)error_from_thread(hr);
    return nullptr;
  }
  return d10;
}

bool depth_bounds_of(ID3D12Device* device) {
  Features options;
  const i32 asked = device_calls().check_feature(device, Feature::Options2, &options);
  if (asked < 0) (void)error_from_thread(asked);
  const bool supported = asked >= 0 && options.depth_bounds;
  say(Level::Info, std::format("host device: depth bounds test supported={}", supported));
  return supported;
}

DepthStencilUavCaps depth_stencil_uav_of(ID3D12Device* device) {
  Features options;
  const i32 asked = device_calls().check_feature(device, Feature::UavOfDepthStencil, &options);
  if (asked < 0) (void)error_from_thread(asked);
  const DepthStencilUavCaps caps{asked >= 0 && options.depth_stencil_uav, asked >= 0 && options.d32s8_interleaved};
  say(Level::Info, std::format("host device: depth/stencil UAV supported={} d32s8_interleaved={}", caps.supported,
                               caps.d32s8_interleaved));
  return caps;
}

std::expected<void, WinError> enhanced_barriers(ID3D12Device* device) {
  const DeviceCalls& c = device_calls();
  Features options;
  const i32 asked = c.check_feature(device, Feature::Options12, &options);
  if (asked < 0) (void)error_from_thread(asked);
  if (asked < 0 || !options.enhanced_barriers) {
    return std::unexpected(error_new(kDxgiErrorUnsupported,
                                     "the host device has no D3D12 enhanced barriers "
                                     "(D3D12_OPTIONS12.EnhancedBarriersSupported), which the layer requires"));
  }
  ID3D12Device10* d10 = nullptr;
  if (const i32 hr = c.device10(device, &d10); hr < 0) {
    const WinError e = error_from_thread(hr);
    return std::unexpected(error_new(e.code(),
                                     "the host device is no ID3D12Device10 (D3D12 enhanced barriers: a texture made "
                                     "in a layout), which the layer requires"));
  }
  release(d10);
  void* list = nullptr;
  if (const i32 hr = c.closed_list(device, &list); hr < 0) return std::unexpected(error_from_thread(hr));
  const i32 cast = c.list7(list);
  release(list);
  if (cast < 0) {
    const WinError e = error_from_thread(cast);
    return std::unexpected(error_new(e.code(),
                                     "the host device's command lists are no ID3D12GraphicsCommandList7 (D3D12 "
                                     "enhanced barriers), which the layer requires"));
  }
  return {};
}

std::expected<ID3D12Device*, WinError> create_host_device() {
  const DeviceCalls& c = device_calls();
  std::optional<WinError> last_err;
  DeviceTrace trace(c);
  trace.mark("begin");
  void* factory = c.factory6();
  trace.mark("factory");
  if (factory != nullptr) {
    u32 idx = 0;
    while (void* adapter = c.enum_adapter(factory, idx, kHighPerformance)) {
      idx += 1;
      std::optional<AdapterInfo> desc;
      if (AdapterInfo d; c.adapter_desc(adapter, &d)) desc = d;
      trace.mark("enumerate", idx);
      if (desc && (desc->flags & kAdapterSoftware) != 0) {
        release(adapter);
        continue;
      }
      const std::string name = adapter_name(desc, idx);
      const u32 vendor = desc ? desc->vendor : 0;
      const u64 vram_mb = desc ? desc->dedicated >> 20 : 0;
      const std::string fields = std::format(" adapter={} vendor={:#06x} vram_mb={}", name, vendor, vram_mb);
      ID3D12Device* candidate = nullptr;
      const i32 hr = c.create_device(adapter, kFeatureLevel12, &candidate);
      release(adapter);
      std::expected<ID3D12Device*, WinError> created =
          hr < 0 ? std::expected<ID3D12Device*, WinError>(std::unexpected(error_from_thread(hr)))
          : candidate == nullptr ? std::expected<ID3D12Device*, WinError>(std::unexpected(error_empty()))
                                 : std::expected<ID3D12Device*, WinError>(candidate);
      // Sample after taking any thread error belonging to CreateDevice.
      trace.mark("create", idx);
      if (!created && candidate != nullptr) {
        release(candidate);
        candidate = nullptr;
      }
      if (created) {
        std::expected<void, WinError> barriers = enhanced_barriers(*created);
        trace.mark("barriers", idx);
        if (barriers) {
          c.set_device_adapter(desc ? desc->luid : c.adapter_luid(*created));
          say(Level::Info, "host device: selected high-performance adapter" + fields);
          release(factory);
          return *created;
        }
        say(Level::Info, std::format("host device: skipping adapter without enhanced barriers{} error={}", fields,
                                     error_text(barriers.error())));
        last_err = std::move(barriers.error());
        release(*created);
      } else {
        say(Level::Info, std::format("host device: skipping adapter (D3D12CreateDevice failed){} error={}", fields,
                                     error_text(created.error())));
        last_err = std::move(created.error());
      }
    }
    release(factory);
  }
  trace.mark("default_begin");
  ID3D12Device* device = nullptr;
  if (const i32 hr = c.create_device(nullptr, kFeatureLevel12, &device); hr < 0) {
    WinError e = error_from_thread(hr);
    trace.mark("default_create");
    release(device);
    return std::unexpected(last_err ? *last_err : std::move(e));
  }
  trace.mark("default_create");
  if (device == nullptr) return std::unexpected(last_err ? *last_err : error_empty());
  std::expected<void, WinError> barriers = enhanced_barriers(device);
  trace.mark("default_barriers");
  if (!barriers) {
    release(device);
    return std::unexpected(last_err ? std::move(*last_err) : std::move(barriers.error()));
  }
  c.set_device_adapter(c.adapter_luid(device));
  return device;
}

}  // namespace larp::gpu::host
