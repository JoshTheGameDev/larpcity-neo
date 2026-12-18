#include "graphics_mode.h"

#include <cstdio>
#include <cstdlib>
#include <format>

#include "larp/core/log.h"

namespace larp::app::gfxmode {

namespace {

// The card-memory switches that exist in every flavor's default build (design/HYBRID.md): the start's
// residency rule (it acts only under 7 GiB) and the two halves of patches/rust/common/0002, which change
// no picture. LARP_NEO_PAGER_PARK is not here: its patch is in the open-extra build only.
constexpr Entry kSwitches[] = {
    {"LARP_RESIDENCY_BY_CARD", "1", "residency priorities off on a card under 7 GiB"},
    {"LARP_NEO_CARD_RESERVE", "1", "the layer's share of the card's memory is reserved with Windows"},
    {"LARP_NEO_CARD_TRIM", "1", "no streamed texture is kept for later while the card is over its target"},
};

std::string_view trimmed(std::string_view v) noexcept {
  const auto space = [](char c) { return c == ' ' || (c >= 9 && c <= 13); };
  while (!v.empty() && space(v.front())) v.remove_prefix(1);
  while (!v.empty() && space(v.back())) v.remove_suffix(1);
  return v;
}

bool same_word(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (usize i = 0; i < a.size(); ++i) {
    const char c = a[i] >= 'A' && a[i] <= 'Z' ? static_cast<char>(a[i] + 32) : a[i];
    if (c != b[i]) return false;
  }
  return true;
}

std::wstring wide(std::string_view v) { return std::wstring(v.begin(), v.end()); }

std::optional<std::string> process_env(std::string_view var) {
  const wchar_t* const value = _wgetenv(wide(var).c_str());
  if (value == nullptr) return std::nullopt;
  std::string out;
  for (const wchar_t* p = value; *p != 0; ++p) out.push_back(*p < 0x80 ? static_cast<char>(*p) : '?');
  return out;
}

// What `apply_at_start` did, for `report`.
struct Run {
  Mode mode = Mode::Default;
  bool chosen = false;
  bool unknown = false;
  std::string raw;
  SwitchPlan plan;
};
Run& run() {
  static Run r;
  return r;
}

}  // namespace

std::string_view name(Mode mode) noexcept {
  switch (mode) {
    case Mode::Low: return "low";
    case Mode::Lowest: return "lowest";
    case Mode::Default: break;
  }
  return "default";
}

Mode parse(std::optional<std::string_view> value, bool* unknown) noexcept {
  if (unknown != nullptr) *unknown = false;
  if (!value) return Mode::Default;
  const std::string_view v = trimmed(*value);
  if (v.empty() || same_word(v, "default")) return Mode::Default;
  if (same_word(v, "low")) return Mode::Low;
  if (same_word(v, "lowest")) return Mode::Lowest;
  if (unknown != nullptr) *unknown = true;
  return Mode::Default;
}

std::span<const Entry> switches(Mode mode) noexcept {
  if (mode == Mode::Default) return {};
  return kSwitches;
}

std::span<const Entry> settings(Mode mode) noexcept {
  switch (mode) {
    case Mode::Low: return presets::kLowSettings;
    case Mode::Lowest: return presets::kLowestSettings;
    case Mode::Default: break;
  }
  return {};
}

SwitchPlan plan_switches(Mode mode, const Env& env) {
  SwitchPlan plan;
  for (const Entry& e : switches(mode)) {
    // A value of blanks only is "not set", as the readers of these variables take it.
    const std::optional<std::string> has = env(e.name);
    if (has && !trimmed(*has).empty()) {
      plan.stands.emplace_back(e.name, std::string(trimmed(*has)));
    } else {
      plan.set.emplace_back(e.name, e.value);
    }
  }
  return plan;
}

std::string summary(Mode mode, const SwitchPlan& plan, std::span<const hle::settings::StartDefaultResult> results) {
  using hle::settings::StartDefaultFate;
  std::string set;
  std::string left;
  const auto add = [](std::string& to, std::string text) {
    if (!to.empty()) to += ", ";
    to += text;
  };
  for (const auto& [var, value] : plan.set) add(set, std::format("{}={}", var, value));
  for (const auto& [var, value] : plan.stands) add(left, std::format("{}={} (set by you)", var, value));
  for (const hle::settings::StartDefaultResult& r : results) {
    switch (r.fate) {
      case StartDefaultFate::Taken: add(set, std::format("{} = {}", r.def.key, r.def.value)); break;
      case StartDefaultFate::FileSet:
        add(left, std::format("{} = {} (settings.ini; the mode's is {})", r.def.key, r.stands, r.def.value));
        break;
      case StartDefaultFate::EnvFixed:
        add(left, std::format("{} = {} (the mode's is {})", r.def.key, r.stands, r.def.value));
        break;
      case StartDefaultFate::NotAnOption:
        add(left, std::format("{} = {} (not an option of this build)", r.def.key, r.def.value));
        break;
    }
  }
  return std::format("graphics mode {} ({}): set for this run: {}; left as you set them: {}. Nothing was written to "
                     "settings.ini",
                     name(mode), kVariable, set.empty() ? "nothing" : set, left.empty() ? "nothing" : left);
}

void apply_at_start() {
  Run& r = run();
  const std::optional<std::string> raw = process_env(kVariable);
  r.chosen = raw.has_value();
  r.raw = raw.value_or("");
  r.mode = parse(raw ? std::optional<std::string_view>(*raw) : std::nullopt, &r.unknown);
  if (r.mode == Mode::Default) return;
  r.plan = plan_switches(r.mode, process_env);
  // First thing in `main`: no thread of ours reads the environment yet.
  for (const auto& [var, value] : r.plan.set) _wputenv_s(wide(var).c_str(), wide(value).c_str());
  std::vector<hle::settings::StartDefault> defaults;
  for (const Entry& e : settings(r.mode)) defaults.push_back({std::string(e.name), std::string(e.value)});
  hle::settings::set_start_defaults(std::move(defaults));
}

Mode current() noexcept { return run().mode; }
bool chosen_by_player() noexcept { return run().chosen; }

void report() {
  const Run& r = run();
  if (r.unknown)
    log_text(Level::Warn, "larp::run",
             std::format("{}=\"{}\" is none of default, low, lowest: the default is used", kVariable, r.raw));
  if (r.mode == Mode::Default) return;
  const std::string line = summary(r.mode, r.plan, hle::settings::start_default_results());
  std::printf("%s\n", line.c_str());
  std::fflush(stdout);
  log_text(Level::Info, "larp::run", line);
}

}  // namespace larp::app::gfxmode
