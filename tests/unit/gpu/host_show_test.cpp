// host.rs's Host::present (gpu/host_show.h) on stand-in calls: no window is made or shown and no device is used. Each
// test saves the tables and statics it changes and puts them back, and drops the presenter it made.
#include "larp/gpu/host_show.h"

#include <algorithm>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "check.h"
#include "larp/gpu/host.h"
#include "larp/gpu/host_present.h"

namespace {

namespace ho = larp::gpu::host;
namespace rs = larp::gpu::resource;
using larp::i32;
using larp::iptr;
using larp::u32;
using larp::u64;
using larp::usize;

std::vector<std::string> g_said;
u32 g_desc_format = 28;
bool g_alive = true;

void* at(usize v) { return reinterpret_cast<void*>(v); }

struct Saved {
  ho::PresentCalls present = ho::present_calls();
  ho::ShowCalls show = ho::show_calls();
  usize shown = ho::g_shown_in.load();
  bool tearing = ho::g_tearing.load();
  bool oversized = ho::g_oversized_swapchain.load();
  iptr window = ho::g_present_window.load();
  u64 size = ho::g_output_size.load();
  Saved() {
    g_said.clear();
    g_desc_format = 28;
    g_alive = true;
  }
  ~Saved() {
    ho::set_show_calls(show);
    ho::set_present_calls(present);
    ho::g_shown_in.store(shown);
    ho::g_tearing.store(tearing);
    ho::g_oversized_swapchain.store(oversized);
    ho::g_present_window.store(window);
    ho::g_output_size.store(size);
  }
};

// The presenter's calls: the title's window 0x200, a 2560x1440 monitor, every object made.
ho::PresentCalls presenting() {
  ho::PresentCalls c;
  c.is_window = [](void*) { return g_alive; };
  c.enum_windows = [](bool (*visit)(void*, void*), void* context) { (void)visit(at(0x200), context); };
  c.window_process = [](void*) { return u32{7}; };
  c.current_process = [] { return u32{7}; };
  c.is_window_visible = [](void*) { return true; };
  c.set_dpi_context = [](iptr) { return iptr{0}; };
  c.monitor_from_window = [](void* hwnd) { return hwnd; };
  c.monitor_rect = [](void*) -> std::optional<ho::Rect> { return ho::Rect{0, 0, 2560, 1440}; };
  c.post_message = [](void*, u32) { return true; };
  c.env = [](const char*) -> std::optional<std::string> { return std::nullopt; };
  c.create_factory = []() -> std::expected<void*, ho::WinError> { return at(1); };
  c.cast = [](void* o, ho::Iface) -> std::expected<void*, ho::WinError> { return at(reinterpret_cast<usize>(o) + 10); };
  c.check_tearing = [](void*, i32* allowed) -> std::expected<void, ho::WinError> {
    *allowed = 0;
    return {};
  };
  c.create_swap_chain = [](void*, void*, void*, const ho::SwapDesc&) -> std::expected<void*, ho::WinError> {
    g_said.emplace_back("swap chain");
    return at(2);
  };
  c.parent_factory = [](void*) -> std::expected<void*, ho::WinError> { return at(3); };
  c.associate = [](void*, void*, u32) -> std::expected<void, ho::WinError> { return {}; };
  c.release = [](void*) {};
  c.hdr_apply_swap_chain = [](void*, i32) {};
  c.overlay_presented = [] {};
  c.new_list = [](const ho::Host&) -> std::expected<larp::gpu::list::HostList*, ho::WinError> {
    return static_cast<larp::gpu::list::HostList*>(at(0x40));
  };
  c.list_close = [](larp::gpu::list::HostList*) { g_said.emplace_back("close"); };
  c.drop_list = [](larp::gpu::list::HostList*) {};
  c.log_video_memory = [](const ho::Host&, std::string_view) {};
  c.log = [](larp::Level, std::string_view text) { g_said.emplace_back(text); };
  return c;
}

// Host::present's calls: textures of 1920x1080 in g_desc_format, nothing generated, not sent ahead.
ho::ShowCalls showing() {
  ho::ShowCalls c;
  c.desc = [](ID3D12Resource*) { return ho::ShownDesc{static_cast<i32>(g_desc_format), 1920, 1080}; };
  c.for_planes = [](std::pair<u32, u32> own, std::span<const std::pair<u32, u32>>) { return own; };
  c.exposure_active = [] { return false; };
  c.aspect_viewport = [](std::array<u32, 2>) { return false; };
  c.settle_now = [](usize) { g_said.emplace_back("settle"); };
  c.resize_buffers = [](void*, u32, u32 w, u32 h, i32, u32) -> std::expected<void, ho::WinError> {
    g_said.push_back(std::format("resize {}x{}", w, h));
    return {};
  };
  c.back_index = [](void*) { return u32{0}; };
  c.back_buffer = [](void*, u32) -> std::expected<ID3D12Resource*, ho::WinError> {
    return static_cast<ID3D12Resource*>(at(0x77));
  };
  c.present = [](void*, u32, u32) {
    g_said.emplace_back("Present");
    return 0;
  };
  c.late = [] { return false; };
  c.finished = [] { return u64{0}; };
  c.list_reset = [](larp::gpu::list::HostList*) { g_said.emplace_back("reset"); };
  c.command_list = [](larp::gpu::list::HostList* l) { return reinterpret_cast<ID3D12GraphicsCommandList*>(l); };
  c.cardzones_layer = [](ID3D12GraphicsCommandList*, bool, const char*) {};
  c.cardzones_layer_close = [](ID3D12GraphicsCommandList*) {};
  c.bracket = [](const rs::HostTexture&, u32) {
    return std::pair{std::vector<larp::gpu::barriers::Texture>{}, std::vector<larp::gpu::barriers::Texture>{}};
  };
  c.record_textures = [](ID3D12GraphicsCommandList*, std::span<const larp::gpu::barriers::Texture>) {};
  c.barrier = [](ID3D12GraphicsCommandList*, const ho::Transition& t) {
    g_said.push_back(std::format("barrier {:#x}>{:#x}", t.before, t.after));
  };
  c.copy_resource = [](ID3D12GraphicsCommandList*, ID3D12Resource*, ID3D12Resource*) { g_said.emplace_back("copy"); };
  c.planes_record = [](const ho::Host&, ID3D12GraphicsCommandList*, ID3D12Resource*, std::array<u32, 2>, i32,
                       ID3D12Resource*, i32, bool) { return true; };
  c.overlay_shown = [] { return false; };
  c.execute = [](const ho::Host&, larp::gpu::list::HostList*) { g_said.emplace_back("execute"); };
  c.now_ns = [] { return larp::i64{0}; };
  c.present_ahead = [](u64, u64, larp::i64) {};
  c.meter_frame = [](ho::Meter&, void*) { g_said.emplace_back("meter"); };
  return c;
}

// A texture whose resource is never touched: the stand-ins answer for it.
class Plain final : public ID3D12Resource {
 public:
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override {
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG left = --refs_;
    if (left == 0) delete this;
    return left;
  }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void** out) override {
    *out = nullptr;
    return E_NOINTERFACE;
  }
  HRESULT STDMETHODCALLTYPE Map(UINT, const D3D12_RANGE*, void**) override { return E_NOTIMPL; }
  void STDMETHODCALLTYPE Unmap(UINT, const D3D12_RANGE*) override {}
  D3D12_RESOURCE_DESC STDMETHODCALLTYPE GetDesc() override {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = 64;
    d.Height = 64;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    return d;
  }
  D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE GetGPUVirtualAddress() override { return 0; }
  HRESULT STDMETHODCALLTYPE WriteToSubresource(UINT, const D3D12_BOX*, const void*, UINT, UINT) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE ReadFromSubresource(void*, UINT, UINT, UINT, const D3D12_BOX*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetHeapProperties(D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS*) override { return E_NOTIMPL; }

 private:
  ~Plain() = default;
  ULONG refs_ = 1;
};

std::shared_ptr<rs::HostTexture> texture() { return rs::detail::texture_for_tests(new Plain(), 0, std::nullopt); }

}  // namespace

// A picture of a format no swap chain takes is not shown, and said.
TEST(gpu_host_show_unpresentable_format) {
  const Saved saved;
  ho::set_present_calls(presenting());
  ho::set_show_calls(showing());
  g_desc_format = 41;
  ho::Host host;
  const auto shown = texture();
  CHECK(!ho::present(host, *shown, {}, 1).has_value());
  CHECK(g_said.size() == 1 && g_said[0].find("cannot be presented format=41") != std::string::npos);
}

// The first present makes the presenter and copies the picture whole: to COPY_DEST, the copy, back to PRESENT, the
// list closed and executed, Present, the meter; the next one of another size makes the buffers again.
TEST(gpu_host_show_copy_then_resize) {
  const Saved saved;
  ho::set_present_calls(presenting());
  ho::set_show_calls(showing());
  ho::Host host;
  const auto shown = texture();
  CHECK(ho::present(host, *shown, {}, 1) == std::optional<bool>(false));
  CHECK(host.presenter.value != nullptr && ho::g_shown_in.load() == 0x200);
  std::vector<std::string> copy;
  for (const std::string& s : g_said) {
    if (s == "copy" || s == "Present" || s == "meter" || s == "execute" || s == "reset" || s.starts_with("barrier"))
      copy.push_back(s);
  }
  const std::vector<std::string> want{"reset", "barrier 0x0>0x400", "copy", "barrier 0x400>0x0", "execute", "Present",
                                      "meter"};
  CHECK(copy == want);
  g_said.clear();
  ho::ShowCalls c = showing();
  c.desc = [](ID3D12Resource*) { return ho::ShownDesc{28, 1280, 720}; };
  ho::set_show_calls(c);
  CHECK(ho::present(host, *shown, {}, 2) == std::optional<bool>(false));
  CHECK(g_said.size() > 2 && g_said[0] == "settle" && g_said[1] == "resize 1280x720");
  ho::drop_presenter(host);
  CHECK(host.presenter.value == nullptr);
}

// A presenter whose window went is dropped and made again for the title's current window.
TEST(gpu_host_show_window_gone) {
  const Saved saved;
  ho::set_present_calls(presenting());
  ho::set_show_calls(showing());
  ho::Host host;
  const auto shown = texture();
  CHECK(ho::present(host, *shown, {}, 1).has_value());
  g_said.clear();
  g_alive = false;
  CHECK(ho::present(host, *shown, {}, 2).has_value());
  CHECK(!g_said.empty() && g_said[0].starts_with("swap chain: its window was destroyed"));
  CHECK(std::ranges::count(g_said, std::string("swap chain")) == 1);
  ho::drop_presenter(host);
}

TEST(gpu_host_show_defers_resize_and_window_replacement_while_fg_holds_a_buffer) {
  const Saved saved;
  ho::set_present_calls(presenting());
  auto c = showing();
  c.dlssfg_before_resize = [] { return false; };
  ho::set_show_calls(c);
  ho::Host host;
  const auto shown = texture();
  const auto made = ho::present(host, *shown, {}, 1);
  REQUIRE(made.has_value());
  void* const original = host.presenter.value;
  c.desc = [](ID3D12Resource*) { return ho::ShownDesc{28, 1280, 720}; };
  ho::set_show_calls(c);
  g_said.clear();
  CHECK(!ho::present(host, *shown, {}, 2));
  CHECK(host.presenter.value == original && std::ranges::count(g_said, std::string("resize 1280x720")) == 0);
  g_alive = false;
  CHECK(!ho::present(host, *shown, {}, 3));
  CHECK(host.presenter.value == original && std::ranges::count(g_said, std::string("swap chain")) == 0);
  ho::drop_presenter(host);
  CHECK(!host.presenter.value);
}

TEST(gpu_host_show_streamline_captures_clean_hudless_before_overlay_planes) {
  const Saved saved;
  std::vector<void*> released;
  ho::PresentCalls pc = presenting();
  pc.release = [](void* p) {
    // Track release of the hudless resource created below.
    if (p == at(0x88)) g_said.emplace_back("release_hudless");
  };
  ho::set_present_calls(pc);

  larp::gpu::slfg::HudlessTag captured;
  ho::ShowCalls c = showing();
  c.slfg_live = [] { return true; };
  c.slfg_hudless_enabled = [] { return true; };
  c.hudless_create = [](const ho::Host&, u32 w, u32 h, i32 fmt, i32 state) -> ID3D12Resource* {
    g_said.push_back(std::format("hudless_create {}x{} f{} s={:#x}", w, h, fmt, state));
    return static_cast<ID3D12Resource*>(at(0x88));
  };
  c.hudless_presented = [](ID3D12Resource*) -> ID3D12Resource* { return nullptr; };
  c.copy_resource = [](ID3D12GraphicsCommandList*, ID3D12Resource* to, ID3D12Resource* from) {
    g_said.push_back(std::format("copy {}<-{}", reinterpret_cast<usize>(to), reinterpret_cast<usize>(from)));
  };
  c.planes_record = [](const ho::Host&, ID3D12GraphicsCommandList*, ID3D12Resource*, std::array<u32, 2>, i32,
                       ID3D12Resource*, i32, bool blend) {
    g_said.push_back(std::format("plane blend={}", blend ? 1 : 0));
    return true;
  };
  static larp::gpu::slfg::HudlessTag* s_captured = nullptr;
  s_captured = &captured;
  c.slfg_before_present = [](u64, std::array<u32, 2>, u32, larp::gpu::slfg::HudlessTag tag) {
    *s_captured = std::move(tag);
  };
  c.reflex_presenting = [] { return u64{1}; };
  c.slfg_after_present = [] {};
  ho::set_show_calls(c);

  ho::Host host;
  const auto shown = texture();
  const auto ui = texture();
  const std::array<std::shared_ptr<rs::HostTexture>, 1> over{ui};
  CHECK(ho::present(host, *shown, over, 1) == std::optional<bool>(false));
  CHECK(captured.resource == at(0x88));
  CHECK(captured.size == (std::array<u32, 2>{1920, 1080}));
  CHECK(captured.format == 28);
  CHECK(captured.keep != nullptr);

  // Clean HUD-less copy of `back` (0x77 -> 0x88) must be recorded BEFORE overlay planes (blend=1).
  const auto copy_it = std::ranges::find(g_said, std::string("copy 136<-119"));
  const auto blend_it = std::ranges::find(g_said, std::string("plane blend=1"));
  CHECK(copy_it != g_said.end() && blend_it != g_said.end() && copy_it < blend_it);

  captured = {};
  ho::drop_presenter(host);
  CHECK(std::ranges::count(g_said, std::string("release_hudless")) == 1);
  (void)released;
}

TEST(gpu_host_show_streamline_hudless_under_exposure_renders_title_hudless) {
  const Saved saved;
  ho::PresentCalls pc = presenting();
  pc.release = [](void* p) {
    if (p == at(0x88)) g_said.emplace_back("release_hudless");
    if (p == at(0x99)) g_said.emplace_back("release_title_hudless");
  };
  ho::set_present_calls(pc);

  static bool s_overlay_shown = false;
  static larp::gpu::slfg::HudlessTag* s_captured = nullptr;
  larp::gpu::slfg::HudlessTag captured;
  s_captured = &captured;

  ho::ShowCalls c = showing();
  c.slfg_live = [] { return true; };
  c.slfg_hudless_enabled = [] { return true; };
  c.exposure_active = [] { return true; };
  c.overlay_shown = [] { return s_overlay_shown; };
  c.overlay_record = [](const ho::Host&, ID3D12GraphicsCommandList*, ID3D12Resource*, i32, u32, u32) {
    return std::optional<std::vector<ID3D12Resource*>>{};
  };
  c.hudless_create = [](const ho::Host&, u32, u32, i32, i32) -> ID3D12Resource* {
    return static_cast<ID3D12Resource*>(at(0x88));
  };
  c.hudless_presented = [](ID3D12Resource*) -> ID3D12Resource* {
    return static_cast<ID3D12Resource*>(at(0x99));
  };
  c.barrier = [](ID3D12GraphicsCommandList*, const ho::Transition& t) {
    g_said.push_back(std::format("barrier {} {:#x}>{:#x}", reinterpret_cast<usize>(t.resource), t.before, t.after));
  };
  c.copy_resource = [](ID3D12GraphicsCommandList*, ID3D12Resource* to, ID3D12Resource* from) {
    g_said.push_back(std::format("copy {}<-{}", reinterpret_cast<usize>(to), reinterpret_cast<usize>(from)));
  };
  c.planes_record = [](const ho::Host&, ID3D12GraphicsCommandList*, ID3D12Resource* target, std::array<u32, 2>, i32,
                       ID3D12Resource* plane, i32, bool blend) {
    g_said.push_back(std::format("plane {}<-{} blend={}", reinterpret_cast<usize>(target),
                                 reinterpret_cast<usize>(plane), blend ? 1 : 0));
    return true;
  };
  c.retire = [](std::vector<ID3D12Resource*> buffers) {
    for (ID3D12Resource* r : buffers) {
      g_said.push_back(std::format("retire {}", reinterpret_cast<usize>(r)));
    }
  };
  c.slfg_before_present = [](u64, std::array<u32, 2>, u32, larp::gpu::slfg::HudlessTag tag) {
    *s_captured = std::move(tag);
  };
  c.reflex_presenting = [] { return u64{1}; };
  c.slfg_after_present = [] {};
  ho::set_show_calls(c);

  ho::Host host;
  const auto shown = texture();

  for (const bool ov : {false, true}) {
    s_overlay_shown = ov;
    g_said.clear();
    captured = {};
    CHECK(ho::present(host, *shown, {}, 1) == std::optional<bool>(false));
    CHECK(captured.resource == at(0x88));
    // Must render title_hudless (0x99) into hudless_slot (0x88), never copying back (0x77) into hudless_slot.
    CHECK(std::ranges::find(g_said, std::format("plane {}<-{} blend=0", 0x88, 0x99)) != g_said.end());
    CHECK(std::ranges::find(g_said, std::format("copy {}<-{}", 0x88, 0x77)) == g_said.end());
    CHECK(std::ranges::find(g_said, std::format("barrier {} 0x400>0x80", 0x99)) != g_said.end());
    CHECK(std::ranges::find(g_said, std::format("barrier {} 0x40>0x4", 0x88)) != g_said.end());
    CHECK(std::ranges::find(g_said, std::format("barrier {} 0x4>0x40", 0x88)) != g_said.end());
    CHECK(std::ranges::find(g_said, std::format("barrier {} 0x80>0x400", 0x99)) != g_said.end());
    CHECK(std::ranges::find(g_said, std::format("retire {}", 0x99)) != g_said.end());
    CHECK(std::ranges::find(g_said, std::string("release_title_hudless")) == g_said.end());
  }

  captured = {};
  g_said.clear();
  ho::drop_presenter(host);
  // Two presents allocated two ring slots (each returned at(0x88)), both released on drop_presenter.
  CHECK(std::ranges::count(g_said, std::string("release_hudless")) == 2);
}

TEST(gpu_host_show_streamline_hudless_ring_exhaustion_omits_tag_and_retires_in_flight) {
  const Saved saved;
  static std::vector<void*> s_released;
  static std::vector<void*> s_retired;
  static u64 s_finished = 0;
  static u64 s_next_flight = 0;
  static usize s_next_hud = 0x500;
  static larp::gpu::slfg::HudlessTag* s_captured = nullptr;

  s_released.clear();
  s_retired.clear();
  s_finished = 0;
  s_next_flight = 0;
  s_next_hud = 0x500;

  ho::PresentCalls pc = presenting();
  pc.release = [](void* p) {
    const usize v = reinterpret_cast<usize>(p);
    if (v >= 0x500 && v < 0x600) s_released.push_back(p);
  };
  ho::set_present_calls(pc);

  larp::gpu::slfg::HudlessTag captured;
  s_captured = &captured;

  ho::ShowCalls c = showing();
  c.slfg_live = [] { return true; };
  c.slfg_hudless_enabled = [] { return true; };
  c.late = [] { return true; };
  c.finished = [] { return s_finished; };
  c.execute_own = [](const ho::Host&, larp::gpu::list::HostList*, std::span<const usize>) { return ++s_next_flight; };
  c.hudless_create = [](const ho::Host&, u32, u32, i32, i32) -> ID3D12Resource* {
    return static_cast<ID3D12Resource*>(at(s_next_hud++));
  };
  c.hudless_presented = [](ID3D12Resource*) -> ID3D12Resource* { return nullptr; };
  c.retire = [](std::vector<ID3D12Resource*> buffers) {
    for (ID3D12Resource* r : buffers) s_retired.push_back(r);
  };
  c.slfg_before_present = [](u64, std::array<u32, 2>, u32, larp::gpu::slfg::HudlessTag tag) {
    *s_captured = std::move(tag);
  };
  c.reflex_presenting = [] { return u64{1}; };
  c.slfg_after_present = [] {};
  ho::set_show_calls(c);

  ho::Host host;
  const auto shown = texture();
  const auto ui = texture();
  const std::array<std::shared_ptr<rs::HostTexture>, 1> over{ui};

  // Fill all kHudlessRingSize slots while keeping external tag references alive.
  std::vector<larp::gpu::slfg::HudlessTag> kept_tags;
  for (usize i = 0; i < ho::kHudlessRingSize; ++i) {
    captured = {};
    CHECK(ho::present(host, *shown, over, 1 + i) == std::optional<bool>(false));
    CHECK(captured.resource != nullptr);
    kept_tags.push_back(std::move(captured));
  }

  // Ring is exhausted: next present must omit the HUD-less tag instead of overwriting slot 0.
  captured = {};
  CHECK(ho::present(host, *shown, over, 100) == std::optional<bool>(false));
  CHECK(captured.resource == nullptr);
  CHECK(std::ranges::any_of(g_said, [](const std::string& s) {
    return s.find("HUD-less ring exhausted") != std::string::npos;
  }));

  // Drop external tag refs while GPU flight has not finished (finished == 0).
  kept_tags.clear();
  CHECK(s_released.empty());

  // Resize while slots are still in flight: slots must go to c.retire, not inline pc.release.
  c.desc = [](ID3D12Resource*) { return ho::ShownDesc{28, 1280, 720}; };
  ho::set_show_calls(c);
  CHECK(ho::present(host, *shown, {}, 101) == std::optional<bool>(false));
  CHECK(s_retired.size() == ho::kHudlessRingSize);
  CHECK(s_released.empty());

  ho::drop_presenter(host);
}
