// `larp run --imports-report <FILE>`: the imports no module of ours binds, per DLL, as API names only, for
// the user's census of what a title still needs. Nothing else goes in: no paths, hashes or title names.
//
// The file is text, one block per DLL (names lowercased, sorted), each a header line and key=value lines:
//   larp-imports-report 1
//   [kernel32.dll]
//   hle=120
//   host=3
//   missing=GetFoo
//   missing=#17
#pragma once

#include <string>
#include <vector>

#include "larp/core/base.h"
#include "larp/loader/image.h"

namespace larp::app::imports_report {

class Report {
 public:
  // Adds what one image's binding found; a DLL named by several images is summed.
  void add(const loader::BindReport& bound);

  // The text of the file.
  [[nodiscard]] std::string text() const;

  // Writes `text()` to `path` (UTF-8); false when it could not be written.
  [[nodiscard]] bool write(const std::string& path) const;

 private:
  struct Entry {
    std::string dll;  // lowercase
    usize hle = 0;
    usize host = 0;
    std::vector<std::string> missing;
  };
  // The entry of `dll`, made if new.
  Entry& entry(const std::string& dll);
  std::vector<Entry> dlls_;
};

}  // namespace larp::app::imports_report
