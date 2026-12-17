// crash_report.h's platform-neutral part: the names and severities of
// exception codes and the lines the report picks out. The report itself is
// the platform's (crash_report_win.cpp).
#include "larp/loader/crash_report.h"

#include <optional>
#include <string_view>

#include "crash_report_internal.h"

namespace larp::crash {

namespace detail {

constexpr CodeName kCodes[] = {
    {0xC0000005, "EXCEPTION_ACCESS_VIOLATION", ""},
    {0xC000001D, "EXCEPTION_ILLEGAL_INSTRUCTION", "an instruction this processor does not have"},
    {0xC0000096, "EXCEPTION_PRIV_INSTRUCTION", "an instruction only the system may run"},
    {0xC0000094, "EXCEPTION_INT_DIVIDE_BY_ZERO", ""},
    {0xC00000FD, "EXCEPTION_STACK_OVERFLOW", "the thread's stack is used up"},
    {0x80000003, "EXCEPTION_BREAKPOINT", "a breakpoint: a title asserts with one, fatal without a debugger"},
    {0x80000004, "EXCEPTION_SINGLE_STEP", ""},
    {0x80000001, "EXCEPTION_GUARD_PAGE", "a guard page was touched"},
    {0x80000002, "EXCEPTION_DATATYPE_MISALIGNMENT", ""},
    {0xC0000006, "EXCEPTION_IN_PAGE_ERROR", "a page of a mapped file could not be read"},
    {0xC0000008, "EXCEPTION_INVALID_HANDLE", ""},
    {0xC0000017, "STATUS_NO_MEMORY", ""},
    {0xC0000025, "EXCEPTION_NONCONTINUABLE_EXCEPTION", ""},
    {0xC0000026, "EXCEPTION_INVALID_DISPOSITION", ""},
    {0xC000008C, "EXCEPTION_ARRAY_BOUNDS_EXCEEDED", ""},
    {0xC000008D, "EXCEPTION_FLT_DENORMAL_OPERAND", ""},
    {0xC000008E, "EXCEPTION_FLT_DIVIDE_BY_ZERO", ""},
    {0xC000008F, "EXCEPTION_FLT_INEXACT_RESULT", ""},
    {0xC0000090, "EXCEPTION_FLT_INVALID_OPERATION", ""},
    {0xC0000091, "EXCEPTION_FLT_OVERFLOW", ""},
    {0xC0000092, "EXCEPTION_FLT_STACK_CHECK", ""},
    {0xC0000093, "EXCEPTION_FLT_UNDERFLOW", ""},
    {0xC0000095, "EXCEPTION_INT_OVERFLOW", ""},
    {0xC000012D, "STATUS_COMMITMENT_LIMIT", "the system has no memory left to commit"},
    {0xC0000135, "STATUS_DLL_NOT_FOUND", ""},
    {0xC0000139, "STATUS_ENTRYPOINT_NOT_FOUND", ""},
    {0xC000013A, "STATUS_CONTROL_C_EXIT", ""},
    {0xC0000142, "STATUS_DLL_INIT_FAILED", ""},
    {0xC0000374, "STATUS_HEAP_CORRUPTION", "the heap found its own data overwritten"},
    {0xC0000409, "STATUS_STACK_BUFFER_OVERRUN", "a fail-fast: the program ended itself at once on a failed check"},
    {0xC0000420, "STATUS_ASSERTION_FAILURE", ""},
    {0xC0000602, "STATUS_FAIL_FAST_EXCEPTION", "a fail-fast: the program ended itself at once on a failed check"},
    {0xE06D7363, "CPP_EXCEPTION", "a C++ exception"},
    {0x40010005, "DBG_CONTROL_C", ""},
    {0x40010006, "DBG_PRINTEXCEPTION_C", "debug output"},
    {0x4001000A, "DBG_PRINTEXCEPTION_WIDE_C", "debug output"},
    {0x406D1388, "MS_VC_EXCEPTION", "a thread's name being set"},
    {0x887A0005, "DXGI_ERROR_DEVICE_REMOVED", "the graphics card was lost"},
    {0x887A0006, "DXGI_ERROR_DEVICE_HUNG", "the graphics card stopped answering"},
    {0x887A0007, "DXGI_ERROR_DEVICE_RESET", "the graphics card was reset"},
    {0x887A0020, "DXGI_ERROR_DRIVER_INTERNAL_ERROR", "the graphics driver failed"},
};

const CodeName* code_entry(u32 code) noexcept {
  for (const CodeName& c : kCodes)
    if (c.code == code) return &c;
  return nullptr;
}

}  // namespace detail

namespace {

using detail::CodeName;
using detail::code_entry;

constexpr char lower(char ch) noexcept { return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch; }

// `needle` (lower case) in `text`, whatever the text's case.
bool contains_lower(std::string_view text, std::string_view needle) noexcept {
  if (needle.size() > text.size()) return false;
  for (usize at = 0; at + needle.size() <= text.size(); ++at) {
    usize i = 0;
    while (i < needle.size() && lower(text[at + i]) == needle[i]) ++i;
    if (i == needle.size()) return true;
  }
  return false;
}

}  // namespace

std::string_view code_name(u32 code) noexcept {
  const CodeName* entry = code_entry(code);
  return entry != nullptr ? entry->name : std::string_view{};
}

Severity classify(u32 code) noexcept {
  switch (code) {
    // crash.rs's FATAL list.
    case 0xC0000005:  // access violation
    case 0xC000001D:  // illegal instruction
    case 0xC0000096:  // privileged instruction
    case 0xC0000094:  // integer divide by zero
    case 0xC00000FD:  // stack overflow
    case 0x80000003:  // breakpoint
      return Severity::FirstChance;
    case 0xC0000374:  // heap corruption
    case 0xC0000409:  // fail-fast (a stack buffer overrun's code)
    case 0xC0000602:  // fail-fast exception
      return Severity::Fatal;
    default:
      return Severity::Quiet;
  }
}

std::optional<ReporterFile> title_reporter_file(std::string_view line) noexcept {
  if (!is_title_reporter_line(line)) return std::nullopt;
  constexpr std::string_view kAdded = ":Added file '";
  const usize added = line.find(kAdded);
  if (added == std::string_view::npos) return std::nullopt;
  const usize label = added + kAdded.size();
  const usize label_end = line.find("' (", label);
  if (label_end == std::string_view::npos) return std::nullopt;
  const usize path = label_end + 3;
  const usize path_end = line.rfind(')');
  if (path_end == std::string_view::npos || path_end <= path) return std::nullopt;
  return ReporterFile{line.substr(label, label_end - label), line.substr(path, path_end - path)};
}

bool gpu_lost_line(std::string_view line) noexcept {
  constexpr std::string_view kNeedles[] = {
      "device removed", "device hung",  "device reset", "device_removed", "device_hung",
      "device_reset",   "0x887a0005",   "0x887a0006",   "0x887a0007",     "0x887a0020",
      "driver_internal_error",
  };
  for (const std::string_view needle : kNeedles)
    if (contains_lower(line, needle)) return true;
  return false;
}

}  // namespace larp::crash
