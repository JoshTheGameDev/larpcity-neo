// larp.exe's text in a console: UTF-8, as it is in a file.
//
// Every line larp.exe prints is UTF-8 (paths, the user's own folder names among them), written through the C
// runtime's narrow streams, which hand the bytes to a console as they are. A console reads bytes in its output
// code page, the OEM one by default (850, 437, 866, ...), so a letter outside ASCII in a path came out as two
// others (U+00E9 as U+251C U+00AE on code page 850). The Rust build writes a console's text as UTF-16
// (WriteConsoleW), so it shows as written.
//
// While larp.exe runs, a console its stdout or stderr goes to reads UTF-8 (code page 65001), and the code page it
// had is put back when the program ends: through `exit` (a title's too) or a return from `main`, and on Ctrl+C,
// Ctrl+Break or the console being closed. A process ended from outside, or by a crash, leaves the console at
// 65001, which shows text as written. Output to a file or a pipe (a redirect, the launcher's logs\play.log) is not
// touched, nor is a console already at 65001.
#pragma once

namespace larp::app::console {

// Call first in `main`, before anything is printed.
void show_utf8();

}  // namespace larp::app::console
