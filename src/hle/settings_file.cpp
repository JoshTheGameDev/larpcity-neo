// Port of larp-hle settings/file.rs, as the released Rust build has it
// (06c7b857): a byte order mark is skipped, an option's old key is read and
// saved as its current one, a changed line keeps its inline comment, and the
// default file has the layer's own keys in a `[layer]` section.
#include "larp/hle/settings_file.h"

#include <cstddef>
#include <optional>
#include <utility>

namespace larp::hle::settings::file {

namespace {

using ::larp::game::settings::Page;
using ::larp::game::settings::Setting;
using ::larp::game::settings::SETTINGS;
using ::larp::game::settings::When;

// Rust's str::trim: Unicode White_Space, on UTF-8.
constexpr bool ws3(u8 a, u8 b, u8 c) noexcept {
  if (a == 0xE1) return b == 0x9A && c == 0x80;  // U+1680
  if (a == 0xE2) {
    // U+2000..U+200A, U+2028, U+2029, U+202F; U+205F
    if (b == 0x80) return (c >= 0x80 && c <= 0x8A) || c == 0xA8 || c == 0xA9 || c == 0xAF;
    return b == 0x81 && c == 0x9F;
  }
  if (a == 0xE3) return b == 0x80 && c == 0x80;  // U+3000
  return false;
}

constexpr bool ws1(u8 c) noexcept { return (c >= 0x09 && c <= 0x0D) || c == 0x20; }

usize ws_front(std::string_view s) noexcept {
  const usize n = s.size();
  if (n == 0) return 0;
  const u8 a = static_cast<u8>(s[0]);
  if (ws1(a)) return 1;
  if (n >= 2 && a == 0xC2) {
    const u8 b = static_cast<u8>(s[1]);
    if (b == 0x85 || b == 0xA0) return 2;
  }
  if (n >= 3 && ws3(a, static_cast<u8>(s[1]), static_cast<u8>(s[2]))) return 3;
  return 0;
}

usize ws_back(std::string_view s) noexcept {
  const usize n = s.size();
  if (n == 0) return 0;
  const u8 last = static_cast<u8>(s[n - 1]);
  if (ws1(last)) return 1;
  if (n >= 2 && static_cast<u8>(s[n - 2]) == 0xC2 && (last == 0x85 || last == 0xA0)) return 2;
  if (n >= 3 && ws3(static_cast<u8>(s[n - 3]), static_cast<u8>(s[n - 2]), last)) return 3;
  return 0;
}

std::string_view trim(std::string_view s) noexcept {
  for (usize n = ws_front(s); n != 0; n = ws_front(s)) s.remove_prefix(n);
  for (usize n = ws_back(s); n != 0; n = ws_back(s)) s.remove_suffix(n);
  return s;
}

struct ParsedEntry {
  std::string_view key, value, comment;
};

// Read the value and the comment together so a menu edit preserves the
// same comment the reader saw. An apostrophe is an ordinary path character.
std::optional<ParsedEntry> entry(std::string_view line) noexcept {
  const std::string_view t = trim(line);
  if (t.empty() || t.front() == ';' || t.front() == '#' || t.front() == '[') return std::nullopt;
  const usize eq = t.find('=');
  if (eq == std::string_view::npos) return std::nullopt;
  const std::string_view key = trim(t.substr(0, eq));
  const std::string_view value = trim(t.substr(eq + 1));
  if (value.starts_with('"')) {
    // A closing quote must end the value or precede a comment. Quotes
    // in the comment belong to the comment. Malformed values fall through
    // to the original plain-value rule.
    for (usize at = value.find('"', 1); at != std::string_view::npos; at = value.find('"', at + 1)) {
      const std::string_view rest = trim(value.substr(at + 1));
      if (rest.empty() || rest.front() == ';' || rest.front() == '#')
        return ParsedEntry{key, value.substr(1, at - 1), rest};
    }
  }
  const usize at = value.find_first_of(";#");
  if (at == std::string_view::npos) return ParsedEntry{key, value, {}};
  return ParsedEntry{key, trim(value.substr(0, at)), value.substr(at)};
}

bool needs_quotes(std::string_view value) noexcept {
  return value.starts_with('"') || value.find_first_of(";#") != std::string_view::npos || trim(value) != value;
}

// Rust's str::parse::<i64>: an optional sign, then decimal digits only.
std::optional<i64> parse_i64(std::string_view s) noexcept {
  bool negative = false;
  if (!s.empty() && (s.front() == '+' || s.front() == '-')) {
    negative = s.front() == '-';
    s.remove_prefix(1);
  }
  if (s.empty()) return std::nullopt;
  const u64 limit = negative ? (u64{1} << 63) : (u64{1} << 63) - 1;
  u64 n = 0;
  for (const char c : s) {
    if (c < '0' || c > '9') return std::nullopt;
    const u64 d = static_cast<u64>(c - '0');
    if (n > (limit - d) / 10) return std::nullopt;
    n = n * 10 + d;
  }
  return negative ? static_cast<i64>(~n + 1) : static_cast<i64>(n);
}

}  // namespace

std::string_view section(Page page) noexcept {
  switch (page) {
    case Page::Picture: return "picture";
    case Page::RayTracing: return "ray_tracing";
    case Page::Untested: return "untested";
  }
  return "untested";
}

File File::parse(std::string_view text) {
  // Rust's str::lines: split at \n, one \r before it dropped; no empty last
  // line after a final \n.
  File file;
  // A byte order mark (an editor's "UTF-8 with BOM") would otherwise stay on
  // the first line and hide its key, as `controls.ini` skips it.
  while (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
  usize pos = 0;
  while (pos < text.size()) {
    const usize nl = text.find('\n', pos);
    std::string_view line;
    if (nl == std::string_view::npos) {
      line = text.substr(pos);
      pos = text.size();
    } else {
      line = text.substr(pos, nl - pos);
      pos = nl + 1;
      if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    }
    file.lines_.emplace_back(line);
    // An option's old key is read, and saved again, as its current one.
    if (const auto e = entry(line)) {
      if (const auto fresh = ::larp::game::settings::renamed_key(e->key)) {
        std::string& stored = file.lines_.back();
        const std::string old(e->key);
        stored.replace(stored.find(old), old.size(), *fresh);
      }
    }
  }
  return file;
}

std::vector<usize> File::strays() const {
  std::vector<usize> out;
  for (usize i = 0; i < lines_.size(); ++i) {
    const std::string_view t = trim(lines_[i]);
    const bool plain =
        t.empty() || t.front() == ';' || t.front() == '#' || (t.front() == '[' && t.back() == ']');
    if (!plain && !entry(lines_[i])) out.push_back(i + 1);
  }
  return out;
}

std::vector<Entry> File::entries() const {
  std::vector<Entry> out;
  for (usize i = 0; i < lines_.size(); ++i) {
    if (const auto e = entry(lines_[i])) out.push_back(Entry{i + 1, e->key, e->value});
  }
  return out;
}

void File::set(std::string_view key, std::string_view value, Page page) {
  std::string line;
  line.reserve(key.size() + 5 + value.size());
  line += key;
  line += " = ";
  if (needs_quotes(value)) {
    line += '"';
    line += value;
    line += '"';
  } else {
    line += value;
  }
  for (usize i = lines_.size(); i-- > 0;) {
    const auto e = entry(lines_[i]);
    if (e && e->key == key) {
      // The replaced line's inline comment stays after the new value.
      if (!e->comment.empty()) {
        line += ' ';
        line += e->comment;
      }
      lines_[i] = std::move(line);
      return;
    }
  }
  std::string header = "[";
  header += section(page);
  header += "]";
  bool found = false;
  usize start = 0;
  for (usize i = 0; i < lines_.size(); ++i) {
    if (trim(lines_[i]) == header) {
      start = i;
      found = true;
      break;
    }
  }
  if (!found) {
    lines_.emplace_back();
    lines_.push_back(std::move(header));
    lines_.push_back(std::move(line));
    return;
  }
  // After the section's last entry, or its header.
  usize end = lines_.size();
  for (usize i = start + 1; i < lines_.size(); ++i) {
    const std::string_view t = trim(lines_[i]);
    if (!t.empty() && t.front() == '[') {
      end = i;
      break;
    }
  }
  usize after = start;
  for (usize i = end; i-- > start + 1;) {
    if (entry(lines_[i])) {
      after = i;
      break;
    }
  }
  lines_.insert(lines_.begin() + static_cast<std::ptrdiff_t>(after + 1), std::move(line));
}

std::string File::text() const {
  std::string out;
  for (usize i = 0; i < lines_.size(); ++i) {
    if (i != 0) out.push_back('\n');
    out += lines_[i];
  }
  out.push_back('\n');
  return out;
}

std::string values(const Setting& setting) {
  const auto choices = setting.choices;
  std::vector<std::optional<i64>> numbers;
  numbers.reserve(choices.size());
  bool all = true;
  for (const auto& c : choices) {
    std::optional<i64> n = parse_i64(c.text);
    if (n && static_cast<double>(*n) != c.value) n.reset();
    all = all && n.has_value();
    numbers.push_back(n);
  }
  bool consecutive = numbers.size() > 4 && all;
  for (usize i = 1; consecutive && i < numbers.size(); ++i) {
    const i64 next = static_cast<i64>(static_cast<u64>(*numbers[i - 1]) + 1);
    consecutive = *numbers[i] == next;
  }
  std::string out = "default";
  if (consecutive) {
    out += ", ";
    out += choices.front().text;
    out += " to ";
    out += choices.back().text;
    return out;
  }
  for (const auto& c : choices) {
    out += ", ";
    out += c.text;
  }
  return out;
}

std::string when(const When& w) {
  switch (w.tag) {
    case When::Tag::Now: return "Takes effect at once.";
    case When::Tag::Reset: return "Takes effect at once: the title makes its renderer's resources again.";
    case When::Tag::Start: break;
  }
  std::string out = "Takes effect at the next start (";
  out += w.reason;
  out += ").";
  return out;
}

std::string default_text() {
  std::string out =
      "; The compatibility layer's settings for this title: the title's graphics settings, which the\n"
      "; console build has no menu for, and the layer's own options.\n"
      ";\n"
      "; `default` leaves the title's own value (the layer's, for one of the layer's options): with every key at\n"
      "; default this file changes nothing. The menu over the game (F10) shows the same options and writes\n"
      "; each change here at once, keeping these comments. An environment variable that sets the same thing\n"
      "; (each option's comment names it) wins over this file. Unknown keys and values not listed are\n"
      "; reported in the log and ignored.\n";
  for (const Page page : {Page::Picture, Page::RayTracing, Page::Untested}) {
    out.push_back('\n');
    switch (page) {
      case Page::Picture:
        out += "; Settings whose effect was read in the title's code.\n";
        break;
      case Page::RayTracing:
        out += "; Ray tracing quality, denoiser bypasses, and per-area live toggles.\n";
        break;
      case Page::Untested:
        out +=
            "; Untested: settings the title reads whose effect on this host is not known. Quality levels:\n"
            "; low, medium, high, ultra.\n";
        break;
    }
    out.push_back('[');
    out += section(page);
    out += "]\n";
    for (const Setting& s : SETTINGS) {
      if (s.page != page) continue;
      out.push_back('\n');
      out += "; ";
      out += s.label;
      out += ". ";
      out += s.about;
      out.push_back('\n');
      out += "; Values: ";
      out += values(s);
      out += ". ";
      out += when(s.when);
      if (s.env) {
        out.push_back(' ');
        out += *s.env;
        out += " wins over it.";
      }
      out.push_back('\n');
      out += s.key;
      out += " = default\n";
    }
  }
  // The layer's own keys (settings.h LAYER_KEYS), not in the menu.
  out +=
      "\n; Layer settings read at startup.\n"
      "[layer]\n"
      "\n"
      "; Pipeline cache folder. Where compiled pipelines (the driver's blobs) and the lists of the title's\n"
      "; pipelines are kept, in place of the cache's pipelines folder. Enclose paths containing ; or # in\n"
      "; double quotes, for example \"D:\\My #1 games\\cache\".\n"
      "; Values: default, a folder's path. Takes effect at the next start. LARP_PIPELINE_CACHE_DIR wins over it.\n"
      "pipeline_cache_dir = default\n"
      "\n"
      "; Keep warmed graphics pipelines resident in system RAM. Enable only on PCs with 64 GB\n"
      "; or more of installed system RAM and sufficient commit headroom.\n"
      "; Values: default (off), off, on. Takes effect at the next start. LARP_KEEP_GRAPHICS_PIPELINES wins.\n"
      "keep_graphics_pipelines = default\n";
  return out;
}

}  // namespace larp::hle::settings::file
