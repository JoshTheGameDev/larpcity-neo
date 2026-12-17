// The title's id, feature checks, invites and events (port of larp-hle
// modules/xgame.rs); see the header. The host calls it makes are behind
// xgame_io.h (xgame_win.cpp on Windows).
#include "larp/hle/modules/xgame.h"

#include <algorithm>
#include <functional>
#include <utility>

#include "larp/core/log.h"
#include "larp/hle/modules/lifecycle.h"
#include "larp/hle/runtime.h"
#include "xgame_io.h"

namespace larp::hle::xgame {

namespace {

using io::own_args;
using io::widen;
using xgameruntime::Object;

// Unicode White_Space, as the Rust's `split_whitespace`.
constexpr bool is_space(wchar_t c) noexcept {
  return (c >= 0x0009 && c <= 0x000D) || c == 0x0020 || c == 0x0085 || c == 0x00A0 || c == 0x1680 ||
         (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

Hresult title_id(const Object*, u32* out) { return xgameruntime::put(out, runtime::title().id); }

// As documented: the title ends (suspended first, as on any end) and the
// game starts again in a new process; this never returns. The title
// relaunches itself (its own path from `GetModuleFileNameA`) with arguments
// from its configuration. The new `larp run` gets the same options, the new
// executable, and the title's arguments after `--` (the title reads the
// whole command line).
[[noreturn]] void launch_new_game(const Object*, const char* exe_in, const char* args_in, const void*) {
  const std::string exe = xgameruntime::text(exe_in).value_or(std::string());
  const std::string args = xgameruntime::text(args_in).value_or(std::string());
  LARP_LOG(Info, "hle", "XLaunchNewGame: relaunching", log_arg("exe", exe), log_arg("args", args));
  std::wstring current;
  if (const auto base = runtime::main_image()) {
    if (const auto path = runtime::image_path(*base)) current = io::path_wide(*path);
  }
  std::vector<std::wstring> command = detail::relaunch_args(own_args(), current, exe, args);
  lifecycle::end_title("XLaunchNewGame", [command = std::move(command)]() { lifecycle::relaunch(command); });
  io::sleep_forever();
}

// Runtime areas by number, in the public feature list's order, that we
// serve: accessibility (0), app capture (1), async calls and providers
// (2, 3), display (4), game (5), invites (6), game saves (7), game UI (8),
// launcher (9), networking (10), packages (11), persistent local storage
// (12), speech synthesis (13), store (14), system (15), task queues (16),
// users (18), error reports (19), game events (20). Not threads (17) or
// game streaming (21).
constexpr u32 kAvailable[20] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 18, 19, 20};

bool is_feature_available(const Object*, u32 feature) {
  return std::find(std::begin(kAvailable), std::end(kAvailable), feature) != std::end(kAvailable);
}

// Nothing raises these events offline, so the callback never runs.
Hresult register_callback(const Object*, const void*, void*, const void*, u64* out) {
  return xgameruntime::put(out, xgameruntime::token());
}
bool unregister_callback(const Object*, u64, bool) { return true; }

// Accepted and dropped; the name goes to the debug log.
Hresult write_event(const Object*, const void*, const char*, const char*, const char* name, const char*,
                    const char*) {
  if (name != nullptr) {
    LARP_LOG(Trace, "hle", "game event: dropped", log_arg("name", std::string_view(name)));
  }
  return xgameruntime::kOk;
}

const xgameruntime::Methods<5> kTitleVtable{{
    LARP_HLE_MISSING(0),
    LARP_HLE_SLOT(xgameruntime::add_ref),
    LARP_HLE_SLOT(xgameruntime::add_ref),
    LARP_HLE_SLOT(title_id),         // 0x18
    LARP_HLE_SLOT(launch_new_game),  // 0x20
}};

const xgameruntime::Methods<4> kFeaturesVtable{{
    LARP_HLE_MISSING(0),
    LARP_HLE_SLOT(xgameruntime::add_ref),
    LARP_HLE_SLOT(xgameruntime::add_ref),
    LARP_HLE_SLOT(is_feature_available),  // 0x18
}};

const xgameruntime::Methods<5> kInvitesVtable{{
    LARP_HLE_MISSING(0),
    LARP_HLE_SLOT(xgameruntime::add_ref),
    LARP_HLE_SLOT(xgameruntime::add_ref),
    LARP_HLE_SLOT(register_callback),    // 0x18
    LARP_HLE_SLOT(unregister_callback),  // 0x20
}};

const xgameruntime::Methods<4> kEventsVtable{{
    LARP_HLE_MISSING(0),
    LARP_HLE_SLOT(xgameruntime::add_ref),
    LARP_HLE_SLOT(xgameruntime::add_ref),
    LARP_HLE_SLOT(write_event),  // 0x18
}};

}  // namespace

const xgameruntime::Object title_object{kTitleVtable.slots, "title"};
const xgameruntime::Object features_object{kFeaturesVtable.slots, "features"};
const xgameruntime::Object invites_object{kInvitesVtable.slots, "invites"};
const xgameruntime::Object events_object{kEventsVtable.slots, "events"};

std::span<const xgameruntime::Interface> interfaces() noexcept {
  static const xgameruntime::Interface kInterfaces[] = {
      {kTitleProvider, kTitleIid, &title_object},
      {kFeatures, kFeatures, &features_object},
      {kInvites, kInvites, &invites_object},
      {kEvents, kEvents, &events_object},
  };
  return kInterfaces;
}

namespace detail {

std::vector<std::wstring> relaunch_args(std::vector<std::wstring> ours, std::wstring_view current,
                                        std::string_view exe, std::string_view args) {
  std::vector<std::wstring> out;
  for (std::wstring& arg : ours) {
    if (arg == L"--") break;
    out.push_back(std::move(arg));
  }
  if (!exe.empty()) {
    const auto slot = std::find_if(out.begin(), out.end(), [&](const std::wstring& a) { return a == current; });
    if (slot != out.end()) *slot = widen(exe);
  }
  const std::wstring wide = widen(args);
  bool any = false;
  for (usize i = 0; i < wide.size();) {
    while (i < wide.size() && is_space(wide[i])) ++i;
    usize end = i;
    while (end < wide.size() && !is_space(wide[end])) ++end;
    if (end > i) {
      if (!any) out.emplace_back(L"--");
      any = true;
      out.emplace_back(wide.substr(i, end - i));
    }
    i = end;
  }
  return out;
}

}  // namespace detail

}  // namespace larp::hle::xgame
