// `refdiff gpu-host-device <n>` (the Rust side: host.rs's device choice and features verbatim with the same
// driver on stand-ins): per case one of 4 groups: create_host_device over a scripted factory, adapters and default
// device; enhanced_barriers; the features (barycentrics, mesh shaders, format casting, device10, depth bounds); the
// windows crate's Error texts (From<HRESULT>, from_hresult, new, empty) on the real system calls. The stand-ins say
// each call. Never two draws of the Mix in one expression.
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "larp/gpu/host_device.h"

using namespace larp;

namespace {

namespace ho = larp::gpu::host;

struct Mix {
  u64 s;
  u64 next() {
    u64 z = (s += 0x9e37'79b9'7f4a'7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58'476d'1ce4'e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d0'49bb'1331'11ebull;
    return z ^ (z >> 31);
  }
  u32 below(u32 n) { return static_cast<u32>(next() % n); }
};

constexpr std::array<u32, 12> CODES = {0x8000'4005, 0x8000'4002, 0x887A'0004, 0x8007'000E, 0x887A'0002, 0x8007'0057,
                                       0x887A'0005, 0xD000'0022, 0x887A'0006, 0x8876'017C, 0x1000'0001, 0x0000'0000};
constexpr std::array<std::string_view, 10> MESSAGES = {
    "", "the host device has none", "trailing spaces  ", "tabs and lines\t\r\n", " ", "gr\xC3\xB6\xC3\x9F" "e",
    "line\xE2\x80\xA8", "\xF0\x9F\x98\x80 wide", "x\x0B\x0C", "multi\nline"};
constexpr std::array<std::u16string_view, 6> NAMES = {u"NVIDIA GeForce RTX", u"AMD Radeon", u"", u"Intel(R) UHD",
                                                      u"Microsoft Basic Render Driver", u"été 中"};

std::string g_log;

struct Script {
  u32 id = 0;
  ho::Luid luid;
  i32 bary_hr = 0, bary = 0, tier_hr = 0, tier = 0, model_hr = 0, model = 0, o12_hr = 0, enhanced = 0, relaxed = 0,
      bounds_hr = 0, bounds = 0, device10 = 0, list = 0, list7 = 0;
};
struct AdapterScript {
  std::optional<ho::AdapterInfo> desc;
  i32 create_hr = 0;
  bool made = false;
  Script device;
};

bool g_factory = false;
std::vector<AdapterScript> g_adapters;
AdapterScript g_default;
// The devices made in the case (stand-ins: pointers to these).
std::vector<Script*> g_made;

std::string hex(i32 v) { return std::format("{:#x}", static_cast<u32>(v)); }

i32 code(Mix& m) {
  const u32 pick = m.below(14);
  if (pick < 12) return static_cast<i32>(CODES[pick]);
  const u32 r = static_cast<u32>(m.next());
  return static_cast<i32>(r | 0x8000'0000u);
}
i32 answer(Mix& m, u32 ok) {
  const u32 pick = m.below(4);
  return pick < ok ? 0 : code(m);
}
Script script(Mix& m, u32 id) {
  Script s;
  s.id = id;
  s.luid.low = static_cast<u32>(m.next());
  s.luid.high = static_cast<i32>(static_cast<u32>(m.next()));
  s.bary_hr = answer(m, 3);
  s.bary = static_cast<i32>(m.below(2));
  s.tier_hr = answer(m, 3);
  const u32 tier_pick = m.below(3);
  s.tier = std::array<i32, 3>{0, 1, 81}[tier_pick];
  s.model_hr = answer(m, 3);
  const u32 model_pick = m.below(4);
  s.model = std::array<i32, 4>{0x65, 0x66, 0x67, 0x60}[model_pick];
  s.o12_hr = answer(m, 3);
  s.enhanced = m.below(4) == 0 ? 0 : 1;
  s.relaxed = static_cast<i32>(m.below(2));
  s.bounds_hr = answer(m, 3);
  s.bounds = static_cast<i32>(m.below(2));
  s.device10 = answer(m, 3);
  s.list = answer(m, 3);
  s.list7 = answer(m, 3);
  return s;
}
ho::AdapterInfo desc(Mix& m) {
  ho::AdapterInfo d;
  const u32 name = m.below(static_cast<u32>(NAMES.size()) + 1);
  if (name < NAMES.size()) {
    for (usize i = 0; i < NAMES[name].size(); ++i) d.description[i] = static_cast<u16>(NAMES[name][i]);
  } else {
    for (usize i = 0; i < 128; ++i) d.description[i] = static_cast<u16>(0x41 + i % 26);
    d.description[5] = 0xD800;
  }
  const u32 vendor = m.below(5);
  d.vendor = std::array<u32, 5>{0x10de, 0x1002, 0x8086, 0x1414, 0}[vendor];
  const u32 vram = m.below(4);
  d.dedicated = std::array<u64, 4>{0, u64{128} << 20, (u64{12} << 30) + 12345, (u64{1} << 20) - 1}[vram];
  d.luid.low = static_cast<u32>(m.next());
  d.luid.high = static_cast<i32>(static_cast<u32>(m.next()));
  const u32 flags = m.below(4);
  d.flags = std::array<u32, 4>{0, 2, 1, 3}[flags];
  return d;
}

void say(std::string text) {
  g_log += text;
  g_log += '\n';
}
Script& of(ID3D12Device* device) { return *reinterpret_cast<Script*>(device); }
ID3D12Device* made(const Script& s) {
  g_made.push_back(new Script(s));
  return reinterpret_cast<ID3D12Device*>(g_made.back());
}

int g_object = 0;  // stand-in factory, adapters' base, device10s and lists point here (+ index)

void install() {
  ho::DeviceCalls c;
  c.factory6 = []() -> void* {
    say(std::format("factory {}", g_factory));
    if (g_factory) return &g_object;
    (void)ho::error_from_thread(static_cast<i32>(0x8000'4002u));
    return nullptr;
  };
  c.enum_adapter = [](void*, u32 idx, i32 pref) -> void* {
    say(std::format("enum {} {}", idx, pref));
    if (idx < g_adapters.size()) return &g_adapters[idx];
    (void)ho::error_from_thread(static_cast<i32>(0x887A'0002u));
    return nullptr;
  };
  c.adapter_desc = [](void* adapter, ho::AdapterInfo* out) {
    const AdapterScript& a = *static_cast<AdapterScript*>(adapter);
    say(std::format("desc {} {}", &a - g_adapters.data(), a.desc.has_value()));
    if (!a.desc) {
      (void)ho::error_from_thread(static_cast<i32>(0x8007'0057u));
      return false;
    }
    *out = *a.desc;
    return true;
  };
  c.create_device = [](void* adapter, u32 level, ID3D12Device** device) -> i32 {
    const AdapterScript& a = adapter == nullptr ? g_default : *static_cast<AdapterScript*>(adapter);
    say(std::format("create {} {:#x} {} {}", a.device.id, level, hex(a.create_hr), a.made));
    if (a.made) *device = made(a.device);
    return a.create_hr;
  };
  c.check_feature = [](ID3D12Device* device, ho::Feature f, ho::Features* io) -> i32 {
    const Script& s = of(device);
    say(std::format("q {} feature {}", s.id, static_cast<u32>(f)));
    switch (f) {
      case ho::Feature::Options3: io->barycentrics = s.bary != 0; return s.bary_hr;
      case ho::Feature::Options7: io->mesh_tier = s.tier; return s.tier_hr;
      case ho::Feature::ShaderModel:
        say(std::format("q {} asks model {:#x}", s.id, io->shader_model));
        io->shader_model = s.model;
        return s.model_hr;
      case ho::Feature::Options12:
        io->enhanced_barriers = s.enhanced != 0;
        io->relaxed_casting = s.relaxed != 0;
        return s.o12_hr;
      case ho::Feature::Options2: io->depth_bounds = s.bounds != 0; return s.bounds_hr;
      case ho::Feature::UavOfDepthStencil:
        io->depth_stencil_uav = false;
        io->d32s8_interleaved = false;
        return static_cast<i32>(0x8007'0057u);
      default: std::abort();
    }
  };
  c.device10 = [](ID3D12Device* device, ID3D12Device10** out) -> i32 {
    const Script& s = of(device);
    say(std::format("q {} device10", s.id));
    if (s.device10 >= 0) *out = reinterpret_cast<ID3D12Device10*>(&g_object);
    return s.device10;
  };
  c.closed_list = [](ID3D12Device* device, void** list) -> i32 {
    const Script& s = of(device);
    say(std::format("q {} closed_list 0", s.id));
    if (s.list >= 0) *list = device;
    return s.list;
  };
  c.list7 = [](void* list) -> i32 {
    const Script& s = of(static_cast<ID3D12Device*>(list));
    say(std::format("q {} list7", s.id));
    return s.list7;
  };
  c.adapter_luid = [](ID3D12Device* device) {
    say(std::format("q {} luid", of(device).id));
    return of(device).luid;
  };
  c.release = [](void*) {};
  c.set_device_adapter = [](ho::Luid l) { say(std::format("set_device_adapter {} {}", l.low, l.high)); };
  c.log = [](Level level, std::string_view text) {
    say(std::format("{} {}", level == Level::Info ? "INFO" : "OTHER", text));
  };
  ho::set_device_calls(c);
}

void result(std::string& out, const std::expected<void, ho::WinError>& r) {
  out += r ? std::string("ok\n") : std::format("err {} {}\n", hex(r.error().code()), ho::error_text(r.error()));
}

void device_choice(Mix& m, std::string& out) {
  g_factory = m.below(8) != 0;
  const u32 n = m.below(5);
  g_adapters.clear();
  for (u32 i = 0; i < n; ++i) {
    AdapterScript a;
    const bool has_desc = m.below(6) != 0;
    const ho::AdapterInfo d = desc(m);
    if (has_desc) a.desc = d;
    a.create_hr = answer(m, 3);
    a.made = m.below(8) != 0;
    a.device = script(m, i + 1);
    g_adapters.push_back(a);
  }
  g_default.create_hr = answer(m, 3);
  g_default.made = m.below(8) != 0;
  g_default.device = script(m, 100);
  std::expected<ID3D12Device*, ho::WinError> got = ho::create_host_device();
  out += got ? std::format("ok {}\n", of(*got).id)
             : std::format("err {} {}\n", hex(got.error().code()), ho::error_text(got.error()));
}

void barriers(Mix& m, std::string& out) {
  ID3D12Device* device = made(script(m, 7));
  result(out, ho::enhanced_barriers(device));
}

std::string option_text(std::optional<bool> v) { return v ? std::format("Some({})", *v) : std::string("None"); }

void features(Mix& m, std::string& out) {
  ID3D12Device* device = made(script(m, 9));
  const std::optional<bool> b = ho::barycentrics_supported(device);
  const std::optional<bool> s = ho::mesh_shaders_supported(device);
  const bool mesh = ho::mesh_shaders_of(device);
  const ho::Casting casting = ho::format_casting_of(device);
  const bool device10 = ho::device10_of(device) != nullptr;
  const bool bounds = ho::depth_bounds_of(device);
  out += std::format("bary {} mesh {} {} casting {} {} {} device10 {} bounds {}\n", option_text(b), option_text(s),
                     mesh, casting.device != nullptr, casting.relaxed, casting.device10, device10, bounds);
}

void errors(Mix& m, std::string& out) {
  const i32 c = code(m);
  ho::WinError e = ho::error_from_thread(c);
  out += std::format("from {} {} {}\n", hex(c), hex(e.code()), ho::error_text(e));
  e = ho::error_from_hresult(c);
  out += std::format("hresult {} {}\n", hex(e.code()), ho::error_text(e));
  const i32 c2 = code(m);
  const u32 msg = m.below(static_cast<u32>(MESSAGES.size()));
  e = ho::error_new(c2, MESSAGES[msg]);
  out += std::format("new {} {} {} {}\n", hex(c2), msg, hex(e.code()), ho::error_text(e));
  const ho::WinError e2 = ho::error_new(e.code(), "again: the code of the one before");
  out += std::format("again {} {}\n", hex(e2.code()), ho::error_text(e2));
  e = ho::error_empty();
  out += std::format("empty {} {}\n", hex(e.code()), ho::error_text(e));
}

int cases(u64 n) {
  install();
  Mix m{0x4057'de71};
  std::string all;
  for (u64 i = 0; i < n; ++i) {
    const u32 g = m.below(4);
    std::string out;
    switch (g) {
      case 0: device_choice(m, out); break;
      case 1: barriers(m, out); break;
      case 2: features(m, out); break;
      default: errors(m, out); break;
    }
    for (Script* s : g_made) delete s;
    g_made.clear();
    all += std::format("c{} g{}\n", i, g);
    all += g_log;
    g_log.clear();
    all += out;
    if (all.size() > (1u << 20)) {
      std::fwrite(all.data(), 1, all.size(), stdout);
      all.clear();
    }
  }
  std::fwrite(all.data(), 1, all.size(), stdout);
  return 0;
}

}  // namespace

int gpu_host_device_run(int argc, char** argv) {
  if (argc < 3 || std::strcmp(argv[1], "gpu-host-device") != 0) return -1;
  return cases(std::strtoull(argv[2], nullptr, 10));
}
