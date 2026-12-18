#include "advice.h"

#include <format>

#include "../common/graphics_presets.h"

namespace larp::launcher {

namespace {

constexpr std::string_view kYouHave = " (you have ";
constexpr std::string_view kByMode = ". The graphics mode gives this by itself";

bool preset_supplies(std::string_view mode, std::string_view key, std::string_view value) {
  if (same_text(mode, "low")) {
    for (const presets::Setting& setting : presets::kLowSettings)
      if (setting.name == key && same_text(setting.value, value)) return true;
    return false;
  }
  if (same_text(mode, "lowest")) {
    for (const presets::Setting& setting : presets::kLowestSettings)
      if (setting.name == key && same_text(setting.value, value)) return true;
  }
  return false;
}

// `; why (you have X). The graphics mode gives ...` of a line to copy.
void read_reason(std::string_view comment, AdviceItem& item) {
  if (const usize at = comment.find(kByMode); at != std::string_view::npos) {
    item.by_mode = true;
    comment = comment.substr(0, at);
  }
  if (comment.ends_with(')')) {
    if (const usize at = comment.rfind(kYouHave); at != std::string_view::npos) {
      item.has = std::string(comment.substr(at + kYouHave.size(), comment.size() - at - kYouHave.size() - 1));
      comment = comment.substr(0, at);
    }
  }
  item.why = std::string(trim(comment));
}

}  // namespace

Result<PcReport> report_of_file(std::string_view text) {
  PcReport report;
  enum class Part { Head, Facts, Options, Settings, Fixes, Notes } part = Part::Head;
  std::string comment;
  bool known = false;
  for (const std::string_view raw : lines_of(without_bom(text))) {
    const std::string_view t = trim(raw);
    if (t == "System check") {
      part = Part::Facts;
      known = true;
      continue;
    }
    if (t.starts_with("Lines for options.ini")) {
      part = Part::Options;
      comment.clear();
      continue;
    }
    if (t.starts_with("Lines for settings.ini")) {
      part = Part::Settings;
      comment.clear();
      continue;
    }
    if (t.starts_with("To do outside the program")) {
      part = Part::Fixes;
      continue;
    }
    if (t == "Notes:") {
      part = Part::Notes;
      continue;
    }
    if (t.empty()) continue;
    switch (part) {
      case Part::Head: break;
      case Part::Facts: {
        // `  card         NVIDIA ...`: a name of one or two words, two blanks or more, the text.
        if (!raw.starts_with("  ")) break;
        const usize gap = t.find("  ");
        if (gap == std::string_view::npos) {
          report.facts.emplace_back(std::string(), std::string(t));
        } else {
          std::string label(t.substr(0, gap));
          std::string value(trim(t.substr(gap)));
          if (label == "note") report.notes.push_back(std::move(value));
          else report.facts.emplace_back(std::move(label), std::move(value));
        }
        break;
      }
      case Part::Options:
      case Part::Settings: {
        if (t.front() == ';') {
          comment = std::string(trim(t.substr(1)));
          break;
        }
        const usize eq = t.find('=');
        if (eq == std::string_view::npos) break;  // the rest of the section's heading
        AdviceItem item;
        item.where = part == Part::Options ? Where::OptionsIni : Where::SettingsIni;
        item.key = std::string(trim(t.substr(0, eq)));
        item.value = std::string(trim(t.substr(eq + 1)));
        if (item.key.empty() || item.key.find(' ') != std::string::npos) break;
        read_reason(comment, item);
        comment.clear();
        report.items.push_back(std::move(item));
        break;
      }
      case Part::Fixes: {
        if (!t.starts_with("- ")) break;
        AdviceItem item;
        std::string_view body = t.substr(2);
        if (body.ends_with('.')) body.remove_suffix(1);
        const usize colon = body.find(": ");
        item.value = std::string(body.substr(0, colon));
        if (colon != std::string_view::npos) item.why = std::string(body.substr(colon + 2));
        report.items.push_back(std::move(item));
        break;
      }
      case Part::Notes: {
        if (!t.starts_with("- ")) break;
        std::string_view body = t.substr(2);
        if (body.ends_with('.')) body.remove_suffix(1);
        // The notes are in the findings too (`note`); each is kept once.
        bool have = false;
        for (const std::string& n : report.notes) have = have || n == body;
        if (!have) report.notes.emplace_back(body);
        break;
      }
    }
  }
  if (!known) return fail("recommended-settings.txt has no system check in it");
  return report;
}

std::string recommended_mode(const PcReport& report) {
  for (const AdviceItem& item : report.items)
    if (item.where == Where::OptionsIni && item.key == "graphics_mode") return item.value;
  return {};
}

std::vector<Change> plan_apply(const PcReport& report, const Ini& options, const Ini& settings, bool have_settings,
                               Flavor flavor) {
  const std::vector<OptionKey> keys = option_keys(flavor);
  std::vector<Change> out;
  bool mode_applied = false;
  std::string active_mode;
  bool have_mode_item = false;
  for (const AdviceItem& item : report.items)
    if (item.where == Where::OptionsIni && item.key == "graphics_mode") have_mode_item = true;
  // A report with no mode recommendation was made with the file's own mode already in effect.
  if (!have_mode_item) {
    if (const std::optional<std::string> mode = options.get("graphics_mode")) {
      const std::string current = lower(*mode);
      mode_applied = (same_text(current, "low") || same_text(current, "lowest")) &&
                     option_valid(flavor, "graphics_mode", current);
      if (mode_applied) active_mode = current;
    }
  }
  // options.ini first: whether the mode is applied decides what the mode covers in settings.ini.
  for (const Where where : {Where::OptionsIni, Where::SettingsIni}) {
    for (const AdviceItem& item : report.items) {
      if (item.where != where) continue;
      Change c;
      c.where = where;
      c.key = item.key;
      c.to = item.value;
      c.why = item.why;
      if (where == Where::OptionsIni) {
        const OptionKey* known = nullptr;
        for (const OptionKey& k : keys)
          if (k.key == item.key) known = &k;
        if (known == nullptr) {
          c.possible = false;
          c.blocked = "this package's options.ini has no such key";
          out.push_back(std::move(c));
          continue;
        }
        const std::optional<std::string> has = options.get(item.key);
        c.from = lower(has.value_or(std::string(known->shipped)));
        if (c.from == lower(c.to)) {
          // A mode the file already has is as applied as one ticked for this Apply.
          if (c.key == "graphics_mode" && lower(c.to) != "default" &&
              option_valid(flavor, "graphics_mode", lower(c.to))) {
            mode_applied = true;
            active_mode = lower(c.to);
          }
          continue;
        }
        if (!option_valid(flavor, item.key, lower(c.to))) {
          c.possible = false;
          c.blocked = "this package's launchers do not take that value";
          out.push_back(std::move(c));
          continue;
        }
        c.yours = c.from != known->shipped;
        c.ticked = !c.yours;
        if (c.key == "graphics_mode" && c.ticked) {
          mode_applied = true;
          active_mode = lower(c.to);
        }
      } else {
        const std::optional<std::string> has = have_settings ? settings.get(item.key) : std::nullopt;
        c.from = has.value_or("default");
        if (same_text(c.from, c.to)) continue;
        if (!have_settings) {
          c.possible = false;
          c.blocked = "there is no settings.ini yet: the first start of the game writes it";
        } else if (!has) {
          c.possible = false;
          c.blocked = "this build's settings.ini has no such key";
        } else {
          c.yours = !same_text(c.from, "default");
          c.by_mode = item.by_mode && mode_applied && preset_supplies(active_mode, item.key, item.value);
          c.ticked = !c.yours && !c.by_mode;
        }
      }
      out.push_back(std::move(c));
    }
  }
  return out;
}

std::string change_text(const Change& change) {
  return std::format("{}: {} -> {}", change.key, change.from.empty() ? "(not set)" : change.from, change.to);
}

void apply_to(const std::vector<Change>& changes, Ini& options, Ini& settings) {
  for (const Change& c : changes) {
    if (!c.ticked || !c.possible) continue;
    if (c.where == Where::OptionsIni) options.put(c.key, c.to);
    else if (c.where == Where::SettingsIni) settings.set(c.key, c.to);
  }
}

Result<std::vector<Path>> apply(const std::vector<Change>& changes, const Path& options_ini, const Path& settings_ini) {
  std::vector<Path> written;
  for (const Where where : {Where::OptionsIni, Where::SettingsIni}) {
    bool any = false;
    for (const Change& c : changes) any = any || (c.where == where && c.ticked && c.possible);
    if (!any) continue;
    const Path& file = where == Where::OptionsIni ? options_ini : settings_ini;
    // The file as it is now, not as it was when the page was made.
    Result<std::string> text = read_file(file);
    if (!text) return std::unexpected(text.error());
    Ini ini = Ini::parse(*text);
    Ini other;
    std::vector<Change> mine;
    for (const Change& c : changes)
      if (c.where == where) mine.push_back(c);
    if (where == Where::OptionsIni) apply_to(mine, ini, other);
    else apply_to(mine, other, ini);
    const std::string next = ini.text();
    if (next == *text) continue;
    if (Result<void> saved = backup_file(file); !saved) return std::unexpected(saved.error());
    if (Result<void> done = write_file(file, next); !done) return std::unexpected(done.error());
    written.push_back(file);
  }
  return written;
}

}  // namespace larp::launcher
