// host.rs's host device (gpu/host_device.h). The Rust has no tests of this section (its device is made only in a
// run); these test the windows crate's error texts, the adapter choice and the barrier checks on stand-ins, and the
// checks and features on a real device through the host d3d12.dll where there is one.
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d12.h>

#include "check.h"
#include "larp/gpu/host_device.h"

using namespace larp;
namespace ho = larp::gpu::host;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

bool has(std::string_view s, std::string_view part) { return s.find(part) != std::string_view::npos; }

// Stand-in adapters: each a (software, create HRESULT, enhanced barriers) and its device.
struct Fake {
  bool software = false;
  i32 create = 0;
  bool enhanced = true;
  u32 id = 0;
};
std::vector<Fake> g_fakes;
Fake g_default;
std::vector<std::string> g_said;
std::vector<u32> g_adapter_set;

void stand_ins(ho::DeviceMemory (*sample)() = nullptr) {
  ho::DeviceCalls c;
  c.device_memory = sample;
  c.factory6 = []() -> void* { return &g_fakes; };
  c.enum_adapter = [](void*, u32 idx, i32) -> void* { return idx < g_fakes.size() ? &g_fakes[idx] : nullptr; };
  c.adapter_desc = [](void* a, ho::AdapterInfo* out) {
    const Fake& f = *static_cast<Fake*>(a);
    out->flags = f.software ? ho::kAdapterSoftware : 0;
    out->vendor = 0x10de;
    out->luid.low = f.id;
    out->description[0] = 'A';
    return true;
  };
  c.create_device = [](void* a, u32, ID3D12Device** d) -> i32 {
    Fake& f = a == nullptr ? g_default : *static_cast<Fake*>(a);
    if (f.create >= 0) *d = reinterpret_cast<ID3D12Device*>(&f);
    return f.create;
  };
  c.check_feature = [](ID3D12Device* d, ho::Feature, ho::Features* io) -> i32 {
    io->enhanced_barriers = reinterpret_cast<Fake*>(d)->enhanced;
    return 0;
  };
  c.device10 = [](ID3D12Device* d, ID3D12Device10** out) -> i32 {
    *out = reinterpret_cast<ID3D12Device10*>(d);
    return 0;
  };
  c.closed_list = [](ID3D12Device* d, void** list) -> i32 {
    *list = d;
    return 0;
  };
  c.list7 = [](void*) -> i32 { return 0; };
  c.adapter_luid = [](ID3D12Device* d) { return ho::Luid{reinterpret_cast<Fake*>(d)->id, 0}; };
  c.release = [](void*) {};
  c.set_device_adapter = [](ho::Luid l) { g_adapter_set.push_back(l.low); };
  c.log = [](Level, std::string_view text) { g_said.emplace_back(text); };
  ho::set_device_calls(c);
}

}  // namespace

TEST(gpu_host_device_errors_say_themselves_as_the_windows_crate) {
  CK(ho::hresult_text(static_cast<i32>(0x887A'0005u)) == "0x887A0005");
  CK(ho::hresult_text(0) == "0x00000000");
  CK(ho::error_empty().code() == 0);
  CK(ho::error_from_hresult(0).code() == 0);
  // A code the system has no text for: the code alone.
  CK(ho::error_text(ho::error_from_hresult(static_cast<i32>(0x8876'017Cu))) == "0x8876017C");
  const std::string fail = ho::error_text(ho::error_from_hresult(static_cast<i32>(0x8000'4005u)));
  CK(fail.ends_with(" (0x80004005)") && fail.size() > 13);
  // A message given: it, trimmed at its end; one all space is none.
  CK(ho::error_text(ho::WinError{5, std::string("named")}) == "named (0x00000005)");
  CK(ho::error_text(ho::WinError{5, std::string()}) == "0x00000005");
}

TEST(gpu_host_device_utf16_is_made_utf8_as_from_utf16_lossy) {
  const std::vector<u16> mixed = {'a', 0xD83D, 0xDE00, 0xD800, 'b', 0xDC00, 0x4E2D, ' ', '\t', '\r', '\n'};
  CK(ho::utf16_lossy(mixed) ==
     "a\xF0\x9F\x98\x80\xEF\xBF\xBD" "b\xEF\xBF\xBD\xE4\xB8\xAD \t\r\n");
  CK(ho::utf16_lossy_trimmed(mixed) == "a\xF0\x9F\x98\x80\xEF\xBF\xBD" "b\xEF\xBF\xBD\xE4\xB8\xAD");
  CK(ho::utf16_lossy_trimmed(std::vector<u16>{0x0B, 0x0C, 0x2028}) == "\x0B\x0C\xE2\x80\xA8");
}

TEST(gpu_host_device_the_first_hardware_adapter_with_enhanced_barriers_is_chosen) {
  stand_ins();
  g_fakes = {{true, 0, true, 1}, {false, static_cast<i32>(0x887A'0004u), true, 2}, {false, 0, false, 3},
             {false, 0, true, 4}, {false, 0, true, 5}};
  g_said.clear();
  g_adapter_set.clear();
  auto got = ho::create_host_device();
  REQUIRE(got.has_value());
  CK(reinterpret_cast<Fake*>(*got)->id == 4);
  CK(g_adapter_set == std::vector<u32>{4});
  REQUIRE(g_said.size() == 3);
  CK(g_said[0].starts_with("host device: skipping adapter (D3D12CreateDevice failed) adapter=A vendor=0x10de"));
  CK(g_said[1].starts_with("host device: skipping adapter without enhanced barriers adapter=A"));
  CK(has(g_said[1], "error=the host device has no D3D12 enhanced barriers"));
  CK(g_said[2] == "host device: selected high-performance adapter adapter=A vendor=0x10de vram_mb=0");
  ho::set_device_calls(ho::DeviceCalls{});
}

TEST(gpu_host_device_the_fallback_keeps_the_last_adapters_error) {
  stand_ins();
  g_fakes = {{false, static_cast<i32>(0x8000'4005u), true, 1}};
  g_default = {false, 0, false, 9};
  auto got = ho::create_host_device();
  REQUIRE(!got.has_value());
  CK(got.error().code() == static_cast<i32>(0x8000'4005u));
  // No adapter tried: the default device's own error.
  g_fakes.clear();
  got = ho::create_host_device();
  REQUIRE(!got.has_value());
  CK(has(ho::error_text(got.error()), "no D3D12 enhanced barriers"));
  g_default = {false, 0, true, 9};
  g_adapter_set.clear();
  got = ho::create_host_device();
  REQUIRE(got.has_value());
  CK(g_adapter_set == std::vector<u32>{9});
  ho::set_device_calls(ho::DeviceCalls{});
}

TEST(gpu_host_device_memory_samples_are_local_to_each_attempt) {
  static u64 ticks;
  ticks = 0;
  stand_ins([] {
    ho::DeviceMemory m;
    m.time_us = ticks;
    ticks += 125;
    if (m.time_us == 0) return m;  // both counter queries failed
    constexpr u64 mib = u64{1} << 20;
    m.working_set = 23 * mib;
    m.private_bytes = 19 * mib;
    m.available = 258 * mib;
    m.commit_total = 600 * mib + 1;
    m.commit_limit = 700 * mib;
    if (m.time_us > 125) {
      m.private_working_set = 8 * mib;
      m.shared_commit = 0;
    }
    return m;
  });
  g_fakes = {{false, 0, true, 7}};
  g_said.clear();
  g_adapter_set.clear();
  const auto got = ho::create_host_device();
  ho::set_device_calls(ho::DeviceCalls{});
  REQUIRE(got.has_value());
  CK(g_adapter_set == std::vector<u32>{7});
  REQUIRE(g_said.size() == 6);
  CK(has(g_said[0], "phase=begin adapter=0 interval_us=0 working_set_mib=-1 private_mib=-1"));
  CK(has(g_said[0], "available_mib=-1 system_commit_mib=-1 system_limit_mib=-1 headroom_mib=-1"));
  CK(has(g_said[1], "phase=factory adapter=0 interval_us=125 working_set_mib=23 private_mib=19"));
  CK(has(g_said[1], "private_ws_mib=-1 shared_commit_mib=-1"));
  CK(has(g_said[2], "phase=enumerate adapter=1 interval_us=125"));
  CK(has(g_said[2], "private_ws_mib=8 shared_commit_mib=0 available_mib=258"));
  // Compute headroom before rounding the two readings to MiB.
  CK(has(g_said[2], "system_commit_mib=600 system_limit_mib=700 headroom_mib=99"));
  CK(has(g_said[3], "phase=create adapter=1 interval_us=125"));
  CK(has(g_said[4], "phase=barriers adapter=1 interval_us=125"));
  CK(has(g_said[5], "selected high-performance adapter"));
}

TEST(gpu_host_device_memory_trace_keeps_adapter_failure_and_default_order) {
  stand_ins([] {
    ho::DeviceMemory m;
    m.commit_total = 2;
    m.commit_limit = 1;
    return m;
  });
  g_fakes = {{false, static_cast<i32>(0x8000'4005u), true, 1}};
  g_default = {false, 0, false, 9};
  g_said.clear();
  g_adapter_set.clear();
  const auto got = ho::create_host_device();
  ho::set_device_calls(ho::DeviceCalls{});
  REQUIRE(!got.has_value());
  CK(got.error().code() == static_cast<i32>(0x8000'4005u));
  CK(g_adapter_set.empty());
  REQUIRE(g_said.size() == 8);
  CK(has(g_said[3], "phase=create adapter=1"));
  CK(has(g_said[4], "skipping adapter (D3D12CreateDevice failed)"));
  CK(has(g_said[5], "phase=default_begin adapter=0"));
  CK(has(g_said[6], "phase=default_create adapter=0"));
  CK(has(g_said[7], "phase=default_barriers adapter=0"));
  CK(has(g_said[7], "headroom_mib=0"));
}

TEST(gpu_host_device_a_real_device_is_checked) {
  const HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  REQUIRE(d3d12 != nullptr);
  ID3D12Device* device = nullptr;
  if (ho::real_device_calls().create_device(nullptr, ho::kFeatureLevel12, &device) < 0 || device == nullptr) {
    std::printf("  (no host D3D12 device: its checks not tested)\n");
    return;
  }
  const auto barriers = ho::enhanced_barriers(device);
  const ho::Casting casting = ho::format_casting_of(device);
  if (barriers) {
    ID3D12Device10* d10 = ho::device10_of(device);
    CK(d10 != nullptr);
    if (d10 != nullptr) reinterpret_cast<IUnknown*>(d10)->Release();
    CK(casting.device10);
  } else {
    CK(has(ho::error_text(barriers.error()), "which the layer requires"));
  }
  CK(casting.relaxed == (casting.device != nullptr));
  if (casting.device != nullptr) reinterpret_cast<IUnknown*>(casting.device)->Release();
  (void)ho::barycentrics_supported(device);
  (void)ho::mesh_shaders_supported(device);
  const ho::AgilityPreviewCaps caps = ho::probe_agility_caps(device);
  std::printf("  agility_caps: sdk=%u rbt=%u async=%u fb=%u sm=0x%x rt=%u dsuav=%d ser=%d byte=%d gdesc=%d rtas=%d\n",
              caps.sdk_version, caps.resource_binding_tier, caps.async_commands_impl, caps.fence_barriers_tier,
              caps.highest_shader_model, caps.raytracing_tier, caps.depth_stencil_uav ? 1 : 0,
              caps.ser_reorders ? 1 : 0, caps.byte_offset_views ? 1 : 0, caps.gpu_copy_descriptors ? 1 : 0,
              caps.indirect_rtas ? 1 : 0);
  CK(ho::cached_agility_caps().resource_binding_tier == caps.resource_binding_tier);
  device->Release();
}
