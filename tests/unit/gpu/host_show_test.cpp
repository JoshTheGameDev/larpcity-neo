// host.rs's Host::present (gpu/host_show.h) on stand-in calls: no window is made or shown and no device is used. Each
// test saves the tables and statics it changes and puts them back, and drops the presenter it made.
#include "larp/gpu/host_show.h"
#include "larp/gpu/aggregate_return.h"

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
                       ID3D12Resource*, i32, bool, bool) { return true; };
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
  LARP_AGGREGATE_FORWARD(D3D12_RESOURCE_DESC)
  D3D12_RESOURCE_DESC STDMETHODCALLTYPE GetDesc() LARP_AGGREGATE_OVERRIDE {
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
                       ID3D12Resource*, i32, bool blend, bool) {
    g_said.push_back(std::format("plane blend={}", blend ? 1 : 0));
    return true;
  };
  static larp::gpu::slfg::HudlessTag* s_captured = nullptr;
  s_captured = &captured;
  c.slfg_before_present = [](u64, std::array<u32, 2>, u32, larp::gpu::slfg::HudlessTag tag,
                             larp::gpu::slfg::UiTag) { *s_captured = std::move(tag); };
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
                       ID3D12Resource* plane, i32, bool blend, bool) {
    g_said.push_back(std::format("plane {}<-{} blend={}", reinterpret_cast<usize>(target),
                                 reinterpret_cast<usize>(plane), blend ? 1 : 0));
    return true;
  };
  c.retire = [](std::vector<ID3D12Resource*> buffers) {
    for (ID3D12Resource* r : buffers) {
      g_said.push_back(std::format("retire {}", reinterpret_cast<usize>(r)));
    }
  };
  c.slfg_before_present = [](u64, std::array<u32, 2>, u32, larp::gpu::slfg::HudlessTag tag,
                             larp::gpu::slfg::UiTag) { *s_captured = std::move(tag); };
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
  c.slfg_before_present = [](u64, std::array<u32, 2>, u32, larp::gpu::slfg::HudlessTag tag,
                             larp::gpu::slfg::UiTag) { *s_captured = std::move(tag); };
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

TEST(gpu_host_show_streamline_renders_dedicated_ui_ring_in_hdr10_and_sdr) {
  const Saved saved;
  static std::vector<void*> s_released;
  static std::vector<void*> s_retired;
  s_released.clear();
  s_retired.clear();

  ho::PresentCalls pc = presenting();
  pc.release = [](void* p) { s_released.push_back(p); };
  ho::set_present_calls(pc);

  static u32 s_format = 24;
  static larp::gpu::slfg::HudlessTag* s_hud = nullptr;
  static larp::gpu::slfg::UiTag* s_ui = nullptr;
  larp::gpu::slfg::HudlessTag hud_tag;
  larp::gpu::slfg::UiTag ui_tag;
  s_hud = &hud_tag;
  s_ui = &ui_tag;

  ho::ShowCalls c = showing();
  c.desc = [](ID3D12Resource*) { return ho::ShownDesc{static_cast<i32>(s_format), 1920, 1080}; };
  c.slfg_live = [] { return true; };
  c.slfg_hudless_enabled = [] { return true; };
  c.slfg_ui_recomp_enabled = [] { return true; };
  c.hudless_create = [](const ho::Host&, u32, u32, i32 fmt, i32) -> ID3D12Resource* {
    g_said.push_back(std::format("create_slot f{}", fmt));
    return static_cast<ID3D12Resource*>(at(fmt == 10 ? 0x901 : fmt == 24 ? 0x801 : 0x902));
  };
  c.hudless_presented = [](ID3D12Resource*) -> ID3D12Resource* { return nullptr; };
  c.barrier = [](ID3D12GraphicsCommandList*, const ho::Transition& t) {
    g_said.push_back(std::format("barrier {} {:#x}>{:#x}", reinterpret_cast<usize>(t.resource), t.before, t.after));
  };
  c.clear_rtv = [](const ho::Host&, ID3D12GraphicsCommandList*, ID3D12Resource* target) {
    g_said.push_back(std::format("clear_rtv {}", reinterpret_cast<usize>(target)));
  };
  c.planes_record = [](const ho::Host&, ID3D12GraphicsCommandList*, ID3D12Resource* target, std::array<u32, 2>, i32 fmt,
                       ID3D12Resource*, i32, bool blend, bool ui_capture) {
    g_said.push_back(std::format("plane {} f{} blend={} ui_capture={}", reinterpret_cast<usize>(target), fmt,
                                 blend ? 1 : 0, ui_capture ? 1 : 0));
    return true;
  };
  c.slfg_before_present = [](u64, std::array<u32, 2>, u32, larp::gpu::slfg::HudlessTag hud,
                             larp::gpu::slfg::UiTag ui) {
    *s_hud = std::move(hud);
    *s_ui = std::move(ui);
  };
  c.reflex_presenting = [] { return u64{1}; };
  c.slfg_after_present = [] {};
  ho::set_show_calls(c);

  ho::Host host;
  const auto shown = texture();
  const auto ui_plane = texture();
  const std::array<std::shared_ptr<rs::HostTexture>, 1> over{ui_plane};

  // HDR10 backbuffer (format 24) must allocate UI slot in R16G16B16A16_FLOAT (format 10), never R10G10B10A2.
  s_format = 24;
  CHECK(ho::present(host, *shown, over, 1) == std::optional<bool>(false));
  CHECK(hud_tag.resource == at(0x801) && hud_tag.format == 24);
  CHECK(ui_tag.resource == at(0x901) && ui_tag.format == 10);
  CHECK(std::ranges::find(g_said, std::string("create_slot f10")) != g_said.end());
  CHECK(std::ranges::find(g_said, std::format("barrier {} 0x40>0x4", 0x901)) != g_said.end());
  CHECK(std::ranges::find(g_said, std::format("clear_rtv {}", 0x901)) != g_said.end());
  CHECK(std::ranges::find(g_said, std::format("plane {} f24 blend=1 ui_capture=0", 0x77)) != g_said.end());
  CHECK(std::ranges::find(g_said, std::format("plane {} f10 blend=1 ui_capture=1", 0x901)) != g_said.end());
  CHECK(std::ranges::find(g_said, std::format("barrier {} 0x4>0x40", 0x901)) != g_said.end());

  // Switch to SDR (format 28): UI slot uses R8G8B8A8_UNORM (format 28).
  g_said.clear();
  hud_tag = {};
  ui_tag = {};
  s_format = 28;
  CHECK(ho::present(host, *shown, over, 2) == std::optional<bool>(false));
  CHECK(ui_tag.resource == at(0x902) && ui_tag.format == 28);
  CHECK(std::ranges::find(g_said, std::string("create_slot f28")) != g_said.end());
  CHECK(std::ranges::find(g_said, std::format("plane {} f28 blend=1 ui_capture=0", 0x77)) != g_said.end());
  CHECK(std::ranges::find(g_said, std::format("plane {} f28 blend=1 ui_capture=1", 0x902)) != g_said.end());

  hud_tag = {};
  ui_tag = {};
  ho::drop_presenter(host);
  CHECK(std::ranges::find(s_released, at(0x901)) != s_released.end());
  CHECK(std::ranges::find(s_released, at(0x902)) != s_released.end());
}

TEST(gpu_host_show_reflex_markers_bracket_execute_and_present_in_order) {
  const Saved saved;
  ho::set_present_calls(presenting());

  ho::ShowCalls c = showing();
  c.slfg_live = [] { return true; };
  c.slfg_hudless_enabled = [] { return false; };
  c.reflex_claim_frame = [] {
    g_said.emplace_back("claim_frame");
    return u64{42};
  };
  c.execute = [](const ho::Host&, larp::gpu::list::HostList*) { g_said.emplace_back("execute"); };
  c.reflex_submit_end = [](u64 f) { g_said.push_back(std::format("submit_end {}", f)); };
  c.slfg_before_present = [](u64 f, std::array<u32, 2>, u32, larp::gpu::slfg::HudlessTag,
                             larp::gpu::slfg::UiTag) {
    g_said.push_back(std::format("slfg_before_present {}", f));
  };
  c.reflex_present_start = [](u64 f) { g_said.push_back(std::format("present_start {}", f)); };
  c.slfg_after_present = [] { g_said.emplace_back("slfg_after_present"); };
  c.reflex_present_end = [](u64 f) { g_said.push_back(std::format("present_end {}", f)); };
  ho::set_show_calls(c);

  ho::Host host;
  const auto shown = texture();
  g_said.clear();
  CHECK(ho::present(host, *shown, {}, 1) == std::optional<bool>(false));

  std::vector<std::string> seq;
  for (const std::string& s : g_said) {
    if (s == "claim_frame" || s == "execute" || s.starts_with("submit_end") ||
        s.starts_with("slfg_before_present") || s.starts_with("present_start") || s == "Present" ||
        s == "slfg_after_present" || s.starts_with("present_end")) {
      seq.push_back(s);
    }
  }
  const std::vector<std::string> want{
      "claim_frame",       "execute", "submit_end 42",      "slfg_before_present 42",
      "present_start 42",  "Present", "slfg_after_present", "present_end 42",
  };
  CHECK(seq == want);

  ho::drop_presenter(host);
}

TEST(gpu_host_show_streamline_skips_ui_ring_when_title_hudless_used) {
  const Saved saved;
  ho::set_present_calls(presenting());

  static ID3D12Resource* s_title_hudless = nullptr;
  static larp::gpu::slfg::HudlessTag* s_hud = nullptr;
  static larp::gpu::slfg::UiTag* s_ui = nullptr;
  larp::gpu::slfg::HudlessTag hud_tag;
  larp::gpu::slfg::UiTag ui_tag;
  s_hud = &hud_tag;
  s_ui = &ui_tag;

  ho::ShowCalls c = showing();
  c.slfg_live = [] { return true; };
  c.slfg_hudless_enabled = [] { return true; };
  c.slfg_ui_recomp_enabled = [] { return true; };
  c.hudless_create = [](const ho::Host&, u32, u32, i32 fmt, i32) -> ID3D12Resource* {
    return static_cast<ID3D12Resource*>(at(fmt == 10 ? 0x901 : 0x801));
  };
  c.hudless_presented = [](ID3D12Resource*) -> ID3D12Resource* { return s_title_hudless; };
  c.clear_rtv = [](const ho::Host&, ID3D12GraphicsCommandList*, ID3D12Resource*) {};
  c.retire = [](std::vector<ID3D12Resource*>) {};
  c.slfg_before_present = [](u64, std::array<u32, 2>, u32, larp::gpu::slfg::HudlessTag hud,
                             larp::gpu::slfg::UiTag ui) {
    *s_hud = std::move(hud);
    *s_ui = std::move(ui);
  };
  c.reflex_presenting = [] { return u64{1}; };
  c.slfg_after_present = [] {};
  ho::set_show_calls(c);

  ho::Host host;
  const auto shown = texture();
  const auto ui_plane = texture();
  const std::array<std::shared_ptr<rs::HostTexture>, 1> over{ui_plane};

  // When title_hudless was used, ui_tag must remain empty even with overlay planes present.
  s_title_hudless = static_cast<ID3D12Resource*>(at(0x99));
  CHECK(ho::present(host, *shown, over, 1) == std::optional<bool>(false));
  CHECK(hud_tag.resource != nullptr);
  CHECK(ui_tag.resource == nullptr);

  // Without title_hudless, ui_tag is populated from over.
  hud_tag = {};
  ui_tag = {};
  s_title_hudless = nullptr;
  CHECK(ho::present(host, *shown, over, 2) == std::optional<bool>(false));
  CHECK(hud_tag.resource != nullptr);
  CHECK(ui_tag.resource != nullptr);

  hud_tag = {};
  ui_tag = {};
  ho::drop_presenter(host);
}

TEST(gpu_host_show_streamline_retires_ui_ring_when_ui_recomp_turns_off) {
  const Saved saved;
  static std::vector<void*> s_retired;
  static u64 s_finished = 0;
  static u64 s_next_flight = 0;
  static bool s_ui_recomp = true;
  static larp::gpu::slfg::HudlessTag* s_hud = nullptr;
  static larp::gpu::slfg::UiTag* s_ui = nullptr;

  s_retired.clear();
  s_finished = 0;
  s_next_flight = 0;
  s_ui_recomp = true;

  ho::set_present_calls(presenting());

  larp::gpu::slfg::HudlessTag hud_tag;
  larp::gpu::slfg::UiTag ui_tag;
  s_hud = &hud_tag;
  s_ui = &ui_tag;

  ho::ShowCalls c = showing();
  c.desc = [](ID3D12Resource*) { return ho::ShownDesc{24, 1920, 1080}; };
  c.slfg_live = [] { return true; };
  c.slfg_hudless_enabled = [] { return true; };
  c.slfg_ui_recomp_enabled = [] { return s_ui_recomp; };
  c.late = [] { return true; };
  c.finished = [] { return s_finished; };
  c.execute_own = [](const ho::Host&, larp::gpu::list::HostList*, std::span<const usize>) { return ++s_next_flight; };
  c.hudless_create = [](const ho::Host&, u32, u32, i32 fmt, i32) -> ID3D12Resource* {
    return static_cast<ID3D12Resource*>(at(fmt == 10 ? 0x901 : 0x801));
  };
  c.hudless_presented = [](ID3D12Resource*) -> ID3D12Resource* { return nullptr; };
  c.clear_rtv = [](const ho::Host&, ID3D12GraphicsCommandList*, ID3D12Resource*) {};
  c.retire = [](std::vector<ID3D12Resource*> buffers) {
    for (ID3D12Resource* r : buffers) s_retired.push_back(r);
  };
  c.slfg_before_present = [](u64, std::array<u32, 2>, u32, larp::gpu::slfg::HudlessTag hud,
                             larp::gpu::slfg::UiTag ui) {
    *s_hud = std::move(hud);
    *s_ui = std::move(ui);
  };
  c.reflex_presenting = [] { return u64{1}; };
  c.slfg_after_present = [] {};
  ho::set_show_calls(c);

  ho::Host host;
  const auto shown = texture();
  const auto ui_plane = texture();
  const std::array<std::shared_ptr<rs::HostTexture>, 1> over{ui_plane};

  // Frame 1: UI recomposition active allocates the UI slot (0x901).
  CHECK(ho::present(host, *shown, over, 1) == std::optional<bool>(false));
  CHECK(ui_tag.resource == at(0x901));
  CHECK(s_retired.empty());

  // Release external tag refs while GPU flight is still in flight (s_finished == 0), then reject UI recomp.
  hud_tag = {};
  ui_tag = {};
  s_ui_recomp = false;

  // Frame 2: UI ring retires 0x901 via c.retire and stops populating ui_tag.
  CHECK(ho::present(host, *shown, over, 2) == std::optional<bool>(false));
  CHECK(ui_tag.resource == nullptr);
  CHECK(s_retired == (std::vector<void*>{at(0x901)}));

  // Frame 3: ring metadata was zeroed, so 0x901 is not retired twice.
  hud_tag = {};
  ui_tag = {};
  CHECK(ho::present(host, *shown, over, 3) == std::optional<bool>(false));
  CHECK(ui_tag.resource == nullptr);
  CHECK(s_retired.size() == 1);

  hud_tag = {};
  ui_tag = {};
  ho::drop_presenter(host);
}
