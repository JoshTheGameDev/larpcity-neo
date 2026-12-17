#include "larp/shader/emit/validator.h"

#include <windows.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

namespace larp::shader::emit {

namespace {
using Hresult = i32;

struct Guid {
  u32 a;
  u16 b;
  u16 c;
  u8 d[8];
};

constexpr Guid kClsidDxcValidator = {0x8ca3'e215, 0xf728, 0x4cf3, {0x8c, 0xdd, 0x88, 0xaf, 0x91, 0x75, 0x87, 0xa1}};
constexpr Guid kIidIDxcValidator = {0xa6e8'2bd2, 0x1fd7, 0x4826, {0x98, 0x11, 0x28, 0x57, 0xe7, 0x97, 0xf4, 0x9a}};
// DxcValidatorFlags_InPlaceEdit: sign the container we pass.
constexpr u32 kInPlaceEdit = 1;

using CreateInstance = Hresult(__stdcall*)(const Guid*, const Guid*, void**);

// A method of a COM object (a pointer to a table of method pointers) by its
// slot in the object's interface.
template <class F>
F method(void* obj, usize slot) noexcept {
  void* const* table = *static_cast<void* const* const*>(obj);
  return reinterpret_cast<F>(table[slot]);
}

void release(void* obj) noexcept {
  // Slot 2 of every COM interface is Release.
  if (obj != nullptr) method<u32(__stdcall*)(void*)>(obj, 2)(obj);
}

// An IDxcBlob over our bytes: QueryInterface, AddRef, Release,
// GetBufferPointer, GetBufferSize. Lives on the caller's stack.
struct Blob;
struct BlobVtable {
  Hresult(__stdcall* qi)(Blob*, const u8*, void**);
  u32(__stdcall* add_ref)(Blob*);
  u32(__stdcall* release)(Blob*);
  u8*(__stdcall* ptr)(Blob*);
  usize(__stdcall* len)(Blob*);
};
struct Blob {
  const BlobVtable* vtable;
  u8* data;
  usize len;
};

// IUnknown and IDxcBlob, as raw GUID bytes.
constexpr std::array<u8, 16> kIUnknown = {0, 0, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
constexpr std::array<u8, 16> kIDxcBlob = {0x08, 0xfb, 0xa5, 0x8b, 0x95, 0x51, 0xe2, 0x40,
                                          0xac, 0x58, 0x0d, 0x98, 0x9c, 0x3a, 0x01, 0x02};

Hresult __stdcall blob_qi(Blob* self, const u8* iid, void** out) {
  if (std::memcmp(iid, kIUnknown.data(), 16) == 0 || std::memcmp(iid, kIDxcBlob.data(), 16) == 0) {
    *out = self;
    return 0;
  }
  *out = nullptr;
  return static_cast<Hresult>(0x8000'4002u);  // E_NOINTERFACE
}
u32 __stdcall blob_ref(Blob*) { return 1; }
u8* __stdcall blob_ptr(Blob* self) { return self->data; }
usize __stdcall blob_len(Blob* self) { return self->len; }

constexpr BlobVtable kBlobVtable = {blob_qi, blob_ref, blob_ref, blob_ptr, blob_len};

void put_utf8(std::string& out, u32 c) {
  if (c < 0x80) {
    out.push_back(static_cast<char>(c));
  } else if (c < 0x800) {
    out.push_back(static_cast<char>(0xc0 | (c >> 6)));
    out.push_back(static_cast<char>(0x80 | (c & 0x3f)));
  } else if (c < 0x10000) {
    out.push_back(static_cast<char>(0xe0 | (c >> 12)));
    out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3f)));
    out.push_back(static_cast<char>(0x80 | (c & 0x3f)));
  } else {
    out.push_back(static_cast<char>(0xf0 | (c >> 18)));
    out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3f)));
    out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3f)));
    out.push_back(static_cast<char>(0x80 | (c & 0x3f)));
  }
}

// UTF-16 as UTF-8, an unpaired surrogate as U+FFFD (the Rust's lossy forms).
std::string utf8_lossy(std::wstring_view s) {
  std::string out;
  for (usize i = 0; i < s.size(); ++i) {
    u32 c = static_cast<u16>(s[i]);
    if (c >= 0xd800 && c < 0xdc00 && i + 1 < s.size() && static_cast<u16>(s[i + 1]) >= 0xdc00 &&
        static_cast<u16>(s[i + 1]) < 0xe000) {
      c = 0x10000 + ((c - 0xd800) << 10) + (static_cast<u16>(s[i + 1]) - 0xdc00);
      ++i;
    } else if (c >= 0xd800 && c < 0xe000) {
      c = 0xfffd;
    }
    put_utf8(out, c);
  }
  return out;
}

// The same text with every unpaired surrogate replaced by U+FFFD.
std::wstring utf16_lossy(std::wstring_view s) {
  std::wstring out(s);
  for (usize i = 0; i < out.size(); ++i) {
    const u32 c = static_cast<u16>(out[i]);
    if (c >= 0xd800 && c < 0xdc00 && i + 1 < out.size() && static_cast<u16>(out[i + 1]) >= 0xdc00 &&
        static_cast<u16>(out[i + 1]) < 0xe000) {
      ++i;
    } else if (c >= 0xd800 && c < 0xe000) {
      out[i] = static_cast<wchar_t>(0xfffd);
    }
  }
  return out;
}

// Bytes as UTF-8, each ill-formed part as U+FFFD (the Rust's
// String::from_utf8_lossy: one replacement per maximal ill-formed prefix).
std::string from_utf8_lossy(std::span<const u8> b) {
  std::string out;
  usize i = 0;
  const auto cont = [&](usize at, u8 lo, u8 hi) { return at < b.size() && b[at] >= lo && b[at] <= hi; };
  while (i < b.size()) {
    const u8 c = b[i];
    usize n = 0;  // bytes of a well-formed sequence
    usize bad = 1;  // bytes of the ill-formed part otherwise
    if (c < 0x80) {
      n = 1;
    } else if (c >= 0xc2 && c <= 0xdf) {
      if (cont(i + 1, 0x80, 0xbf)) n = 2;
    } else if (c >= 0xe0 && c <= 0xef) {
      const u8 lo = c == 0xe0 ? 0xa0 : 0x80;
      const u8 hi = c == 0xed ? 0x9f : 0xbf;
      if (cont(i + 1, lo, hi)) {
        if (cont(i + 2, 0x80, 0xbf)) {
          n = 3;
        } else {
          bad = 2;
        }
      }
    } else if (c >= 0xf0 && c <= 0xf4) {
      const u8 lo = c == 0xf0 ? 0x90 : 0x80;
      const u8 hi = c == 0xf4 ? 0x8f : 0xbf;
      if (cont(i + 1, lo, hi)) {
        if (!cont(i + 2, 0x80, 0xbf)) {
          bad = 2;
        } else if (!cont(i + 3, 0x80, 0xbf)) {
          bad = 3;
        } else {
          n = 4;
        }
      }
    }
    if (n != 0) {
      out.append(reinterpret_cast<const char*>(b.data()) + i, n);
      i += n;
    } else {
      out.append("\xEF\xBF\xBD");
      i += bad;
    }
  }
  return out;
}

// The Rust's str::trim: Unicode white space off both ends.
std::string_view trim(std::string_view s) {
  static constexpr std::string_view kSpace[] = {
      " ",            "\t",           "\n",           "\v",           "\f",           "\r",           "\xC2\x85",
      "\xC2\xA0",     "\xE1\x9A\x80", "\xE2\x80\x80", "\xE2\x80\x81", "\xE2\x80\x82", "\xE2\x80\x83", "\xE2\x80\x84",
      "\xE2\x80\x85", "\xE2\x80\x86", "\xE2\x80\x87", "\xE2\x80\x88", "\xE2\x80\x89", "\xE2\x80\x8A", "\xE2\x80\xA8",
      "\xE2\x80\xA9", "\xE2\x80\xAF", "\xE2\x81\x9F", "\xE3\x80\x80",
  };
  for (bool again = true; again;) {
    again = false;
    for (const std::string_view w : kSpace) {
      if (s.starts_with(w)) {
        s.remove_prefix(w.size());
        again = true;
      }
      if (s.ends_with(w)) {
        s.remove_suffix(w.size());
        again = true;
      }
    }
  }
  return s;
}

std::string hex_message(const char* text, Hresult hr, const char* tail) {
  char buf[96];
  std::snprintf(buf, sizeof buf, "%s0x%x%s", text, static_cast<u32>(hr), tail);
  return buf;
}

bool exists(const std::wstring& path) noexcept { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }
}  // namespace

std::optional<std::wstring> Validator::default_path() {
  SetLastError(ERROR_SUCCESS);
  const DWORD n = GetEnvironmentVariableW(L"LARP_DXIL", nullptr, 0);
  if (n != 0 || GetLastError() != ERROR_ENVVAR_NOT_FOUND) {
    std::wstring value(n, L'\0');
    const DWORD got = n == 0 ? 0 : GetEnvironmentVariableW(L"LARP_DXIL", value.data(), n);
    value.resize(got < n ? got : 0);
    return value;
  }
  const std::wstring kits = L"C:\\Program Files (x86)\\Windows Kits\\10\\bin";
  WIN32_FIND_DATAW entry;
  const HANDLE dir = FindFirstFileW((kits + L"\\*").c_str(), &entry);
  if (dir == INVALID_HANDLE_VALUE) return std::nullopt;
  // The last of the paths in the Rust's order: only the version folder
  // differs, compared as its UTF-8 bytes.
  std::optional<std::pair<std::string, std::wstring>> best;
  do {
    const std::wstring_view name = entry.cFileName;
    if (name == L"." || name == L"..") continue;
    std::wstring path = kits + L"\\" + std::wstring(name) + L"\\x64\\dxil.dll";
    if (!exists(path)) continue;
    std::string key = utf8_lossy(name);
    if (!best || best->first < key) best.emplace(std::move(key), std::move(path));
  } while (FindNextFileW(dir, &entry) != 0);
  FindClose(dir);
  if (!best) return std::nullopt;
  return std::move(best->second);
}

std::expected<Validator, std::string> Validator::load(std::optional<std::wstring_view> path) {
  // The name with its terminator, as the Rust keeps it (and prints it).
  std::wstring name = utf16_lossy(path.value_or(L"dxil.dll"));
  name.push_back(L'\0');
  const HMODULE module = LoadLibraryW(name.c_str());
  if (module == nullptr) return std::unexpected("cannot load " + utf8_lossy(name));
  const FARPROC proc = GetProcAddress(module, "DxcCreateInstance");
  if (proc == nullptr) {
    FreeLibrary(module);
    return std::unexpected(std::string("dxil.dll lacks DxcCreateInstance"));
  }
  const auto create = reinterpret_cast<CreateInstance>(proc);
  void* object = nullptr;
  const Hresult hr = create(&kClsidDxcValidator, &kIidIDxcValidator, &object);
  if (hr < 0 || object == nullptr) {
    FreeLibrary(module);
    return std::unexpected(hex_message("DxcCreateInstance(validator) failed: ", hr, ""));
  }
  return Validator(object);
}

std::expected<void, std::string> Validator::validate(std::span<u8> container) {
  Blob blob{&kBlobVtable, container.data(), container.size()};
  // IDxcValidator::Validate (slot 3) with our blob; then IDxcOperationResult
  // GetStatus (3) and GetErrorBuffer (5), and IDxcBlob GetBufferPointer (3)
  // / GetBufferSize (4).
  void* result = nullptr;
  const auto run = method<Hresult(__stdcall*)(void*, Blob*, u32, void**)>(object_, 3);
  const Hresult hr = run(object_, &blob, kInPlaceEdit, &result);
  if (hr < 0 || result == nullptr) return std::unexpected(hex_message("Validate failed: ", hr, ""));
  Hresult status = 0;
  method<Hresult(__stdcall*)(void*, Hresult*)>(result, 3)(result, &status);
  std::string text;
  if (status < 0) {
    void* errors = nullptr;
    if (method<Hresult(__stdcall*)(void*, void**)>(result, 5)(result, &errors) >= 0 && errors != nullptr) {
      const u8* data = method<const u8*(__stdcall*)(void*)>(errors, 3)(errors);
      const usize len = method<usize(__stdcall*)(void*)>(errors, 4)(errors);
      std::string all = from_utf8_lossy(std::span<const u8>(data, data == nullptr ? 0 : len));
      while (!all.empty() && all.back() == '\0') all.pop_back();
      text = std::string(trim(all));
      release(errors);
    }
    if (text.empty()) text = hex_message("rejected (", status, ")");
  }
  release(result);
  if (status < 0) return std::unexpected(std::move(text));
  return {};
}

Validator& Validator::operator=(Validator&& other) noexcept {
  if (this != &other) {
    release(object_);
    object_ = other.object_;
    other.object_ = nullptr;
  }
  return *this;
}

Validator::~Validator() { release(object_); }

}  // namespace larp::shader::emit
