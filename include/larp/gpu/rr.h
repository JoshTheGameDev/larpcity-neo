#pragma once

#include <array>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/core/base.h"
#include "larp/gpu/resource.h"

struct ID3D12Resource;

namespace larp::gpu::list {
struct HostList;
}  // namespace larp::gpu::list

namespace larp::gpu::rr {

// Built-in G-buffer pass layout for title `7952987A`:
// 6 targets at render resolution + depth:
//   slot 0: albedo (sRGB8, typeless 28 -> view 29)
//   slot 1: oct24 normals in .rgb + gloss in .a (R8G8B8A8_UNORM 28)
//   slot 2: F0^2 specular reflectance (R8G8B8A8_UNORM 28)
inline constexpr const char* kBuiltIn =
    "pass:29/28/28/28/34/28,albedo:0,specular:2f0sq,normals:1oct24,roughness:1gloss";

// Reconstructed camera view state extracted from title compute shader constants.
struct View {
  std::array<std::array<f32, 4>, 4> world_to_view{};
  std::array<std::array<f32, 4>, 4> view_to_world{};
  std::array<f32, 3> position{};
  std::array<f32, 2> scale{};

  [[nodiscard]] static std::optional<View> of_constants(std::span<const u32> words) noexcept;
};

// Resolved guide resources for one DLSS Ray Reconstruction evaluation.
struct Guides {
  ID3D12Resource* albedo = nullptr;
  ID3D12Resource* specular = nullptr;
  ID3D12Resource* normals = nullptr;
  ID3D12Resource* roughness = nullptr;
  ID3D12Resource* hit = nullptr;
  ID3D12Resource* reactive = nullptr;
  ID3D12Resource* specular_mv = nullptr;
  ID3D12Resource* before_transparency = nullptr;
  bool packed = false;
  bool converted = false;
  std::optional<View> view;
  // Keeps referenced title resources and host copies alive past NGX Evaluate.
  std::vector<resource::TextureHold> held;
};

struct DispatchInputs {
  std::array<u32, 2> render{};
  u32 flags = 0;
  std::array<f32, 2> mv_scale{1.0f, 1.0f};
  std::array<f32, 2> planes{0.1f, 10000.0f};
  f32 fov = 0.0f;
  bool reset = false;
  usize color_title = 0;
  usize depth_title = 0;
  ID3D12Resource* color = nullptr;
  ID3D12Resource* depth = nullptr;
  ID3D12Resource* vectors = nullptr;
};

enum class RtArea : u8 { Gi = 0, Reflections = 1, Shadows = 2 };

void ask(std::optional<bool> on);
[[nodiscard]] bool asked();
[[nodiscard]] bool ready();
[[nodiscard]] bool diag_enabled();
[[nodiscard]] u32 preset();
[[nodiscard]] std::string status();

void ask_shadow_bypass(std::optional<bool> on) noexcept;
void ask_holefill_bypass(std::optional<bool> on) noexcept;
[[nodiscard]] bool holefill_bypass_wanted();
void set_sr_half_res(bool half_res) noexcept;
[[nodiscard]] bool sr_half_res() noexcept;

void ask_rt_area(RtArea area, bool enabled) noexcept;
[[nodiscard]] bool rt_area_enabled(RtArea area) noexcept;
[[nodiscard]] bool any_rt_area_disabled() noexcept;

[[nodiscard]] bool skip_compute_dispatch(std::string_view shader_hash);
// Whether LARP_SKIP_COMPUTE names any compute program (read once). The dispatch gates test it so the skip list
// applies with Ray Reconstruction off.
[[nodiscard]] bool skip_list_active() noexcept;

[[nodiscard]] bool switching(bool by_rr) noexcept;
void took(bool by_rr);
void eval_succeeded() noexcept;
void eval_failed(u32 result);
void creation_failed();
void release_guides() noexcept;

void note_view(std::span<const u32> words);
void note_camera(const std::array<std::array<f32, 4>, 4>& camera_matrix, f32 fov_degrees, f32 aspect) noexcept;
void note_hit_distance(usize resource);
void note_hit_distance_fallback(usize resource);
[[nodiscard]] bool shadow_bypass_wanted();
[[nodiscard]] bool skip_denoiser_dispatch(std::string_view shader_hash);
void snapshot_before_transparency(const list::HostList& list, usize color, usize depth);

[[nodiscard]] std::optional<Guides> gather(const list::HostList& list, const DispatchInputs& inputs);

namespace gbuffer {

[[nodiscard]] bool active();
[[nodiscard]] usize expected_slots();
void bound(std::span<const std::pair<usize, u32>> slots, usize depth);

}  // namespace gbuffer

namespace detail {

// LARP_SKIP_COMPUTE's value as program hashes: comma-separated items of exactly 16 hex digits, white space
// around each ignored. Any other item goes to `bad` (when given) and is left out.
[[nodiscard]] std::vector<u64> parse_skip_list(std::string_view value, std::vector<std::string>* bad = nullptr);

struct Kinds {

  bool oct24 = false;
  u32 rough_channel = 0;
  bool gloss = false;
  u32 specular = 0;
  friend constexpr bool operator==(const Kinds&, const Kinds&) = default;
};

struct ConvertInput {
  ID3D12Resource* texture = nullptr;
  u32 view_format = 0;
};

struct ConvertParams {
  std::array<u32, 2> render{};
  Kinds kinds{};
  std::array<ConvertInput, 4> inputs{};
  ID3D12Resource* hit = nullptr;
  ID3D12Resource* color = nullptr;
  ID3D12Resource* depth = nullptr;
  ID3D12Resource* vectors = nullptr;
  ID3D12Resource* pre_trans = nullptr;
  std::optional<View> view;
  std::array<f32, 2> mv_scale{1.0f, 1.0f};
  std::array<f32, 2> planes{0.1f, 10000.0f};
  bool depth_inverted = false;
  bool has_prev_clip = false;
  std::array<std::array<f32, 4>, 4> prev_clip{};
  bool want_reactive = false;
  bool want_spec_mv = false;
};

[[nodiscard]] bool is_typeless(u32 format) noexcept;
[[nodiscard]] u32 resource_format(ID3D12Resource* texture) noexcept;
[[nodiscard]] std::array<u64, 2> resource_size(ID3D12Resource* texture) noexcept;
[[nodiscard]] u32 convert_view_format(const ConvertInput& input) noexcept;

[[nodiscard]] std::expected<std::array<ID3D12Resource*, 6>, std::string> convert_record(const list::HostList& list,
                                                                                         const ConvertParams& params);

[[nodiscard]] ID3D12Resource* copy_before_transparency(const list::HostList& list, ID3D12Resource* color_tex,
                                                       ID3D12Resource* depth_tex, u32 color_layout);

void release_resource(ID3D12Resource* res) noexcept;
void release_targets() noexcept;
void release_pre_trans() noexcept;

}  // namespace detail

}  // namespace larp::gpu::rr
