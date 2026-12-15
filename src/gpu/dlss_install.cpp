// dlss.rs (rel-src 06c7b857), part 2's outside calls: the real NgxCalls (the registry, LoadLibraryW/GetProcAddress, the
// host, the host list and its draw state, resources, cardzones), FsrCalls' host entries and DlssCalls' ngx/fsr/env.
// sharpen::record (NgxCalls::sharpen_record, FsrCalls::sharpen_strength) and dlssfg::dispatched are set by their own
// ports' install().
#include <Windows.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>

#include "larp/core/log.h"
#include "larp/gpu/barriers.h"
#include "larp/gpu/cardzones.h"
#include "larp/gpu/draw.h"
#include "larp/gpu/dlss.h"
#include "larp/gpu/dlss_ngx.h"
#include "larp/gpu/dlssfg.h"
#include "larp/gpu/fsr.h"
#include "larp/gpu/host.h"
#include "larp/gpu/host_adapter.h"
#include "larp/gpu/host_list.h"
#include "larp/gpu/list.h"
#include "larp/gpu/resource.h"
#include "larp/gpu/rr.h"
#include "larp/gpu/texture.h"

namespace larp::gpu::dlss {

namespace {

using object::This;

std::wstring wide_of(std::string_view s) {
  if (s.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring out(static_cast<usize>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
  return out;
}

// String::from_utf16_lossy (an unpaired surrogate is U+FFFD).
std::string lossy_of(std::wstring_view w) {
  std::string out;
  for (usize i = 0; i < w.size(); ++i) {
    u32 c = static_cast<u16>(w[i]);
    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < w.size() && static_cast<u16>(w[i + 1]) >= 0xDC00 &&
        static_cast<u16>(w[i + 1]) <= 0xDFFF) {
      c = 0x10000 + ((c - 0xD800) << 10) + (static_cast<u16>(w[i + 1]) - 0xDC00u);
      ++i;
    } else if (c >= 0xD800 && c <= 0xDFFF) {
      c = 0xFFFD;
    }
    if (c < 0x80) {
      out += static_cast<char>(c);
    } else if (c < 0x800) {
      out += static_cast<char>(0xC0 | (c >> 6));
      out += static_cast<char>(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
      out += static_cast<char>(0xE0 | (c >> 12));
      out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (c & 0x3F));
    } else {
      out += static_cast<char>(0xF0 | (c >> 18));
      out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
      out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (c & 0x3F));
    }
  }
  return out;
}

void* host_device() {
  host::Host* h = host::host();
  return h != nullptr ? static_cast<void*>(h->device) : nullptr;
}

std::optional<std::string> registry_text(const char* key, const char* value) {
  const std::wstring k = wide_of(key);
  const std::wstring v = wide_of(value);
  std::wstring buffer(1024, L'\0');
  DWORD bytes = static_cast<DWORD>(buffer.size() * 2);
  const LSTATUS status =
      RegGetValueW(HKEY_LOCAL_MACHINE, k.c_str(), v.c_str(), RRF_RT_REG_SZ, nullptr, buffer.data(), &bytes);
  if (status != ERROR_SUCCESS) return std::nullopt;
  const usize len = buffer.find(L'\0');
  return lossy_of(std::wstring_view(buffer).substr(0, len == std::wstring::npos ? buffer.size() : len));
}

usize load_library(const std::string& path) {
  return reinterpret_cast<usize>(LoadLibraryW(wide_of(path).c_str()));
}

usize get_proc(usize module, const char* name) {
  return reinterpret_cast<usize>(GetProcAddress(reinterpret_cast<HMODULE>(module), name));
}

std::optional<std::string> beside_exe() {
  std::wstring path(32768, L'\0');
  const DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
  if (n == 0) return std::nullopt;
  path.resize(n);
  const std::filesystem::path dir = std::filesystem::path(path).parent_path() / L"dlss";
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec)) return std::nullopt;
  return lossy_of(dir.native());
}

std::string temp_dir() {
  std::wstring path(MAX_PATH + 1, L'\0');
  const DWORD n = GetTempPathW(static_cast<DWORD>(path.size()), path.data());
  path.resize(n);
  return lossy_of(path);
}

void log_video_memory(const char* when) {
  if (host::Host* h = host::host()) host::log_video_memory(h->adapter, when);
}

void with_state(This title_list, const fsr::StateBody& body) {
  if (std::optional<list::Recording> r = list::state_of(title_list)) body(r->host, r->state);
}

bool texture_alias(const list::HostList* list, This resource, This source) {
  return texture::alias(list, reinterpret_cast<usize>(resource), reinterpret_cast<usize>(source));
}

void cardzones_own(const list::HostList* list, const char* name) { cardzones::own(*list, name); }

void* command_list(const list::HostList* list) { return list->list; }

void after_foreign(list::RecordState* state, const list::HostList* list) {
  reinterpret_cast<draw::State*>(state)->after_foreign(list);
}

void hold(const list::HostList* list, std::shared_ptr<void> thing) { list->hold(std::move(thing)); }

bool host_side(This resource) { return static_cast<bool>(resource::host_side(resource)); }

std::optional<std::string> env(const char* name) {
  const char* v = std::getenv(name);  // NOLINT(concurrency-mt-unsafe)
  if (!v) return std::nullopt;
  return std::string(v);
}

ffx::Library library_of(Library l) noexcept { return l == Library::Ditto ? ffx::Library::Ditto : ffx::Library::Amd; }

bool rr_runtime_present(const char* model_folder) {
  constexpr wchar_t kDll[] = L"nvngx_dlssd.dll";
  if (GetModuleHandleW(kDll) != nullptr) return true;
  std::error_code ec;
  if (model_folder != nullptr && *model_folder != '\0') {
    const std::filesystem::path p = std::filesystem::path(wide_of(model_folder)) / kDll;
    if (std::filesystem::is_regular_file(p, ec)) return true;
  }
  wchar_t exe[1024];
  const DWORD n = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
  if (n > 0 && n < std::size(exe)) {
    const std::filesystem::path p = std::filesystem::path(std::wstring_view(exe, n)).replace_filename(kDll);
    if (std::filesystem::is_regular_file(p, ec)) return true;
  }
  return std::filesystem::is_regular_file(kDll, ec);
}

std::optional<RrGuides> rr_gather_bridge(const list::HostList* list, const RrDispatchInputs& inputs) {
  if (list == nullptr) return std::nullopt;
  if (const dlssfg::CameraSource src = dlssfg::camera_source()) {
    if (const std::optional<dlssfg::Camera> cam = src()) {
      rr::note_camera(cam->matrix, cam->fov_degrees, cam->aspect);
    }
  }
  const rr::DispatchInputs rr_in{
      .render = inputs.render,
      .flags = inputs.flags,
      .mv_scale = inputs.mv_scale,
      .planes = inputs.planes,
      .fov = inputs.fov,
      .reset = inputs.reset,
      .color_title = inputs.color_title,
      .depth_title = inputs.depth_title,
      .color = inputs.color,
      .depth = inputs.depth,
      .vectors = inputs.vectors,
  };
  auto g = rr::gather(*list, rr_in);
  if (!g) return std::nullopt;
  auto kept = std::make_shared<std::vector<resource::TextureHold>>(std::move(g->held));
  RrGuides out;
  out.albedo = g->albedo;
  out.specular = g->specular;
  out.normals = g->normals;
  out.roughness = g->roughness;
  out.hit = g->hit;
  out.reactive = g->reactive;
  out.specular_mv = g->specular_mv;
  out.before_transparency = g->before_transparency;
  out.packed = g->packed;
  out.converted = g->converted;
  if (g->view) {
    out.has_view = true;
    out.world_to_view = g->view->world_to_view;
  }
  out.keep = std::move(kept);
  return out;
}

}  // namespace

void install() {
  NgxCalls n = ngx_calls();
  n.host_device = &host_device;
  n.registry_text = &registry_text;
  n.load_library = &load_library;
  n.get_proc = &get_proc;
  n.beside_exe = &beside_exe;
  n.temp_dir = &temp_dir;
  n.log_video_memory = &log_video_memory;
  n.with_state = &with_state;
  n.alias_of = &resource::alias_of;
  n.texture_alias = &texture_alias;
  n.list_uses = &list::uses;
  n.host_resource = &resource::host_resource;
  n.cardzones_own = &cardzones_own;
  n.command_list = &command_list;
  n.after_foreign = &after_foreign;
  n.hold = &hold;
  n.create_clock = nullptr;
  const auto intervals = env("LARP_FRAME_INTERVALS");
  if (intervals && *intervals == "1") n.create_clock = []() noexcept { return std::chrono::steady_clock::now(); };
  n.rr_runtime_present = &rr_runtime_present;
  n.rr_ready = &rr::ready;
  n.rr_preset = &rr::preset;
  n.rr_gather = &rr_gather_bridge;
  n.rr_switching = &rr::switching;
  n.rr_took = &rr::took;
  n.rr_eval_succeeded = &rr::eval_succeeded;
  n.rr_eval_failed = &rr::eval_failed;
  n.rr_creation_failed = &rr::creation_failed;
  set_ngx_calls(n);

  fsr::FsrCalls f = fsr::fsr_calls();
  f.log_video_memory = &log_video_memory;
  f.with_state = &with_state;
  f.cardzones_own = &cardzones_own;
  f.host_side = &host_side;
  f.title_transition = &barriers::title_transition;
  f.input_resource = &input_resource;
  f.output_resource = &output_resource;
  f.command_list = &command_list;
  f.after_foreign = &after_foreign;
  f.hold = &hold;
  f.trace_first_dispatch = log_cap() >= Level::Debug;
  fsr::set_fsr_calls(f);

  DlssCalls d = dlss_calls();
  d.ngx_ready = [] { return ngx() != nullptr; };
  d.fsr_ready = [](Library l) { return fsr::ready(library_of(l)); };
  d.fsr_version = [](Library l) { return fsr::version(library_of(l)); };
  if (!d.env) d.env = &env;
  set_dlss_calls(d);
}

}  // namespace larp::gpu::dlss
