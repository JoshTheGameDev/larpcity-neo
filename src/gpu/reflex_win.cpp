// reflex.cpp's platform part on Windows (reflex_host.h): loading NVAPI, as
// before reflex.cpp became platform-neutral, and the environment.
#include <windows.h>

#include <format>

#include "env_win.h"
#include "larp/core/log.h"
#include "larp/gpu/present_hooks.h"
#include "reflex_host.h"

namespace larp::gpu::reflex::host {

namespace {

constexpr std::string_view kModule = "larp_gpu::reflex";

using detail::Api;

i32 __cdecl unused_mode(void*, detail::SleepMode*) { return -1; }
i32 __cdecl unused_sleep(void*) { return -1; }
i32 __cdecl unused_marker(void*, detail::Marker*) { return -1; }

}  // namespace

Loaded load() {
  const present::PresentHooks hooks = present::present_hooks();
  ID3D12Device* const device = hooks.host_device != nullptr ? hooks.host_device() : nullptr;
  if (device == nullptr) return {false, {}, "no host device"};
  if (hooks.slfg_reflex_ready != nullptr && hooks.slfg_reflex_ready()) {
    log_text(Level::Info, kModule,
             "Reflex: through Streamline (its frame generation needs Streamline's Reflex and PCL markers)");
    return {true, Api{true, nullptr, unused_mode, unused_sleep, unused_marker}, {}};
  }
  const HMODULE module = LoadLibraryW(L"nvapi64.dll");
  if (module == nullptr) return {false, {}, "no nvapi64.dll: the card's driver is not NVIDIA's"};
  const FARPROC found = GetProcAddress(module, "nvapi_QueryInterface");
  if (found == nullptr) return {false, {}, "nvapi64.dll has no nvapi_QueryInterface"};
  const auto query = reinterpret_cast<void*(__cdecl*)(u32)>(reinterpret_cast<void*>(found));
  void* const initialize = query(detail::kInitialize);
  if (initialize == nullptr) return {false, {}, "NVAPI has no NvAPI_Initialize"};
  void* const set_sleep_mode = query(detail::kSetSleepMode);
  if (set_sleep_mode == nullptr) return {false, {}, "NVAPI has no NvAPI_D3D_SetSleepMode"};
  void* const sleep = query(detail::kSleep);
  if (sleep == nullptr) return {false, {}, "NVAPI has no NvAPI_D3D_Sleep"};
  void* const marker = query(detail::kSetLatencyMarker);
  if (marker == nullptr) return {false, {}, "NVAPI has no NvAPI_D3D_SetLatencyMarker"};
  const i32 status = reinterpret_cast<i32(__cdecl*)()>(initialize)();
  if (status != 0) return {false, {}, std::format("NvAPI_Initialize: status {}", status)};
  return {true,
          Api{false, device, reinterpret_cast<i32(__cdecl*)(void*, detail::SleepMode*)>(set_sleep_mode),
              reinterpret_cast<i32(__cdecl*)(void*)>(sleep),
              reinterpret_cast<i32(__cdecl*)(void*, detail::Marker*)>(marker)},
          {}};
}

std::optional<std::string> sleep_setting() { return env::var(L"LARP_REFLEX_SLEEP"); }

}  // namespace larp::gpu::reflex::host
