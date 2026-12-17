// dlssfg.rs part 3b, the feature: NGX's made, evaluated and let go on a fake core; a context refused; OwnList and
// Pictures let go in the Rust's order. The calls table saved and restored.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <expected>
#include <map>
#include <memory>
#include <new>
#include <numbers>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "check.h"
#include "larp/gpu/dlss_ngx.h"
#include "larp/gpu/dlssfg.h"

using namespace larp;
namespace fg = larp::gpu::dlssfg;
namespace dl = larp::gpu::dlss;
namespace mv = larp::gpu::mvfg;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

std::vector<std::string> g_said;
std::vector<std::string> g_set;
u32 g_mvfg_made = 0;
std::array<u32, 2> g_mvfg_render{};

std::map<std::string, fg::F4> g_matrices;
std::map<std::string, f32> g_scalars;

void set_u32(dl::Params*, const char* name, u32 v) { g_set.push_back(std::string(name) + "=" + std::to_string(v)); }
void set_f32(dl::Params*, const char* name, f32 v) {
  g_set.emplace_back(name);
  g_scalars[name] = v;
}
void set_resource(dl::Params*, const char* name, void* v) {
  g_set.push_back(std::string(name) + "=" + std::to_string(reinterpret_cast<usize>(v)));
}
void set_pointer(dl::Params*, const char* name, const void* v) {
  g_set.emplace_back(name);
  const std::string_view key(name);
  if (v && (key == "DLSSG.CameraViewToClip" || key == "DLSSG.ClipToCameraView" ||
            key == "DLSSG.ClipToPrevClip" || key == "DLSSG.PrevClipToClip")) {
    // Some of the matrices live only until evaluate returns.
    std::memcpy(g_matrices[name].data(), v, sizeof(fg::F4));
  }
}
std::array<usize, 17> g_vtable{};
dl::Params g_params{};
u32 allocate(dl::Params** out) {
  *out = &g_params;
  return 1;
}
u32 destroy(dl::Params*) {
  g_said.emplace_back("destroy");
  return 1;
}
u32 g_create_result = 1;
u32 create(void*, i32 feature, dl::Params*, void** handle) {
  g_said.push_back("create " + std::to_string(feature));
  *handle = g_create_result == 1 ? reinterpret_cast<void*>(usize{0x77}) : nullptr;
  return g_create_result;
}
u32 evaluate(void*, const void* handle, const dl::Params*, const void*) {
  g_said.push_back("evaluate " + std::to_string(reinterpret_cast<usize>(handle)));
  return 1;
}
u32 release(void* handle) {
  g_said.push_back("release " + std::to_string(reinterpret_cast<usize>(handle)));
  return 1;
}
dl::Ngx g_ngx{};

ID3D12Resource* res(usize i) { return reinterpret_cast<ID3D12Resource*>(i); }

struct Calls {
  fg::DlssfgCalls before = fg::dlssfg_calls();
  Calls() {
    g_said.clear();
    g_matrices.clear();
    g_scalars.clear();
    g_set.clear();
    g_create_result = 1;
    g_mvfg_made = 0;
    g_mvfg_render = {};
    const dl::Layout& layout = dl::kLayouts[1];
    g_vtable[layout.set_u32] = reinterpret_cast<usize>(&set_u32);
    g_vtable[layout.set_f32] = reinterpret_cast<usize>(&set_f32);
    g_vtable[layout.set_d3d12] = reinterpret_cast<usize>(&set_resource);
    g_vtable[layout.set_pointer] = reinterpret_cast<usize>(&set_pointer);
    g_params.vtable = g_vtable.data();
    g_ngx.allocate = allocate;
    g_ngx.destroy = destroy;
    g_ngx.create = create;
    g_ngx.evaluate = evaluate;
    g_ngx.release = release;
    g_ngx.layout = layout;
    fg::DlssfgCalls c;
    c.log = [](int, const std::string& text) { g_said.push_back(text); };
    c.ngx = []() -> const dl::Ngx* { return &g_ngx; };
    c.dlssg_version = [] {
      g_said.emplace_back("version");
      return std::string("stand-in");
    };
    c.unlock_loaded_providers = [] { g_said.emplace_back("unlocked"); };
    c.release = [](ID3D12Resource* t) { g_said.push_back("rel " + std::to_string(reinterpret_cast<usize>(t))); };
    c.release_object = [](void* o) { g_said.push_back("obj " + std::to_string(reinterpret_cast<usize>(o))); };
    c.log_video_memory = [](const char*) { g_said.emplace_back("memory"); };
    fg::set_dlssfg_calls(c);
    fg::detail::reset_for_tests();
    fg::detail::reset_features_for_tests();
  }
  ~Calls() {
    g_create_result = 1;
    fg::detail::reset_for_tests();
    fg::detail::reset_features_for_tests();
    fg::set_dlssfg_calls(before);
  }
  Calls(const Calls&) = delete;
  Calls& operator=(const Calls&) = delete;
};

bool has_set(const std::string& s) {
  for (const std::string& x : g_set) {
    if (x == s) return true;
  }
  return false;
}

}  // namespace

TEST(dlssfg_feature_ngx_made_evaluated_and_let_go) {
  Calls calls;
  fg::Made made;
  made.generator = fg::Generator::Dlss;
  made.picture = fg::PictureKey{1920, 1080, 10};
  made.render = {1280, 720};
  auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(usize{0x10});
  std::optional<fg::Feature> feature = fg::make_feature(list, made);
  CK(feature.has_value());
  CK(feature->made_for == made);
  CK(std::holds_alternative<fg::NgxFeature>(feature->of));
  CK(std::get<0>(feature->of).handle == 0x77);
  CK(fg::features_made(fg::Generator::Dlss) == 1);
  CK(has_set("Width=1920") && has_set("DLSSG.BackbufferFormat=10") && has_set("DLSSG.InternalHeight=720"));
  CK(g_said.front() == "memory");
  CK(g_said[1] == "unlocked" && g_said[2] == "create 11" && g_said[3] == "unlocked" && g_said[4] == "memory");

  {
    fg::Pictures pictures;
    pictures.kept = res(1);
    pictures.generated = {res(2), res(3)};
    pictures.made_for = made.picture;
    fg::Inputs inputs;
    inputs.copies = std::make_shared<fg::InputCopies>();
    inputs.copies->depth = res(4);
    inputs.copies->vectors = res(5);
    inputs.render = {1280, 720};
    inputs.vectors_size = {1280, 720};
    inputs.depth_inverted = true;
    fg::Camera camera{fg::kIdentity, 0.2f, 900.0f, 60.0f, 16.0f / 9.0f};
    const fg::ViewInputs projection{{900.0f, 0.2f}, std::numbers::pi_v<f32> / 3.0f, true};
    const auto earlier = fg::View::of(camera, projection);
    REQUIRE(earlier.has_value());
    camera.matrix[3][0] = 2.0f;
    const auto now = fg::View::of(camera, projection);
    REQUIRE(now.has_value());
    fg::Evaluation e;
    e.feature = &std::get<0>(feature->of);
    e.pictures = &pictures;
    e.inputs = &inputs;
    e.view = &*earlier;
    e.clip_to_earlier = e.earlier_to_clip = fg::kIdentity;
    e.reset = true;
    e.count = 2;
    g_set.clear();
    CK(fg::evaluate(list, e, 1) == 1);
    CK(has_set("DLSSG.Reset=1") && has_set("DLSSG.DepthInverted=1"));
    CK(g_matrices["DLSSG.ClipToPrevClip"] == fg::kIdentity && g_matrices["DLSSG.PrevClipToClip"] == fg::kIdentity);
    g_set.clear();
    CK(fg::evaluate(list, e, 2) == 1);
    CK(has_set("DLSSG.OutputInterpolated=3") && has_set("DLSSG.MVecs=5") && has_set("DLSSG.Depth=4"));
    CK(has_set("DLSSG.HUDLess=0") && has_set("DLSSG.ColorBuffersHDR=1") && has_set("DLSSG.Reset=0"));
    CK(has_set("DLSSG.MultiFrameCount=2") && has_set("DLSSG.MultiFrameIndex=2"));

    // A camera moving right needs opposite offsets in the two clip transforms.
    e.view = &*now;
    e.clip_to_earlier = fg::single(now->clip_to_clip_of(*earlier));
    e.earlier_to_clip = fg::single(earlier->clip_to_clip_of(*now));
    e.reset = false;
    g_set.clear();
    g_matrices.clear();
    g_scalars.clear();
    CK(fg::evaluate(list, e, 1) == 1);
    CK(has_set("DLSSG.Reset=0") && has_set("DLSSG.CameraMotionIncluded=1"));
    CK(g_matrices["DLSSG.CameraViewToClip"] == fg::single(now->to_clip));
    CK(g_matrices["DLSSG.ClipToCameraView"] == fg::single(now->from_clip));
    CK(g_matrices["DLSSG.ClipToPrevClip"] == e.clip_to_earlier && e.clip_to_earlier[2][0] > 0.0f);
    CK(g_matrices["DLSSG.PrevClipToClip"] == e.earlier_to_clip && e.earlier_to_clip[2][0] < 0.0f);
    CK(g_scalars["DLSSG.CameraPosX"] == 2.0f && g_scalars["DLSSG.CameraFwdZ"] == -1.0f);
    CK(g_said.back() == "evaluate 119");
    g_said.clear();
  }
  // Inputs (declared last) let go first, depth then vectors; then pictures: kept, then the generated in order.
  CK(g_said.size() == 5 && g_said[0] == "rel 4" && g_said[1] == "rel 5" && g_said[2] == "rel 1" &&
     g_said[3] == "rel 2" && g_said[4] == "rel 3");
  g_said.clear();
  feature.reset();
  CK(g_said.size() == 2 && g_said[0] == "release 119" && g_said[1] == "destroy");
}

TEST(dlssfg_create_timing_excludes_provider_hooks_and_cannot_interfere_with_failure_cleanup) {
  Calls calls;
  struct Restore {
    dl::NgxCalls saved = dl::ngx_calls();
    ~Restore() { dl::set_ngx_calls(saved); }
  } restore;
  auto n = restore.saved;
  n.create_clock = nullptr;
  dl::set_ngx_calls(n);
  fg::Made made;
  made.generator = fg::Generator::Dlss;
  made.picture = fg::PictureKey{1920, 1080, 10};
  made.render = {1280, 720};
  auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(usize{0x10});
  g_create_result = 0xBAD0'0004u;
  CK(!fg::make_feature(list, made));
  CK(g_said.size() > 4 && g_said[3] == "unlocked" && g_said[4] == "destroy");

  g_said.clear();
  n.create_clock = []() noexcept {
    return std::chrono::steady_clock::time_point{} + std::chrono::microseconds{100 * static_cast<i64>(g_said.size())};
  };
  dl::set_ngx_calls(n);
  auto c = fg::dlssfg_calls();
  c.log = [](int, const std::string& text) {
    g_said.push_back(text);
    if (text.starts_with("NGX CreateFeature ")) throw std::bad_alloc{};
  };
  fg::set_dlssfg_calls(c);
  CK(!fg::make_feature(list, made));
  REQUIRE(g_said.size() > 5);
  CK(g_said[1] == "unlocked" && g_said[2] == "create 11" && g_said[3] == "unlocked");
  CK(g_said[4] == "NGX CreateFeature feature=frame_generation host_us=100 result=0xbad00004");
  const auto count = [](std::string_view event) { return std::ranges::count(g_said, event); };
  CK(g_said[5] == "destroy" && count("destroy") == 1);
  g_create_result = 1;
  CK(fg::make_feature(list, made).has_value());
  CK(count("destroy") == 2 && count("release 119") == 1);
}

TEST(dlssfg_feature_destroys_parameters_if_release_warning_cannot_allocate) {
  Calls calls;
  auto c = fg::dlssfg_calls();
  c.log = [](int, const std::string&) {
    g_said.emplace_back("warning");
    throw std::bad_alloc{};
  };
  fg::set_dlssfg_calls(c);
  const auto saved = g_ngx.release;
  g_ngx.release = [](void*) -> u32 {
    g_said.emplace_back("release");
    return 0xBAD0'0001u;
  };
  {
    fg::NgxFeature feature(0x77, reinterpret_cast<usize>(&g_params));
  }
  g_ngx.release = saved;
  CK(g_said == std::vector<std::string>{"release", "warning", "destroy"});
}

TEST(dlssfg_feature_only_an_unsupported_creation_disables_dlss_for_the_session) {
  Calls calls;
  constexpr auto dlss = fg::Generator::Dlss;
  constexpr auto fsr = fg::Generator::Fsr;
  constexpr u32 unsupported = 0xBAD0'0001u;
  auto& state = fg::detail::state();
  state.offered[fg::index(dlss)].set(1u);
  state.offered[fg::index(fsr)].set(1u);
  REQUIRE(fg::chosen() == dlss);
  fg::Made made;
  made.generator = dlss;
  made.picture = fg::PictureKey{1920, 1080, 10};
  made.render = {1280, 720};
  auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(usize{0x10});
  const auto count = [](std::string_view event) { return std::ranges::count(g_said, event); };

  // Failure to allocate the map says nothing about creating the feature.
  g_ngx.allocate = [](dl::Params** out) {
    *out = nullptr;
    return unsupported;
  };
  CK(!fg::make_feature(list, made) && fg::can(dlss));
  CK(count("create 11") == 0 && count("destroy") == 0);
  g_ngx.allocate = allocate;

  // Missing handle, invalid parameters, unsupported formats and GPU memory
  // pressure must leave a later picture free to succeed.
  for (u32 result : {0xBAD0'0004u, 0xBAD0'0005u, 0xBAD0'0008u, 0xBAD0'000Du, 0xBAD0'000Eu}) {
    g_said.clear();
    g_create_result = result;
    CK(!fg::make_feature(list, made) && fg::can(dlss));
    CK(count("destroy") == 1 && count("release 119") == 0 && count("version") == 0);
  }
  g_said.clear();
  g_create_result = 1;
  made.picture = fg::PictureKey{1280, 720, 87};
  made.render = {960, 540};
  CK(fg::make_feature(list, made).has_value());
  CK(count("destroy") == 1 && count("release 119") == 1);

  g_said.clear();
  g_create_result = unsupported;
  CK(!fg::make_feature(list, made) && !fg::can(dlss));
  CK(fg::chosen() == fsr && fg::can(fsr));
  const auto off = fg::offered_by(dlss);
  REQUIRE(!off);
  CK(off.error().find("FeatureNotSupported") != std::string::npos);
  // A second refusal still frees its map but only reports once.
  CK(!fg::make_feature(list, made));
  CK(count("version") == 1 && count("destroy") == 2 && count("release 119") == 0);
  fg::ask_generator(1);
  CK(fg::chosen() == dlss && !fg::offered());
}

TEST(dlssfg_feature_a_context_without_its_runtime_is_not_made) {
  Calls calls;
  // fsrfg's own make, without a FidelityFX runtime (fsrfg's table saved and put back).
  const larp::gpu::fsrfg::FsrfgCalls saved = larp::gpu::fsrfg::fsrfg_calls();
  larp::gpu::fsrfg::FsrfgCalls none = saved;
  none.api = [](larp::gpu::ffx::Library) -> const larp::gpu::ffx::Api* { return nullptr; };
  larp::gpu::fsrfg::set_fsrfg_calls(none);
  fg::Made made;
  made.generator = fg::Generator::Fsr;
  made.picture = fg::PictureKey{100, 50, 28};
  made.render = {50, 25};
  made.flags = 0x2c;
  CK(!fg::make_feature(nullptr, made).has_value());
  CK(fg::features_made(fg::Generator::Fsr) == 0);
  CK(g_said.size() == 3);
  CK(g_said[1] == std::string("FSR frame generation: no FidelityFX runtime"
                              "; the title's frames are presented as they are picture=100x50 format 28 render=50x25 flags=0x2c"));
  larp::gpu::fsrfg::set_fsrfg_calls(saved);
}

TEST(dlssfg_feature_mvfg_rejects_depth_and_motion_of_different_extents) {
  Calls calls;
  auto c = fg::dlssfg_calls();
  c.mvfg_make = [](std::array<u32, 2>, i32, std::array<u32, 2> render)
      -> std::expected<mv::Context, std::string> {
    ++g_mvfg_made;
    g_mvfg_render = render;
    return mv::Context{};
  };
  fg::set_dlssfg_calls(c);
  fg::Made made;
  made.generator = fg::Generator::Mvfg;
  made.picture = fg::PictureKey{1920, 1080, 10};
  made.render = {1280, 720};
  made.vectors_size = {1920, 1080};
  auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(usize{0x10});
  g_said.clear();
  CK(!fg::make_feature(list, made).has_value());
  CK(g_mvfg_made == 0 && fg::features_made(fg::Generator::Mvfg) == 0);
  const std::string refused = "MVFG frame generation: the depth's 1280x720 and the motion vectors' 1920x1080 differ, "
                              "and it needs both at one size; the title's frames are presented as they are "
                              "picture=1920x1080 format 10";
  CK(g_said == (std::vector<std::string>{"memory", refused, "memory"}));
  // Equal extents make a context for that size.
  made.vectors_size = made.render;
  g_said.clear();
  std::optional<fg::Feature> feature = fg::make_feature(list, made);
  REQUIRE(feature.has_value());
  CK(std::holds_alternative<mv::Context>(feature->of));
  CK(g_mvfg_made == 1 && g_mvfg_render == (std::array<u32, 2>{1280, 720}));
  CK(fg::features_made(fg::Generator::Mvfg) == 1);
  CK(g_said == (std::vector<std::string>{"memory", "memory",
                                         "MVFG frame generation: context made picture=1920x1080 format 10 "
                                         "render=1280x720 card_memory_mb=0 generated_each=0"}));
}

TEST(dlssfg_feature_own_list_lets_go_allocator_then_list) {
  Calls calls;
  {
    fg::OwnList a;
    a.allocator = reinterpret_cast<ID3D12CommandAllocator*>(usize{8});
    a.list = reinterpret_cast<ID3D12GraphicsCommandList*>(usize{9});
    fg::OwnList b(std::move(a));
    CK(a.allocator == nullptr && b.list != nullptr && b.zones != nullptr);
  }
  CK(g_said.size() == 2 && g_said[0] == "obj 8" && g_said[1] == "obj 9");
}

TEST(dlssfg_feature_hdr10_sets_color_buffers_hdr) {
  Calls calls;
  auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(usize{0x10});
  fg::Camera camera{fg::kIdentity, 0.2f, 900.0f, 60.0f, 16.0f / 9.0f};
  const auto view = fg::View::of(camera, fg::ViewInputs{{900.0f, 0.2f}, std::numbers::pi_v<f32> / 3.0f, true});
  REQUIRE(view.has_value());

  for (const auto [format, want] : std::array<std::pair<i32, const char*>, 2>{
           {{24, "DLSSG.ColorBuffersHDR=1"}, {28, "DLSSG.ColorBuffersHDR=0"}}}) {
    fg::Made made;
    made.generator = fg::Generator::Dlss;
    made.picture = fg::PictureKey{1920, 1080, format};
    made.render = {1280, 720};
    auto feature = fg::make_feature(list, made);
    REQUIRE(feature.has_value());
    fg::Pictures pictures;
    pictures.kept = res(1);
    pictures.generated = {res(2)};
    pictures.made_for = made.picture;
    fg::Inputs inputs;
    inputs.copies = std::make_shared<fg::InputCopies>();
    inputs.copies->depth = res(4);
    inputs.copies->vectors = res(5);
    inputs.render = {1280, 720};
    inputs.vectors_size = {1280, 720};
    fg::Evaluation e;
    e.feature = &std::get<0>(feature->of);
    e.pictures = &pictures;
    e.inputs = &inputs;
    e.view = &*view;
    e.clip_to_earlier = e.earlier_to_clip = fg::kIdentity;
    e.count = 1;
    g_set.clear();
    CK(fg::evaluate(list, e, 1) == 1);
    CK(has_set(want));
  }
}
