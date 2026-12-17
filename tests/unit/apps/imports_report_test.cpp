// `larp run --imports-report`: the text of the file (sorted, one block per DLL, API names only), the sum over
// images, the file written, and the option's parsing.
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "check.h"
#include "../../../apps/larp/cli.h"
#include "../../../apps/larp/imports_report.h"

using namespace larp;
namespace ir = larp::app::imports_report;

namespace {

loader::BindReport made() {
  loader::BindReport b;
  b.by_dll = {{"KERNEL32.dll", 5, 2, 0}, {"user32.dll", 0, 0, 0}};
  b.missing = {{"user32.dll", "SetFoo"}, {"USER32.dll", "#17"}, {"user32.dll", "AaFoo"}, {"user32.dll", "SetFoo"}};
  return b;
}

}  // namespace

TEST(imports_report_text_is_sorted_per_dll_with_counts) {
  ir::Report r;
  r.add(made());
  CHECK(r.text() ==
        "larp-imports-report 1\n[kernel32.dll]\nhle=5\nhost=2\n[user32.dll]\nhle=0\nhost=0\n"
        "missing=#17\nmissing=AaFoo\nmissing=SetFoo\n");
}

TEST(imports_report_sums_images_and_adds_dlls_only_missing) {
  ir::Report r;
  r.add(made());
  loader::BindReport second;
  second.by_dll = {{"kernel32.dll", 1, 1, 0}};
  second.missing = {{"a.dll", "X"}};
  r.add(second);
  const std::string t = r.text();
  CHECK(t.find("[a.dll]\nhle=0\nhost=0\nmissing=X\n") < t.find("[kernel32.dll]"));
  CHECK(t.find("[kernel32.dll]\nhle=6\nhost=3\n") != std::string::npos);
}

TEST(imports_report_writes_the_file) {
  const std::filesystem::path p = std::filesystem::temp_directory_path() / "larp_imports_report_test.txt";
  ir::Report r;
  r.add(made());
  REQUIRE(r.write(p.string()));
  std::string got;
  {
    std::ifstream in(p, std::ios::binary);
    got.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }
  CHECK(got == r.text());
  std::error_code ec;
  std::filesystem::remove(p, ec);
  CHECK(!r.write((std::filesystem::temp_directory_path() / "larp_no_such_dir_x" / "f.txt").string()));
}

TEST(imports_report_option_parses) {
  using namespace larp::app;
  const auto parse_of = [](std::vector<std::string> a) { return parse(a); };
  auto cli = parse_of({"run", "a.exe", "--imports-report", "r.txt", "--execute"});
  REQUIRE(cli.has_value());
  CHECK(cli->run.imports_report == "r.txt" && cli->run.execute);
  cli = parse_of({"run", "--imports-report=out/r.txt", "a.exe"});
  REQUIRE(cli.has_value());
  CHECK(cli->run.imports_report == "out/r.txt");
  const auto no_value = parse_of({"run", "a.exe", "--imports-report"});
  CHECK(!no_value.has_value());
  const auto flag_value = parse_of({"run", "a.exe", "--imports-report", "--execute"});
  CHECK(!flag_value.has_value());
  const auto plain = parse_of({"run", "a.exe"});
  REQUIRE(plain.has_value());
  CHECK(!plain->run.imports_report.has_value());
}
