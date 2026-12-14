// Port of larp-hle modules/gameinput.rs at 06c7b857 (with its inner `mod host` and `mod
// menu_share`): the Windows host input (XInput pads, the keyboard while our process has focus)
// and the trainer menu page's mapping at its fixed address. The hub and COM tables are in
// gameinput.cpp (built everywhere); the SDL host source is in gameinput/sdl.cpp (over sdl_win.cpp here).
#include "larp/hle/modules/gameinput.h"
#include "gameinput/menu_share.h"

#include <array>
#include <atomic>
#include <chrono>
#include <string_view>
#include <thread>

#include "larp/core/log.h"
#include "larp/hle/host.h"
#include "larp/hle/modules/gameinput/stats.h"

#include <windows.h>

namespace larp::hle::gameinput {

namespace {

using Clock = std::chrono::steady_clock;

Duration since(Instant from) noexcept { return std::chrono::duration_cast<Duration>(Clock::now() - from); }

}  // namespace

std::optional<std::string> env_string(const wchar_t* name) {
  const DWORD need = GetEnvironmentVariableW(name, nullptr, 0);
  if (need == 0) return std::nullopt;
  std::wstring value(need, L'\0');
  const DWORD got = GetEnvironmentVariableW(name, value.data(), need);
  if (got >= need) return std::nullopt;
  value.resize(got);
  return path_text(Path(value));
}

std::optional<Path> env_path(const wchar_t* name) {
  const DWORD need = GetEnvironmentVariableW(name, nullptr, 0);
  if (need <= 1) return std::nullopt;  // unset, or empty (the terminator alone)
  std::wstring value(need, L'\0');
  const DWORD got = GetEnvironmentVariableW(name, value.data(), need);
  if (got == 0 || got >= need) return std::nullopt;
  value.resize(got);
  return Path(value);
}

namespace menu_share {

Page* map() {
  void* const at = VirtualAlloc(reinterpret_cast<void*>(kAddress), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  if (reinterpret_cast<uptr>(at) != kAddress) {
    LARP_LOG(Info, "gameinput", "trainer menu page not mapped (address taken)");
    return nullptr;
  }
  // Committed, zeroed, ours for the process' life; only atomics live there.
  Page* const page = static_cast<Page*>(at);
  page->version.store(1, std::memory_order_relaxed);
  page->magic.store(kMagic, std::memory_order_release);
  LARP_LOG(Info, "gameinput", "trainer menu page mapped (LARP_TRAINER=1)");
  return page;
}

}  // namespace menu_share

// ---- Host input: XInput pads, the keyboard while our process has focus ----

namespace host {
namespace {

// XInput, declared by hand: resolved at run time from xinput1_4.dll.
constexpr u16 kDpadUp = 0x0001;
constexpr u16 kDpadDown = 0x0002;
constexpr u16 kDpadLeft = 0x0004;
constexpr u16 kDpadRight = 0x0008;
constexpr u16 kStart = 0x0010;
constexpr u16 kBack = 0x0020;
constexpr u16 kLeftThumb = 0x0040;
constexpr u16 kRightThumb = 0x0080;
constexpr u16 kLeftShoulder = 0x0100;
constexpr u16 kRightShoulder = 0x0200;
constexpr u16 kPadA = 0x1000;
constexpr u16 kPadB = 0x2000;
constexpr u16 kPadX = 0x4000;
constexpr u16 kPadY = 0x8000;

/// `XINPUT_STATE`.
struct XInputState {
  u32 packet_number;
  XInputGamepad gamepad;
};
static_assert(sizeof(XInputState) == 16);

/// `XINPUT_VIBRATION`.
struct XInputVibration {
  u16 left_motor_speed;
  u16 right_motor_speed;
};

using GetStateFn = u32(u32 index, XInputState* state);
using SetStateFn = u32(u32 index, XInputVibration* vibration);

/// `ERROR_DEVICE_NOT_CONNECTED` (winerror.h), named here instead of through <windows.h>.
constexpr u32 kErrorDeviceNotConnected = 1167;

uptr xinput(std::string_view name) {
  const auto found = ::larp::hle::host::function("xinput1_4.dll", name);
  if (!found) {
    LARP_LOG(Warn, "gameinput", "host pads: the host's xinput1_4.dll lacks a function, no XInput pad is seen",
             log_arg("name", name));
    return 0;
  }
  return *found;
}

/// `XInputGetState`; without XInput every slot is empty.
u32 get_state(usize slot, XInputState* state) {
  static GetStateFn* const fn = reinterpret_cast<GetStateFn*>(xinput("XInputGetState"));
  if (fn == nullptr) return kErrorDeviceNotConnected;
  return fn(static_cast<u32>(slot), state);
}

void set_state(usize slot, XInputVibration* vibration) {
  static SetStateFn* const fn = reinterpret_cast<SetStateFn*>(xinput("XInputSetState"));
  if (fn != nullptr) fn(static_cast<u32>(slot), vibration);
}

/// Asking XInput about an empty slot is slow (up to 67 ms), so a thread of
/// its own does it, this often (empty_slots()); the poll thread asks only
/// about slots with a pad.
constexpr std::chrono::seconds kEmptySlotRecheck{1};
/// Per host slot: a pad was there when it was last asked about.
std::array<std::atomic<bool>, PADS> g_connected{};
/// A trigger pressed past this counts as down in the edge lines.
constexpr u8 kTriggerDown = 128;

/// Asks XInput about every slot that had no pad when last asked.
void empty_slots() {
  for (usize slot = 0; slot < PADS; ++slot) {
    if (g_connected[slot].load(std::memory_order_relaxed)) continue;
    XInputState state{};
    const Instant asked = Clock::now();
    const bool found = get_state(slot, &state) == 0;
    stats::get_state(since(asked), false);
    g_connected[slot].store(found, std::memory_order_relaxed);
  }
}

bool start_empty_slots() {
  empty_slots();
  std::thread([] {
    thread::set_name("gameinput: empty slots");
    for (;;) {
      std::this_thread::sleep_for(kEmptySlotRecheck);
      empty_slots();
    }
  }).detach();
  return true;
}

struct HostButton {
  u16 host;
  u32 bit;
};

constexpr HostButton kButtons[14] = {
    {kStart, MENU},
    {kBack, VIEW},
    {kPadA, A},
    {kPadB, B},
    {kPadX, X},
    {kPadY, Y},
    {kDpadUp, UP},
    {kDpadDown, DOWN},
    {kDpadLeft, LEFT},
    {kDpadRight, RIGHT},
    {kLeftShoulder, LEFT_SHOULDER},
    {kRightShoulder, RIGHT_SHOULDER},
    {kLeftThumb, LEFT_STICK},
    {kRightThumb, RIGHT_STICK},
};

}  // namespace

PadState convert(const XInputGamepad& pad) noexcept {
  const auto stick = [](i16 v) {
    const float f = static_cast<float>(v) / 32767.0f;
    return f < -1.0f ? -1.0f : f;
  };
  PadState out;
  for (const HostButton& b : kButtons) {
    if ((pad.buttons & b.host) != 0) out.buttons |= b.bit;
  }
  out.left_trigger = static_cast<float>(pad.left_trigger) / 255.0f;
  out.right_trigger = static_cast<float>(pad.right_trigger) / 255.0f;
  out.left_x = stick(pad.thumb_lx);
  out.left_y = stick(pad.thumb_ly);
  out.right_x = stick(pad.thumb_rx);
  out.right_y = stick(pad.thumb_ry);
  return out;
}

u16 xinput_buttons(u32 buttons) noexcept {
  u32 all = 0;
  for (const HostButton& b : kButtons) {
    if ((buttons & b.bit) != 0) all |= b.host;
  }
  return static_cast<u16>(all);
}

std::optional<PadState> Host::pad(usize slot) {
  // The slots are asked about once here, so that the first poll sees the
  // pads there are, then by a thread of their own.
  static const bool started = start_empty_slots();
  (void)started;
  if (!g_connected[slot].load(std::memory_order_relaxed)) return std::nullopt;
  XInputState state{};
  const Instant asked = Clock::now();
  const bool failed = get_state(slot, &state) != 0;
  stats::get_state(since(asked), !failed);
  if (failed) {
    g_connected[slot].store(false, std::memory_order_relaxed);
    packets_.gone(slot);
    return std::nullopt;
  }
  const u32 down = static_cast<u32>(state.gamepad.buttons) |
                   (static_cast<u32>(state.gamepad.left_trigger >= kTriggerDown) << 16) |
                   (static_cast<u32>(state.gamepad.right_trigger >= kTriggerDown) << 17);
  const PadState out = convert(state.gamepad);
  packets_.read(slot, state.packet_number, down, out);
  return out;
}

std::vector<KeyState> Host::keys() { return host::keys(); }

Rumbler Host::rumbler() const {
  return [](usize slot, u16 low, u16 high) {
    // Every slot is asked to rumble; XInput is slow on an empty one.
    if (!g_connected[slot].load(std::memory_order_relaxed)) return;
    XInputVibration speeds{low, high};
    const Instant asked = Clock::now();
    // An empty slot just fails.
    set_state(slot, &speeds);
    stats::set_state(since(asked));
  };
}

void stop_xinput_rumble() {
  XInputVibration zero{0, 0};
  for (usize slot = 0; slot < PADS; ++slot) {
    // An empty slot just fails.
    if (g_connected[slot].exchange(false, std::memory_order_acq_rel)) set_state(slot, &zero);
  }
}

bool focused() {
  DWORD process = 0;
  // A null window gives process 0.
  GetWindowThreadProcessId(GetForegroundWindow(), &process);
  return process == GetCurrentProcessId();
}

std::vector<KeyState> keys() {
  if (!focused()) return {};
  // Left/right modifier keys only, as devices report them; no mouse buttons
  // (below 0x08).
  std::vector<u8> held;
  for (u32 vk = 0x08; vk <= 0xFE; ++vk) {
    if (vk >= 0x10 && vk <= 0x12) continue;
    if (GetAsyncKeyState(static_cast<int>(vk)) < 0) held.push_back(static_cast<u8>(vk));
  }
  return key_states(held);
}

std::vector<KeyState> key_states(std::span<const u8> held) {
  std::vector<KeyState> down;
  down.reserve(held.size());
  for (const u8 vk : held) {
    KeyState key;
    key.scan_code = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
    key.virtual_key = vk;
    // shortcut: no characters (code point 0); the title reads scan codes and
    // virtual keys only.
    down.push_back(key);
  }
  return down;
}

}  // namespace host

bool xinput_pad_present() {
  for (usize slot = 0; slot < PADS; ++slot) {
    host::XInputState state{};
    if (host::get_state(slot, &state) == 0) return true;
  }
  return false;
}

void shutdown() {
  // The Rust's also stops the haptics and the PlayStation pads (not ported).
  host::stop_xinput_rumble();
}

}  // namespace larp::hle::gameinput
