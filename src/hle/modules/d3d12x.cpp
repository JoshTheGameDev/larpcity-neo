// `d3d12_xs.dll` (port of larp-hle modules/d3d12x.rs): the title's imports,
// passed on to the GPU layer's entry points. Ending the process on a host
// GPU failure is the platform's (d3d12x_win.cpp).
#include "larp/hle/modules/d3d12x.h"

#include <atomic>
#include <mutex>
#include <string>

#include "larp/core/log.h"
#include "larp/hle/modules/gameinput.h"
#include "larp/hle/modules/xmem.h"
#include "larp/loader/crash.h"
#include "d3d12x_host.h"

namespace larp::hle::d3d12x {

namespace {

GpuEntry& entry() {
  static GpuEntry* e = new GpuEntry;  // read by title threads until exit
  return *e;
}

std::atomic<u64> g_missing{0};

// An entry nobody filled: said once per entry, by name.
#define LARP_D3D12X_MISSING(name_)                                                                  \
  do {                                                                                              \
    g_missing.fetch_add(1, std::memory_order_relaxed);                                              \
    LARP_LOG_ONCE(Error, "larp_hle::modules::d3d12x",                                               \
                  "gpu entry: not implemented in this build's GPU layer, the call fails (E_NOTIMPL)", \
                  ::larp::log_arg("entry", std::string_view(name_)),                                \
                  ::larp::log_arg("layer", std::string_view(entry().name ? entry().name : "none"))); \
  } while (0)

// A host GPU failure ends the run like a crash: reported to the crash log,
// then the process ends as the console ends a title.
void host_gpu_failed(const char* what, usize len) {
  gameinput::shutdown();
  crash::log_crash("larp: host GPU failure: " + std::string(what, len));
  host::end_process(kDeviceRemoved);
}

}  // namespace

void set_gpu_entry(const GpuEntry& e) noexcept { entry() = e; }
const GpuEntry& gpu_entry() noexcept { return entry(); }

void use_shader_cache(const Path& dir, const Path& pipelines) {
  const GpuEntry& e = entry();
  if (e.use_pipeline_cache) e.use_pipeline_cache(pipelines.c_str());
  if (e.use_shader_cache) e.use_shader_cache(dir.c_str());
}

void configure_graphics_pipeline_residency(bool keep) {
  if (auto f = entry().configure_graphics_pipeline_residency) f(keep);
}
void set_default_present_cap(u32 width, u32 height) {
  if (auto f = entry().set_default_present_cap) f(width, height);
}
void set_native_output(u32 width, u32 height) {
  if (auto f = entry().set_native_output) f(width, height);
}

bool shader_replace_open(std::string* error) {
  const GpuEntry& e = entry();
  if (!e.shader_replace_open) return true;
  char text[512] = {};
  if (e.shader_replace_open(text, sizeof text)) return true;
  if (error) *error = text;
  return false;
}

void feed_watchdog_at(uptr at) {
  if (auto f = entry().feed_watchdog_at) f(at);
}
void stacks_at_stall(void (*dump)()) {
  if (auto f = entry().stacks_at_stall) f(dump);
}
void cardmem_ask(bool given, u64 bytes) {
  if (auto f = entry().cardmem_ask) f(given, bytes);
}

i32 D3D12ConfigureVirtualMemoryX(void* config) {
  if (auto f = entry().configure_virtual_memory) return f(config);
  LARP_D3D12X_MISSING("D3D12ConfigureVirtualMemoryX");
  return kNotImpl;
}

// Device creation; first hands the device the title's general allocator
// (`XMemAlloc`, which honours the title's hooks) for resource memory.
i32 D3D12XboxCreateDevice(const void* adapter, const u32* parameters, const void* iid, void** out) {
  const GpuEntry& e = entry();
  if (!e.create_device) {
    LARP_D3D12X_MISSING("D3D12XboxCreateDevice");
    return kNotImpl;
  }
  if (e.use_allocator) e.use_allocator(&xmem::XMemAlloc, &xmem::XMemFree);
  if (e.on_failure) e.on_failure(&host_gpu_failed);
  return e.create_device(adapter, parameters, iid, out);
}

i32 D3D12SerializeRootSignature(const void* desc, u32 version, void** blob, void** error) {
  if (auto f = entry().serialize_root_signature) return f(desc, version, blob, error);
  LARP_D3D12X_MISSING("D3D12SerializeRootSignature");
  return kNotImpl;
}

i32 D3D12SerializeVersionedRootSignature(const void* desc, void** blob, void** error) {
  if (auto f = entry().serialize_versioned_root_signature) return f(desc, blob, error);
  LARP_D3D12X_MISSING("D3D12SerializeVersionedRootSignature");
  return kNotImpl;
}

// The AMD upscaler's (Series S).
i32 D3D12CreateRootSignatureDeserializer(const u8* blob, usize size, const void* iid, void** out) {
  if (auto f = entry().create_root_signature_deserializer) return f(blob, size, iid, out);
  LARP_D3D12X_MISSING("D3D12CreateRootSignatureDeserializer");
  return kNotImpl;
}

// 189819f1-1db6-4b57-be54-1821339b85f7, as larp_gpu::device::IID.
extern const u8 IID_ID3D12Device[16] = {0xf1, 0x19, 0x98, 0x18, 0xb6, 0x1d, 0x57, 0x4b,
                                        0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7};

HleModule module() {
  static constexpr std::string_view kDlls[] = {"d3d12_xs.dll"};
  return HleModule{"d3d12x",
                   kDlls,
                   {
                       LARP_HLE_EXPORT(D3D12ConfigureVirtualMemoryX),
                       LARP_HLE_EXPORT(D3D12XboxCreateDevice),
                       LARP_HLE_EXPORT(D3D12SerializeRootSignature),
                       LARP_HLE_EXPORT(D3D12SerializeVersionedRootSignature),
                       LARP_HLE_EXPORT(D3D12CreateRootSignatureDeserializer),
                       HleExport{"IID_ID3D12Device", reinterpret_cast<uptr>(&IID_ID3D12Device[0])},
                   }};
}

namespace detail {
u64 missing_calls() noexcept { return g_missing.load(std::memory_order_relaxed); }
}  // namespace detail

}  // namespace larp::hle::d3d12x
