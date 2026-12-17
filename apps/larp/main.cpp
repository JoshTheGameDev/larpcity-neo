// `larp`: the command-line front end (port of apps/larp main.rs; the
// commands the C++ build has so far are `run`, `config`, `zip-logs`,
// `nv-profile` and `inspect`).
//
// Every command reads the user's own files and writes only to stdout or to
// the user's cache and data directories (outside the repository); `zip-logs`
// writes its archive beside the installed program, where its logs are, and
// `nv-profile --mb` and `--remove` change the NVIDIA driver's profiles.
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#ifdef LARP_GPU_LAYER
#include "agility.h"
#endif
#include "cli.h"
#include "edition.h"
#include "graphics_mode.h"
#include "host_name.h"
#include "inspect.h"
#include "larp/core/config.h"
#include "larp/core/log.h"
#include "main.h"
#include "mods.h"
#include "neo_switches.h"
#include "nvprofile.h"
#include "run.h"
#include "start.h"
#include "ziplogs.h"

namespace {

using namespace larp;

std::string utf8(const Path& p) {
  const std::u8string s = p.u8string();
  return std::string(s.begin(), s.end());
}

// One log setup for every command, on stderr. `LARP_LOG` picks the most
// verbose level shown (`error`, `warn`, `info`, `debug`, `trace`; the first
// bare level of a `target=level,level` list as the Rust takes); info without
// it, as the Rust's release build.
void init_logging() {
  LogOptions options;
  options.cap = Level::Info;
  if (const std::optional<std::string> value = app::platform::log_variable())
    options.cap = app::parse_log_level(*value);
  log_init(options);
}

int show_config() {
  const Result<Config> cfg = Config::load();
  if (!cfg) {
    std::fprintf(stderr, "Error: reading the configuration: %s\n", std::string(errc_text(cfg.error().code)).c_str());
    return 1;
  }
  const std::string game = app::start::describe_game_dir(cfg->game_dir);
  // The Rust's larp_core::i18n is not ported: this build's texts are English
  // whatever `--lang` or the system asks for.
  std::printf("build       : %s, %s\n", app::edition::build().c_str(), std::string(app::edition::kWhat).c_str());
  std::printf("language    : en (English)\n");
  std::printf("game_dir    : %s\n", game.c_str());
  std::printf("cache_dir   : %s\n", utf8(cfg->cache_dir).c_str());
  std::printf("data_dir    : %s\n", utf8(cfg->data_dir).c_str());
  std::vector<Path> all;
  if (cfg->game_dir) all.push_back(*cfg->game_dir);
  all.push_back(cfg->cache_dir);
  all.push_back(cfg->data_dir);
  for (const Path& p : all) {
    if (const Result<void> ok = ensure_outside_repo(p); !ok)
      std::printf("POLICY VIOLATION: %s is inside a repository (%s)\n", utf8(p).c_str(),
                  std::string(errc_text(ok.error().code)).c_str());
  }
  return 0;
}

}  // namespace

// The commands, whatever the platform (main.h); the platform's entry (main_win.cpp's wmain) has set up the
// standard streams, read the switch file and the console's code page first.
int larp_main(std::vector<std::string> args) {
  // The graphics mode (graphics_mode.h): `default`, which is unset too, does nothing.
  app::gfxmode::apply_at_start();
#ifdef LARP_GPU_LAYER
  // Before anything loads Direct3D 12 (agility.h).
  app::choose_agility();
#endif
  init_logging();
  const std::expected<app::Cli, std::string> cli = app::parse(args);
  if (!cli) {
    std::fprintf(stderr, "%s\n", cli.error().c_str());
    log_shutdown();
    return 2;
  }
  if (cli->lang && *cli->lang != "en" && *cli->lang != "auto")
    LARP_LOG(Warn, "larp", "--lang: this build has the English texts only", log_arg("lang", std::string_view(*cli->lang)));
  int code = 0;
  switch (cli->command) {
    case app::Command::Help:
      std::fputs(std::string(app::usage()).c_str(), stdout);
      break;
    case app::Command::Version:
      std::printf("%s %s - larp 0.1.0 (C++)\n%s\n", std::string(app::edition::kName).c_str(),
                  app::edition::build().c_str(), std::string(app::edition::kNote).c_str());
      break;
    case app::Command::NotPorted:
      std::fprintf(stderr, "error: the command '%s' is not in the C++ build yet (use the Rust larp)\n",
                   cli->name.c_str());
      code = 2;
      break;
    case app::Command::Config:
      code = show_config();
      break;
    case app::Command::ZipLogs:
      code = app::ziplogs::run();
      break;
    case app::Command::NvProfile:
      code = app::nvprofile::run(cli->nv_profile);
      break;
    case app::Command::Inspect:
      code = app::inspect::run(cli->inspect);
      break;
    case app::Command::Run: {
      // Read this installation's profile before loading mods. Defer advice
      // until the system check can confirm the adapter.
      app::RunArgs run = cli->run;
      // Capture this installation before a mod alias can change the process name.
      const auto own = app::nvprofile::own_path();
      // The mod alias, before anything that can load a mod: a proxy or mod
      // reads the process' name once, in its `DllMain`, so LARP_HOST_NAME
      // (host_name.h) has to be in place by then, or a patch gated on that
      // name stays off.
      std::optional<app::host_name::Guard> host;
      if (run.execute) host = app::host_name::apply();
      // The first lines of a play.log: which build, and which edition.
      std::printf("larp build %s\n%s\n", app::edition::build().c_str(), std::string(app::edition::kNote).c_str());
      std::fflush(stdout);
      // As main.rs: the driver's shader heap for this program, read (never
      // set) and said in the log; device-removed reports need it. (Of the
      // advisor only this check is here, not its look at the memory's speed.)
      const app::nvprofile::StartHeap heap = app::nvprofile::read_at_start(own);
      // The start options chosen in the settings menu, where the environment
      // and the command line leave them.
      const auto [stream, card] = app::start::menu_choices(
          Path(std::u8string(run.exe.begin(), run.exe.end())), run.stream_budget, run.card_budget);
      run.stream_budget = stream;
      run.card_budget = card;
      // A measurement leg's card budget (neo_switches.h), when nothing above names one.
      if (!run.card_budget) run.card_budget = app::neo::card_budget_switch(app::kMaxBudgetMb);
      // MFG Unlocker, a `winmm.dll` proxy and the mods folders (mods.h), with the start options the menu
      // chose in place; the alias ends with them.
      if (host) app::mods::load_all(std::move(*host), app::mods::rust_layer(), app::mods::release_hosts());
      host.reset();
      code = app::run(run, heap);
      break;
    }
  }
  std::fflush(stdout);
  log_shutdown();
  return code;
}
