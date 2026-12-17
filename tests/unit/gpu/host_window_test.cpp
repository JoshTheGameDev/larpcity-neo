// host.rs's window tests (alt_enter_tests, presenter_window_proc_tests, borderless_tests at 06c7b857) on
// gpu/host_window.h, on stand-in calls: no window is made or shown. Each test saves the tables and statics it changes
// and puts them back.
#include "larp/gpu/host_window.h"

#include <mutex>
#include <tuple>
#include <vector>

#include "check.h"
#include "larp/gpu/host_present.h"
#include "larp/hle/gpu_hooks.h"

namespace {

namespace ho = larp::gpu::host;
using larp::iptr;
using larp::u32;
using larp::u8;
using larp::usize;

// What the callback was last given: 0 nothing, 1 windowed, 2 borderless.
u8 g_given = 0;
void record(bool borderless) { g_given = borderless ? 2 : 1; }

std::vector<std::tuple<usize, u32, usize, iptr>> g_recorded;
bool test_handler(void* hwnd, u32 message, usize wparam, iptr lparam) {
  g_recorded.emplace_back(reinterpret_cast<usize>(hwnd), message, wparam, lparam);
  return message == ho::kWmLButtonDown;
}

usize g_defaulted = 0;

struct Saved {
  ho::WindowCalls calls = ho::window_calls();
  std::optional<ho::Windowed> windowed = ho::detail::windowed();
  usize shown = ho::g_shown_in.load();
  ho::WindowMessageHandler handler = ho::on_presenter_message(nullptr);
  Saved() {
    g_recorded.clear();
    g_defaulted = 0;
    // Nothing reaches Win32: the default procedure is counted, the rest fail or answer nothing.
    ho::WindowCalls c;
    c.def_window_proc = [](void*, u32, usize, iptr) {
      ++g_defaulted;
      return iptr{0};
    };
    c.set_window_pos = [](void*, std::optional<iptr>, larp::i32, larp::i32, larp::i32, larp::i32,
                          u32) -> std::expected<void, ho::WinError> { return {}; };
    c.get_placement = [](void*, ho::Placement*) -> std::expected<void, ho::WinError> {
      return std::unexpected(ho::error_empty());
    };
    c.monitor_from_window = [](void*, u32) -> void* { return nullptr; };
    c.monitor_info = [](void*, ho::MonitorInfo*) { return false; };
    c.log = [](larp::Level, std::string_view) {};
    ho::set_window_calls(c);
  }
  ~Saved() {
    (void)ho::on_presenter_message(handler);
    ho::g_shown_in.store(shown);
    ho::detail::set_windowed(windowed);
    ho::set_window_calls(calls);
    g_recorded.clear();
  }
};

ho::Windowed a_window_before() { return ho::Windowed{1, 0, 0, ho::Placement{}, false}; }

bool short_(bool exact, bool composed, bool wine) { return ho::Borderless{exact, composed, wine}.stays_short(); }

// A window's style as the stand-in calls keep it, and whether they say it runs under Wine.
iptr g_style = 0;
bool g_wine = false;

// Stand-in calls under which a window of style `g_style` is on a monitor of 1920 by 1080.
void use_a_known_window() {
  ho::WindowCalls c;
  c.get_long = [](void*, larp::i32 index) { return index == ho::kGwlStyle ? g_style : iptr{0}; };
  c.set_long = [](void*, larp::i32 index, iptr value) {
    if (index == ho::kGwlStyle) g_style = value;
    return iptr{0};
  };
  c.get_placement = [](void*, ho::Placement*) -> std::expected<void, ho::WinError> { return {}; };
  c.set_placement = [](void*, const ho::Placement&) -> std::expected<void, ho::WinError> { return {}; };
  c.monitor_from_window = [](void*, u32) -> void* { return reinterpret_cast<void*>(usize{1}); };
  c.monitor_info = [](void*, ho::MonitorInfo* info) {
    info->monitor = ho::Rect{0, 0, 1920, 1080};
    return true;
  };
  c.on_wine = [] { return g_wine; };
  ho::set_window_calls(c);
}

constexpr iptr kFrame = static_cast<iptr>(ho::kWsOverlappedWindow);
constexpr iptr kPopup = static_cast<iptr>(ho::kWsPopup);
constexpr iptr kVisible = static_cast<iptr>(ho::kWsVisible);
constexpr iptr kMaximize = static_cast<iptr>(ho::kWsMaximize);

}  // namespace

// The callback gets the mode the window ended in: borderless after a switch to it, windowed after the way back, the
// unchanged mode after a switch that could not be made, and nothing is called without one.
TEST(gpu_host_window_key_switch_reports_the_resulting_mode) {
  const Saved saved;
  ho::detail::set_windowed(a_window_before());
  ho::report_key_switch(&record);
  const u8 to_borderless = g_given;
  ho::detail::set_windowed(std::nullopt);
  ho::report_key_switch(&record);
  const u8 to_windowed = g_given;
  g_given = 0;
  ho::report_key_switch(&record);
  const u8 after_failure = g_given;
  g_given = 0;
  ho::report_key_switch(nullptr);
  const u8 unregistered = g_given;
  CHECK(to_borderless == 2);
  CHECK(to_windowed == 1);
  CHECK(after_failure == 1);
  CHECK(unregistered == 0);
}

TEST(gpu_host_window_proc_routes_messages_to_registered_handler) {
  const Saved saved;
  void* fake = reinterpret_cast<void*>(usize{0x5050});
  using Rec = std::tuple<usize, u32, usize, iptr>;

  // With no handler installed, messages pass through unconsumed.
  CHECK(!ho::dispatch_presenter_message(fake, ho::kWmLButtonDown, 1, 2));
  CHECK(!ho::handle_presenter_window_proc(fake, ho::kWmLButtonDown, 1, 2));

  // Installed, and none before.
  CHECK(ho::on_presenter_message(&test_handler) == nullptr);

  // A consumed message: true / 0 without the default procedure.
  CHECK(ho::dispatch_presenter_message(fake, ho::kWmLButtonDown, 0x11, 0x22));
  CHECK(ho::window_proc(fake, ho::kWmLButtonDown, 0x33, 0x44) == 0);
  CHECK(g_defaulted == 0);

  // An unconsumed one passes through.
  CHECK(!ho::handle_presenter_window_proc(fake, ho::kWmMouseMove, 0x55, 0x66));
  CHECK((g_recorded == std::vector<Rec>{Rec{0x5050, ho::kWmLButtonDown, 0x11, 0x22},
                                        Rec{0x5050, ho::kWmLButtonDown, 0x33, 0x44},
                                        Rec{0x5050, ho::kWmMouseMove, 0x55, 0x66}}));
  g_recorded.clear();

  // SC_KEYMENU (with low-nibble modifiers) is swallowed before the handler; other WM_SYSCOMMANDs reach it.
  CHECK(ho::window_proc(fake, ho::kWmSysCommand, usize{ho::kScKeyMenu} | 0x0003, 0) == 0);
  CHECK(g_recorded.empty());
  CHECK(!ho::handle_presenter_window_proc(fake, ho::kWmSysCommand, ho::kScRestore, 0));
  CHECK((g_recorded == std::vector<Rec>{Rec{0x5050, ho::kWmSysCommand, ho::kScRestore, 0}}));
  g_recorded.clear();

  // Alt+Enter on SHOWN_IN comes before the handler (a repeatless WM_SYSCHAR switches nothing); F10 reaches it.
  ho::g_shown_in.store(0x5050);
  CHECK(ho::window_proc(fake, ho::kWmSysChar, usize{'\r'}, iptr{1} << 29) == 0);
  CHECK(g_recorded.empty());
  CHECK(!ho::handle_presenter_window_proc(fake, ho::kWmSysKeyDown, 0x79, iptr{1} << 29));
  CHECK((g_recorded == std::vector<Rec>{Rec{0x5050, ho::kWmSysKeyDown, 0x79, iptr{1} << 29}}));

  // Swapping back to none gives the handler back and stops the dispatch.
  CHECK(ho::on_presenter_message(nullptr) == &test_handler);
  g_recorded.clear();
  CHECK(!ho::dispatch_presenter_message(fake, ho::kWmLButtonDown, 1, 2));
  CHECK(g_recorded.empty());
}

TEST(gpu_host_window_windows_keeps_a_pixel_off_only_for_composed_flip) {
  CHECK(short_(false, true, false));
  CHECK(!short_(false, false, false));
  CHECK(!short_(true, true, false));
}

// winex11 sets _NET_WM_STATE_FULLSCREEN only for a window that covers its whole monitor.
TEST(gpu_host_window_wine_covers_its_monitor_exactly) {
  CHECK(!short_(false, true, true));
  CHECK(!short_(false, false, true));
  CHECK(!short_(true, true, true));
}

// larp-gpu host.rs `fullscreen_tests` (upstream #4195, #6415): the frame goes, WS_POPUP is set only under Wine, and a
// Wine window also loses WS_MAXIMIZE; the bits are winuser.h's.
TEST(gpu_host_window_borderless_style_drops_frame_sets_popup_only_on_wine_and_is_idempotent) {
  static_assert(ho::kWsPopup == 0x8000'0000u && ho::kWsVisible == 0x1000'0000u && ho::kWsMaximize == 0x0100'0000u);
  const iptr initial = kFrame | kVisible;
  const iptr wine = ho::borderless_style(initial, true);
  static_assert((wine & kFrame) == 0);
  static_assert((wine & kPopup) != 0);
  static_assert((wine & kVisible) != 0);
  CHECK(ho::borderless_style(wine, true) == wine);

  const iptr native = ho::borderless_style(initial, false);
  static_assert((native & kFrame) == 0);
  static_assert((native & kPopup) == 0);
  static_assert((native & kVisible) != 0);
  CHECK(ho::borderless_style(native, false) == native);
}

TEST(gpu_host_window_borderless_style_unmaximizes_only_on_wine_and_restore_maximizes_again) {
  const iptr maximized = kFrame | kVisible | kMaximize;
  const iptr wine = ho::borderless_style(maximized, true);
  static_assert((wine & kMaximize) == 0);
  static_assert((wine & kVisible) != 0);
  static_assert((wine & kPopup) != 0);
  CHECK((ho::borderless_style(maximized, false) & kMaximize) != 0);
  const iptr back = ho::restored_style(maximized, wine);
  static_assert((back & kMaximize) != 0);
  static_assert((back & kPopup) == 0);
}

TEST(gpu_host_window_restored_style_preserves_live_visibility) {
  const iptr saved_hidden = kFrame;
  const iptr current_visible = kPopup | kVisible;
  const iptr restored = ho::restored_style(saved_hidden, current_visible);
  static_assert((restored & kVisible) != 0);
  static_assert((restored & kFrame) == saved_hidden);
}

// The switch itself, on stand-in calls: Wine's window loses WS_MAXIMIZE and gets WS_POPUP, a native one only loses
// the frame, and the way back keeps the live WS_VISIBLE of a style saved before the window was shown.
TEST(gpu_host_window_switch_applies_the_style_by_host_and_restores_visible) {
  const Saved saved;
  for (const bool wine : {true, false}) {
    use_a_known_window();
    g_wine = wine;
    const iptr hwnd_style = kFrame | kVisible | kMaximize;
    g_style = hwnd_style;
    ho::detail::set_windowed(std::nullopt);
    ho::switch_borderless(reinterpret_cast<void*>(usize{0x5050}));
    CHECK(ho::detail::windowed().has_value());
    CHECK((g_style & kFrame) == 0);
    CHECK((g_style & kPopup) == (wine ? kPopup : 0));
    CHECK((g_style & kMaximize) == (wine ? 0 : kMaximize));
    CHECK((g_style & kVisible) != 0);
    ho::switch_borderless(reinterpret_cast<void*>(usize{0x5050}));
    CHECK(!ho::detail::windowed().has_value());
    CHECK(g_style == hwnd_style);
  }
  use_a_known_window();
  g_wine = true;
  g_style = kFrame;
  ho::detail::set_windowed(std::nullopt);
  ho::switch_borderless(reinterpret_cast<void*>(usize{0x5050}));
  g_style |= kVisible;
  ho::switch_borderless(reinterpret_cast<void*>(usize{0x5050}));
  CHECK((g_style & kVisible) != 0);
  g_wine = false;
}

// A switch whose place or monitor is not known leaves the window and WINDOWED as they were; set_borderless with no
// window shown posts nothing.
TEST(gpu_host_window_switch_unknown_place_and_nothing_shown) {
  const Saved saved;
  ho::detail::set_windowed(std::nullopt);
  ho::switch_borderless(reinterpret_cast<void*>(usize{0x5050}));
  CHECK(!ho::detail::windowed().has_value());
  ho::g_shown_in.store(0);
  CHECK(!ho::set_borderless(true));
}

// fill_window_hooks sets gpu_hooks' alt_enter and PresentCalls' window only.
TEST(gpu_host_window_fill_hooks) {
  const larp::hle::GpuHooks hooks = larp::hle::gpu_hooks();
  const ho::PresentCalls present = ho::present_calls();
  ho::fill_window_hooks();
  CHECK(larp::hle::gpu_hooks().alt_enter != nullptr);
  CHECK(ho::present_calls().window != nullptr);
  CHECK(ho::present_calls().is_window == present.is_window);
  larp::hle::set_gpu_hooks(hooks);
  ho::set_present_calls(present);
}
