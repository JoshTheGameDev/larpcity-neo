// The entry of the `larp` program whatever the platform (main.cpp) and the little it needs from the platform
// (main_win.cpp, which also holds wmain); not part of any other interface.
#pragma once

#include <optional>
#include <string>
#include <vector>

// The commands for the arguments without the program's name, in UTF-8; the process' exit code.
int larp_main(std::vector<std::string> args);

namespace larp::app::platform {

// `LARP_LOG` as the environment holds it (none: not set, empty or too long).
[[nodiscard]] std::optional<std::string> log_variable();

}  // namespace larp::app::platform
