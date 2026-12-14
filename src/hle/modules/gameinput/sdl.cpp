// Port of larp-hle modules/gameinput/sdl.rs: the platform-neutral host source over SDL3's
// gamepad API (the `Api` table, the gamepad thread, `start()`). The platform sides are
// `load()` and `pump()` (sdl_win.cpp; shared declarations in sdl_internal.h).
//
// SDL's video subsystem is not started by this source, so SDL makes no window to show; its
// joystick code makes message-only windows, which no enumeration of windows lists.
#include "larp/hle/modules/gameinput/sdl.h"
#include "sdl_internal.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <format>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "larp/core/log.h"

namespace larp::hle::gameinput::sdl {

namespace detail {

/// A C string of SDL's, or "" for none.
std::string text(const char* s) { return s == nullptr ? std::string() : std::string(s); }

std::string Api::error() const { return text(get_error()); }

std::optional<std::vector<u32>> Api::gamepads() const {
  int count = 0;
  u32* list = get_gamepads(&count);
  if (list == nullptr) return std::nullopt;
  // SDL's array of `count` ids, freed with SDL_free.
  std::vector<u32> ids(list, list + (count > 0 ? count : 0));
  sdl_free(list);
  return ids;
}

}  // namespace detail

void detail::OpenRetries::keep_listed(std::span<const u32> listed) {
  std::erase_if(pending_, [&](const auto& entry) {
    return std::ranges::find(listed, entry.first) == listed.end();
  });
}

bool detail::OpenRetries::ready(u32 id, Instant now) const {
  const auto it = pending_.find(id);
  return it == pending_.end() || now >= it->second.next;
}

bool detail::OpenRetries::failed(u32 id, Instant now) {
  const auto [it, first] = pending_.try_emplace(id);
  Retry& retry = it->second;
  retry.next = now + retry.delay;
  retry.delay = std::min(retry.delay * 2, std::chrono::milliseconds{4000});
  return first;
}

namespace {

using detail::Api;
using detail::Gamepad;
using detail::load;
using detail::pump;
using detail::text;

using Clock = std::chrono::steady_clock;

/// The thread's period. XInput is read at each poll (8 ms); a snapshot is at
/// most this much older than SDL's state when a poll reads it.
constexpr std::chrono::milliseconds kTick{1};
/// How long the hub's start waits for SDL to start before it gives up on it.
constexpr std::chrono::seconds kStartWait{10};
/// SDL runs a rumble for a duration; the title, as XInput, sets a speed that
/// holds until the next. A speed is sent for this long and sent again after
/// kRumbleResend (SDL then only moves its end), so it holds until the title
/// changes it, and ends by itself should this thread stop.
constexpr u32 kRumbleHoldMs = 2000;
constexpr std::chrono::seconds kRumbleResend{1};

// SDL3, declared by hand from SDL 3.4's headers (no SDL headers here).
constexpr u32 kSdlInitGamepad = 0x2000;  // SDL_INIT_GAMEPAD

/// SDL's hints for a process that is not SDL's app, set before it starts
/// (`SDL_hints.h`).
struct Hint {
  const char* name;
  const char* value;
};
constexpr Hint kHints[3] = {
    // SDL would set the system timer to 1 ms for the process: the title's
    // timing would then differ with SDL3.dll there or not.
    {"SDL_TIMER_RESOLUTION", "0"},
    // SDL would turn SIGINT and SIGTERM into a quit event nobody here reads.
    {"SDL_NO_SIGNAL_HANDLERS", "1"},
    // The pads are read whatever window has focus, as XInput reads them;
    // focus is the layer's to judge (the keyboard's).
    {"SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1"},
};

/// A slot's pad as the poll reads it.
struct Snapshot {
  PadState state;
  /// What is down, in Packets' layout.
  u32 down = 0;
  /// The changes of the slot's state the thread has seen.
  u32 changes = 0;
};

using Speeds = std::pair<u16, u16>;

/// Between the thread and the source.
struct Shared {
  std::mutex pads_mutex;
  std::array<std::optional<Snapshot>, PADS> pads{};
  /// The motor speeds the title asked for last per slot (low, high) that the
  /// thread has not sent yet.
  std::mutex rumble_mutex;
  std::array<std::optional<Speeds>, PADS> rumble{};
};

/// The source: SDL's pads, the keyboard as with XInput.
class Sdl final : public Source {
 public:
  explicit Sdl(std::shared_ptr<Shared> shared) noexcept : shared_(std::move(shared)) {}

  std::optional<PadState> pad(usize slot) override {
    std::optional<Snapshot> snapshot;
    {
      std::lock_guard lock(shared_->pads_mutex);
      snapshot = shared_->pads[slot];
    }
    if (!snapshot) {
      packets_.gone(slot);
      return std::nullopt;
    }
    packets_.read(slot, snapshot->changes, snapshot->down, snapshot->state);
    return snapshot->state;
  }

  std::vector<KeyState> keys() override { return host::keys(); }

  /// Leaves the speeds for the thread, which owns SDL.
  Rumbler rumbler() const override {
    return [shared = shared_](usize slot, u16 low, u16 high) {
      std::lock_guard lock(shared->rumble_mutex);
      shared->rumble[slot] = Speeds{low, high};
    };
  }

 private:
  std::shared_ptr<Shared> shared_;
  Packets packets_;
};

/// The start's answer, handed over as an unbuffered channel does: a thread
/// that starts after the wait gave up finds no one to tell, and stops SDL.
struct Started {
  std::mutex mutex;
  std::condition_variable cv;
  std::optional<std::expected<std::string, std::string>> result;
  bool abandoned = false;

  bool send(std::expected<std::string, std::string> r) {
    std::lock_guard lock(mutex);
    if (abandoned) return false;
    result = std::move(r);
    cv.notify_all();
    return true;
  }
};

/// SDL loaded, its hints set and its gamepads started.
std::expected<std::pair<Api, std::string>, std::string> start_sdl() {
  auto loaded = load();
  if (!loaded) return std::unexpected(loaded.error());
  const Api& api = loaded->first;
  // SDL_Init refuses a process whose entry point is not SDL's without it.
  api.set_main_ready();
  for (const Hint& hint : kHints) api.set_hint(hint.name, hint.value);
  if (!api.init(kSdlInitGamepad)) {
    const std::string why = api.error();
    api.quit();
    return std::unexpected(std::format("SDL's gamepads did not start: {}", why));
  }
  // Nothing reads SDL's events here: the state is read from the pads.
  api.set_joystick_events_enabled(false);
  api.set_gamepad_events_enabled(false);
  const int version = api.get_version();
  std::string what = std::format("SDL {}.{}.{} ({})", version / 1000000, version / 1000 % 1000, version % 1000,
                                 path_text(loaded->second));
  return std::pair<Api, std::string>{api, std::move(what)};
}

Raw read_raw(const Api& api, Gamepad gamepad) {
  Raw raw;
  raw.buttons = buttons_from([&](int button) { return api.get_gamepad_button(gamepad, button); });
  for (usize axis = 0; axis < AXES; ++axis) raw.axes[axis] = api.get_gamepad_axis(gamepad, static_cast<int>(axis));
  return raw;
}

Snapshot snapshot_of(const Raw& raw, u32 changes) {
  Snapshot s;
  s.state = raw.state();
  s.down = raw.down();
  s.changes = changes;
  return s;
}

/// A pad SDL opened, in a slot.
struct Pad {
  u32 id = 0;
  Gamepad gamepad = nullptr;
  std::string name;
  Raw raw;
  /// The speeds being held, and when they were last sent.
  std::optional<std::pair<Speeds, Clock::time_point>> rumble;
};

/// What the thread keeps across ticks.
struct Thread {
  Api api;
  Shared* shared = nullptr;
  std::array<std::optional<Pad>, PADS> pads{};
  /// Per slot, the changes of its state seen, a pad coming counting as one:
  /// it only rises, whichever pad is in the slot.
  std::array<u32, PADS> changes{};
  detail::OpenRetries retries;
  /// SDL refused a rumble (said once).
  bool rumble_refused = false;

  void tick() {
    pump();
    api.update_gamepads();
    plug();
    read();
    rumble();
  }

  /// Closes the pads that went, opens those that came.
  void plug() {
    const auto listed = api.gamepads();
    if (!listed) return;
    const auto lists = [&](u32 id) {
      for (const u32 other : *listed) {
        if (other == id) return true;
      }
      return false;
    };
    for (usize slot = 0; slot < PADS; ++slot) {
      if (!pads[slot]) continue;
      Pad& pad = *pads[slot];
      if (lists(pad.id) && api.gamepad_connected(pad.gamepad)) continue;
      LARP_LOG(Info, "gameinput", "host pads: disconnected", log_arg("slot", slot), log_arg("name", pad.name));
      api.close_gamepad(pad.gamepad);
      pads[slot].reset();
      std::lock_guard lock(shared->pads_mutex);
      shared->pads[slot].reset();
    }
    retries.keep_listed(*listed);
    for (const u32 id : *listed) {
      bool known = false;
      for (const auto& p : pads) known = known || (p && p->id == id);
      if (known || !retries.ready(id, Clock::now())) continue;
      usize slot = PADS;
      for (usize i = 0; i < PADS; ++i) {
        if (!pads[i]) {
          slot = i;
          break;
        }
      }
      if (slot == PADS) return;
      const Gamepad gamepad = api.open_gamepad(id);
      if (gamepad == nullptr) {
        if (retries.failed(id, Clock::now())) {
          const std::string why = api.error();
          LARP_LOG(Warn, "gameinput", "host pads: SDL could not open a pad, will retry", log_arg("id", id),
                   log_arg("why", why));
        }
        continue;
      }
      retries.opened(id);
      Pad pad;
      pad.id = id;
      pad.gamepad = gamepad;
      pad.name = text(api.get_gamepad_name(gamepad));
      LARP_LOG(Info, "gameinput", "host pads: connected", log_arg("slot", slot), log_arg("name", pad.name));
      pad.raw = read_raw(api, gamepad);
      const Raw raw = pad.raw;
      pads[slot] = std::move(pad);
      changes[slot] += 1;
      std::lock_guard lock(shared->pads_mutex);
      shared->pads[slot] = snapshot_of(raw, changes[slot]);
    }
  }

  /// The open pads' states into the snapshot.
  void read() {
    std::array<std::optional<Snapshot>, PADS> changed{};
    bool any = false;
    for (usize slot = 0; slot < PADS; ++slot) {
      if (!pads[slot]) continue;
      Pad& pad = *pads[slot];
      const Raw raw = read_raw(api, pad.gamepad);
      if (raw != pad.raw) {
        pad.raw = raw;
        changes[slot] += 1;
        changed[slot] = snapshot_of(raw, changes[slot]);
        any = true;
      }
    }
    if (any) {
      std::lock_guard lock(shared->pads_mutex);
      for (usize slot = 0; slot < PADS; ++slot) {
        if (changed[slot]) shared->pads[slot] = changed[slot];
      }
    }
  }

  /// Sends the speeds the title asked for, and again those held (a request
  /// for an empty slot is dropped, as XInput's fails); 0, 0 stops.
  void rumble() {
    std::array<std::optional<Speeds>, PADS> asked{};
    {
      std::lock_guard lock(shared->rumble_mutex);
      asked = shared->rumble;
      shared->rumble = {};
    }
    for (usize slot = 0; slot < PADS; ++slot) {
      if (!pads[slot]) continue;
      Pad& pad = *pads[slot];
      std::optional<Speeds> speeds = asked[slot];
      if (!speeds && pad.rumble && Clock::now() - pad.rumble->second >= kRumbleResend) speeds = pad.rumble->first;
      if (!speeds) continue;
      const bool stop = speeds->first == 0 && speeds->second == 0;
      const bool sent = api.rumble_gamepad(pad.gamepad, speeds->first, speeds->second, stop ? 0 : kRumbleHoldMs);
      if (!sent && !rumble_refused) {
        rumble_refused = true;
        const std::string why = api.error();
        LARP_LOG(Warn, "gameinput", "host pads: SDL refused a rumble, the pad stays still", log_arg("slot", slot),
                 log_arg("why", why));
      }
      if (stop) {
        pad.rumble.reset();
      } else {
        pad.rumble = std::pair<Speeds, Clock::time_point>{*speeds, Clock::now()};
      }
    }
  }

  /// Closes the pads and stops SDL.
  void stop() {
    for (auto& pad : pads) {
      if (pad) api.close_gamepad(pad->gamepad);
      pad.reset();
    }
    api.quit();
  }
};

/// The thread that owns SDL: starts it, tells `ready` how it went, then
/// ticks for as long as the process runs.
void run(const std::shared_ptr<Started>& ready, const std::shared_ptr<Shared>& shared) {
  auto started = start_sdl();
  if (!started) {
    ready->send(std::unexpected(started.error()));
    return;
  }
  Thread thread_state;
  thread_state.api = started->first;
  thread_state.shared = shared.get();
  // The first poll sees the pads there are.
  thread_state.tick();
  if (!ready->send(std::expected<std::string, std::string>(std::move(started->second)))) {
    thread_state.stop();
    return;
  }
  for (;;) {
    std::this_thread::sleep_for(kTick);
    thread_state.tick();
  }
}

}  // namespace

PadState Raw::state() const noexcept {
  const auto stick = [](float v) {
    const float f = v / 32767.0f;
    return f < -1.0f ? -1.0f : (f > 1.0f ? 1.0f : f);
  };
  const auto trigger = [](float v) {
    const float f = v / 32767.0f;
    return f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
  };
  const auto axis = [&](usize i) { return static_cast<float>(axes[i]); };
  PadState out;
  out.buttons = buttons;
  out.left_trigger = trigger(axis(4));
  out.right_trigger = trigger(axis(5));
  out.left_x = stick(axis(0));
  out.left_y = stick(-axis(1));
  out.right_x = stick(axis(2));
  out.right_y = stick(-axis(3));
  return out;
}

u32 Raw::down() const noexcept {
  return static_cast<u32>(host::xinput_buttons(buttons)) | (static_cast<u32>(axes[4] >= TRIGGER_DOWN) << 16) |
         (static_cast<u32>(axes[5] >= TRIGGER_DOWN) << 17);
}

std::expected<std::unique_ptr<Source>, std::string> start() {
  auto shared = std::make_shared<Shared>();
  auto ready = std::make_shared<Started>();
  std::thread([ready, shared] {
    thread::set_name("gameinput: sdl");
    run(ready, shared);
  }).detach();
  std::unique_lock lock(ready->mutex);
  if (!ready->cv.wait_for(lock, kStartWait, [&] { return ready->result.has_value(); })) {
    ready->abandoned = true;
    return std::unexpected(std::format("SDL's gamepads did not start within {} s", kStartWait.count()));
  }
  if (!*ready->result) return std::unexpected(ready->result->error());
  const std::string what = **ready->result;
  lock.unlock();
  LARP_LOG(Info, "gameinput", "host pads: from SDL", log_arg("source", what));
  return std::unique_ptr<Source>(std::make_unique<Sdl>(std::move(shared)));
}

}  // namespace larp::hle::gameinput::sdl
