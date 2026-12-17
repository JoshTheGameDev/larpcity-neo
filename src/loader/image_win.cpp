// The Windows parts of loading a prepared image (port of larp-loader windows.rs): putting it in memory as a
// real Windows module, looking up its exports, writing its slots and running its main thread. The shared parts
// are in image.cpp; the two meet in image_internal.h.
//
// Where this differs from the Rust, by need:
//  - `ImageInfo::has_relocations` is taken from the base-relocation
//    directory; `ImportSymbol`'s text for an ordinal is written `#<ordinal>`.
#include "larp/loader/image.h"

#include <windows.h>

#include "image_internal.h"
#include "larp/core/log.h"
#include "larp/loader/threads.h"
#include "larp/loader/tls.h"
#include "larp/loader/tls_watch.h"

namespace larp::loader {

namespace detail {

Result<LoadedImage> load_with(const PreparedImage& prepared, const Path& dir,
                              std::shared_ptr<const void> backing) noexcept {
  LARP_TRY(ensure_outside_repo(dir));
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) {
    const std::string dir_text = shown(dir);
    const i32 os = ec.value();
    LARP_LOG(Error, "loader", "creating the directory failed", log_arg("dir", dir_text), LARP_KV(os));
    return err(Errc::Platform, os);
  }
  const Path path = dir / Path(prepared.file_name());
  LARP_TRY(write_if_changed(path, prepared.bytes));

  // The image has no entry point and no imports, so loading it runs no
  // title code.
  const HMODULE module = LoadLibraryExW(path.c_str(), nullptr, 0);
  if (module == nullptr) {
    const DWORD os = GetLastError();
    const std::string path_text = shown(path);
    const bool has_relocations = prepared.info.dirs[pe::kDirBaseReloc].rva != 0 &&
                                 prepared.info.dirs[pe::kDirBaseReloc].size != 0;
    const std::string_view note =
        has_relocations ? std::string_view{} : std::string_view{"image has no relocations; its preferred base may be taken"};
    LARP_LOG(Error, "loader", "LoadLibraryExW failed", log_arg("path", path_text), LARP_KV(os),
             log_arg("note", note));
    return err(Errc::Platform, static_cast<i32>(os));
  }
  LoadedImage loaded = LoadedImage::adopt(module, path, prepared.info, std::move(backing));
  // A DLL indexes its TLS properly; only an exe assumes index 0.
  if (!loaded.info().is_dll()) {
    // Just mapped, and no title code has run.
    LARP_TRY(tls::redirect(loaded.base(), loaded.info()));
  }
  {
    const std::string path_text = shown(loaded.path());
    LARP_LOG(Debug, "loader", "image mapped", hex("base", loaded.base()),
             hex("preferred", loaded.info().image_base), log_arg("path", path_text));
  }
  threads::mapped(loaded);
  return loaded;
}

}  // namespace detail

namespace {

DWORD WINAPI title_main(void* param) {
  const std::unique_ptr<std::shared_ptr<detail::MainState>> held(
      static_cast<std::shared_ptr<detail::MainState>*>(param));
  detail::MainState& state = **held;
  thread::set_name("title-main");
  state.on_start();
  tls_watch::arm_this_thread();
  for (const TitleDll& dll : state.dlls) {
    const Result<void> attached = dll.second.attach();
    if (!attached) {
      const std::string& name = dll.first;
      LARP_LOG(Error, "loader", "attaching a title DLL failed", log_arg("dll", name));
      state.result = std::unexpected(attached.error());
      return 0;
    }
  }
  const LoadedImage& image = *state.image;
  image.run_tls_callbacks(kDllProcessAttach);
  threads::attached(image.base());
  using Entry = u32 (*)(void*);
  // The entry RVA came from the original image header.
  const Entry entry = reinterpret_cast<Entry>(image.base() + image.info().entry_rva);
  state.result = entry(nullptr);
  return 0;
}

}  // namespace

// ---------------------------------------------------------------- TitleThread

TitleThread::TitleThread(TitleThread&& o) noexcept : handle_(o.handle_), state_(std::move(o.state_)) {
  o.handle_ = nullptr;
}

TitleThread& TitleThread::operator=(TitleThread&& o) noexcept {
  if (this != &o) {
    if (handle_ != nullptr) CloseHandle(handle_);
    handle_ = o.handle_;
    state_ = std::move(o.state_);
    o.handle_ = nullptr;
  }
  return *this;
}

TitleThread::~TitleThread() {
  if (handle_ != nullptr) CloseHandle(handle_);
}

Result<u32> TitleThread::join() noexcept {
  if (handle_ == nullptr || !state_) return err(Errc::NotFound);
  const DWORD waited = WaitForSingleObject(handle_, INFINITE);
  if (waited != WAIT_OBJECT_0) {
    return err(Errc::Platform, static_cast<i32>(GetLastError()));
  }
  CloseHandle(handle_);
  handle_ = nullptr;
  const Result<u32> result = state_->result;
  state_.reset();
  return result;
}

// ---------------------------------------------------------------- LoadedImage

std::optional<uptr> LoadedImage::export_address(std::string_view name) const noexcept {
  if (name.find('\0') != std::string_view::npos) return std::nullopt;
  const std::string terminated(name);
  const FARPROC found = GetProcAddress(static_cast<HMODULE>(module_), terminated.c_str());
  if (found == nullptr) return std::nullopt;
  return reinterpret_cast<uptr>(found);
}

std::optional<uptr> LoadedImage::export_symbol(const pe::ImportSymbol& symbol) const noexcept {
  if (!symbol.by_ordinal) return export_address(symbol.name);
  // MAKEINTRESOURCE-style ordinal lookup.
  const FARPROC found =
      GetProcAddress(static_cast<HMODULE>(module_), reinterpret_cast<LPCSTR>(static_cast<uptr>(symbol.ordinal)));
  if (found == nullptr) return std::nullopt;
  return reinterpret_cast<uptr>(found);
}

Result<void> LoadedImage::write_slots(std::span<const std::pair<u32, uptr>> slots) const noexcept {
  for (const auto& [rva, address] : slots) {
    volatile u64* slot = reinterpret_cast<volatile u64*>(base() + rva);
    DWORD old = 0;
    if (VirtualProtect(reinterpret_cast<void*>(base() + rva), 8, PAGE_READWRITE, &old) == 0) {
      const DWORD os = GetLastError();
      LARP_LOG(Error, "loader", "VirtualProtect(IAT slot) failed", detail::hex("rva", rva), LARP_KV(os));
      return err(Errc::Platform, static_cast<i32>(os));
    }
    // Inside the image, now writable, 8-byte aligned by the PE format.
    *slot = static_cast<u64>(address);
    DWORD ignored = 0;
    VirtualProtect(reinterpret_cast<void*>(base() + rva), 8, old, &ignored);
  }
  return {};
}

std::expected<void, SlotError> LoadedImage::write_pointer(u32 rva, uptr pointer) const noexcept {
  const auto slot = pointer_slot(rva);
  if (!slot) return std::unexpected(slot.error());
  void* const page = reinterpret_cast<void*>(base() + rva);
  DWORD old = 0;
  if (VirtualProtect(page, 8, PAGE_READWRITE, &old) == 0)
    return std::unexpected(SlotError{SlotError::Kind::Unwritable, rva, GetLastError()});
  **slot = static_cast<u64>(pointer);
  DWORD ignored = 0;
  VirtualProtect(page, 8, old, &ignored);
  return {};
}

Result<TitleThread> LoadedImage::spawn_main(std::shared_ptr<const LoadedImage> image, std::vector<TitleDll> dlls,
                                            void (*on_start)()) noexcept {
  if (image->info_.entry_rva == 0) {
    LARP_LOG(Error, "loader", "image has no entry point");
    return err(Errc::Unsupported);
  }
  usize stack = static_cast<usize>(image->info_.stack_reserve);
  if (stack < (usize{1} << 20)) stack = usize{1} << 20;

  auto state = std::make_shared<detail::MainState>();
  state->image = std::move(image);
  state->dlls = std::move(dlls);
  state->on_start = on_start;

  auto* param = new std::shared_ptr<detail::MainState>(state);
  const HANDLE handle = CreateThread(nullptr, stack, &title_main, param, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
  if (handle == nullptr) {
    const DWORD os = GetLastError();
    delete param;
    LARP_LOG(Error, "loader", "spawning title main thread failed", LARP_KV(os));
    return err(Errc::Platform, static_cast<i32>(os));
  }
  TitleThread thread_handle;
  thread_handle.handle_ = handle;
  thread_handle.state_ = std::move(state);
  return thread_handle;
}

void LoadedImage::unload() noexcept {
  threads::unmapped(base());
  FreeLibrary(static_cast<HMODULE>(module_));
  module_ = nullptr;
}

}  // namespace larp::loader
