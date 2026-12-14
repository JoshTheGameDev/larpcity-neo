// `gameinput.dll`: input devices from the host (port of larp-hle
// modules/gameinput.rs at 06c7b857). The title gets six: a gamepad per host
// slot (0-3), connected while the host lists a pad there; a stand-in gamepad
// (FALLBACK), connected while no host slot has one; and the keyboard.
//
// The host's pads come from SDL3 when its DLL is there and starts
// (gameinput/sdl.h: XInput's pads and the DualShock 4 and DualSense too),
// else from XInput (`host` below). The keyboard and mouse press every pad
// there is (gameinput/mouse.h, or the fixed table FALLBACK_BUTTONS with
// mouse and keyboard off) while the keys are mapped (maps_keys()): under
// `LARP_CONTROLS=auto`, while no host pad pressed anything in the last
// 300 ms.
//
// A poll thread turns host state into readings (a new one per change).
// `LARP_INPUT_SCRIPT` plays a script of presses on host slot 0
// (gameinput/script.h).
//
// Not ported (the release's modules behind them are not): the PlayStation
// HID pads of gameinput/playstation.rs (adaptive triggers, the touchpad,
// the light bar) and gameinput/haptics.rs; the functions that only pass on
// to them are declared here and answer "not there" (see each).
//
// Note for code inside this namespace: the nested namespace `host` (the
// Rust's inner `mod host`) hides `larp::hle::host` (host.h) for unqualified
// names; write `::larp::hle::host::function` (LARP_HLE_HOST already does).
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/core/base.h"
#include "larp/core/platform.h"
#include "larp/hle/modules/xgameruntime.h"
#include "larp/hle/registry.h"

namespace larp::hle::gameinput {

using xgameruntime::Hresult;
using Duration = std::chrono::nanoseconds;
using Instant = std::chrono::steady_clock::time_point;

/// The documented errors.
inline constexpr Hresult DEVICE_DISCONNECTED = static_cast<Hresult>(0x838A0001u);
inline constexpr Hresult DEVICE_NOT_FOUND = static_cast<Hresult>(0x838A0002u);
inline constexpr Hresult READING_NOT_FOUND = static_cast<Hresult>(0x838A0003u);
inline constexpr Hresult REFERENCE_TOO_OLD = static_cast<Hresult>(0x838A0004u);

/// Gamepad buttons; the title maps each bit to one of its pad buttons.
inline constexpr u32 MENU = 0x1;
inline constexpr u32 VIEW = 0x2;
inline constexpr u32 A = 0x4;
inline constexpr u32 B = 0x8;
inline constexpr u32 X = 0x10;
inline constexpr u32 Y = 0x20;
inline constexpr u32 UP = 0x40;
inline constexpr u32 DOWN = 0x80;
inline constexpr u32 LEFT = 0x100;
inline constexpr u32 RIGHT = 0x200;
inline constexpr u32 LEFT_SHOULDER = 0x400;
inline constexpr u32 RIGHT_SHOULDER = 0x800;
inline constexpr u32 LEFT_STICK = 0x1000;
inline constexpr u32 RIGHT_STICK = 0x2000;

/// Host pad slots, each a device of the title's (devices 0..PADS).
inline constexpr usize PADS = 4;
/// The title's other devices: the stand-in gamepad there is while no host
/// slot has a pad, and the keyboard.
inline constexpr usize FALLBACK = PADS;
inline constexpr usize KEYBOARD = PADS + 1;
inline constexpr usize DEVICES = PADS + 2;

/// A virtual key and the pad button it presses.
struct KeyButton {
  u8 key;
  u32 button;
};

/// The keyboard's stand-in gamepad (virtual key, button); README lists it.
/// Sticks: W/A/S/D left, I/J/K/L right; triggers Z and C.
inline constexpr std::array<KeyButton, 14> FALLBACK_BUTTONS = {{
    {0x1B, MENU},  // Esc
    {0x09, VIEW},  // Tab
    {0x0D, A},     // Enter
    {0x08, B},     // Backspace
    {0x58, X},     // 'X'
    {0x59, Y},     // 'Y'
    {0x26, UP},    // arrows
    {0x28, DOWN},
    {0x25, LEFT},
    {0x27, RIGHT},
    {0x51, LEFT_SHOULDER},   // 'Q'
    {0x45, RIGHT_SHOULDER},  // 'E'
    {0x46, LEFT_STICK},      // 'F'
    {0x48, RIGHT_STICK},     // 'H'
}};

/// A gamepad reading: triggers 0 to 1, sticks -1 to 1 (up positive). The
/// title reads this layout.
struct PadState {
  u32 buttons = 0;
  float left_trigger = 0.0f;
  float right_trigger = 0.0f;
  float left_x = 0.0f;
  float left_y = 0.0f;
  float right_x = 0.0f;
  float right_y = 0.0f;

  /// Whether anything on the pad is pressed or held off its rest.
  [[nodiscard]] constexpr bool pressed() const noexcept {
    const float axes[6] = {left_trigger, right_trigger, left_x, left_y, right_x, right_y};
    if (buttons != 0) return true;
    for (const float v : axes) {
      if ((v < 0.0f ? -v : v) > 0.25f) return true;
    }
    return false;
  }

  friend constexpr bool operator==(const PadState&, const PadState&) = default;
};
static_assert(sizeof(PadState) == 28);

/// One key held down: scan code (0xE0xx when extended), character, key. The
/// title reads this layout.
struct KeyState {
  u32 scan_code = 0;
  u32 code_point = 0;
  u8 virtual_key = 0;
  bool dead_key = false;

  friend constexpr bool operator==(const KeyState&, const KeyState&) = default;
};
static_assert(sizeof(KeyState) == 12);

/// What sets a pad's motor speeds on the host (slot; low frequency, left;
/// high frequency, right). Apart from the source: the host's call can block,
/// and must not hold up the readings.
using Rumbler = std::function<void(usize slot, u16 low, u16 high)>;

/// The host's input.
class Source {
 public:
  virtual ~Source() = default;
  /// The pad in host slot `slot`, nullopt when the slot is empty.
  virtual std::optional<PadState> pad(usize slot) = 0;
  /// Keys held down; none while the title's window lacks focus.
  virtual std::vector<KeyState> keys() = 0;
  virtual Rumbler rumbler() const = 0;
};

/// A pad of the host's (not the script, not the keyboard) has pressed
/// something since the start.
extern std::atomic<bool> HOST_PAD_USED;

/// Which controls the keys are mapped by (gameinput/controls.h's Mode; the
/// header is not included here, it includes this one).
namespace controls {
enum class Mode : u8;
}

/// Per host slot, until when (now()'s clock) its pad's last press keeps the
/// keyboard and mouse off the pads.
struct PadActivity {
  std::array<std::atomic<u64>, PADS> until{};

  /// A read of `slot`: a pad pressing something has the pads for 300 ms.
  void observe(usize slot, const PadState& pad, u64 now_us) noexcept;
  /// `slot` was found empty.
  void gone(usize slot) noexcept;
  /// Whether the keyboard and mouse press the pads: always under `mnk`;
  /// under `auto` while no pad is active; under `pad` (mouse and keyboard
  /// off, the fixed table's keys) until a host pad was ever used.
  [[nodiscard]] bool maps_keys(controls::Mode mode, bool ever_used, u64 now_us) const noexcept;
};

/// PadActivity's answer for the host's pads now.
[[nodiscard]] bool maps_keys();
/// Per host slot: the times the host's state for it changed (its packet
/// number), since the last report.
extern std::array<std::atomic<u64>, PADS> HOST_PACKETS;
/// Per host slot: by how much its packet number rose, since the last report
/// (above HOST_PACKETS: the host's state changed more than once between two
/// polls).
extern std::array<std::atomic<u64>, PADS> HOST_PACKET_STEPS;

/// What a read of a host slot with a pad feeds besides its state, for either
/// host source: the counts of its packet number, a debug line per press and
/// release, the pads' activity (maps_keys()) and HOST_PAD_USED.
struct Packets {
  /// The packet number last seen per slot.
  std::array<std::optional<u32>, PADS> packet{};
  /// Per slot, what was down when last read: XInput's button bits, and above
  /// them (bits 16, 17) the two triggers past half way.
  std::array<u32, PADS> down{};

  /// A read of `slot`: its packet number (a count of the host state's
  /// changes), what is down (in `down`'s layout), its state.
  void read(usize slot, u32 packet_now, u32 down_now, const PadState& pad);
  /// `slot` was found empty: the next pad there starts a count of its own.
  void gone(usize slot) noexcept;
};

/// Microseconds, the clock of every timestamp we hand out.
[[nodiscard]] u64 now() noexcept;

/// The F10 settings menu has the input.
[[nodiscard]] bool f10_open() noexcept;
/// Tests: what f10_open() answers until the next poll.
void set_f10_open_for_test(bool open) noexcept;

/// The fixed table's stand-in pad from the keys held (FALLBACK_BUTTONS,
/// W/A/S/D, I/J/K/L, Z and C).
[[nodiscard]] PadState fallback_table(std::span<const KeyState> keys) noexcept;

/// The keyboard's (and mouse's) stand-in pad: mouse::mnk_pad when mouse and
/// keyboard is on, else fallback_table.
[[nodiscard]] PadState fallback(std::span<const KeyState> keys);

/// A pad with the keyboard's stand-in state on top: its buttons added, and a
/// trigger or stick the keys drive taking the keys' value while held.
[[nodiscard]] PadState with_keys(PadState pad, const PadState& keys) noexcept;

/// A poll's share for the settings menu.
struct MenuPoll {
  /// The menu's actions (pending.h's settings bits) held on the pads and the
  /// keyboard: F10, F7, the arrows, Enter, Escape, Tab, Page Up/Down, Q, E,
  /// Space, F; the d-pad, A, B, X, Y, the shoulders; View + Menu or both
  /// shoulders + View (the menu's switch on a pad); the left stick past half
  /// way as a d-pad.
  u32 held = 0;
  /// The pads' digital buttons (no stick or trigger).
  u32 pad_buttons = 0;
  /// The keyboard's virtual keys.
  std::vector<u8> raw_vks;
};
[[nodiscard]] MenuPoll menu_poll_state(const std::array<std::optional<PadState>, PADS>& pads,
                                       std::span<const KeyState> keys);

/// The settings menu's share of a poll: whether the menu takes the input
/// (the title then gets pads at rest and no keys).
[[nodiscard]] bool menu_input(const std::array<std::optional<PadState>, PADS>& pads, std::span<const KeyState> keys);

/// `LARP_TRAINER=1` (or `DARNER_TRAINER`; off by default): whether `value`
/// turns it on (trimmed, "1").
[[nodiscard]] bool trainer_said(std::optional<std::string_view> value) noexcept;

/// The release's modules behind these are not ported (see the header's
/// note); each answers as with no PlayStation pad and its features off.
/// Whether a PlayStation pad is connected over HID. Stand-in: no.
[[nodiscard]] bool playstation_pad_present() noexcept;
/// Whether the touchpad drives the world map under `LARP_CONTROLS=pad`.
/// Stand-in: no.
[[nodiscard]] bool playstation_touchpad_map_enabled() noexcept;
/// Stops rumble and lets the adaptive triggers go. Stand-in: nothing, false.
bool stop_playstation_rumble() noexcept;
/// Installs the adaptive-trigger, rumble curve, light bar and haptics hooks.
/// Stand-in: nothing.
void install_dualsense_triggers() noexcept;
/// The light bar's colour (nullopt or "dynamic": the title's). Stand-in:
/// nothing.
void set_dualsense_lightbar(std::optional<std::string_view> spec) noexcept;
/// The haptics' mode; false: not hooked (needs a restart). Stand-in: false.
bool set_dualsense_haptics(std::string_view mode) noexcept;
[[nodiscard]] bool dualsense_haptics_live() noexcept;
void set_dualsense_haptics_gain_db(float db) noexcept;
void set_dualsense_trigger_intensity(std::string_view spec) noexcept;

/// Whether an XInput pad is in any of the four slots right now. Asked once
/// at the start for the prompt style: an empty slot can take up to ~67 ms.
[[nodiscard]] bool xinput_pad_present();

/// Stops the rumble motors of every connected pad (and, when they are
/// ported, lets the adaptive triggers go and stops the haptics). For every
/// way out of the process.
void shutdown();

/// The value of environment variable `name` as a path; nullopt when unset or
/// empty.
[[nodiscard]] std::optional<Path> env_path(const wchar_t* name);
/// A variable of the environment as UTF-8; nullopt when unset (empty when set empty).
[[nodiscard]] std::optional<std::string> env_string(const wchar_t* name);
/// A path for the log (UTF-8).
[[nodiscard]] std::string path_text(const Path& path);

/// The input object; one per hub. Title code sees its vtable only.
struct Object;

/// The DLL's only export (ordinal 1): the input object, static and shared.
Hresult GameInputCreate(const Object** out);

[[nodiscard]] HleModule module();

/// Host input: XInput pads, the keyboard while our process has focus.
namespace host {

/// `XINPUT_GAMEPAD`, declared by hand (XInput is resolved at run time).
struct XInputGamepad {
  u16 buttons;
  u8 left_trigger;
  u8 right_trigger;
  i16 thumb_lx;
  i16 thumb_ly;
  i16 thumb_rx;
  i16 thumb_ry;
};
static_assert(sizeof(XInputGamepad) == 12);

/// Raw values, no dead zone: titles apply their own.
[[nodiscard]] PadState convert(const XInputGamepad& pad) noexcept;
/// Our button bits as XInput's.
[[nodiscard]] u16 xinput_buttons(u32 buttons) noexcept;
/// Whether our process has focus.
[[nodiscard]] bool focused();
/// Keys held down while our process has focus, none without it.
[[nodiscard]] std::vector<KeyState> keys();
/// `held` virtual keys as key states (their scan codes; no characters).
[[nodiscard]] std::vector<KeyState> key_states(std::span<const u8> held);
/// Stops the motors of every XInput pad that was connected.
void stop_xinput_rumble();

class Host final : public Source {
 public:
  std::optional<PadState> pad(usize slot) override;
  std::vector<KeyState> keys() override;
  Rumbler rumbler() const override;

 private:
  Packets packets_;
};

}  // namespace host

}  // namespace larp::hle::gameinput
