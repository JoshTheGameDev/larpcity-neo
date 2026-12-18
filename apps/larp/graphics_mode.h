// The graphics mode (design/LOW-END-MODE.md): one selector for weak cards, LARP_GRAPHICS_MODE, which the
// package's launcher sets from `graphics_mode` of options.ini and a `neo-switches.txt` line can set too.
//
//   default   nothing: unset, empty and `default` are the same, and no code of this file changes anything
//   low       for cards with 6 to 8 GB
//   lowest    for cards with 4 GB
//
// A mode is a bundle of defaults and nothing else:
//   - switches of the start and the layer (environment variables), set only where the variable is unset;
//   - values of the title's settings (hle::settings::set_start_defaults), used only where settings.ini
//     leaves the option at `default` and no variable fixes it. The file is never written.
// Whatever the player set stands. One line at the start says exactly what the mode set and what it left.
//
// The mode's tables and the decisions are plain functions over texts; the unit tests link them.
#pragma once

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/core/base.h"
#include "larp/hle/settings.h"
#include "../common/graphics_presets.h"

namespace larp::app::gfxmode {

inline constexpr std::string_view kVariable = "LARP_GRAPHICS_MODE";

enum class Mode : u8 { Default, Low, Lowest };
[[nodiscard]] std::string_view name(Mode mode) noexcept;

// The variable's value as a mode (trimmed, any case). Unset, empty and `default` are Default; any other
// word is Default too, with `unknown` set.
[[nodiscard]] Mode parse(std::optional<std::string_view> value, bool* unknown = nullptr) noexcept;

using Entry = presets::Setting;
// The variables a mode sets where they are unset. None for Default.
[[nodiscard]] std::span<const Entry> switches(Mode mode) noexcept;
// The settings.ini values a mode gives where the file leaves the option at `default`. None for Default.
[[nodiscard]] std::span<const Entry> settings(Mode mode) noexcept;

// A variable's value, none if unset.
using Env = std::function<std::optional<std::string>(std::string_view)>;

// What a mode does to the environment: the variables to set, and those the player set, which stand.
struct SwitchPlan {
  std::vector<std::pair<std::string_view, std::string_view>> set;
  std::vector<std::pair<std::string_view, std::string>> stands;  // the variable and the player's value
};
[[nodiscard]] SwitchPlan plan_switches(Mode mode, const Env& env);

// The one line of the start: the mode, what it set, and what the player's own values kept from it.
// `results` is hle::settings::start_default_results() after the settings file was read.
[[nodiscard]] std::string summary(Mode mode, const SwitchPlan& plan,
                                  std::span<const hle::settings::StartDefaultResult> results);

// First in `main`, after the switch file: reads the variable, sets the mode's switches and hands its
// settings values to hle::settings. Default does nothing at all.
void apply_at_start();
// The mode of this run and whether the variable was set at all (to anything, `default` included).
[[nodiscard]] Mode current() noexcept;
[[nodiscard]] bool chosen_by_player() noexcept;
// After hle::settings::load: says the line on stdout and in the log. Nothing for Default, but a warning
// for a value that is no mode.
void report();

}  // namespace larp::app::gfxmode
