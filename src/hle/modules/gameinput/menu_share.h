// gameinput's trainer menu page, shared by gameinput.cpp (the exchange with the menu, built
// everywhere) and gameinput_win.cpp (mapping the page at its fixed address). The page's layout is
// the mod menu's (it runs inside the title and looks for the page and its magic).
#pragma once

#include <atomic>

#include "larp/core/base.h"
#include "larp/hle/modules/gameinput.h"

namespace larp::hle::gameinput::menu_share {

/// 64 KiB aligned; the menu looks for the page here.
inline constexpr uptr kAddress = 0x5A52'4F58'0000;
inline constexpr u32 kMagic = 0x5A52'4F58;
inline constexpr u32 kMenuButtons = UP | DOWN | LEFT | RIGHT | A | B | LEFT_SHOULDER | RIGHT_SHOULDER;

struct Page {
  std::atomic<u32> magic;
  std::atomic<u32> version;
  std::atomic<u32> buttons;
  std::atomic<u32> menu_open;
  std::atomic<u32> heartbeat;
};

/// Maps the page at `kAddress`; null when the address is taken (gameinput_win.cpp).
Page* map();
/// Whether `LARP_TRAINER=1` (or `DARNER_TRAINER`) said so.
bool trainer();
/// Publishes the host pads' `buttons`; returns the buttons to hold back from the title.
u32 exchange(u32 buttons);

}  // namespace larp::hle::gameinput::menu_share
