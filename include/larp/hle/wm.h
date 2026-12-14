// Win32 window-manager constants (winuser.h values) without Windows headers, for the platform-neutral input
// code (gameinput's mouse capture, the world map's mouse). Names are the Win32 names in kCamelCase.
#pragma once
#include "larp/core/base.h"

namespace larp::hle::wm {

// Window messages (u32).
inline constexpr u32 kWmDestroy = 0x0002;
inline constexpr u32 kWmMove = 0x0003;
inline constexpr u32 kWmSize = 0x0005;
inline constexpr u32 kWmActivate = 0x0006;
inline constexpr u32 kWmSetFocus = 0x0007;
inline constexpr u32 kWmKillFocus = 0x0008;
inline constexpr u32 kWmSetCursor = 0x0020;
inline constexpr u32 kWmNcDestroy = 0x0082;
inline constexpr u32 kWmInput = 0x00FF;
inline constexpr u32 kWmKeyDown = 0x0100;
inline constexpr u32 kWmKeyUp = 0x0101;
inline constexpr u32 kWmSysKeyDown = 0x0104;
inline constexpr u32 kWmSysKeyUp = 0x0105;
inline constexpr u32 kWmMouseMove = 0x0200;
inline constexpr u32 kWmLButtonDown = 0x0201;
inline constexpr u32 kWmLButtonUp = 0x0202;
inline constexpr u32 kWmRButtonDown = 0x0204;
inline constexpr u32 kWmRButtonUp = 0x0205;
inline constexpr u32 kWmMButtonDown = 0x0207;
inline constexpr u32 kWmMButtonUp = 0x0208;
inline constexpr u32 kWmMouseWheel = 0x020A;
inline constexpr u32 kWmXButtonDown = 0x020B;
inline constexpr u32 kWmXButtonUp = 0x020C;

// Hit-test codes (the low word of WM_SETCURSOR's lParam).
inline constexpr u16 kHtClient = 1;

}  // namespace larp::hle::wm
