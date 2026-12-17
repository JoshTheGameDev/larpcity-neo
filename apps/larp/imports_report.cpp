#include "imports_report.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <fstream>

namespace larp::app::imports_report {

namespace {

std::string lowered(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

}  // namespace

Report::Entry& Report::entry(const std::string& dll) {
  const std::string name = lowered(dll);
  for (Entry& e : dlls_)
    if (e.dll == name) return e;
  return dlls_.emplace_back(Entry{name, 0, 0, {}});
}

void Report::add(const loader::BindReport& bound) {
  for (const loader::DllBinding& d : bound.by_dll) {
    Entry& e = entry(d.dll);
    e.hle += d.hle;
    e.host += d.host;
  }
  for (const loader::MissingImport& m : bound.missing) entry(m.dll).missing.push_back(m.symbol);
}

std::string Report::text() const {
  std::vector<const Entry*> order;
  for (const Entry& e : dlls_) order.push_back(&e);
  std::ranges::sort(order, {}, [](const Entry* e) -> const std::string& { return e->dll; });
  std::string out = "larp-imports-report 1\n";
  const auto lines = [&out](std::string_view key, std::vector<std::string> names) {
    std::ranges::sort(names);
    names.erase(std::unique(names.begin(), names.end()), names.end());
    for (const std::string& name : names) out += std::format("{}={}\n", key, name);
  };
  for (const Entry* e : order) {
    out += std::format("[{}]\nhle={}\nhost={}\n", e->dll, e->hle, e->host);
    lines("missing", e->missing);
  }
  return out;
}

bool Report::write(const std::string& path) const {
  std::ofstream file(std::filesystem::path(std::u8string(path.begin(), path.end())),
                     std::ios::binary | std::ios::trunc);
  if (!file) return false;
  const std::string body = text();
  file.write(body.data(), static_cast<std::streamsize>(body.size()));
  file.flush();
  return static_cast<bool>(file);
}

}  // namespace larp::app::imports_report
