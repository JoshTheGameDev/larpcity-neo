// NVIDIA Reflex: the low latency mode of the driver, through NVAPI (port of
// larp-gpu reflex.rs).
//
// The title's update thread sleeps before each game tick for as long as the
// driver says (NvAPI_D3D_Sleep), and the driver is told where each frame is
// (NvAPI_D3D_SetLatencyMarker): its simulation begins at the game tick and
// ends when the tick returns, its submission begins when the title's submit
// thread reaches it (the origin event, `frame`) and ends at its present; the
// present begins and ends around the swap chain's. A frame is numbered at
// its tick and carries the number to the render thread at the flip of the
// frame heaps, to the submit thread with its token item, and to the present.
//
// NVAPI is loaded from the driver's nvapi64.dll and asked for its functions
// by their interface numbers, as the Rust does: none of NVIDIA's headers is
// in the tree, only the two structures the functions take. With Streamline's
// frame generation live the mode and the markers go through Streamline
// (`slfg`, behind present::PresentHooks until it is ported).
#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "larp/core/base.h"

namespace larp::gpu::reflex {

enum class Mode : u8 { Off = 0, On = 1, Boost = 2 };

// The mode the settings ask for: given to the driver at the next frame.
void set(Mode mode) noexcept;
// What the settings menu says under the option ("" where all is well).
[[nodiscard]] std::string status();

// The title's update thread is about to run a game tick: the driver's sleep,
// then the simulation of a new frame begins.
void tick_begin();
// The game tick tick_begin opened has returned.
void tick_end();
// The update thread flips the frame heaps: the tick it is in has a frame for
// the render thread.
void frame_built() noexcept;
// The render thread posts a frame's token item, with the token the frame's
// record has (0: a new frame).
void frame_posted(u64 token);
// The title's submit thread begins a frame at the origin event.
void submit_begin();
// The title presents: claims the current frame number (0 without the mode) without emitting markers yet.
[[nodiscard]] u64 claim_present_frame();
// Marks the end of GPU command submission for `frame` after the final ExecuteCommandLists.
void mark_submit_end(u64 frame);
// Marks the start of Present() for `frame` immediately before IDXGISwapChain::Present().
void mark_present_start(u64 frame);
// Wrapper that claims the frame and emits SubmitEnd + PresentStart for callers/tests.
[[nodiscard]] u64 present_begin();
// The number of the frame being presented (0: none, Reflex inactive).
[[nodiscard]] u64 presenting() noexcept;
// The present mark_present_start/present_begin opened has been made.
void present_end(u64 frame);
// The log's lines of what was counted since the last, while the mode is on.
void line();

namespace detail {

// NVAPI's interface numbers of the functions used.
inline constexpr u32 kInitialize = 0x0150'E828;
inline constexpr u32 kSetSleepMode = 0xAC1C'A9E0;
inline constexpr u32 kSleep = 0x852C'D1D2;
inline constexpr u32 kSetLatencyMarker = 0xD998'4C05;

// NV_SET_SLEEP_MODE_PARAMS_V1.
struct SleepMode {
  u32 version;
  u8 low_latency;
  u8 boost;
  u32 minimum_interval_us;
  u8 use_markers;
  u8 use_min_queue_time;
  u8 reserved[30];
};
// NV_LATENCY_MARKER_PARAMS_V1.
struct Marker {
  u32 version;
  u64 frame;
  u32 kind;
  u64 reserved0;
  u8 reserved[56];
};
static_assert(sizeof(SleepMode) == 44 && sizeof(Marker) == 88);
// A structure's version word: its size and version 1.
template <class T>
inline constexpr u32 kVersion = static_cast<u32>(sizeof(T)) | 1u << 16;

enum class Kind : u32 {
  SimulationStart = 0,
  SimulationEnd = 1,
  SubmitStart = 2,
  SubmitEnd = 3,
  PresentStart = 4,
  PresentEnd = 5,
};

// The driver's functions (NVAPI's are cdecl) and the device they take.
struct Api {
  bool streamline = false;
  void* device = nullptr;
  i32(__cdecl* set_sleep_mode)(void*, SleepMode*) = nullptr;
  i32(__cdecl* sleep)(void*) = nullptr;
  i32(__cdecl* marker)(void*, Marker*) = nullptr;
};

// Whether tick_begin sleeps, for LARP_REFLEX_SLEEP's value (none: not set).
[[nodiscard]] bool parse_sleep_enabled(std::optional<std::string_view> value);
// line()'s texts for counts: the log's line (none without sleeps) and the
// debug one.
struct Counts {
  u64 sleeps = 0, slept_us = 0, longest_us = 0;
  u64 of_a_tick = 0, of_their_own = 0, not_begun = 0, not_run = 0, refused = 0;
};
[[nodiscard]] std::optional<std::string> sleeps_line(const Counts& c);
[[nodiscard]] std::string debug_line(const Counts& c);
// line()'s work: the counts taken, and the texts for them (the first none
// without sleeps, both none while the mode is off).
[[nodiscard]] std::pair<std::optional<std::string>, std::optional<std::string>> lines();
// For tests: the sleeps' microseconds since the last line and the longest.
void set_slept(u64 us, u64 longest_us) noexcept;
// A sleep before a game tick of `us` microseconds, counted as tick_begin
// counts the driver's.
void slept(u64 us) noexcept;

// For tests: everything as at the start, and `api` (if any) the driver's, as
// if loaded; set(Mode::On) then gives the mode through it at the next call.
void reset(std::optional<Api> api);
// For tests: the mode on, as if the driver had taken it, or off.
void set_active(bool on) noexcept;

}  // namespace detail

}  // namespace larp::gpu::reflex
