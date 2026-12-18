// gameinput's platform-neutral parts, split from gameinput_win.cpp (whose host input and trainer
// menu page mapping stay Windows): the pad/key helpers, the hub (poll threads, readings, callbacks,
// rumble) and the COM tables the title calls. The host source behind it is SDL's (gameinput/sdl.cpp
// over sdl_win.cpp), then the host namespace in gameinput_win.cpp (XInput, the keyboard, the menu page).
#include "larp/hle/modules/gameinput.h"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <mutex>
#include <thread>

#include "larp/core/log.h"
#include "larp/core/overlay_gate.h"
#include "larp/hle/gpu_hooks.h"
#include "larp/hle/host.h"
#include "larp/hle/modules/gameinput/controls.h"
#include "larp/hle/modules/gameinput/mouse.h"
#include "gameinput/menu_share.h"
#include "larp/hle/modules/gameinput/script.h"
#include "larp/hle/modules/gameinput/sdl.h"
#include "larp/hle/modules/gameinput/stats.h"
#include "larp/hle/modules/gameinput/taps.h"
#include "larp/hle/modules/placement.h"
#include "larp/hle/modules/xasync.h"
#include "larp/hle/pending.h"

namespace larp::hle::gameinput {

std::atomic<bool> HOST_PAD_USED{false};
std::array<std::atomic<u64>, PADS> HOST_PACKETS{};
std::array<std::atomic<u64>, PADS> HOST_PACKET_STEPS{};

namespace {

using Clock = std::chrono::steady_clock;

Duration since(Instant from) noexcept { return std::chrono::duration_cast<Duration>(Clock::now() - from); }

constexpr Hresult kNoInterface = static_cast<Hresult>(0x80004002u);

/// Input kinds (bits) our devices have.
constexpr u32 kKeyboardKind = 0x10;
constexpr u32 kGamepadKind = 0x40000;
/// Device status of a connected device: connected, input enabled.
constexpr u32 kStatusConnected = 0x3;
constexpr u32 kAsyncEnumeration = 1;

/// Readings kept per device for next/previous lookups.
constexpr usize kHistory = 32;
constexpr std::chrono::milliseconds kPoll{8};

constexpr u64 kRumbleSet = u64{1} << 32;

bool has_key(std::span<const KeyState> keys, u8 vk) noexcept {
  for (const KeyState& k : keys) {
    if (k.virtual_key == vk) return true;
  }
  return false;
}

/// The settings menu has the input, as the last poll found it.
std::atomic<bool> g_menu_open{false};

PadActivity g_activity;

/// Stand-ins for larp-hle modules/gameinput/playstation.rs (not ported): no
/// PlayStation pad over HID, its trigger hooks off.
namespace playstation {
constexpr bool hooks_enabled() noexcept { return false; }
constexpr bool enabled() noexcept { return false; }
constexpr void set_levels(float, float) noexcept {}
}  // namespace playstation


}  // namespace

/// `LARP_TRAINER=1`: a page shared with a mod menu running inside the title
/// (the Rust's `mod menu_share`). The host pads' buttons are published
/// there, and while the menu says it is open the buttons that drive it
/// (d-pad, A, B, the shoulders) are held back from the title. The menu
/// writes a heartbeat; one that stops ends the hold within a second.
/// Without the switch no page is mapped and nothing changes.
namespace menu_share {

bool trainer() {
  static const bool on = trainer_said(env_string(L"LARP_TRAINER")) || trainer_said(env_string(L"DARNER_TRAINER"));
  return on;
}

/// Publishes the host pads' `buttons`; returns the buttons to hold back from
/// the title.
u32 exchange(u32 buttons) {
  static Page* const page = trainer() ? map() : nullptr;
  if (page == nullptr) return 0;
  page->buttons.store(buttons, std::memory_order_release);
  if (page->menu_open.load(std::memory_order_acquire) != 1) return 0;
  const u32 beat = page->heartbeat.load(std::memory_order_acquire);
  static std::mutex mutex;
  static u32 last_beat = 0;
  static std::optional<Instant> last_at;
  const std::lock_guard lock(mutex);
  const Instant at = Clock::now();
  if (last_beat != beat || !last_at) {
    last_beat = beat;
    last_at = at;
  }
  if (at - *last_at > std::chrono::seconds(1)) return 0;
  return kMenuButtons;
}

}  // namespace menu_share

bool trainer_said(std::optional<std::string_view> value) noexcept {
  if (!value) return false;
  std::string_view v = *value;
  const auto space = [](char c) { return c == ' ' || (c >= '\t' && c <= '\r'); };
  while (!v.empty() && space(v.front())) v.remove_prefix(1);
  while (!v.empty() && space(v.back())) v.remove_suffix(1);
  return v == "1";
}

bool playstation_pad_present() noexcept { return false; }
bool playstation_touchpad_map_enabled() noexcept { return false; }
bool stop_playstation_rumble() noexcept { return false; }
void install_dualsense_triggers() noexcept {}
void set_dualsense_lightbar(std::optional<std::string_view>) noexcept {}
bool set_dualsense_haptics(std::string_view) noexcept { return false; }
bool dualsense_haptics_live() noexcept { return false; }
void set_dualsense_haptics_gain_db(float) noexcept {}
void set_dualsense_trigger_intensity(std::string_view) noexcept {}

void PadActivity::observe(usize slot, const PadState& pad, u64 now_us) noexcept {
  if (pad.pressed()) {
    until[slot].store(now_us > ~u64{0} - 300'000 ? ~u64{0} : now_us + 300'000, std::memory_order_relaxed);
  }
}

void PadActivity::gone(usize slot) noexcept { until[slot].store(0, std::memory_order_relaxed); }

bool PadActivity::maps_keys(controls::Mode mode, bool ever_used, u64 now_us) const noexcept {
  switch (mode) {
    case controls::Mode::Auto:
      for (const std::atomic<u64>& u : until) {
        if (now_us < u.load(std::memory_order_relaxed)) return false;
      }
      return true;
    case controls::Mode::Mnk: return true;
    // The older keyboard stand-in is kept in pad mode.
    case controls::Mode::Pad: return !ever_used;
  }
  return true;
}

bool maps_keys() {
  return g_activity.maps_keys(mouse::controls_mode(), HOST_PAD_USED.load(std::memory_order_relaxed), now());
}

u64 now() noexcept {
  static const Instant start = Clock::now();
  return static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
}

bool f10_open() noexcept { return g_menu_open.load(std::memory_order_relaxed); }
void set_f10_open_for_test(bool open) noexcept { g_menu_open.store(open, std::memory_order_relaxed); }

void Packets::read(usize slot, u32 packet_now, u32 down_now, const PadState& pad) {
  const u32 steps = packet[slot] ? packet_now - *packet[slot] : 0;
  if (!packet[slot] || *packet[slot] != packet_now) {
    packet[slot] = packet_now;
    stats::host_packet(slot, steps);
  }
  // A line per press and release, with the log's own time: beside the
  // kernel's time for the same event it gives the delay below this read.
  if (down_now != down[slot]) {
    const u32 before = down[slot];
    const std::string buttons = std::format("{:#06x} -> {:#06x}", before & 0xffff, down_now & 0xffff);
    const std::string triggers = std::format("({}, {}) -> ({}, {})", (before >> 16) & 1, (before >> 17) & 1,
                                             (down_now >> 16) & 1, (down_now >> 17) & 1);
    LARP_LOG_RATE(Debug, 20, 0, "gameinput",
                  "input edge: host slot buttons, triggers down (left, right), packet number up",
                  log_arg("slot", slot), log_arg("buttons", buttons), log_arg("triggers", triggers),
                  log_arg("packet_up", steps));
    down[slot] = down_now;
  }
  g_activity.observe(slot, pad, now());
  if (!HOST_PAD_USED.load(std::memory_order_relaxed) && pad.pressed()) {
    HOST_PAD_USED.store(true, std::memory_order_relaxed);
    LARP_LOG(Debug, "gameinput", "input: first activity on a host pad", log_arg("slot", slot));
  }
}

void Packets::gone(usize slot) noexcept {
  if (packet[slot]) g_activity.gone(slot);
  packet[slot].reset();
}

static PadState sample_keys(std::span<const KeyState> keys, taps::Sample* sample, bool system_chord = false) {
  if (mouse::mnk_enabled()) return mouse::mnk_pad(keys, sample, system_chord);
  return fallback_table(keys);
}

PadState fallback(std::span<const KeyState> keys) { return sample_keys(keys, nullptr); }

PadState fallback_table(std::span<const KeyState> keys) noexcept {
  const auto on = [&](u8 vk) { return has_key(keys, vk) ? 1.0f : 0.0f; };
  PadState out;
  for (const KeyButton& kb : FALLBACK_BUTTONS) {
    if (has_key(keys, kb.key)) out.buttons |= kb.button;
  }
  out.left_trigger = on(0x5A);                // Z
  out.right_trigger = on(0x43);               // C
  out.left_x = on(0x44) - on(0x41);           // D - A
  out.left_y = on(0x57) - on(0x53);           // W - S
  out.right_x = on(0x4C) - on(0x4A);          // L - J
  out.right_y = on(0x49) - on(0x4B);          // I - K
  return out;
}

PadState with_keys(PadState pad, const PadState& keys) noexcept {
  const auto pick = [](float p, float k) { return k != 0.0f ? k : p; };
  PadState out;
  out.buttons = pad.buttons | keys.buttons;
  out.left_trigger = pick(pad.left_trigger, keys.left_trigger);
  out.right_trigger = pick(pad.right_trigger, keys.right_trigger);
  out.left_x = pick(pad.left_x, keys.left_x);
  out.left_y = pick(pad.left_y, keys.left_y);
  out.right_x = pick(pad.right_x, keys.right_x);
  out.right_y = pick(pad.right_y, keys.right_y);
  return out;
}

MenuPoll menu_poll_state(const std::array<std::optional<PadState>, PADS>& pads, std::span<const KeyState> keys) {
  namespace menu = pending::settings;
  struct KeyAction {
    u8 key;
    u32 action;
  };
  struct ButtonAction {
    u32 bit;
    u32 action;
  };
  // Virtual keys: F10, F7, the arrows, Enter, Escape, Tab, Page Up, Page
  // Down, Q and E (the tabs), Space and F (back to the default: the row, the
  // tab).
  static constexpr KeyAction kKeys[15] = {
      {0x79, menu::TOGGLE},    {0x76, menu::FIRST_PERSON}, {0x26, menu::UP},        {0x28, menu::DOWN},
      {0x25, menu::LEFT},      {0x27, menu::RIGHT},        {0x0D, menu::CONFIRM},   {0x1B, menu::BACK},
      {0x09, menu::NEXT_PAGE}, {0x21, menu::PREV_PAGE},    {0x22, menu::NEXT_PAGE}, {0x51, menu::PREV_PAGE},
      {0x45, menu::NEXT_PAGE}, {0x20, menu::RESET},        {0x46, menu::RESET_ALL},
  };
  static constexpr ButtonAction kButtons[10] = {
      {UP, menu::UP},     {DOWN, menu::DOWN}, {LEFT, menu::LEFT},               {RIGHT, menu::RIGHT},
      {A, menu::CONFIRM}, {B, menu::BACK},    {LEFT_SHOULDER, menu::PREV_PAGE}, {RIGHT_SHOULDER, menu::NEXT_PAGE},
      {X, menu::RESET},   {Y, menu::RESET_ALL},
  };
  MenuPoll out;
  for (const KeyAction& k : kKeys) {
    if (has_key(keys, k.key)) out.held |= k.action;
  }
  for (const auto& slot : pads) {
    if (!slot) continue;
    const PadState& pad = *slot;
    // The menu's switch on a pad: View + Menu, or both shoulders + View.
    constexpr u32 kChordViewMenu = VIEW | MENU;
    constexpr u32 kChordBumpersView = LEFT_SHOULDER | RIGHT_SHOULDER | VIEW;
    if ((pad.buttons & kChordViewMenu) == kChordViewMenu || (pad.buttons & kChordBumpersView) == kChordBumpersView) {
      out.held |= menu::TOGGLE;
    }
    for (const ButtonAction& b : kButtons) {
      if ((pad.buttons & b.bit) != 0) out.held |= b.action;
    }
    // The left stick as a d-pad.
    if (pad.left_y > 0.5f) out.held |= menu::UP;
    if (pad.left_y < -0.5f) out.held |= menu::DOWN;
    if (pad.left_x < -0.5f) out.held |= menu::LEFT;
    if (pad.left_x > 0.5f) out.held |= menu::RIGHT;
    out.pad_buttons |= pad.buttons;
  }
  out.raw_vks.reserve(keys.size());
  for (const KeyState& k : keys) out.raw_vks.push_back(k.virtual_key);
  return out;
}

bool menu_input(const std::array<std::optional<PadState>, PADS>& pads, std::span<const KeyState> keys) {
  namespace menu = pending::settings;
  const MenuPoll poll = menu_poll_state(pads, keys);
  bool pad_pressed = false;
  for (const auto& pad : pads) pad_pressed = pad_pressed || (pad && pad->pressed());
  if (pad_pressed || !keys.empty()) menu::from_pad(pad_pressed && keys.empty());
  const bool taken = menu::input_with_state(poll.held, poll.pad_buttons, poll.raw_vks);
  g_menu_open.store(taken, std::memory_order_relaxed);
  return taken;
}

std::string path_text(const Path& path) {
  const auto text = path.u8string();
  return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}


// ---- The objects the title calls ----

struct Hub;

struct Object {
  const void* const* vtable;
  Hub* hub;
};

namespace {

/// What a device says about itself. The title reads `id` (+0x20); the rest
/// follows the public layout and is zero where we have nothing to say.
struct DeviceInfo {
  u32 size;
  u16 vendor;
  u16 product;
  u16 revision;
  u8 interface_number;
  u8 collection;
  u16 usage[2];
  u16 versions[8];
  u8 id[32];
  u8 root_id[32];
  i32 family;
  u32 capabilities;
  u32 supported_input;
  u32 rumble_motors;
  /// Counts and optional detail pointers.
  u64 rest[26];
};
static_assert(offsetof(DeviceInfo, id) == 0x20);

struct Device {
  const void* const* vtable;
  Hub* hub;
  usize index;
  DeviceInfo info;
};

const void* const* input_table() noexcept;
const void* const* device_table() noexcept;
const void* const* reading_table() noexcept;

u32 kind_of(usize index) noexcept { return index == KEYBOARD ? kKeyboardKind : kGamepadKind; }

void init_device(Device& device, usize index) {
  device = Device{};
  device.vtable = device_table();
  device.index = index;
  DeviceInfo& info = device.info;
  info.size = static_cast<u32>(sizeof(DeviceInfo));
  std::memcpy(info.id, "larp", 4);
  info.id[31] = static_cast<u8>(index + 1);
  std::memcpy(info.root_id, info.id, sizeof info.id);
  info.supported_input = kind_of(index);
  // Low and high frequency, and the trigger motors with the PlayStation
  // trigger hooks on (not ported: never).
  info.rumble_motors = index < PADS ? (playstation::hooks_enabled() ? 0xFu : 0x3u) : 0u;
}

struct Value {
  bool is_pad = false;
  PadState pad{};
  std::vector<KeyState> keys;

  friend bool operator==(const Value&, const Value&) = default;
};

struct Reading {
  const void* const* vtable;
  std::atomic<u32> refs;
  const Device* device;
  u64 sequence;
  u64 timestamp;
  Value value;

  Reading(const Device* d, u64 seq, u64 time, Value v)
      : vtable(reading_table()), refs(1), device(d), sequence(seq), timestamp(time), value(std::move(v)) {}

  [[nodiscard]] u32 kind() const noexcept { return value.is_pad ? kGamepadKind : kKeyboardKind; }
};

u32 reading_add_ref(const Reading* self);
u32 reading_release(const Reading* self);

/// A counted reference to a reading.
class Ref {
 public:
  explicit Ref(Reading* r) noexcept : r_(r) {}
  Ref(Ref&& o) noexcept : r_(std::exchange(o.r_, nullptr)) {}
  Ref& operator=(Ref&& o) noexcept {
    if (this != &o) {
      if (r_ != nullptr) reading_release(r_);
      r_ = std::exchange(o.r_, nullptr);
    }
    return *this;
  }
  Ref(const Ref&) = delete;
  Ref& operator=(const Ref&) = delete;
  ~Ref() {
    if (r_ != nullptr) reading_release(r_);
  }
  [[nodiscard]] Reading* get() const noexcept { return r_; }
  Reading* operator->() const noexcept { return r_; }

 private:
  Reading* r_;
};

using DeviceCallback = void (*)(u64 token, void* context, const Device* device, u64 timestamp, u32 current,
                                u32 previous);

struct Event;

struct Registration {
  u64 token = 0;
  /// One device's address, or 0 for any.
  uptr device = 0;
  u32 kind = 0;
  u32 status = 0;
  void* context = nullptr;
  DeviceCallback callback = nullptr;

  [[nodiscard]] bool matches(const std::array<Device, DEVICES>& devices, usize index) const noexcept {
    return (kind_of(index) & kind) != 0 && (device == 0 || device == reinterpret_cast<uptr>(&devices[index]));
  }
  [[nodiscard]] Event event(usize device_index, u64 timestamp, u32 current, u32 previous) const noexcept;
};

struct Event {
  Registration registration;
  usize device;
  u64 timestamp;
  u32 current;
  u32 previous;
};

Event Registration::event(usize device_index, u64 timestamp, u32 current, u32 previous) const noexcept {
  return Event{*this, device_index, timestamp, current, previous};
}

struct Slot {
  bool connected = false;
  u64 sequence = 0;
  std::deque<Ref> history;
};

struct State {
  /// The keys were mapped onto the pads at the last poll.
  bool mapped = true;
  std::array<taps::Taps, FALLBACK + 1> taps{};
  std::array<Slot, DEVICES> slots;
  std::vector<Registration> callbacks;
  /// Asynchronous enumerations, delivered by the next poll.
  std::vector<Event> pending;
  /// Device callbacks running now: token and thread.
  std::vector<std::pair<u64, u32>> running;

  /// Records a device's state: a reading when it changed, callbacks when the
  /// device came or went.
  void update(const std::array<Device, DEVICES>& devices, usize index, std::optional<Value> value, u64 now_us,
              std::vector<Event>& events) {
    Slot& slot = slots[index];
    const bool was = slot.connected;
    slot.connected = value.has_value();
    if (value && (!was || slot.history.empty() || !(slot.history.back()->value == *value))) {
      slot.sequence += 1;
      if (value->is_pad) stats::changed(index, slot.sequence, now_us, value->pad);
      if (slot.history.size() == kHistory) slot.history.pop_front();
      slot.history.emplace_back(new Reading(&devices[index], slot.sequence, now_us, std::move(*value)));
    }
    if (was != slot.connected) {
      LARP_LOG(Debug, "gameinput", "input device: connection changed", log_arg("device", index),
               log_arg("connected", !was));
      const u32 current = was ? 0 : kStatusConnected;
      const u32 previous = was ? kStatusConnected : 0;
      for (const Registration& r : callbacks) {
        if (r.matches(devices, index) && (r.status & kStatusConnected) != 0) {
          events.push_back(r.event(index, now_us, current, previous));
        }
      }
    }
  }

  /// A poll's state for the devices: `pads` the host's, `keys` the
  /// keyboard's; `blocked`: the settings menu or the pipelines' making has
  /// the input, and the title gets pads at rest and no keys.
  std::vector<Event> poll(const std::array<Device, DEVICES>& devices, std::array<std::optional<PadState>, PADS> pads,
                          std::vector<KeyState> keys, bool blocked, bool system_chord) {
    const u64 now_us = now();
    std::vector<Event> events = std::move(pending);
    pending.clear();
    if (blocked) {
      for (auto& pad : pads) {
        if (pad) pad = PadState{};
      }
      keys.clear();
    }
    bool any_pad = false;
    for (const auto& pad : pads) any_pad = any_pad || pad.has_value();
    const bool now_mapped = !blocked && maps_keys();
    if (std::exchange(mapped, now_mapped) != now_mapped) {
      // Relative mouse packets received during the other device's turn must
      // not all become one turn of the camera on hand-off.
      mouse::discard_motion();
    }
    taps::Sample sample;
    const PadState typed = now_mapped ? sample_keys(keys, &sample, system_chord) : PadState{};
    const bool capture = now_mapped && mouse::mouse_captured();
    for (usize slot = 0; slot <= FALLBACK; ++slot) {
      // The stand-in pad is there only while no host slot has one.
      std::optional<PadState> pad = slot < PADS ? pads[slot] : (any_pad ? std::nullopt : std::optional(PadState{}));
      // The keyboard also presses every connected pad: hosts list pads that
      // press nothing (a keyboard's analog-joystick interface, a virtual
      // copy of a pad), and with one listed the stand-in is gone, so a title
      // waiting on "its" pad (at its start screen) never heard the keyboard.
      const u16 physical = pad ? taps::bits(*pad) : 0;
      const PadState pressed = taps[slot].poll(typed, capture && pad.has_value(), now_us, sample, physical);
      std::optional<Value> value;
      if (pad) {
        value.emplace();
        value->is_pad = true;
        value->pad = with_keys(*pad, pressed);
      }
      update(devices, slot, std::move(value), now_us, events);
    }
    Value key_value;
    key_value.keys = std::move(keys);
    update(devices, KEYBOARD, std::move(key_value), now_us, events);
    return events;
  }
};

/// The performance panel's key, F9: each press shows or hides the panel. The
/// title is not given the key.
constexpr u8 kF9 = 0x78;

std::vector<KeyState> perf_key(std::vector<KeyState> keys) {
  static std::atomic<bool> held_before{false};
  const bool held = has_key(keys, kF9);
  if (held_before.exchange(held, std::memory_order_relaxed) != held && held) overlay_perf_toggle();
  std::erase_if(keys, [](const KeyState& k) { return k.virtual_key == kF9; });
  return keys;
}

#if defined(LARP_DIAGNOSTICS)
/// Diagnostics: F7 captures the next frame with its targets; F8, while the
/// pass recorder is on, starts or stops its continuous recording. The title
/// is not given a key taken here.
std::vector<KeyState> record_keys(std::vector<KeyState> keys) {
  static constexpr u8 kKeys[2] = {0x76, 0x77};
  static std::atomic<bool> held_before[2] = {};
  const bool taken[2] = {true, passrec_on()};
  for (usize i = 0; i < 2; ++i) {
    if (!taken[i]) continue;
    const bool held = has_key(keys, kKeys[i]);
    if (held_before[i].exchange(held, std::memory_order_relaxed) != held && held) {
      if (i == 0) {
        capture_key();
      } else {
        passrec_key();
      }
    }
  }
  std::erase_if(keys, [&](const KeyState& k) {
    return (taken[0] && k.virtual_key == kKeys[0]) || (taken[1] && k.virtual_key == kKeys[1]);
  });
  return keys;
}
#endif

}  // namespace

struct Hub {
  Object object{};
  std::array<Device, DEVICES> devices{};
  /// Apart from the state: XInput can be slow, and the title reads readings
  /// every frame.
  std::mutex source_mutex;
  std::unique_ptr<Source> source;
  mouse::detail::AltChords alt_chords;
  /// Sets motor speeds on the host; taken by the rumble thread alone.
  std::mutex rumbler_mutex;
  Rumbler rumbler;
  /// The motor levels the title asked for last on each pad and the rumble
  /// thread has not set yet: kRumbleSet, the low motor's level << 16, the
  /// high's.
  std::array<std::atomic<u64>, PADS> rumble_wanted{};
  std::mutex state_mutex;
  State state;
  /// A device callback returned.
  std::condition_variable returned;

  [[nodiscard]] std::optional<usize> index(const Device* device) const noexcept {
    for (usize i = 0; i < DEVICES; ++i) {
      if (&devices[i] == device) return i;
    }
    return std::nullopt;
  }

  /// Sets on the host the motor levels the title asked for since the last
  /// time, the newest per pad.
  void rumble() {
    for (usize slot = 0; slot < PADS; ++slot) {
      const u64 wanted = rumble_wanted[slot].exchange(0, std::memory_order_relaxed);
      if ((wanted & kRumbleSet) != 0) {
        std::lock_guard lock(rumbler_mutex);
        rumbler(slot, static_cast<u16>((wanted >> 16) & 0xffff), static_cast<u16>(wanted & 0xffff));
      }
    }
  }

  /// Runs callbacks, never under our lock: they call back into us. One
  /// unregistered since the event was taken does not run, and
  /// `UnregisterCallback` waits for one that runs.
  void deliver(const std::vector<Event>& events) {
    const u32 me = thread::current_id();
    for (const Event& e : events) {
      const Registration& r = e.registration;
      {
        std::lock_guard lock(state_mutex);
        bool there = false;
        for (const Registration& c : state.callbacks) there = there || c.token == r.token;
        if (!there) continue;
        state.running.emplace_back(r.token, me);
      }
      r.callback(r.token, r.context, &devices[e.device], e.timestamp, e.current, e.previous);
      {
        std::lock_guard lock(state_mutex);
        for (usize i = 0; i < state.running.size(); ++i) {
          if (state.running[i].first == r.token && state.running[i].second == me) {
            state.running[i] = state.running.back();
            state.running.pop_back();
            break;
          }
        }
      }
      returned.notify_all();
    }
  }

  /// Reads the host once; device callbacks run on the calling thread.
  void poll() {
    stats::poll_begins();
    std::array<std::optional<PadState>, PADS> pads;
    std::vector<KeyState> keys;
    bool system_chord = false;
    {
      const Instant asked = Clock::now();
      std::lock_guard lock(source_mutex);
      const Duration wait = since(asked);
      for (usize slot = 0; slot < PADS; ++slot) pads[slot] = source->pad(slot);
      // `LARP_TRAINER=1`: the host pads' buttons go to the mod menu's shared
      // page, and its buttons are held back while it is open.
      u32 all_buttons = 0;
      for (const auto& pad : pads) all_buttons |= pad ? pad->buttons : 0u;
      if (const u32 held_by_trainer = menu_share::exchange(all_buttons); held_by_trainer != 0) {
        for (auto& pad : pads) {
          if (pad) pad->buttons &= ~held_by_trainer;
        }
      }
      const Instant typed = Clock::now();
      keys = source->keys();
      // Filter before both F10 and pad mapping. While out of focus the
      // host reports no keys, which does not imply Alt or Tab came up.
      if (!keys.empty() || (alt_chords.held && host::focused())) system_chord = alt_chords.filter(keys);
      stats::poll_host(wait, since(typed));
    }
#if defined(LARP_DIAGNOSTICS)
    keys = record_keys(std::move(keys));
#endif
    keys = perf_key(std::move(keys));
    // The mod menu's overlay window (Kerosene through ViceHook) takes the screen and the keyboard
    // focus without the title knowing, so the game keeps playing behind a page being read. Ask the
    // overlay gate here, once per poll, and let its answer rest the title's input the same way the
    // layer's own menu does; the answer comes back when the overlay closes. larp/core/overlay_gate.h.
    overlay_gate::sample();
    if (const std::string line = overlay_gate::status_line(); !line.empty())
      log_text(Level::Info, "larp::overlay_gate", line);
    // Mapped mouse buttons rest as well as the host's keys and pads while
    // the settings menu or the pipelines' making has the input.
    const bool blocked = menu_input(pads, keys) || holding_input() || overlay_gate::held();
    std::vector<Event> events;
    {
      std::lock_guard lock(state_mutex);
      events = state.poll(devices, pads, std::move(keys), blocked, system_chord);
    }
    stats::polled();
    deliver(events);
  }
};

namespace {

Hub* new_hub(std::unique_ptr<Source> source) {
  Hub* hub = new Hub;  // never freed
  hub->object = Object{input_table(), hub};
  for (usize i = 0; i < DEVICES; ++i) {
    init_device(hub->devices[i], i);
    hub->devices[i].hub = hub;
  }
  hub->rumbler = source->rumbler();
  hub->source = std::move(source);
  return hub;
}

/// A hub over the host's input, polled from now on.
Hub* start_hub(std::unique_ptr<Source> source) {
  Hub* hub = new_hub(std::move(source));
  on_every_report(&stats::report);
  on_present(&stats::presented);
  hub->poll();
  std::thread([hub] {
    thread::set_name("gameinput: poll");
    placement::title_thread();
    for (;;) {
      std::this_thread::sleep_for(kPoll);
      hub->poll();
    }
  }).detach();
  std::thread([hub] {
    thread::set_name("gameinput: rumble");
    for (;;) {
      std::this_thread::sleep_for(kPoll);
      hub->rumble();
    }
  }).detach();
  return hub;
}

/// The host's input: pads from SDL when it starts, else from XInput; the
/// keyboard either way.
std::unique_ptr<Source> host_source() {
  auto started = sdl::start();
  if (started) return std::move(*started);
  const std::string why = started.error();
  LARP_LOG(Warn, "gameinput", "host pads: from XInput, which sees no DualShock 4 or DualSense",
           log_arg("why", why));
  return std::make_unique<host::Host>();
}

Hub* the_hub() {
  static Hub* const hub = start_hub(script::wrap(host_source()));
  return hub;
}

using Out = const void**;

Hub& hub_of(const Object* self) noexcept { return *self->hub; }

/// Clears a COM out pointer and returns `hr`.
Hresult fail(Out out, Hresult hr) noexcept {
  if (out != nullptr) *out = nullptr;
  return hr;
}

/// Gives the title a reference to `reading`, or fails as with none.
Hresult hand(Out out, const Reading* reading) {
  if (out == nullptr) return xasync::kInvalidArg;
  if (reading != nullptr) {
    reading_add_ref(reading);
    *out = reading;
    return xgameruntime::kOk;
  }
  return fail(out, READING_NOT_FOUND);
}

Hresult no_interface(const void*, const void*, Out out) {
  LARP_LOG(Warn, "gameinput", "input: QueryInterface not implemented");
  return fail(out, kNoInterface);
}

/// The input object and devices live as long as the process.
u32 add_ref(const void*) { return 1; }

u64 timestamp(const Object*) {
  stats::timestamp();
  return now();
}

/// Counts what a reading call on `device` answers (`stats`).
void counted(const State& state, std::optional<usize> device, const Reading* found, bool current) {
  if (found == nullptr) {
    stats::failed(device, false);
    return;
  }
  if (found->value.is_pad) {
    const usize index = found->device->index;
    stats::pad_reading(index, found->sequence, found->timestamp, state.slots[index].sequence, current);
  }
}

Hresult current_reading(const Object* self, u32 kind, const Device* device, Out out) {
  Hub& hub = hub_of(self);
  const std::optional<usize> index = hub.index(device);
  stats::call(stats::Call::Current, index);
  std::lock_guard lock(hub.state_mutex);
  State& state = hub.state;
  const auto newest = [&](usize i) -> const Reading* {
    const auto& history = state.slots[i].history;
    if (history.empty() || (history.back()->kind() & kind) == 0) return nullptr;
    return history.back().get();
  };
  const Reading* found = nullptr;
  if (device == nullptr) {
    for (usize i = 0; i < DEVICES; ++i) {
      if (!state.slots[i].connected) continue;
      const Reading* r = newest(i);
      if (r != nullptr && (found == nullptr || r->timestamp >= found->timestamp)) found = r;
    }
  } else {
    if (!index) return fail(out, xasync::kInvalidArg);
    if (!state.slots[*index].connected) return fail(out, DEVICE_DISCONNECTED);
    found = newest(*index);
  }
  LARP_LOG(Trace, "gameinput", "input: current reading", log_arg("kind", kind),
           log_arg("device", index ? static_cast<i64>(*index) : i64{-1}),
           log_arg("sequence", found != nullptr ? static_cast<i64>(found->sequence) : i64{-1}));
  counted(state, index, found, true);
  const Hresult result = hand(out, found);
  // The title consumed this sample. A later poll can surface the next press.
  if (result == xgameruntime::kOk && found != nullptr && found->value.is_pad && found->device->index <= FALLBACK) {
    state.taps[found->device->index].read(found->value.pad);
  }
  return result;
}

/// The reading after (`forward`) or before `reference` on its device.
Hresult relative(const Object* self, const Reading* reference, u32 kind, const Device* device, Out out,
                 bool forward) {
  if (reference == nullptr) return fail(out, xasync::kInvalidArg);
  Hub& hub = hub_of(self);
  const std::optional<usize> index = hub.index(reference->device);
  stats::call(forward ? stats::Call::Next : stats::Call::Previous, index);
  // shortcut: with no device given only the reference's device is walked,
  // not every device's readings in time order; the title walks only keyboard
  // readings (one device) and the current pad's previous one.
  if (!index) return fail(out, xasync::kInvalidArg);
  if (device != nullptr && device != reference->device) return fail(out, xasync::kInvalidArg);
  std::lock_guard lock(hub.state_mutex);
  const auto& history = hub.state.slots[*index].history;
  if (history.empty() || reference->sequence < history.front()->sequence) {
    stats::failed(index, true);
    return fail(out, REFERENCE_TOO_OLD);
  }
  const Reading* found = nullptr;
  if (forward) {
    for (auto it = history.begin(); it != history.end(); ++it) {
      if ((*it)->sequence > reference->sequence && ((*it)->kind() & kind) != 0) {
        found = it->get();
        break;
      }
    }
  } else {
    for (auto it = history.rbegin(); it != history.rend(); ++it) {
      if ((*it)->sequence < reference->sequence && ((*it)->kind() & kind) != 0) {
        found = it->get();
        break;
      }
    }
  }
  counted(hub.state, index, found, false);
  return hand(out, found);
}

Hresult next_reading(const Object* self, const Reading* reference, u32 kind, const Device* device, Out out) {
  return relative(self, reference, kind, device, out, true);
}

Hresult previous_reading(const Object* self, const Reading* reference, u32 kind, const Device* device, Out out) {
  return relative(self, reference, kind, device, out, false);
}

/// The device's reading at `time`, among those still kept.
Hresult temporal_reading(const Object* self, u64 time, const Device* device, Out out) {
  Hub& hub = hub_of(self);
  const std::optional<usize> index = hub.index(device);
  stats::call(stats::Call::Temporal, index);
  if (!index) return fail(out, xasync::kInvalidArg);
  std::lock_guard lock(hub.state_mutex);
  const auto& history = hub.state.slots[*index].history;
  const Reading* found = nullptr;
  for (auto it = history.rbegin(); it != history.rend(); ++it) {
    if ((*it)->timestamp <= time) {
      found = it->get();
      break;
    }
  }
  counted(hub.state, index, found, false);
  return hand(out, found);
}

std::atomic<u64> g_next_token{1};

Hresult token(u64* out) noexcept {
  if (out != nullptr) *out = g_next_token.fetch_add(1, std::memory_order_relaxed);
  return xgameruntime::kOk;
}

// shortcut: reading callbacks never run; the title registers none (it polls).
Hresult register_reading(const Object*, const void*, u32, float, void*, const void*, u64* out) {
  LARP_LOG(Warn, "gameinput", "input: reading callbacks are never called");
  return token(out);
}

/// Device callbacks run on our poll thread when a device comes or goes.
/// Enumeration reports the devices already there: blocking on the caller's
/// thread before we return (the title registers holding a lock its callback
/// takes again), asynchronous on the next poll.
Hresult register_device(const Object* self, const Device* device, u32 kind, u32 status, u32 enumeration,
                        void* context, DeviceCallback callback, u64* out) {
  if (callback == nullptr) return xasync::kInvalidArg;
  Hub& hub = hub_of(self);
  Registration registration;
  registration.token = g_next_token.fetch_add(1, std::memory_order_relaxed);
  registration.device = reinterpret_cast<uptr>(device);
  registration.kind = kind;
  registration.status = status;
  registration.context = context;
  registration.callback = callback;
  std::vector<Event> found;
  {
    std::lock_guard lock(hub.state_mutex);
    State& state = hub.state;
    if (enumeration != 0 && (status & kStatusConnected) != 0) {
      const u64 now_us = now();
      for (usize i = 0; i < DEVICES; ++i) {
        if (state.slots[i].connected && registration.matches(hub.devices, i)) {
          found.push_back(registration.event(i, now_us, kStatusConnected, 0));
        }
      }
    }
    LARP_LOG(Debug, "gameinput", "input: device callback registered", log_arg("kind", kind),
             log_arg("enumeration", enumeration), log_arg("devices", found.size()));
    state.callbacks.push_back(registration);
    if (enumeration == kAsyncEnumeration) {
      for (const Event& e : found) state.pending.push_back(e);
      found.clear();
    }
  }
  if (out != nullptr) *out = registration.token;
  hub.deliver(found);
  return xgameruntime::kOk;
}

/// Guide button and keyboard layout callbacks: neither ever changes here.
Hresult register_other(const Object*, const void*, void*, const void*, u64* out) { return token(out); }

void forget(const Object* self, u64 tok) {
  Hub& hub = hub_of(self);
  std::lock_guard lock(hub.state_mutex);
  std::erase_if(hub.state.callbacks, [tok](const Registration& r) { return r.token == tok; });
  std::erase_if(hub.state.pending, [tok](const Event& e) { return e.registration.token == tok; });
}

void stop_callback(const Object* self, u64 tok) { forget(self, tok); }

/// Stops the callback, then waits up to `timeout` µs for a call of it that
/// is running; false on time-out, or from inside that callback (it cannot
/// wait for itself), as documented. Either way it is never called again.
bool unregister_callback(const Object* self, u64 tok, u64 timeout) {
  forget(self, tok);
  Hub& hub = hub_of(self);
  const u32 me = thread::current_id();
  // A deadline the clock cannot hold: wait without end.
  constexpr u64 kLongestWaitUs = 0x7FFFFFFFFFFFFFFFull / 2000;
  const bool forever = timeout > kLongestWaitUs;
  const Instant deadline =
      forever ? Instant{} : Clock::now() + std::chrono::microseconds(static_cast<i64>(timeout));
  std::unique_lock lock(hub.state_mutex);
  for (;;) {
    usize running = 0;
    bool mine = false;
    for (const auto& r : hub.state.running) {
      if (r.first != tok) continue;
      ++running;
      mine = mine || r.second == me;
    }
    if (mine) return false;
    if (running == 0) return true;
    if (forever) {
      hub.returned.wait(lock);
    } else {
      const Instant at = Clock::now();
      if (at > deadline) return false;
      hub.returned.wait_for(lock, deadline - at);
    }
  }
}

/// Dispatcher and aggregate device: no title of ours asks for them.
Hresult create_dispatcher(const Object*, Out out) {
  LARP_LOG(Warn, "gameinput", "input: dispatcher not implemented");
  return fail(out, xasync::kNotImpl);
}

Hresult create_aggregate(const Object*, u32, Out out) {
  LARP_LOG(Warn, "gameinput", "input: aggregate device not implemented");
  return fail(out, xasync::kNotImpl);
}

Hresult find_by_id(const Object* self, const u8* id, Out out) {
  if (id == nullptr || out == nullptr) return fail(out, xasync::kInvalidArg);
  for (const Device& device : hub_of(self).devices) {
    if (std::memcmp(device.info.id, id, 32) == 0) {
      *out = &device;
      return xgameruntime::kOk;
    }
  }
  return fail(out, DEVICE_NOT_FOUND);
}

/// Lookup by object, platform handle or platform string: our devices have
/// none of these.
Hresult find_device(const Object*, const void*, Out out) { return fail(out, DEVICE_NOT_FOUND); }

Hresult enable_oem_device(const Object*, u16, u16, u8, u8) { return xgameruntime::kOk; }

void set_focus_policy(const Object*, u32) {}

const DeviceInfo* device_info(const Device* self) { return &self->info; }

u32 device_status(const Device* self) {
  Hub& hub = *self->hub;
  std::lock_guard lock(hub.state_mutex);
  return hub.state.slots[self->index].connected ? kStatusConnected : 0;
}

// shortcut: trigger motors are dropped. XInput has none; SDL drives them
// (`SDL_RumbleGamepadTriggers`) on pads that have them, and is not asked to.
// The title sends trigger levels in slot 0x50.
void set_rumble(const Device* self, const float* params) {
  if (self->index >= PADS) return;
  const float low = params != nullptr ? params[0] : 0.0f;
  const float high = params != nullptr ? params[1] : 0.0f;
  // The trigger motors' levels are the PlayStation pads' (not ported).
  if (playstation::enabled()) playstation::set_levels(params != nullptr ? params[2] : 0.0f, params != nullptr ? params[3] : 0.0f);
  const auto speed = [](float level) -> u64 {
    if (std::isnan(level)) return 0;
    return static_cast<u64>(static_cast<u16>(std::clamp(level, 0.0f, 1.0f) * 65535.0f));
  };
  // The call returns at once, as the API's does: the levels are left for the
  // rumble thread, which sets the newest on the host. The title calls this
  // from its input update; the host's call can block.
  const Instant asked = Clock::now();
  const u64 wanted = kRumbleSet | (speed(low) << 16) | speed(high);
  self->hub->rumble_wanted[self->index].store(wanted, std::memory_order_relaxed);
  stats::rumble(since(asked));
}

template <usize SLOT>
Hresult unsupported(const void*) {
  LARP_LOG(Warn, "gameinput", "input device: method not implemented", log_arg("slot", SLOT));
  return xasync::kNotImpl;
}

#define LARP_GAMEINPUT_UNSUPPORTED(n) \
  (reinterpret_cast<const void*>(static_cast<Hresult (*)(const void*)>(&unsupported<n>)))

u32 reading_add_ref(const Reading* self) {
  return const_cast<Reading*>(self)->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}

u32 reading_release(const Reading* self) {
  const u32 left = const_cast<Reading*>(self)->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (left == 0) delete self;
  return left;
}

u32 input_kind(const Reading* self) { return self->kind(); }

u64 sequence_number(const Reading* self, u32 kind) { return (self->kind() & kind) != 0 ? self->sequence : 0; }

u64 reading_timestamp(const Reading* self) { return self->timestamp; }

void reading_device(const Reading* self, const Device** out) {
  // Devices need no reference.
  if (out != nullptr) *out = self->device;
}

u32 key_count(const Reading* self) {
  return self->value.is_pad ? 0u : static_cast<u32>(self->value.keys.size());
}

u32 key_state(const Reading* self, u32 count, KeyState* out) {
  if (self->value.is_pad || out == nullptr) return 0;
  const auto& keys = self->value.keys;
  const usize n = keys.size() < count ? keys.size() : static_cast<usize>(count);
  if (n != 0) std::memcpy(out, keys.data(), n * sizeof(KeyState));
  return static_cast<u32>(n);
}

bool gamepad_state(const Reading* self, PadState* out) {
  if (out == nullptr) return false;
  if (!self->value.is_pad) {
    // Clear stale buttons and axes so callers querying a non-gamepad reading do not keep old state.
    *out = PadState{};
    return false;
  }
  *out = self->value.pad;
  return true;
}

/// Kinds our devices do not have: no count, no state.
usize nothing(const void*) { return 0; }

const void* const* input_table() noexcept {
  static const void* const table[22] = {
      LARP_HLE_SLOT(no_interface),         // 0x00
      LARP_HLE_SLOT(add_ref),              // 0x08 AddRef
      LARP_HLE_SLOT(add_ref),              // 0x10 Release
      LARP_HLE_SLOT(timestamp),            // 0x18
      LARP_HLE_SLOT(current_reading),      // 0x20
      LARP_HLE_SLOT(next_reading),         // 0x28
      LARP_HLE_SLOT(previous_reading),     // 0x30
      LARP_HLE_SLOT(temporal_reading),     // 0x38
      LARP_HLE_SLOT(register_reading),     // 0x40
      LARP_HLE_SLOT(register_device),      // 0x48
      LARP_HLE_SLOT(register_other),       // 0x50 guide button
      LARP_HLE_SLOT(register_other),       // 0x58 keyboard layout
      LARP_HLE_SLOT(stop_callback),        // 0x60
      LARP_HLE_SLOT(unregister_callback),  // 0x68
      LARP_HLE_SLOT(create_dispatcher),    // 0x70
      LARP_HLE_SLOT(create_aggregate),     // 0x78
      LARP_HLE_SLOT(find_by_id),           // 0x80
      LARP_HLE_SLOT(find_device),          // 0x88 by object
      LARP_HLE_SLOT(find_device),          // 0x90 by platform handle
      LARP_HLE_SLOT(find_device),          // 0x98 by platform string
      LARP_HLE_SLOT(enable_oem_device),    // 0xa0
      LARP_HLE_SLOT(set_focus_policy),     // 0xa8
  };
  return table;
}

const void* const* device_table() noexcept {
  static const void* const table[21] = {
      LARP_HLE_SLOT(no_interface),       // 0x00
      LARP_HLE_SLOT(add_ref),            // 0x08 AddRef
      LARP_HLE_SLOT(add_ref),            // 0x10 Release
      LARP_HLE_SLOT(device_info),        // 0x18
      LARP_HLE_SLOT(device_status),      // 0x20
      LARP_GAMEINPUT_UNSUPPORTED(0x28),  // battery
      LARP_GAMEINPUT_UNSUPPORTED(0x30),  // force feedback
      LARP_GAMEINPUT_UNSUPPORTED(0x38),  //
      LARP_GAMEINPUT_UNSUPPORTED(0x40),  //
      LARP_GAMEINPUT_UNSUPPORTED(0x48),  // haptics
      LARP_HLE_SLOT(set_rumble),         // 0x50
      LARP_GAMEINPUT_UNSUPPORTED(0x58),  // input synchronization
      LARP_GAMEINPUT_UNSUPPORTED(0x60),  //
      LARP_GAMEINPUT_UNSUPPORTED(0x68),  // power off
      LARP_GAMEINPUT_UNSUPPORTED(0x70),  // raw device access
      LARP_GAMEINPUT_UNSUPPORTED(0x78),  //
      LARP_GAMEINPUT_UNSUPPORTED(0x80),  //
      LARP_GAMEINPUT_UNSUPPORTED(0x88),  //
      LARP_GAMEINPUT_UNSUPPORTED(0x90),  //
      LARP_GAMEINPUT_UNSUPPORTED(0x98),  //
      LARP_GAMEINPUT_UNSUPPORTED(0xa0),  //
  };
  return table;
}

const void* const* reading_table() noexcept {
  static const void* const table[25] = {
      LARP_HLE_SLOT(no_interface),       // 0x00
      LARP_HLE_SLOT(reading_add_ref),    // 0x08
      LARP_HLE_SLOT(reading_release),    // 0x10
      LARP_HLE_SLOT(input_kind),         // 0x18
      LARP_HLE_SLOT(sequence_number),    // 0x20
      LARP_HLE_SLOT(reading_timestamp),  // 0x28
      LARP_HLE_SLOT(reading_device),     // 0x30
      LARP_HLE_SLOT(nothing),            // 0x38 raw report
      LARP_HLE_SLOT(nothing),            // 0x40 controller axes, buttons, switches
      LARP_HLE_SLOT(nothing),            // 0x48
      LARP_HLE_SLOT(nothing),            // 0x50
      LARP_HLE_SLOT(nothing),            // 0x58
      LARP_HLE_SLOT(nothing),            // 0x60
      LARP_HLE_SLOT(nothing),            // 0x68
      LARP_HLE_SLOT(key_count),          // 0x70
      LARP_HLE_SLOT(key_state),          // 0x78
      LARP_HLE_SLOT(nothing),            // 0x80 mouse
      LARP_HLE_SLOT(nothing),            // 0x88 touch
      LARP_HLE_SLOT(nothing),            // 0x90
      LARP_HLE_SLOT(nothing),            // 0x98 motion
      LARP_HLE_SLOT(nothing),            // 0xa0 arcade stick
      LARP_HLE_SLOT(nothing),            // 0xa8 flight stick
      LARP_HLE_SLOT(gamepad_state),      // 0xb0
      LARP_HLE_SLOT(nothing),            // 0xb8 racing wheel
      LARP_HLE_SLOT(nothing),            // 0xc0 UI navigation
  };
  return table;
}

/// The window's messages for the mouse (the Rust's window procedure calls
/// `mouse::handle_window_message` itself; here it is one of gpu_hooks.h's
/// window inputs): a message it takes answers 0.
std::optional<iptr> mouse_window_input(void* hwnd, u32 message, uptr wparam, iptr lparam) {
  if (mouse::handle_window_message(hwnd, message, wparam, lparam)) return iptr{0};
  return std::nullopt;
}

}  // namespace

Hresult GameInputCreate(const Object** out) {
  LARP_LOG(Debug, "gameinput", "GameInputCreate: called");
  on_window_input(&mouse_window_input);
  if (out == nullptr) return xasync::kInvalidArg;
  *out = &the_hub()->object;
  return xgameruntime::kOk;
}

HleModule module() {
  static constexpr std::string_view kDlls[] = {"gameinput.dll"};
  HleModule m;
  m.name = "gameinput";
  m.dlls = kDlls;
  // Titles import it by ordinal only.
  m.exports.push_back(HleExport{"#1", reinterpret_cast<uptr>(&GameInputCreate)});
  return m;
}

namespace detail {

TestHub::TestHub(std::unique_ptr<Source> source) : hub_(new_hub(std::move(source))) {}

TestHub::~TestHub() { delete hub_; }

void TestHub::poll() { hub_->poll(); }

const Object* TestHub::object() const noexcept { return &hub_->object; }

}  // namespace detail

}  // namespace larp::hle::gameinput
