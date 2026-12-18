// slfg.rs part 1: the Rust's tests (LARP_FG_BACKEND's names, the plugin folders slInit is given, the card checked and
// the card the device was made on), the Streamline result names, the frame index, and one run on stand-in Streamline
// exports: init (folder, load, slInit, support), device_made (the device handed over, the queue made through the
// proxy), swap_chain_factory, swap_chain_made and Reflex; the calls table put back and the process state forgotten.
// Part 2: a present with the upscaler's inputs tagged, DLSS-G switched on and stepped down, what it showed, resizing,
// the menu's status, f32 as Rust's Debug; install() setting slfg's entries of the host's tables (each put back).
// shader_replace.h first: windows.h (through host_device.h) defines `interface`, a name it uses.
#include "larp/gpu/shader_replace.h"
#include "larp/gpu/slfg.h"

#include <cmath>
#include <limits>

#include <map>
#include <string>
#include <vector>

#include "check.h"
#include "larp/gpu/host.h"
#include "larp/gpu/host_present.h"
#include "larp/gpu/host_show.h"
#include "larp/gpu/present_hooks.h"

using namespace larp;
namespace sl = larp::gpu::slfg;
namespace abi = larp::gpu::slfg::abi;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

std::vector<std::string> g_seen;
std::map<void*, int> g_refs;
usize g_next = 0x100;
i32 g_reflex_said = 0;

void* made() {
  void* p = reinterpret_cast<void*>((g_next++) << 4);
  g_refs[p] = 1;
  return p;
}

i32 t_init(const abi::Preferences* p, u64 sdk) {
  g_seen.push_back("init " + std::to_string(p->num_paths_to_plugins) + " " + std::to_string(p->num_features_to_load) +
                   (sdk == abi::kSdkVersion ? " sdk" : " ?"));
  p->log_message_callback(abi::kLogWarn, "plugin 'sl.nis' since it is was not requested by the host");
  p->log_message_callback(abi::kLogError, "real trouble  \n");
  return 0;
}
i32 t_supported(u32 feature, const abi::AdapterInfo* info) {
  const auto* luid = reinterpret_cast<const sl::Luid*>(info->device_luid);
  g_seen.push_back("supported " + std::to_string(feature) + " " + std::to_string(luid->low_part));
  return 0;
}
i32 t_requirements(u32, abi::FeatureRequirements* r) {
  r->os_version_detected = abi::Version{10, 0, 22631};
  r->flags = abi::kRequiresHardwareScheduling;
  return 0;
}
i32 t_version(u32, abi::FeatureVersion* v) {
  v->version_sl = abi::Version{2, 7, 0};
  return 0;
}
i32 t_upgrade(void** raw) {
  g_seen.push_back("upgrade");
  *raw = made();
  return 0;
}
i32 t_native(void*, void** native) {
  *native = made();
  return 0;
}
i32 t_set_options(const abi::ReflexOptions* o) {
  g_reflex_said = static_cast<i32>(o->mode) + 40;
  return 0;
}
i32 t_sleep(const abi::FrameToken* token) { return static_cast<i32>(reinterpret_cast<usize>(token)); }
i32 t_marker(u32 kind, const abi::FrameToken*) { return static_cast<i32>(kind) + 100; }
i32 t_never() { return 0; }
u32 g_most = 3;
i32 g_state_code = 0;
u64 g_vram_estimate = 0;
abi::DlssgOptions g_last_state_options{};
bool g_state_options_seen = false;
i32 g_refuse_above = 99;
abi::DlssgOptions g_last_options{};
void* g_completion_fence = nullptr;
u64 g_completion_value = 0;
u64 g_fence_done = 0;
std::vector<u32> g_last_tag_kinds;
std::vector<void*> g_last_tag_resources;
std::vector<abi::Extent> g_last_tag_extents;
bool g_hudless_off_env = false;
bool g_ui_recomp_off_env = false;
bool g_menu_detect_on_env = false;
bool g_reject_ui_recomp = false;

i32 t_dlssg_set(const abi::ViewportHandle*, const abi::DlssgOptions* o) {
  g_last_options = *o;
  g_seen.push_back("dlssg " + std::to_string(o->mode) + " " + std::to_string(o->num_frames_to_generate) + " " +
                   std::to_string(o->num_back_buffers) + " " + std::to_string(o->color_width));
  if (g_reject_ui_recomp && o->mode == abi::kDlssgOn && o->enable_user_interface_recomposition == abi::kTrue) return 25;
  return o->mode == abi::kDlssgOn && static_cast<i32>(o->num_frames_to_generate) > g_refuse_above ? 2 : 0;
}
i32 t_dlssg_state(const abi::ViewportHandle*, abi::DlssgState* s, const abi::DlssgOptions* o) {
  s->num_frames_to_generate_max = g_most;
  s->num_frames_actually_presented = o == nullptr ? 3 : 0;
  s->status = o == nullptr ? 2 : 0;
  s->estimated_vram_usage_in_bytes = g_vram_estimate;
  s->inputs_processing_completion_fence = g_completion_fence;
  s->last_present_inputs_processing_completion_fence_value = g_completion_value;
  if (o != nullptr) {
    g_last_state_options = *o;
    g_state_options_seen = true;
  }
  return g_state_code;
}
i32 t_set_constants(const abi::Constants* c, const abi::FrameToken*, const abi::ViewportHandle*) {
  g_seen.push_back(std::string("constants reset=") + std::to_string(c->reset));
  return 0;
}
i32 t_set_tags(const abi::FrameToken*, const abi::ViewportHandle*, const abi::ResourceTag* tags, u32 n, void*) {
  std::string t = "tags";
  g_last_tag_kinds.clear();
  g_last_tag_resources.clear();
  g_last_tag_extents.clear();
  for (u32 i = 0; i < n; ++i) {
    g_last_tag_kinds.push_back(tags[i].kind);
    g_last_tag_resources.push_back(tags[i].resource != nullptr ? tags[i].resource->native : nullptr);
    g_last_tag_extents.push_back(tags[i].extent);
    t += tags[i].resource == nullptr ? " null" : " " + std::to_string(tags[i].extent.width);
  }
  g_seen.push_back(t);
  return 0;
}
i32 t_function(u32, const char* name, void** out) {
  const std::string n = name;
  *out = n == "slReflexSetOptions" ? reinterpret_cast<void*>(&t_set_options)
         : n == "slReflexSleep"    ? reinterpret_cast<void*>(&t_sleep)
         : n == "slPCLSetMarker"   ? reinterpret_cast<void*>(&t_marker)
         : n == "slDLSSGSetOptions" ? reinterpret_cast<void*>(&t_dlssg_set)
         : n == "slDLSSGGetState"  ? reinterpret_cast<void*>(&t_dlssg_state)
                                   : reinterpret_cast<void*>(&t_never);
  return 0;
}
i32 t_token(abi::FrameToken** token, const u32* index) {
  *token = reinterpret_cast<abi::FrameToken*>(static_cast<usize>(*index) * 2);
  return 0;
}
i32 t_set_device(void*) {
  g_seen.push_back("device");
  return 0;
}

sl::SlfgCalls stand_ins() {
  sl::SlfgCalls c;
  c.env = [](std::string_view name) -> std::optional<std::string> {
    if (name == "LARP_FG_BACKEND") return std::string(" SL ");
    if (name == "LARP_STREAMLINE_DIR") return std::string("C:\\sl");
    if (name == "LARP_STREAMLINE_VERIFY") return std::string("0");
    if (name == "LARP_SL_BUFFERS") return std::string("3");
    if (name == "LARP_FG_HUDLESS" && g_hudless_off_env) return std::string("0");
    if (name == "LARP_SLFG_UI_RECOMP" && g_ui_recomp_off_env) return std::string("0");
    if (name == "LARP_SLFG_MENU_DETECT" && g_menu_detect_on_env) return std::string("1");
    return std::nullopt;
  };
  c.is_file = [](const std::string&) { return true; };
  c.is_dir = [](const std::string&) { return false; };
  c.load_library = [](const std::u16string& file) -> std::expected<void*, std::string> {
    g_seen.push_back(std::u16string_view(file).starts_with(u"C:\\sl\\sl.interposer.dll") ? "load" : "load ?");
    return reinterpret_cast<void*>(0x5000);
  };
  c.get_proc = [](void*, const char* name) -> void* {
    const std::string n = name;
    if (n == "slInit") return reinterpret_cast<void*>(&t_init);
    if (n == "slIsFeatureSupported") return reinterpret_cast<void*>(&t_supported);
    if (n == "slGetFeatureRequirements") return reinterpret_cast<void*>(&t_requirements);
    if (n == "slGetFeatureVersion") return reinterpret_cast<void*>(&t_version);
    if (n == "slUpgradeInterface") return reinterpret_cast<void*>(&t_upgrade);
    if (n == "slGetNativeInterface") return reinterpret_cast<void*>(&t_native);
    if (n == "slGetFeatureFunction") return reinterpret_cast<void*>(&t_function);
    if (n == "slGetNewFrameToken") return reinterpret_cast<void*>(&t_token);
    if (n == "slSetD3DDevice") return reinterpret_cast<void*>(&t_set_device);
    if (n == "slSetConstants") return reinterpret_cast<void*>(&t_set_constants);
    if (n == "slSetTagForFrame") return reinterpret_cast<void*>(&t_set_tags);
    return reinterpret_cast<void*>(&t_never);
  };
  c.free_library = [](void*) { g_seen.push_back("free"); };
  c.adapters_by_preference = []() -> std::optional<std::vector<std::optional<sl::AdapterDesc>>> {
    std::vector<std::optional<sl::AdapterDesc>> v;
    v.push_back(sl::AdapterDesc{u"soft", sl::kAdapterFlagSoftware, sl::Luid{9, 0}});
    v.push_back(sl::AdapterDesc{u"card", 0, sl::Luid{7, 0}});
    return v;
  };
  c.adapter_luid = [](ID3D12Device*) { return sl::Luid{7, 0}; };
  c.create_queue = [](void*) -> std::expected<void*, sl::WinError> { return made(); };
  c.add_ref = [](void* o) { ++g_refs[o]; };
  c.release = [](void* o) { --g_refs[o]; };
  c.log = [](int level, std::string_view target, const std::string& text) {
    g_seen.push_back(std::to_string(level) + (target.empty() ? "" : " " + std::string(target)) + " " + text);
  };
  return c;
}

bool contains(const std::string& text) {
  for (const std::string& s : g_seen) {
    if (s.find(text) != std::string::npos) return true;
  }
  return false;
}

}  // namespace

TEST(slfg_backend_variable_asks_streamline_only_by_its_names) {
  const auto asks = [](std::string_view v) { return sl::asks_streamline(v); };
  CK(asks("streamline"));
  CK(asks("sl"));
  CK(asks("SL"));
  CK(asks(" Streamline\r"));
  CK(!sl::asks_streamline(std::nullopt));
  for (const std::string_view v : {"ngx", "NGX", "", "streamlin", "1"}) CK(!asks(v));
}

TEST(slfg_plugin_search_paths_include_a_distinct_dlss_folder_second_and_once) {
  const sl::SlfgCalls before = sl::slfg_calls();
  sl::set_slfg_calls(sl::SlfgCalls{});
  const std::string streamline = "C:\\Larp\\bin\\streamline";
  const std::string dlss = "C:\\Larp\\bin\\dlss";
  const auto paths = sl::detail::plugin_search_paths(streamline, dlss);
  CK(paths.size() == 2);
  CK(sl::detail::same_path(paths[0], streamline));
  CK(sl::detail::same_path(paths[1], dlss));
  CK(sl::detail::plugin_search_paths(streamline, std::string("c:/larp/bin/streamline/")).size() == 1);
  CK(sl::detail::plugin_search_paths(streamline, std::nullopt).size() == 1);
  sl::set_slfg_calls(before);
}

TEST(slfg_streamline_stays_out_when_the_device_is_on_another_card) {
  CK(!sl::detail::another_card(sl::Luid{1, 0}, sl::Luid{1, 0}));
  CK(!sl::detail::another_card(std::nullopt, sl::Luid{1, 0}));
  const auto why = sl::detail::another_card(sl::Luid{2, 0}, sl::Luid{1, 0});
  CK(why && why->find("different card") != std::string::npos);
}

TEST(slfg_the_first_hardware_card_of_the_order_is_checked) {
  const auto card = [](u32 low, bool software) {
    return std::optional(sl::AdapterDesc{u"", software ? sl::kAdapterFlagSoftware : 0, sl::Luid{low, 0}});
  };
  CK(sl::detail::first_tried({card(9, true), card(1, false), card(2, false)}) == 1);
  CK(sl::detail::first_tried({card(9, true), std::nullopt}) == 1);
  CK(!sl::detail::first_tried({card(9, true)}));
  CK(!sl::detail::first_tried({}));
}

TEST(slfg_result_names_and_frame_index) {
  CK(abi::result_name(0) == "ok");
  CK(abi::result_name(32) == "feature not supported");
  CK(abi::result_name(39) == "warning: out of VRAM");
  CK(abi::result_name(26) == "missing constants");
  CK(abi::result_name(-1) == "unknown result");
  CK(abi::result_name(40) == "unknown result");
  CK(sl::detail::index(0) == 1);
  CK(sl::detail::index(0x1'0000'0000ull) == 1);
  CK(sl::detail::index(5) == 5);
}

TEST(slfg_loads_streamline_and_hands_the_device_over) {
  const sl::SlfgCalls before = sl::slfg_calls();
  sl::detail::reset_for_tests();
  sl::set_slfg_calls(stand_ins());
  g_seen.clear();
  CK(sl::backend_streamline());
  CK(sl::buffers() == 3);
  CK(sl::dir() == std::optional<std::string>("C:\\sl"));
  sl::init();
  CK(contains("load"));
  CK(contains("init 1 3 sdk"));
  CK(contains("supported 1000 7"));
  CK(contains("supported 3 7"));
  CK(contains("3 streamline real trouble"));
  CK(!contains("not requested"));
  CK(contains("Streamline loaded (manual hooking, no downloads) library=C:\\sl\\sl.interposer.dll adapter=card "
              "framegen=true reflex=true"));
  CK(!sl::ready() && !sl::live());
  void* device = made();
  void* queue = sl::device_made(static_cast<ID3D12Device*>(device));
  CK(queue != nullptr);
  CK(contains("device"));
  CK(sl::ready() && sl::reflex_ready() && !sl::live());
  void* factory = made();
  const auto proxies = sl::swap_chain_factory(factory);
  CK(proxies && proxies->first != factory && g_refs[proxies->second] == 2);
  sl::swap_chain_made(true, nullptr);
  CK(sl::live());
  CK(contains("buffers=3"));
  CK(sl::reflex_set(1) == 0 && g_reflex_said == 41);
  CK(sl::reflex_sleep(0x1'0000'0007ull) == 14);
  CK(sl::pcl_marker(3, 5) == 105);
  sl::swap_chain_made(false, nullptr);
  CK(!sl::live() && !sl::ready());
  sl::detail::reset_for_tests();
  CK(!sl::reflex_ready() && sl::reflex_set(1) == -1);
  sl::set_slfg_calls(before);
}

namespace {

u32 g_asked = 0;
int g_kept_freed = 0;
bool g_camera = false;

// Streamline in and live: loaded, the device handed over, its swap chain made.
void live_streamline() {
  sl::init();
  void* device = made();
  (void)sl::device_made(static_cast<ID3D12Device*>(device));
  (void)sl::swap_chain_factory(made());
  sl::swap_chain_made(true, nullptr);
}

sl::SlfgCalls present_stand_ins() {
  sl::SlfgCalls c = stand_ins();
  c.asked_count = [] { return g_asked; };
  c.for_streamline = [](bool) -> std::optional<sl::Frame> {
    sl::Frame f;
    f.depth = reinterpret_cast<void*>(0x9000);
    f.vectors = reinterpret_cast<void*>(0x9100);
    f.render = {1280, 720};
    f.vectors_size = {640, 360};
    f.depth_format = 41;
    f.vectors_format = 16;
    f.constants = [](bool reset) {
      abi::Constants k{};
      k.reset = reset ? 1 : 0;
      k.camera_near = 0.5f;
      return k;
    };
    f.keep = std::shared_ptr<void>(reinterpret_cast<void*>(1), [](void*) { ++g_kept_freed; });
    f.has_camera = g_camera;
    return f;
  };
  c.try_unlock_loaded_providers = [] {};
  c.effective_max_generated = [](u32 native_most) { return native_most; };
  c.gate_patched = [] { return true; };
  c.status_note = []() -> std::optional<std::string> { return std::nullopt; };
  c.fence_completed = [](void*) { return g_fence_done; };
  return c;
}

}  // namespace

TEST(slfg_a_present_tags_the_inputs_and_switches_frame_generation) {
  const sl::SlfgCalls before = sl::slfg_calls();
  sl::detail::reset_for_tests();
  sl::set_slfg_calls(present_stand_ins());
  live_streamline();
  g_seen.clear();
  g_asked = 3;
  g_most = 2;
  g_refuse_above = 99;
  g_kept_freed = 0;
  sl::before_present(1, {1920, 1080});
  CK(contains("constants reset=1"));
  CK(contains("tags 1280 640"));
  CK(contains("most frames generated to each on this card most=2 native_most=2 code=0"));
  CK(contains("dlssg 1 2 3 1920"));
  CK(contains("switched on=true times=3 code=0 result=ok"));
  CK(contains("the first frame with depth and motion vectors tagged render=[1280, 720] motion_vectors=[640, 360] "
              "back_buffer=[1920, 1080] camera=false near=0.5"));
  g_seen.clear();
  sl::before_present(2, {1920, 1080});
  CK(contains("constants reset=0"));
  sl::after_present();
  CK(sl::shown_per_frame() == 3);
  CK(contains("status changed"));
  CK(sl::status() == std::optional<std::string>("DLSS-G through Streamline: 3x (shown 3x)."));
  // Asked for more than the card takes: stepped down.
  sl::resizing();
  CK(sl::shown_per_frame() == 1);
  sl::detail::reset_for_tests();
  CK(g_kept_freed == 2);
  sl::set_slfg_calls(present_stand_ins());
  live_streamline();
  g_seen.clear();
  g_asked = 3;
  g_most = 4;
  g_refuse_above = 1;
  sl::before_present(1, {800, 600});
  CK(contains("stepped down generated frames requested_times=4 fallback_times=2 code=0 result=ok"));
  CK(sl::status() == std::optional<std::string>("DLSS-G through Streamline: 2x (shown 1x)."));
  // A present without a Reflex frame number: off, no tags.
  g_seen.clear();
  sl::before_present(0, {800, 600});
  CK(!contains("constants"));
  CK(contains("dlssg 0 1"));
  sl::detail::reset_for_tests();
  sl::set_slfg_calls(before);
}

// A step down from 6x to 2x stays at 2x after generation is switched off and on again: the provider-load unlock
// does not raise `most` back up.
TEST(slfg_a_step_down_stays_after_generation_is_switched_off_and_on_again) {
  const sl::SlfgCalls before = sl::slfg_calls();
  sl::detail::reset_for_tests();
  sl::SlfgCalls c = present_stand_ins();
  c.gate_patched = [] { return false; };
  sl::set_slfg_calls(c);
  live_streamline();
  g_seen.clear();
  g_asked = 6;
  g_most = 5;
  g_refuse_above = 1;
  sl::before_present(1, {1920, 1080});
  CK(contains("stepped down generated frames requested_times=6 fallback_times=2"));
  CK(sl::status() == std::optional<std::string>("DLSS-G through Streamline: 2x (shown 1x)."));
  // Off at a present without a Reflex frame number.
  sl::before_present(0, {1920, 1080});
  CK(contains("switched on=false"));
  // On again once a run of 12 tagged presents (kSettledRun) settles.
  g_seen.clear();
  for (u64 f = 2; f < 14; ++f) sl::before_present(f, {1920, 1080});
  CK(contains("switched on=true times=2"));
  CK(!contains("Ada MFG gate unlocked"));
  CK(sl::status() == std::optional<std::string>("DLSS-G through Streamline: 2x (shown 1x)."));
  // The next present stays at 2x and asks for 2x, not 6x again.
  g_seen.clear();
  sl::before_present(14, {1920, 1080});
  CK(!contains("stepped down"));
  CK(!contains("times=6"));
  CK(sl::status() == std::optional<std::string>("DLSS-G through Streamline: 2x (shown 1x)."));
  sl::detail::reset_for_tests();
  sl::set_slfg_calls(before);
}

// Generation is switched on again only after a steady run of tagged presents: a tagged present or two between
// untagged ones (a menu or a fade over the world) no longer switches it on and off again.
TEST(slfg_generation_comes_back_on_only_after_a_run_of_tagged_presents) {
  using sl::detail::OnSettle;
  using sl::detail::settled_on;
  OnSettle s;
  // Never on without tagged inputs; the first switch of a run is at once.
  CK(!settled_on(s, false, false));
  CK(settled_on(s, true, false));
  // On: it stays on while tagged, and goes off with the first untagged present.
  CK(settled_on(s, true, true));
  CK(!settled_on(s, false, true));
  // The pair seen in play: 8 tagged presents, then untagged. It stays off throughout.
  for (int i = 0; i < 8; ++i) CK(!settled_on(s, true, false));
  CK(!settled_on(s, false, false));
  // A steady run: off for 11, on at the 12th and after.
  for (int i = 0; i < 11; ++i) CK(!settled_on(s, true, false));
  CK(settled_on(s, true, false));
  CK(settled_on(s, true, true));
  // A run far longer than the count does not wrap.
  OnSettle held;
  held.been_on = true;
  held.tagged_run = 0xFFFFFFFFu;
  CK(settled_on(held, true, false));
}

// Through the present: off at an untagged present, and held off for the tagged ones that follow it.
TEST(slfg_a_present_after_a_menu_does_not_switch_generation_straight_back_on) {
  const sl::SlfgCalls before = sl::slfg_calls();
  sl::detail::reset_for_tests();
  sl::set_slfg_calls(present_stand_ins());
  live_streamline();
  g_asked = 1;
  g_most = 1;
  g_refuse_above = 99;
  sl::before_present(1, {1920, 1080});
  CK(contains("switched on=true"));
  g_seen.clear();
  sl::before_present(0, {1920, 1080});
  CK(contains("switched on=false"));
  g_seen.clear();
  for (u64 f = 2; f < 13; ++f) sl::before_present(f, {1920, 1080});
  CK(!contains("switched on=true"));
  sl::before_present(13, {1920, 1080});
  CK(contains("switched on=true"));
  sl::detail::reset_for_tests();
  sl::set_slfg_calls(before);
}

// upstream/0110: the first tagged frame's line says whether the constants are of the title's camera.
TEST(slfg_the_first_tagged_frame_says_whether_the_camera_is_the_titles) {
  const sl::SlfgCalls before = sl::slfg_calls();
  sl::detail::reset_for_tests();
  sl::set_slfg_calls(present_stand_ins());
  live_streamline();
  g_seen.clear();
  g_asked = 1;
  g_most = 1;
  g_refuse_above = 99;
  g_camera = true;
  sl::before_present(1, {1920, 1080});
  CK(contains("back_buffer=[1920, 1080] camera=true near=0.5"));
  g_seen.clear();
  sl::before_present(2, {1920, 1080});
  CK(!contains("camera=true"));
  g_camera = false;
  sl::detail::reset_for_tests();
  sl::set_slfg_calls(before);
}

// The card memory the frame generation asks for, said once when Streamline answers with a figure,
// and the driver's out-of-memory warning said apart from it: that warning is still an "on", which
// is why a run can lose frame generation mid-play while the layer keeps reporting it running.
TEST(slfg_the_memory_the_frame_generation_wants_is_said_and_its_warning_warns) {
  const sl::SlfgCalls before = sl::slfg_calls();
  sl::detail::reset_for_tests();
  sl::set_slfg_calls(present_stand_ins());
  live_streamline();
  g_seen.clear();
  g_asked = 1;
  g_most = 2;
  g_refuse_above = 99;
  g_vram_estimate = 0;
  g_state_options_seen = false;
  g_state_code = 0;

  // No figure: nothing is said about memory, and the line every run writes is still there.
  sl::before_present(1, {1920, 1080});
  CK(contains("most frames generated to each on this card most=2 native_most=2 code=0"));
  CK(!contains("the card memory it expects"));
  CK(g_state_options_seen && (g_last_state_options.flags & abi::kDlssgRequestVramEstimate) != 0);

  // A figure: said once, in MiB, and only with the first capability line.
  sl::detail::reset_for_tests();
  sl::set_slfg_calls(present_stand_ins());
  live_streamline();
  g_seen.clear();
  g_vram_estimate = 512ull << 20;
  sl::before_present(1, {1920, 1080});
  CK(contains("the card memory it expects mb=512.0 times=3"));

  // The driver's warning: frame generation still comes on, and the log says why it may not stay on.
  sl::detail::reset_for_tests();
  sl::set_slfg_calls(present_stand_ins());
  live_streamline();
  g_seen.clear();
  g_vram_estimate = 0;
  g_state_code = abi::kResultWarnOutOfVram;
  sl::before_present(1, {1920, 1080});
  CK(contains("native_most=1 code=39"));  // 39 read as no capability: one frame to each
  CK(contains("the driver already reports this card too full"));

  g_state_code = 0;
  g_vram_estimate = 0;
  g_state_options_seen = false;
  sl::detail::reset_for_tests();
  sl::set_slfg_calls(before);
}

TEST(slfg_f32_debug_as_rust) {
  CK(sl::detail::f32_debug(1.0f) == "1.0");
  CK(sl::detail::f32_debug(-0.0f) == "-0.0");
  CK(sl::detail::f32_debug(0.5f) == "0.5");
  CK(sl::detail::f32_debug(0.1f) == "0.1");
  CK(sl::detail::f32_debug(1e-5f) == "1e-5");
  CK(sl::detail::f32_debug(3e16f) == "3e16");
  CK(sl::detail::f32_debug(0.0001f) == "0.0001");
  CK(sl::detail::f32_debug(std::numeric_limits<f32>::infinity()) == "inf");
  CK(sl::detail::f32_debug(std::nanf("")) == "NaN");
}

#ifdef _WIN32
// The mods loader asks before the render layer has installed its global calls (#304).
TEST(slfg_mods_look_for_streamline_without_starting_the_renderer) {
  const auto before = sl::slfg_calls();
  auto lookup = sl::runtime_lookup();
  CK(lookup.env && lookup.exe_dir && lookup.is_file);
  CK(!lookup.load_library && !lookup.model_folder && !lookup.create_queue);
  CK(sl::slfg_calls().env == before.env && sl::slfg_calls().is_file == before.is_file);
  CK(sl::slfg_calls().load_library == before.load_library);

  // A named directory takes priority even if the default folder is complete.
  lookup.exe_dir = []() -> std::optional<std::string> { return R"(C:\bin)"; };
  lookup.env = [](std::string_view key) -> std::optional<std::string> {
    if (key == "LARP_STREAMLINE_DIR") return R"(D:\custom folder)";
    return std::nullopt;
  };
  lookup.is_file = [](const std::string& file) { return file.starts_with(R"(C:\bin\streamline\)"); };
  const auto missing = sl::find_runtime(lookup);
  CK(!missing && missing.error() == sl::MissingFile{sl::kInterposer, {R"(D:\custom folder)"}});
  lookup.is_file = [](const std::string& file) { return file != R"(D:\custom folder\sl.reflex.dll)"; };
  const auto partial = sl::find_runtime(lookup);
  CK(!partial && partial.error() == sl::MissingFile{"sl.reflex.dll", {R"(D:\custom folder)"}});
  lookup.is_file = [](const std::string&) { return true; };
  CK(sl::find_runtime(lookup) == R"(D:\custom folder)");

  lookup.env = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };
  CK(sl::find_runtime(lookup) == R"(C:\bin\streamline)");
  lookup.is_file = [](const std::string& file) { return file.starts_with(R"(C:\bin\dlss\)"); };
  CK(sl::find_runtime(lookup) == R"(C:\bin\dlss)");
  lookup.is_file = [](const std::string&) { return false; };
  const auto absent = sl::find_runtime(lookup);
  CK(!absent && absent.error() == sl::MissingFile{sl::kInterposer, {R"(C:\bin\streamline)", R"(C:\bin\dlss)"}});
  lookup.env = [](std::string_view key) -> std::optional<std::string> {
    if (key == "LARP_DLSS_PATH") return R"(D:\models)";
    return std::nullopt;
  };
  lookup.is_file = [](const std::string& file) { return file.starts_with(R"(D:\models\)"); };
  CK(sl::find_runtime(lookup) == R"(D:\models)");
}

TEST(slfg_install_sets_only_its_entries_of_the_host_tables) {
  const sl::SlfgCalls calls = sl::slfg_calls();
  const larp::gpu::present::PresentHooks hooks = larp::gpu::present::present_hooks();
  const larp::gpu::host::CreateCalls create = larp::gpu::host::create_calls();
  const larp::gpu::host::PresentCalls present = larp::gpu::host::present_calls();
  const larp::gpu::host::ShowCalls show = larp::gpu::host::show_calls();
  sl::install();
  CK(sl::slfg_calls().env != nullptr && sl::slfg_calls().load_library != nullptr);
  CK(sl::slfg_calls().log == calls.log && sl::slfg_calls().asked_count == calls.asked_count);
  const auto h = larp::gpu::present::present_hooks();
  CK(h.slfg_live != nullptr && h.slfg_shown_per_frame != nullptr && h.slfg_reflex_ready != nullptr);
  CK(h.slfg_reflex_set != nullptr && h.slfg_pcl_marker != nullptr && h.slfg_reflex_sleep != nullptr);
  const auto& c = larp::gpu::host::create_calls();
  CK(c.streamline != nullptr && c.slfg_init != nullptr && c.slfg_device_made != nullptr);
  CK(c.dred_page_faults == create.dred_page_faults);
  const auto& p = larp::gpu::host::present_calls();
  CK(p.slfg_ready != nullptr && p.slfg_buffers != nullptr && p.slfg_swap_chain_factory != nullptr &&
     p.slfg_swap_chain_made != nullptr);
  CK(p.release == present.release);
  const auto& s = larp::gpu::host::show_calls();
  CK(s.slfg_resizing != nullptr && s.slfg_live != nullptr && s.slfg_hudless_enabled != nullptr &&
     s.slfg_ui_recomp_enabled != nullptr && s.slfg_before_present != nullptr && s.slfg_after_present != nullptr);
  CK(sl::slfg_calls().fence_completed != nullptr);
  larp::gpu::host::set_show_calls(show);
  larp::gpu::host::set_present_calls(present);
  larp::gpu::host::set_create_calls(create);
  larp::gpu::present::set_present_hooks(hooks);
  sl::set_slfg_calls(calls);
  CK(larp::gpu::host::show_calls().slfg_before_present == show.slfg_before_present);
}
#endif

TEST(slfg_tags_hudless_populates_options_and_retires_on_completion_fence) {
  const sl::SlfgCalls before = sl::slfg_calls();
  sl::detail::reset_for_tests();
  g_hudless_off_env = false;
  g_completion_fence = reinterpret_cast<void*>(0xBEEF);
  g_completion_value = 0;
  g_fence_done = 0;
  g_last_options = {};
  g_last_tag_kinds.clear();
  g_last_tag_resources.clear();
  sl::set_slfg_calls(present_stand_ins());
  live_streamline();
  g_seen.clear();
  g_asked = 1;
  g_most = 2;
  g_refuse_above = 99;
  g_kept_freed = 0;

  int hudless_freed = 0;
  sl::HudlessTag hud;
  hud.resource = reinterpret_cast<void*>(0x9200);
  hud.size = {1920, 1080};
  hud.format = 24;
  hud.keep = std::shared_ptr<void>(reinterpret_cast<void*>(2), [&](void*) { ++hudless_freed; });

  g_completion_value = 10;
  sl::before_present(1, {1920, 1080}, 24, hud);
  hud.keep.reset();
  CK(g_last_tag_kinds == (std::vector<u32>{abi::kBufferDepth, abi::kBufferMotionVectors, abi::kBufferHudlessColor}));
  CK(g_last_tag_resources == (std::vector<void*>{reinterpret_cast<void*>(0x9000), reinterpret_cast<void*>(0x9100),
                                                 reinterpret_cast<void*>(0x9200)}));
  CK(contains("hudless=true"));
  CK(g_last_options.color_width == 1920 && g_last_options.color_height == 1080);
  CK(g_last_options.mvec_depth_width == 1280 && g_last_options.mvec_depth_height == 720);
  CK(g_last_options.color_buffer_format == 24 && g_last_options.depth_buffer_format == 41 &&
     g_last_options.mvec_buffer_format == 16 && g_last_options.hud_less_buffer_format == 24);

  // Fence not completed yet: inputs and hudless remain alive across after_present().
  sl::after_present();
  CK(g_kept_freed == 0 && hudless_freed == 0);

  // Present a second frame at fence value 20, then complete fence value 10 only.
  sl::HudlessTag hud2;
  hud2.resource = reinterpret_cast<void*>(0x9300);
  hud2.size = {1920, 1080};
  hud2.format = 24;
  hud2.keep = std::shared_ptr<void>(reinterpret_cast<void*>(3), [&](void*) { ++hudless_freed; });
  g_completion_value = 20;
  g_fence_done = 10;
  sl::before_present(2, {1920, 1080}, 24, hud2);
  hud2.keep.reset();
  CK(g_kept_freed == 1 && hudless_freed == 1);

  // Complete fence value 20: second frame retires on after_present().
  g_fence_done = 20;
  sl::after_present();
  CK(g_kept_freed == 2 && hudless_freed == 2);

  // LARP_FG_HUDLESS=0 suppresses the kBufferHudlessColor tag.
  sl::detail::reset_for_tests();
  g_hudless_off_env = true;
  sl::set_slfg_calls(present_stand_ins());
  live_streamline();
  sl::HudlessTag hud_off;
  hud_off.resource = reinterpret_cast<void*>(0x9400);
  hud_off.size = {1920, 1080};
  hud_off.format = 24;
  g_last_tag_kinds.clear();
  sl::before_present(1, {1920, 1080}, 24, hud_off);
  CK(!sl::hudless_enabled());
  CK(g_last_tag_kinds == (std::vector<u32>{abi::kBufferDepth, abi::kBufferMotionVectors}));
  CK(g_last_options.hud_less_buffer_format == 0);

  g_hudless_off_env = false;
  g_completion_fence = nullptr;
  g_completion_value = 0;
  g_fence_done = 0;
  sl::detail::reset_for_tests();
  sl::set_slfg_calls(before);
}

TEST(slfg_onsettle_warmup_fence_refcounting_and_hudless_options_stability) {
  const sl::SlfgCalls before = sl::slfg_calls();
  sl::detail::reset_for_tests();
  g_hudless_off_env = false;
  void* const fence1 = reinterpret_cast<void*>(0xCE01);
  void* const fence2 = reinterpret_cast<void*>(0xCE02);
  g_refs[fence1] = 1;
  g_refs[fence2] = 1;
  g_completion_fence = fence1;
  g_completion_value = 0;
  g_fence_done = 0;
  g_last_options = {};
  sl::SlfgCalls sc = present_stand_ins();
  using ForSl = std::optional<sl::Frame> (*)(bool);
  static ForSl s_orig_for_sl = nullptr;
  s_orig_for_sl = sc.for_streamline;
  sc.for_streamline = [](bool enabled) -> std::optional<sl::Frame> {
    return enabled ? s_orig_for_sl(true) : std::nullopt;
  };
  sl::set_slfg_calls(sc);
  live_streamline();
  g_seen.clear();
  g_asked = 1;
  g_most = 2;
  g_refuse_above = 99;
  g_kept_freed = 0;

  // Frame 1 turns FG on; stamp completion fence=10 and verify fence1 is AddRef'd once.
  g_completion_value = 10;
  sl::HudlessTag hud;
  hud.resource = reinterpret_cast<void*>(0x9200);
  hud.size = {1920, 1080};
  hud.format = 24;
  sl::before_present(1, {1920, 1080}, 24, hud);
  sl::after_present();
  CK(g_refs[fence1] == 2);

  // Steady hudless across frames 2..3 does NOT re-invoke slDLSSGSetOptions.
  sl::before_present(2, {1920, 1080}, 24, hud);
  sl::after_present();
  sl::before_present(3, {1920, 1080}, 24, hud);
  sl::after_present();
  const auto dlssg_calls = std::ranges::count_if(g_seen, [](const std::string& s) { return s.starts_with("dlssg "); });
  CK(dlssg_calls == 1);

  // Complete fence value 10 so frames 1..3 retire cleanly.
  g_fence_done = 10;
  sl::after_present();
  CK(g_kept_freed == 3);

  // Drop FG off (frame=0), then run OnSettle warmup frames while !state.on:
  // warmup inputs must NOT be tagged or enter `kept` (freed immediately on return from before_present).
  sl::before_present(0, {1920, 1080}, 24, {});
  CK(g_kept_freed == 3);
  g_seen.clear();
  for (u64 f = 4; f <= 8; ++f) {
    sl::before_present(f, {1920, 1080}, 24, hud);
  }
  CK(g_kept_freed == 8);
  CK(!contains("constants") && !contains("tags"));

  // Complete the 12-frame OnSettle run so FG turns back on, then verify a skipped present (fence_value=0)
  // followed by a stamped present (fence_value=30) stamps and retires both without head-of-line blocking.
  for (u64 f = 9; f <= 15; ++f) {
    sl::before_present(f, {1920, 1080}, 24, hud);
  }
  // Frame 15 turned FG back on (15 - 4 + 1 == 12 tagged frames): frame 15 is kept, frames 4..14 freed immediately.
  CK(g_kept_freed == 14);
  g_completion_value = 0;  // Simulate skipped present in after_present
  sl::after_present();
  CK(g_kept_freed == 14);

  g_completion_fence = fence2;  // Switch completion fence: fence1 released, fence2 AddRef'd
  g_completion_value = 30;
  sl::before_present(16, {1920, 1080}, 24, hud);
  sl::after_present();
  CK(g_refs[fence1] == 1);
  CK(g_refs[fence2] == 2);

  // Dropping FG off before fence 30 completes: after_present() must still drain frames 15..16 once fence 30 lands.
  sl::before_present(0, {1920, 1080}, 24, {});
  CK(g_kept_freed == 14);
  g_fence_done = 30;
  sl::after_present();
  CK(g_kept_freed == 16);

  // resizing() releases completion_fence.
  sl::resizing();
  CK(g_refs[fence2] == 1);

  g_completion_fence = nullptr;
  g_completion_value = 0;
  g_fence_done = 0;
  sl::detail::reset_for_tests();
  sl::set_slfg_calls(before);
}

TEST(slfg_sets_options_before_tagging_tags_ui_recomp_and_handles_fallback_and_untag) {
  const sl::SlfgCalls before = sl::slfg_calls();
  sl::detail::reset_for_tests();
  g_hudless_off_env = false;
  g_ui_recomp_off_env = false;
  g_reject_ui_recomp = false;
  g_last_options = {};
  g_last_tag_kinds.clear();
  g_last_tag_resources.clear();
  g_last_tag_extents.clear();
  sl::set_slfg_calls(present_stand_ins());
  live_streamline();
  g_seen.clear();
  g_asked = 1;
  g_most = 2;
  g_refuse_above = 99;
  g_kept_freed = 0;

  sl::HudlessTag hud;
  hud.resource = reinterpret_cast<void*>(0x9200);
  hud.size = {1920, 1080};
  hud.format = 24;
  int ui_freed = 0;
  sl::UiTag ui;
  ui.resource = reinterpret_cast<void*>(0x9300);
  ui.size = {1920, 1080};
  ui.format = 10;
  ui.keep = std::shared_ptr<void>(reinterpret_cast<void*>(4), [&](void*) { ++ui_freed; });

  sl::before_present(1, {1920, 1080}, 24, hud, ui);
  ui.keep.reset();

  const auto dlssg_it = std::ranges::find_if(g_seen, [](const std::string& s) { return s.starts_with("dlssg 1 "); });
  const auto const_it = std::ranges::find_if(g_seen, [](const std::string& s) { return s.starts_with("constants "); });
  const auto tags_it = std::ranges::find_if(g_seen, [](const std::string& s) { return s.starts_with("tags "); });
  REQUIRE(dlssg_it != g_seen.end() && const_it != g_seen.end() && tags_it != g_seen.end());
  CK(dlssg_it < const_it && const_it < tags_it);

  CK(g_last_tag_kinds == (std::vector<u32>{abi::kBufferDepth, abi::kBufferMotionVectors, abi::kBufferHudlessColor,
                                           abi::kBufferUiColorAndAlpha}));
  CK(g_last_tag_resources == (std::vector<void*>{reinterpret_cast<void*>(0x9000), reinterpret_cast<void*>(0x9100),
                                                 reinterpret_cast<void*>(0x9200), reinterpret_cast<void*>(0x9300)}));
  CK(g_last_options.ui_buffer_format == 10);
  CK(g_last_options.enable_user_interface_recomposition == abi::kTrue);
  CK((g_last_options.flags & abi::kDlssgEnableFullscreenMenuDetection) == 0);
  CK(ui_freed == 0);

  // Transition true -> false untags all 4 buffers with zero Extent{}.
  g_last_tag_kinds.clear();
  g_last_tag_resources.clear();
  g_last_tag_extents.clear();
  auto sc_no_inputs = present_stand_ins();
  sc_no_inputs.for_streamline = [](bool) -> std::optional<sl::Frame> { return std::nullopt; };
  sl::set_slfg_calls(sc_no_inputs);
  sl::before_present(2, {1920, 1080}, 24, {}, {});
  CK(g_last_tag_kinds == (std::vector<u32>{abi::kBufferDepth, abi::kBufferMotionVectors, abi::kBufferHudlessColor,
                                           abi::kBufferUiColorAndAlpha}));
  CK(g_last_tag_resources == (std::vector<void*>{nullptr, nullptr, nullptr, nullptr}));
  for (const abi::Extent& e : g_last_tag_extents) CK(e == (abi::Extent{}));
  CK(g_last_options.hud_less_buffer_format == 0);

  // LARP_SLFG_MENU_DETECT=1 explicitly enables fullscreen menu detection.
  sl::detail::reset_for_tests();
  g_menu_detect_on_env = true;
  sl::set_slfg_calls(present_stand_ins());
  live_streamline();
  g_last_options = {};
  sl::before_present(1, {1920, 1080}, 24, hud, ui);
  CK((g_last_options.flags & abi::kDlssgEnableFullscreenMenuDetection) != 0);
  g_menu_detect_on_env = false;

  // LARP_SLFG_UI_RECOMP=0 disables UI recomposition and kBufferUiColorAndAlpha.
  sl::detail::reset_for_tests();
  g_ui_recomp_off_env = true;
  sl::set_slfg_calls(present_stand_ins());
  live_streamline();
  g_last_options = {};
  g_last_tag_kinds.clear();
  sl::before_present(1, {1920, 1080}, 24, hud, ui);
  CK(!sl::ui_recomp_enabled());
  CK(g_last_options.enable_user_interface_recomposition == abi::kFalse);
  CK(g_last_options.ui_buffer_format == 0);
  CK((g_last_options.flags & abi::kDlssgEnableFullscreenMenuDetection) == 0);
  CK(g_last_tag_kinds == (std::vector<u32>{abi::kBufferDepth, abi::kBufferMotionVectors, abi::kBufferHudlessColor}));

  // If slDLSSGSetOptions rejects enable_user_interface_recomposition, it falls back cleanly and latches off.
  sl::detail::reset_for_tests();
  g_ui_recomp_off_env = false;
  g_reject_ui_recomp = true;
  sl::set_slfg_calls(present_stand_ins());
  live_streamline();
  g_last_options = {};
  g_last_tag_kinds.clear();
  CK(sl::ui_recomp_enabled());
  sl::before_present(1, {1920, 1080}, 24, hud, ui);
  CK(!sl::ui_recomp_enabled());
  CK(g_last_options.enable_user_interface_recomposition == abi::kFalse);
  CK(g_last_options.ui_buffer_format == 0);
  CK(g_last_tag_kinds == (std::vector<u32>{abi::kBufferDepth, abi::kBufferMotionVectors, abi::kBufferHudlessColor}));

  g_reject_ui_recomp = false;
  g_ui_recomp_off_env = false;
  sl::detail::reset_for_tests();
  CK(ui_freed == 1);
  sl::set_slfg_calls(before);
}

TEST(slfg_options_meta_stays_stable_across_transient_hudless_and_ui_gaps) {
  const sl::SlfgCalls before = sl::slfg_calls();
  sl::detail::reset_for_tests();
  g_hudless_off_env = false;
  g_ui_recomp_off_env = false;
  g_reject_ui_recomp = false;
  g_last_options = {};
  g_last_tag_kinds.clear();
  g_last_tag_resources.clear();
  sl::set_slfg_calls(present_stand_ins());
  live_streamline();
  g_seen.clear();
  g_asked = 1;
  g_most = 2;
  g_refuse_above = 99;
  g_kept_freed = 0;

  sl::HudlessTag hud;
  hud.resource = reinterpret_cast<void*>(0x9200);
  hud.size = {1920, 1080};
  hud.format = 24;
  sl::UiTag ui;
  ui.resource = reinterpret_cast<void*>(0x9300);
  ui.size = {1920, 1080};
  ui.format = 10;

  const auto dlssg_count = []() {
    return std::ranges::count_if(g_seen, [](const std::string& s) { return s.starts_with("dlssg "); });
  };

  // Frame 1: steady state with both HUD-less and UI tagged.
  sl::before_present(1, {1920, 1080}, 24, hud, ui);
  CK(dlssg_count() == 1);
  CK(g_last_options.enable_user_interface_recomposition == abi::kTrue);
  CK(g_last_options.ui_buffer_format == 10);
  CK(g_last_tag_kinds == (std::vector<u32>{abi::kBufferDepth, abi::kBufferMotionVectors, abi::kBufferHudlessColor,
                                           abi::kBufferUiColorAndAlpha}));

  // Frame 2: UI gap untags kBufferUiColorAndAlpha and disables ui_recomp / ui_buffer_format so
  // Streamline does not keep UI recomposition enabled when kBufferUiColorAndAlpha is nullptr.
  sl::before_present(2, {1920, 1080}, 24, hud, {});
  CK(dlssg_count() == 2);
  CK(g_last_options.enable_user_interface_recomposition == abi::kFalse);
  CK(g_last_options.ui_buffer_format == 0);
  CK(g_last_tag_kinds == (std::vector<u32>{abi::kBufferDepth, abi::kBufferMotionVectors, abi::kBufferHudlessColor,
                                           abi::kBufferUiColorAndAlpha}));
  CK(g_last_tag_resources == (std::vector<void*>{reinterpret_cast<void*>(0x9000), reinterpret_cast<void*>(0x9100),
                                                 reinterpret_cast<void*>(0x9200), nullptr}));

  // Frame 3: transient HUD-less gap untags kBufferHudlessColor without re-invoking slDLSSGSetOptions.
  sl::before_present(3, {1920, 1080}, 24, {}, {});
  CK(dlssg_count() == 2);
  CK(g_last_tag_kinds == (std::vector<u32>{abi::kBufferDepth, abi::kBufferMotionVectors, abi::kBufferHudlessColor}));
  CK(g_last_tag_resources ==
     (std::vector<void*>{reinterpret_cast<void*>(0x9000), reinterpret_cast<void*>(0x9100), nullptr}));

  // Frame 4: both return and re-enable UI recomposition cleanly.
  sl::before_present(4, {1920, 1080}, 24, hud, ui);
  CK(dlssg_count() == 3);
  CK(g_last_options.enable_user_interface_recomposition == abi::kTrue);
  CK(g_last_options.ui_buffer_format == 10);
  CK(g_last_tag_kinds == (std::vector<u32>{abi::kBufferDepth, abi::kBufferMotionVectors, abi::kBufferHudlessColor,
                                           abi::kBufferUiColorAndAlpha}));
  CK(g_last_tag_resources == (std::vector<void*>{reinterpret_cast<void*>(0x9000), reinterpret_cast<void*>(0x9100),
                                                 reinterpret_cast<void*>(0x9200), reinterpret_cast<void*>(0x9300)}));

  sl::detail::reset_for_tests();
  sl::set_slfg_calls(before);
}
