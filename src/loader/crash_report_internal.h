// What crash_report.cpp and crash_report_win.cpp share; not part of the
// module's interface.
#pragma once

#include <string_view>

#include "larp/core/base.h"

namespace larp::crash::detail {

// An exception code, its name and a note for the report (empty: none).
struct CodeName {
  u32 code;
  std::string_view name;
  std::string_view note;
};

// The named code, or null.
[[nodiscard]] const CodeName* code_entry(u32 code) noexcept;

}  // namespace larp::crash::detail
