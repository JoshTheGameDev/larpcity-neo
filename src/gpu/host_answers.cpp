// host.rs's Host answers asked once (mesh_shaders, format_casting, device10, depth_bounds: host.rs 7738-7803;
// is_nvidia_blackwell, nvidia_driver_version: 17603-17654) over 5a's and 5b1's `_of` forms, and the filling of the
// hook tables whose host entries these and host() answer: host_report's ReportHooks (host_present, removed_reason,
// has_messages, dred_on), hostmem's (host_device, host_video_memory_groups), cardmem's (host_initialized,
// host_video_memory), texheap's (host_device) and draw's (host_present, host_depth_bounds).
#include <array>
#include <mutex>
#include <optional>
#include <string>

#include "larp/gpu/cardmem.h"
#include "larp/gpu/draw.h"
#include "larp/gpu/host.h"
#include "larp/gpu/host_adapter.h"
#include "larp/gpu/host_device.h"
#include "larp/gpu/host_report.h"
#include "larp/gpu/hostmem.h"
#include "larp/gpu/texheap.h"

namespace larp::gpu::host {

// ---- Host's answers (the Rust's OnceLock statics; one Host per process) ----

bool Host::mesh_shaders() {
  std::call_once(answers.mesh_asked, [this] { answers.mesh = mesh_shaders_of(device); });
  return answers.mesh;
}

Casting Host::format_casting() {
  std::call_once(answers.casting_asked, [this] { answers.casting = format_casting_of(device); });
  return answers.casting;
}

ID3D12Device10* Host::device10() {
  std::call_once(answers.device10_asked, [this] { answers.device10 = device10_of(device); });
  return answers.device10;
}

bool Host::depth_bounds() {
  std::call_once(answers.bounds_asked, [this] { answers.bounds = depth_bounds_of(device); });
  return answers.bounds;
}

DepthStencilUavCaps Host::depth_stencil_uav() {
  std::call_once(answers.depth_uav_asked, [this] { answers.depth_uav = depth_stencil_uav_of(device); });
  return answers.depth_uav;
}

bool Host::is_nvidia_blackwell() {
  std::call_once(answers.blackwell_asked,
                 [this] { answers.blackwell = is_nvidia_blackwell_of(adapter, create_calls().on_wine()); });
  return answers.blackwell;
}

std::optional<u32> Host::nvidia_driver_version() {
  std::call_once(answers.version_asked,
                 [this] { answers.version = nvidia_driver_version_of(adapter, create_calls().on_wine()); });
  return answers.version;
}

// ---- the hooks ----

namespace {

ID3D12Device* device_of_host() {
  Host* h = host();
  return h != nullptr ? h->device : nullptr;
}

}  // namespace

void fill_host_hooks() {
  // fail: `if let Some(host) = host()`, its device's removed reason and its debug layer's queue.
  ReportHooks& report = report_hooks();
  report.host_present = [] { return host() != nullptr; };
  // Both fail_report and HostList::note_program check this switch. Install
  // the same callback the device uses before any command list is recorded.
  report.dred_on = create_calls().dred_on;
  report.removed_reason = []() -> std::optional<std::string> {
    Host* h = host();
    if (h == nullptr) return std::nullopt;
    const i32 hr = device_calls().removed_reason(h->device);
    if (hr >= 0) return std::nullopt;
    return error_text(error_from_thread(hr));
  };
  report.has_messages = [] {
    Host* h = host();
    return h != nullptr && h->messages != nullptr;
  };
  // Each set_*_hooks takes a whole table: the entries others filled are kept.
  hostmem::HostmemHooks hm = hostmem::hostmem_hooks();
  hm.host_device = device_of_host;
  hm.host_video_memory_groups = [](hostmem::Groups* out) {
    Host* h = host_if_initialized();
    if (h == nullptr) return false;
    const std::optional<std::array<MemoryInfo, 2>> groups = video_memory_groups(h->adapter);
    if (!groups) return false;
    *out = *groups;
    return true;
  };
  hostmem::set_hostmem_hooks(hm);
  cardmem::CardmemHooks cm = cardmem::cardmem_hooks();
  cm.host_initialized = [] { return host_if_initialized() != nullptr; };
  cm.host_video_memory = [](std::array<u64, 4>* out) {
    Host* h = host_if_initialized();
    if (h == nullptr) return false;
    const std::optional<std::array<u64, 4>> memory = video_memory(h->adapter);
    if (!memory) return false;
    *out = *memory;
    return true;
  };
  cardmem::set_cardmem_hooks(cm);
  texheap::TexheapHooks th = texheap::texheap_hooks();
  th.host_device = device_of_host;
  texheap::set_texheap_hooks(th);
  draw::DrawHooks dh = draw::draw_hooks();
  dh.host_present = [] { return host() != nullptr; };
  dh.host_depth_bounds = [] {
    Host* h = host();
    return h != nullptr && h->depth_bounds();
  };
  draw::set_draw_hooks(dh);
}

}  // namespace larp::gpu::host
