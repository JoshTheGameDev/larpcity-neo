// Port of larp-gpu pipeline/created.rs.
//
// The creating thread only puts its record aside (`note`); the files are read
// and written by whoever saves (`save`: the blobs' writer, and the end). A
// run's first save scans the files and works out every record's key, on the
// saving thread, unless the listed thread handed over what it read of them at
// the start (`seed`) and the files still hold those bytes.
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <system_error>

#include "larp/core/hash.h"
#include "larp/gpu/pipeline_parts.h"
#include "larp/gpu/pipeline_state.h"

namespace larp::gpu::pipeline::created {
namespace {

void put_u32(std::vector<u8>& out, u32 v) {
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<u8>(v >> (8 * i)));
}
void put_u64(std::vector<u8>& out, u64 v) {
  for (int i = 0; i < 8; ++i) out.push_back(static_cast<u8>(v >> (8 * i)));
}

using Fresh = std::vector<std::pair<std::string, std::vector<u8>>>;
using Keys = std::unordered_set<std::string>;

std::string os_error(DWORD code) {
  return std::system_category().message(static_cast<int>(code)) + " (os error " + std::to_string(code) + ")";
}

struct File {
  HANDLE handle = INVALID_HANDLE_VALUE;
  File(const Path& path, DWORD access, DWORD disposition,
       DWORD sharing = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)
      : handle(CreateFileW(path.c_str(), access, sharing, nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr)) {}
  File(const File&) = delete;
  File& operator=(const File&) = delete;
  ~File() {
    if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
  }
  [[nodiscard]] bool ok() const { return handle != INVALID_HANDLE_VALUE; }
  [[nodiscard]] std::optional<u64> size() const {
    LARGE_INTEGER n{};
    if (GetFileSizeEx(handle, &n) == 0) return std::nullopt;
    return static_cast<u64>(n.QuadPart);
  }
  [[nodiscard]] bool write(std::span<const u8> out) const {
    usize at = 0;
    while (at < out.size()) {
      DWORD wrote = 0;
      if (WriteFile(handle, out.data() + at, static_cast<DWORD>(std::min<usize>(out.size() - at, usize{1} << 30)),
                    &wrote, nullptr) == 0)
        return false;
      at += wrote;
    }
    return true;
  }
  [[nodiscard]] bool seek(u64 to) const {
    LARGE_INTEGER at{};
    at.QuadPart = static_cast<LONGLONG>(to);
    return SetFilePointerEx(handle, at, nullptr, FILE_BEGIN) != 0;
  }
};

// Serializes the hot-list read/merge/replace across game processes sharing the
// same pipeline directory. The handle releases the lock if its process exits.
struct ExclusiveFile {
  static constexpr ULONGLONG kLockRetryDeadlineMs = 100;
  HANDLE handle = INVALID_HANDLE_VALUE;
  explicit ExclusiveFile(const Path& path) {
    const ULONGLONG started = GetTickCount64();
    for (;;) {
      handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_HIDDEN, nullptr);
      if (handle != INVALID_HANDLE_VALUE) return;
      const DWORD why = GetLastError();
      if (why != ERROR_SHARING_VIOLATION && why != ERROR_LOCK_VIOLATION) return;
      if (GetTickCount64() - started >= kLockRetryDeadlineMs) {
        SetLastError(why);
        return;
      }
      Sleep(1);
    }
  }
  ExclusiveFile(const ExclusiveFile&) = delete;
  ExclusiveFile& operator=(const ExclusiveFile&) = delete;
  ~ExclusiveFile() {
    if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
  }
  [[nodiscard]] bool ok() const { return handle != INVALID_HANDLE_VALUE; }
};

bool not_found(DWORD why) { return why == ERROR_FILE_NOT_FOUND || why == ERROR_PATH_NOT_FOUND; }

// The file's bytes; none for a missing file, any other error returned.
std::expected<std::vector<u8>, std::string> read_or_empty(const Path& path, bool* missing = nullptr) {
  if (missing != nullptr) *missing = false;
  const File file(path, GENERIC_READ, OPEN_EXISTING);
  if (!file.ok()) {
    const DWORD why = GetLastError();
    if (not_found(why)) {
      if (missing != nullptr) *missing = true;
      return std::vector<u8>();
    }
    return std::unexpected(os_error(why));
  }
  std::vector<u8> bytes;
  if (const auto size = file.size()) bytes.reserve(static_cast<usize>(*size));
  std::vector<u8> chunk(kCatalogBufferCapacity);
  for (;;) {
    DWORD got = 0;
    if (ReadFile(file.handle, chunk.data(), static_cast<DWORD>(chunk.size()), &got, nullptr) == 0)
      return std::unexpected(os_error(GetLastError()));
    if (got == 0) break;
    bytes.insert(bytes.end(), chunk.begin(), chunk.begin() + got);
  }
  return bytes;
}

// A catalog file as it was read, to tell later whether it still holds the
// exact same bytes without re-parsing its records: missing, or its length and
// BLAKE3 content hash. A content digest rather than the file system's times,
// whose resolution and delayed writes leave holes.
struct FileFingerprint {
  bool present = false;
  u64 len = 0;
  std::array<u8, 32> hash{};

  // Whether the file at `path` still matches and ends at `whole` (no torn
  // trailing bytes). Checks the length before streaming the digest, so grown,
  // truncated, missing or torn files are turned down without hashing.
  [[nodiscard]] bool matches_at(const Path& path, u64 whole) const {
    const File file(path, GENERIC_READ, OPEN_EXISTING);
    if (!present) return whole == 0 && !file.ok() && not_found(GetLastError());
    if (len != whole || !file.ok() || file.size() != std::optional<u64>(len)) return false;
    Blake3 hasher;
    std::vector<u8> chunk(kCatalogBufferCapacity);
    u64 read_len = 0;
    for (;;) {
      DWORD got = 0;
      if (ReadFile(file.handle, chunk.data(), static_cast<DWORD>(chunk.size()), &got, nullptr) == 0) return false;
      if (got == 0) break;
      read_len += got;
      if (read_len > len) return false;
      hasher.update(std::span<const u8>(chunk).first(got));
    }
    return read_len == len && hasher.finish256() == hash;
  }
};

// The file's bytes and its content fingerprint from one open file: empty and
// missing for a missing file, any other error returned.
std::expected<std::pair<std::vector<u8>, FileFingerprint>, std::string> read_fingerprinted(const Path& path) {
  bool missing = false;
  auto bytes = read_or_empty(path, &missing);
  if (!bytes) return std::unexpected(std::move(bytes.error()));
  FileFingerprint print;
  if (!missing) {
    print.present = true;
    print.len = bytes->size();
    print.hash = blake3_256(*bytes);
  }
  return std::pair(std::move(*bytes), print);
}

struct Reader {
  std::span<const u8> rest;
  std::optional<std::span<const u8>> bytes(usize len) {
    if (len > rest.size()) return std::nullopt;
    const auto taken = rest.first(len);
    rest = rest.subspan(len);
    return taken;
  }
  std::optional<u8> byte() {
    const auto b = bytes(1);
    if (!b) return std::nullopt;
    return (*b)[0];
  }
  std::optional<u32> word() {
    const auto b = bytes(4);
    if (!b) return std::nullopt;
    u32 v;
    std::memcpy(&v, b->data(), 4);
    return v;
  }
  std::optional<u64> qword() {
    const auto b = bytes(8);
    if (!b) return std::nullopt;
    u64 v;
    std::memcpy(&v, b->data(), 8);
    return v;
  }
};

bool starts_with(std::span<const u8> bytes, std::string_view tag) {
  return bytes.size() >= tag.size() && std::memcmp(bytes.data(), tag.data(), tag.size()) == 0;
}

// Visits only complete records, hashing each container once from its actual bytes.
template <class F>
u64 visit_shaders(std::span<const u8> bytes, F&& visit) {
  if (!starts_with(bytes, kShadersTag)) return 0;
  Reader at{bytes.subspan(kShadersTag.size())};
  u64 whole = kShadersTag.size();
  for (;;) {
    const auto len = at.word();
    const auto container = len ? at.bytes(*len) : std::nullopt;
    if (!container) break;
    whole += 4 + container->size();
    visit(blake3_256(*container), *container);
  }
  return whole;
}

// Hashes the saved containers from the file, a buffer at a time. Only
// complete records advance the append boundary, even when a length was torn.
std::expected<std::pair<Keys, u64>, std::string> shader_index(const Path& path) {
  Keys shaders;
  const File file(path, GENERIC_READ, OPEN_EXISTING);
  if (!file.ok()) {
    const DWORD why = GetLastError();
    if (not_found(why)) return std::pair(std::move(shaders), u64{0});
    return std::unexpected(os_error(why));
  }
  std::vector<u8> buffer(kCatalogBufferCapacity);
  usize have = 0, at = 0;
  std::optional<DWORD> failed;
  // Fills the buffer if it is empty; whether any byte is there.
  const auto fill = [&] {
    if (at < have) return true;
    DWORD got = 0;
    if (ReadFile(file.handle, buffer.data(), static_cast<DWORD>(buffer.size()), &got, nullptr) == 0) {
      failed = GetLastError();
      return false;
    }
    at = 0;
    have = got;
    return got != 0;
  };
  // Whether `out` was read whole (not at the file's end).
  const auto read_complete = [&](std::span<u8> out) {
    usize done = 0;
    while (done < out.size()) {
      if (!fill()) return false;
      const usize count = std::min(out.size() - done, have - at);
      std::memcpy(out.data() + done, buffer.data() + at, count);
      at += count;
      done += count;
    }
    return true;
  };
  std::array<u8, 8> tag{};
  if (!read_complete(tag) || std::memcmp(tag.data(), kShadersTag.data(), 8) != 0) {
    if (failed) return std::unexpected(os_error(*failed));
    return std::pair(std::move(shaders), u64{0});
  }
  u64 whole = kShadersTag.size();
  std::array<u8, 4> length{};
  while (read_complete(length)) {
    u32 len;
    std::memcpy(&len, length.data(), 4);
    usize left = len;
    Blake3 hash;
    while (left > 0) {
      if (!fill()) {
        if (failed) return std::unexpected(os_error(*failed));
        return std::pair(std::move(shaders), whole);
      }
      const usize count = std::min(left, have - at);
      hash.update(std::span<const u8>(buffer).subspan(at, count));
      at += count;
      left -= count;
    }
    const auto full = hash.finish256();
    shaders.insert(pipeline::detail::hex(std::span<const u8>(full).first(8)));
    whole += 4 + u64{len};
  }
  if (failed) return std::unexpected(os_error(*failed));
  return std::pair(std::move(shaders), whole);
}

// (Rust's str::trim, for the ASCII a key file holds.)
std::string_view trim(std::string_view text) {
  const auto is_space = [](char ch) { return ch == ' ' || (ch >= '\t' && ch <= '\r'); };
  while (!text.empty() && is_space(text.front())) text.remove_prefix(1);
  while (!text.empty() && is_space(text.back())) text.remove_suffix(1);
  return text;
}

Keys lines_of(std::string_view text) {
  Keys out;
  for (usize at = 0; at < text.size();) {
    const usize end = std::min(text.find('\n', at), text.size());
    const std::string_view line = trim(text.substr(at, end - at));
    at = end + 1;
    if (!line.empty()) out.emplace(line);
  }
  return out;
}

// The keys a key file holds, a line each; an error other than a missing file
// is returned.
std::expected<Keys, std::string> try_read_key_file(const Path& dir, std::string_view file) {
  const auto bytes = read_or_empty(dir / file);
  if (!bytes) return std::unexpected(bytes.error());
  return lines_of({reinterpret_cast<const char*>(bytes->data()), bytes->size()});
}
Keys read_key_file(const Path& dir, std::string_view file) { return try_read_key_file(dir, file).value_or(Keys()); }

// Writes `bodies`, each behind its length, at `whole` of the locked file
// (behind `tag` in a new file), which ends there then; the file's length
// after. What an error leaves unwritten is rewritten by the next append, from
// the last boundary.
std::expected<u64, std::string> append(const File& file, u64 whole, std::string_view tag,
                                       std::span<const std::span<const u8>> bodies) {
  if (!file.seek(whole) || SetEndOfFile(file.handle) == 0) return std::unexpected(os_error(GetLastError()));
  std::vector<u8> out;
  out.reserve(kCatalogBufferCapacity);
  u64 end = whole;
  const auto flush = [&] {
    const bool ok = file.write(out);
    out.clear();
    return ok;
  };
  if (whole == 0) {
    out.insert(out.end(), tag.begin(), tag.end());
    end = tag.size();
  }
  for (const auto body : bodies) {
    if (body.size() > 0xffff'ffffu) return std::unexpected(std::string("pipeline catalog record exceeds u32 length"));
    put_u32(out, static_cast<u32>(body.size()));
    if (out.size() + body.size() > kCatalogBufferCapacity) {
      if (!flush() || !file.write(body)) return std::unexpected(os_error(GetLastError()));
    } else {
      out.insert(out.end(), body.begin(), body.end());
    }
    end += 4 + body.size();
  }
  if (!flush() || FlushFileBuffers(file.handle) == 0) return std::unexpected(os_error(GetLastError()));
  return end;
}

std::expected<u64, std::string> append_shaders(const File& file, u64 whole,
                                               std::span<const std::shared_ptr<Shader>> shaders) {
  std::vector<std::span<const u8>> bodies;
  bodies.reserve(shaders.size());
  for (const auto& shader : shaders) bodies.push_back(shader->container());
  return append(file, whole, kShadersTag, bodies);
}

std::expected<void, std::string> append_quads(const Path& path, std::span<const std::string> keys) {
  const File file(path, FILE_APPEND_DATA | FILE_READ_DATA, OPEN_ALWAYS);
  if (!file.ok()) return std::unexpected(os_error(GetLastError()));
  std::string batch;
  // Checked at every append: a failed write since the files were read may
  // have left the last key without its newline.
  const auto size = file.size();
  if (!size) return std::unexpected(os_error(GetLastError()));
  if (*size != 0) {
    char last = 0;
    DWORD got = 0;
    if (!file.seek(*size - 1) || ReadFile(file.handle, &last, 1, &got, nullptr) == 0 || got != 1)
      return std::unexpected(os_error(GetLastError()));
    if (last != '\n') batch += '\n';
  }
  for (const auto& key : keys) {
    batch += key;
    batch += '\n';
  }
  if (!file.write({reinterpret_cast<const u8*>(batch.data()), batch.size()}))
    return std::unexpected(os_error(GetLastError()));
  return {};
}

constexpr u64 sat_add(u64 a, u64 b) noexcept { return a > ~u64{0} - b ? ~u64{0} : a + b; }

// Pipeline keys are 32 hex digits; normalize to lower-case so hand-edited or
// shared hot-list files match make::Pending::key().
std::optional<std::string> normalize_hex32(std::string_view raw) {
  if (raw.size() != 32) return std::nullopt;
  std::string out(32, '\0');
  for (usize i = 0; i < 32; ++i) {
    const char c = raw[i];
    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) {
      out[i] = c;
    } else if (c >= 'A' && c <= 'F') {
      out[i] = static_cast<char>(c + ('a' - 'A'));
    } else {
      return std::nullopt;
    }
  }
  return out;
}

std::optional<u64> parse_u64_token(std::string_view text) noexcept {
  if (text.empty()) return std::nullopt;
  u64 v = 0;
  for (const char c : text) {
    if (c < '0' || c > '9') return std::nullopt;
    const u64 digit = static_cast<u64>(c - '0');
    if (v > (~u64{0} - digit) / 10) return std::nullopt;
    v = v * 10 + digit;
  }
  return v;
}

bool hot_before(const HotEntry& a, const HotEntry& b) noexcept {
  if (a.total_wait_ms != b.total_wait_ms) return a.total_wait_ms > b.total_wait_ms;
  if (a.count != b.count) return a.count > b.count;
  return a.key < b.key;
}

void trim_hot(std::vector<HotEntry>& entries, usize max_entries) {
  std::ranges::sort(entries, hot_before);
  if (entries.size() > max_entries) entries.resize(max_entries);
}

void accumulate_hot(std::vector<HotEntry>& entries, std::string_view key, u64 wait_ms, u64 count) {
  const auto at = std::ranges::find_if(entries, [&](const HotEntry& e) { return e.key == key; });
  if (at != entries.end()) {
    at->total_wait_ms = sat_add(at->total_wait_ms, wait_ms);
    at->count = sat_add(at->count, count);
  } else {
    entries.push_back(HotEntry{std::string(key), wait_ms, count});
  }
}

bool record_hot_into(std::vector<HotEntry>& entries, std::string_view key, u64 wait_ms, u64 count, usize max_entries) {
  const auto normalized = normalize_hex32(key);
  if (!normalized) return false;
  if (max_entries == 0) {
    entries.clear();
    return true;
  }
  accumulate_hot(entries, *normalized, wait_ms, count);
  trim_hot(entries, max_entries);
  return true;
}

bool note_hot_into(std::vector<HotEntry>& entries, std::string_view key, u64 wait_ms, u64 count) {
  const auto normalized = normalize_hex32(key);
  if (!normalized) return false;
  accumulate_hot(entries, *normalized, wait_ms, count);
  return true;
}

// Plain text, one pipeline per line: "<32-hex-key> <total_wait_ms> <count>"
// or bare "<32-hex-key>" (count=1, wait=0). Blank, `#` comment, and malformed
// lines are skipped individually so one bad line never drops valid entries.
std::vector<HotEntry> parse_hot_text(std::string_view text, usize max_entries) {
  if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
  std::unordered_map<std::string, std::pair<u64, u64>> merged;
  for (usize at = 0; at < text.size();) {
    const usize end = std::min(text.find('\n', at), text.size());
    std::string_view line = text.substr(at, end - at);
    at = end + 1;
    if (const usize hash = line.find('#'); hash != std::string_view::npos) line = line.substr(0, hash);
    line = trim(line);
    if (line.empty()) continue;
    std::array<std::string_view, 4> tokens{};
    usize ntok = 0;
    std::string_view rest = line;
    while (!rest.empty() && ntok < tokens.size()) {
      while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.remove_prefix(1);
      if (rest.empty()) break;
      usize tok_end = 0;
      while (tok_end < rest.size() && rest[tok_end] != ' ' && rest[tok_end] != '\t') ++tok_end;
      tokens[ntok++] = rest.substr(0, tok_end);
      rest.remove_prefix(tok_end);
    }
    if (ntok != 1 && ntok != 3) continue;
    const auto key = normalize_hex32(tokens[0]);
    if (!key) continue;
    u64 wait_ms = 0;
    u64 count = 1;
    if (ntok == 3) {
      const auto w = parse_u64_token(tokens[1]);
      const auto c = parse_u64_token(tokens[2]);
      if (!w || !c) continue;
      wait_ms = *w;
      count = *c;
    }
    auto& slot = merged[*key];
    slot.first = sat_add(slot.first, wait_ms);
    slot.second = sat_add(slot.second, count);
  }
  std::vector<HotEntry> out;
  out.reserve(merged.size());
  for (auto& [key, stats] : merged) out.push_back(HotEntry{key, stats.first, stats.second});
  trim_hot(out, max_entries);
  return out;
}

std::string format_hot_entries(std::span<const HotEntry> entries) {
  std::string out;
  out.reserve(entries.size() * 48);
  for (const HotEntry& e : entries) {
    out += e.key;
    out += ' ';
    out += std::to_string(e.total_wait_ms);
    out += ' ';
    out += std::to_string(e.count);
    out += '\n';
  }
  return out;
}

// Merges pending hot-wait deltas with the existing hot-pipelines.txt on disk,
// bounds to kHotMaxEntries by total wait, and rewrites the file atomically.
// With `age` (the run's first hot save) the stored totals are halved first, so
// a hot list ages once a run however many times the run saves it.
std::expected<void, std::string> save_hot(const Path& dir, std::span<const HotEntry> delta, bool age) {
  const ExclusiveFile lock(dir / L"hot-pipelines.txt.lock");
  if (!lock.ok()) return std::unexpected(os_error(GetLastError()));
  const Path path = dir / kHotFile;
  const auto existing = read_or_empty(path);
  if (!existing) return std::unexpected(existing.error());
  std::vector<HotEntry> merged =
      parse_hot_text({reinterpret_cast<const char*>(existing->data()), existing->size()}, kHotMaxEntries);
  if (age) {
    for (HotEntry& e : merged) {
      e.total_wait_ms /= 2;
      e.count /= 2;
    }
  }
  std::erase_if(merged, [](const HotEntry& e) { return e.total_wait_ms == 0 && e.count == 0; });
  std::unordered_map<std::string, std::pair<u64, u64>> combined;
  combined.reserve(merged.size() + delta.size());
  for (const HotEntry& e : merged) {
    auto& slot = combined[e.key];
    slot.first = sat_add(slot.first, e.total_wait_ms);
    slot.second = sat_add(slot.second, e.count);
  }
  for (const HotEntry& e : delta) {
    auto& slot = combined[e.key];
    slot.first = sat_add(slot.first, e.total_wait_ms);
    slot.second = sat_add(slot.second, e.count);
  }
  merged.clear();
  merged.reserve(combined.size());
  for (auto& [key, stats] : combined) merged.push_back(HotEntry{key, stats.first, stats.second});
  trim_hot(merged, kHotMaxEntries);
  const std::string text = format_hot_entries(merged);
  const auto wrote = write_file_atomic(path, {reinterpret_cast<const u8*>(text.data()), text.size()});
  if (!wrote) {
    if (wrote.error().hr != 0) return std::unexpected(os_error(static_cast<DWORD>(wrote.error().hr)));
    return std::unexpected(std::string(errc_text(wrote.error().code)));
  }
  return {};
}

// Content fingerprints of the list and shader store as the listed thread read them.
struct SeedFingerprints {
  FileFingerprint list, shaders;
};

}  // namespace

// What `read_listed` read of the files: the first save's index, keyed as the
// save keys it.
struct ListedRead::Index {
  Keys keys;
  u64 whole = 0;
  Keys shaders;
  u64 shaders_whole = 0;
  SeedFingerprints fingerprints;
};
ListedRead::ListedRead() : index(std::make_unique<Index>()) {}
ListedRead::ListedRead(ListedRead&&) noexcept = default;
ListedRead& ListedRead::operator=(ListedRead&&) noexcept = default;
ListedRead::~ListedRead() = default;

namespace {

// This run's creations: their keys and their shaders' hashes, and what of
// them is not looked up in the files yet (records by key, containers by
// hash); the pipelines a draw asked a quad mask variant of, and the graphics
// pipelines a draw asked for.
struct Noted {
  Keys keys;
  Fresh fresh;
  Keys shaders;
  Shaders fresh_shaders;
  Keys quads;
  std::vector<std::string> fresh_quads;
  Keys drawn;
  std::vector<std::string> fresh_drawn;
  // Pending wait-time/count deltas since the last save.
  std::vector<HotEntry> fresh_hot;
};

// The files as the saves of this run know them: the keys of the list's
// records, the hashes of the stored containers, each file's length up to its
// last whole record, the pipelines with a quad mask variant, and the graphics
// pipelines draws asked for.
struct Disk {
  Keys keys;
  u64 whole = 0;
  Keys shaders;
  u64 shaders_whole = 0;
  Keys quads;
  Keys drawn;
  u64 drawn_whole = 0;
  // Seeded and not yet checked against the files by a save: the content
  // fingerprints as the seed read them.
  std::optional<SeedFingerprints> seed;

  static std::expected<Disk, std::string> read(const Path& dir) {
    Disk disk;
    {
      const auto bytes = read_or_empty(dir / kFile);
      if (!bytes) return std::unexpected(bytes.error());
      GraphicsStates states;
      disk.whole = visit_listed(*bytes, [&](const Listed& record) { disk.keys.insert(record.key_cached(states)); });
    }
    auto shaders = shader_index(dir / kShadersFile);
    if (!shaders) return std::unexpected(std::move(shaders.error()));
    disk.shaders = std::move(shaders->first);
    disk.shaders_whole = shaders->second;
    disk.quads = read_key_file(dir, kQuadsFile);
    // The drawn keys are indexed at their first save, apart from the shader catalog.
    return disk;
  }

  // Whether the list and the shader store still hold the exact bytes a seed
  // read and end at their last whole record. Replaced or rewritten since,
  // appended to by another instance sharing the cache folder, or unreadable:
  // changed. True for an index not seeded, or checked already.
  [[nodiscard]] bool still_seeded(const Path& dir) const {
    if (!seed) return true;
    return seed->list.matches_at(dir / kFile, whole) && seed->shaders.matches_at(dir / kShadersFile, shaders_whole);
  }

  std::expected<void, std::string> append_drawn(const Path& path, std::vector<std::string>& pending) {
    const File file(path, FILE_APPEND_DATA, OPEN_ALWAYS);
    if (!file.ok()) return std::unexpected(os_error(GetLastError()));
    const auto size = file.size();
    if (!size) return std::unexpected(os_error(GetLastError()));
    // A failed write can leave whole keys before a torn one. Indexed again on
    // the first nonempty file or a changed length; normal saves reuse the index.
    if (*size != drawn_whole) {
      const auto bytes = read_or_empty(path);
      if (!bytes) return std::unexpected(bytes.error());
      auto [found_keys, whole_keys] = detail::drawn_index(*bytes);
      u64 end = whole_keys;
      if (whole_keys != bytes->size()) {
        // An append handle cannot truncate. A file that changed while it was
        // read is not trimmed.
        const File repair(path, GENERIC_WRITE, OPEN_EXISTING);
        if (!repair.ok()) return std::unexpected(os_error(GetLastError()));
        if (repair.size() != std::optional<u64>(bytes->size()))
          return std::unexpected(std::string("drawn pipeline history changed during recovery"));
        if (!repair.seek(end) || SetEndOfFile(repair.handle) == 0) return std::unexpected(os_error(GetLastError()));
      } else if (!bytes->empty() && bytes->back() != '\n') {
        const u8 newline = '\n';
        if (!file.write({&newline, 1})) return std::unexpected(os_error(GetLastError()));
        end += 1;
      }
      drawn = std::move(found_keys);
      drawn_whole = end;
    }
    std::erase_if(pending, [&](const std::string& key) { return drawn.contains(key); });
    std::string batch;
    for (const auto& key : pending) {
      batch += key;
      batch += '\n';
    }
    if (!file.write({reinterpret_cast<const u8*>(batch.data()), batch.size()}))
      return std::unexpected(os_error(GetLastError()));
    drawn_whole += batch.size();
    return {};
  }

  // The files as `read` would know them, from what the listed thread read of
  // them already. The quad mask file is read here; an error other than a
  // missing file is returned, so that the first save reads everything itself.
  //
  // The boundaries are those of the files when the listed thread read them at
  // the start, not when the first save runs: the first save checks the files
  // against what was read (still_seeded) and reads them again if either
  // changed.
  static std::expected<Disk, std::string> seeded(const Path& dir, ListedRead read) {
    auto quad_keys = try_read_key_file(dir, kQuadsFile);
    if (!quad_keys) return std::unexpected(std::move(quad_keys.error()));
    Disk disk;
    disk.keys = std::move(read.index->keys);
    disk.whole = read.index->whole;
    disk.shaders = std::move(read.index->shaders);
    disk.shaders_whole = read.index->shaders_whole;
    disk.quads = std::move(*quad_keys);
    disk.seed = read.index->fingerprints;
    return disk;
  }
};

}  // namespace

namespace detail {
struct Catalog {
  std::mutex noted_mu;
  std::optional<Noted> noted;
  // Held over the writes: one save at a time.
  std::mutex disk_mu;
  std::optional<Disk> disk;
  // Under disk_mu: whether this run's saves have aged the hot list yet.
  bool hot_aged = false;
};
}  // namespace detail

namespace {

detail::Catalog& state() {
  static detail::Catalog& s = *new detail::Catalog;
  return s;
}

Noted& noted_of(detail::Catalog& s) {
  if (!s.noted) s.noted.emplace();
  return *s.noted;
}

std::optional<std::expected<Saved, std::string>> save_to(const Path& dir, detail::Catalog& s,
                                                        const detail::AppendShaders* write_shaders) {
  Fresh fresh;
  Shaders fresh_shaders;
  std::vector<std::string> fresh_quads, fresh_drawn;
  std::vector<HotEntry> fresh_hot;
  {
    std::lock_guard lock(s.noted_mu);
    if (!s.noted) return std::nullopt;
    fresh = std::exchange(s.noted->fresh, {});
    fresh_shaders = std::exchange(s.noted->fresh_shaders, {});
    fresh_quads = std::exchange(s.noted->fresh_quads, {});
    fresh_drawn = std::exchange(s.noted->fresh_drawn, {});
    fresh_hot = std::exchange(s.noted->fresh_hot, {});
  }
  if (fresh.empty() && fresh_shaders.empty() && fresh_quads.empty() && fresh_drawn.empty() && fresh_hot.empty())
    return std::nullopt;
  const auto put_back = [&](Shaders shaders, Fresh records, std::vector<std::string> quad_keys,
                            std::vector<std::string> drawn_keys, std::vector<HotEntry> hot_entries) {
    std::lock_guard lock(s.noted_mu);
    if (!s.noted) return;
    std::ranges::move(shaders, std::back_inserter(s.noted->fresh_shaders));
    std::ranges::move(records, std::back_inserter(s.noted->fresh));
    std::ranges::move(quad_keys, std::back_inserter(s.noted->fresh_quads));
    std::ranges::move(drawn_keys, std::back_inserter(s.noted->fresh_drawn));
    for (const HotEntry& entry : hot_entries)
      (void)note_hot_into(s.noted->fresh_hot, entry.key, entry.total_wait_ms, entry.count);
  };
  // A seed's boundaries and hashes are the files' at the start: the files are
  // read instead if they changed since, rather than cut what another instance
  // appended off at them, or leave out what a replaced file no longer holds.
  if (s.disk && !s.disk->still_seeded(dir)) s.disk.reset();
  if (s.disk) s.disk->seed.reset();
  const auto retry = [&](std::string why) {
    put_back(std::move(fresh_shaders), std::move(fresh), std::move(fresh_quads), std::move(fresh_drawn),
             std::move(fresh_hot));
    return std::unexpected(std::move(why));
  };
  if (!s.disk) {
    auto index = Disk::read(dir);
    if (!index) return retry(std::move(index.error()));
    s.disk = std::move(*index);
  }
  Disk& disk = *s.disk;
  const auto known_record = [&](const auto& e) { return disk.keys.contains(e.first); };
  const auto known_shader = [&](const auto& shader) { return disk.shaders.contains(shader->hash); };
  std::optional<File> list_writer, shader_writer;
  if (std::ranges::all_of(fresh, known_record) && std::ranges::all_of(fresh_shaders, known_shader)) {
    // A duplicate-only save need not open either file for writing.
    fresh.clear();
    fresh_shaders.clear();
  } else {
    // Another instance can append between any two saves. Exclude writers from both files
    // through revalidation and both appends, so a stale boundary cannot truncate their work.
    list_writer.emplace(dir / kFile, GENERIC_READ | GENERIC_WRITE, OPEN_ALWAYS, FILE_SHARE_READ);
    if (!list_writer->ok()) return retry(os_error(GetLastError()));
    shader_writer.emplace(dir / kShadersFile, GENERIC_READ | GENERIC_WRITE, OPEN_ALWAYS, FILE_SHARE_READ);
    if (!shader_writer->ok()) return retry(os_error(GetLastError()));
    if (list_writer->size() != disk.whole || shader_writer->size() != disk.shaders_whole) {
      auto current = Disk::read(dir);
      if (!current) return retry(std::move(current.error()));
      disk = std::move(*current);
    }
    std::erase_if(fresh_shaders, known_shader);
    std::erase_if(fresh, known_record);
  }
  std::erase_if(fresh_quads, [&](const auto& key) { return disk.quads.contains(key); });
  if (!fresh_shaders.empty()) {
    if (write_shaders) shader_writer.reset();  // An injected test appender opens the path itself.
    auto whole = write_shaders ? (*write_shaders)(dir / kShadersFile, disk.shaders_whole, fresh_shaders)
                               : append_shaders(*shader_writer, disk.shaders_whole, fresh_shaders);
    if (!whole) return retry(std::move(whole.error()));
    disk.shaders_whole = *whole;
    for (const auto& shader : fresh_shaders) disk.shaders.insert(shader->hash);
  }
  if (!fresh.empty()) {
    std::vector<std::span<const u8>> bodies;
    bodies.reserve(fresh.size());
    for (const auto& [_, body] : fresh) bodies.emplace_back(body);
    auto whole = append(*list_writer, disk.whole, kTag, bodies);
    if (!whole) {
      put_back({}, std::move(fresh), std::move(fresh_quads), std::move(fresh_drawn), std::move(fresh_hot));
      return std::unexpected(std::move(whole.error()));
    }
    disk.whole = *whole;
  }
  const usize count = fresh.size();
  for (auto& [key, _] : fresh) disk.keys.insert(std::move(key));
  if (!fresh_quads.empty()) {
    if (auto written = append_quads(dir / kQuadsFile, fresh_quads); !written) {
      put_back({}, {}, std::move(fresh_quads), std::move(fresh_drawn), std::move(fresh_hot));
      return std::unexpected(std::move(written.error()));
    }
    for (auto& key : fresh_quads) disk.quads.insert(std::move(key));
  }
  if (std::ranges::any_of(fresh_drawn, [&](const auto& key) { return !disk.drawn.contains(key); })) {
    if (auto written = disk.append_drawn(dir / kDrawnFile, fresh_drawn); !written) {
      put_back({}, {}, {}, std::move(fresh_drawn), std::move(fresh_hot));
      return std::unexpected(std::move(written.error()));
    }
    for (auto& key : fresh_drawn) disk.drawn.insert(std::move(key));
  }
  if (!fresh_hot.empty()) {
    if (auto written = save_hot(dir, fresh_hot, !s.hot_aged); !written) {
      put_back({}, {}, {}, {}, std::move(fresh_hot));
      return std::unexpected(std::move(written.error()));
    }
    s.hot_aged = true;
  }
  return Saved{count, disk.keys.size()};
}

// An input layout's semantic names and raw element fields from a record's data.
struct Layout {
  std::vector<std::string> names;
  std::vector<std::array<u32, 6>> fields;
};
std::optional<Layout> input_layout(std::span<const u8> data) {
  Reader at{data};
  const auto count = at.word();
  if (!count) return std::nullopt;
  Layout layout;
  // Each element takes at least 28 bytes (a name's length and six fields):
  // the room taken is bounded, whatever count a damaged record names.
  const usize cap = std::min<usize>(*count, at.rest.size() / 28);
  layout.names.reserve(cap);
  layout.fields.reserve(cap);
  for (u32 i = 0; i < *count; ++i) {
    const auto len = at.word();
    if (!len) return std::nullopt;
    const auto name = at.bytes(*len);
    // (a name holds no zero byte)
    if (!name || std::ranges::find(*name, u8{0}) != name->end()) return std::nullopt;
    layout.names.emplace_back(reinterpret_cast<const char*>(name->data()), name->size());
    std::array<u32, 6> f{};
    for (u32& v : f) {
      const auto w = at.word();
      if (!w) return std::nullopt;
      v = *w;
    }
    layout.fields.push_back(f);
  }
  return layout;
}

std::shared_ptr<const GraphicsState> decode_graphics_state(std::span<const u8> raw) {
  auto graphics = std::make_shared<GraphicsState>();
  Reader at{raw};
  while (!at.rest.empty()) {
    const auto kind = at.word();
    const auto len = kind ? at.word() : std::nullopt;
    const auto data = len ? at.bytes(*len) : std::nullopt;
    if (!data) break;
    if (*kind == kInputLayout) {
      const auto layout = input_layout(*data);
      if (!layout) continue;
      graphics->set_input_layout(layout->names, layout->fields);
    } else {
      // The type, then the data as the title had it at +4; the room of the
      // largest subobject, so a short record reads zeros.
      alignas(8) u8 subobject[4 + 336] = {};
      std::memcpy(subobject, &*kind, 4);
      if (!data->empty()) std::memcpy(subobject + 4, data->data(), std::min<usize>(data->size(), 336));
      graphics->read(*kind, subobject);
    }
  }
  return graphics;
}

// One record's body, checked in place; its subobjects are not copied.
std::optional<Listed> listed(std::span<const u8> body) {
  Reader at{body};
  Listed out;
  const auto count = at.byte();
  if (!count) return std::nullopt;
  for (u8 i = 0; i < *count; ++i) {
    const auto stage = at.byte();
    if (!stage || *stage >= kStages.size()) return std::nullopt;
    const auto hash = at.qword();
    if (!hash) return std::nullopt;
    out.shaders.emplace_back(kStages[*stage], *hash);
  }
  const auto stream = at.byte();
  if (!stream) return std::nullopt;
  if (*stream != 0) {
    const std::span<const u8> raw = at.rest;
    while (!at.rest.empty()) {
      const auto kind = at.word();
      const auto len = kind ? at.word() : std::nullopt;
      if (!len || !at.bytes(*len)) return std::nullopt;
    }
    out.state = raw;
  }
  return out;
}

}  // namespace

void Record::shader(const Shader& s) {
  const auto stage = std::ranges::find(kStages, s.stage);
  const auto hash = pipeline::detail::hex_u64(s.hash);
  if (stage == kStages.end() || !hash) return;
  shaders_.push_back(static_cast<u8>(stage - kStages.begin()));
  put_u64(shaders_, *hash);
  ++count_;
}

void Record::subobject(u32 kind, const u8* at, usize size) {
  if (!state_) return;
  std::vector<u8> data;
  if (kind == kInputLayout) {
    // An input layout's description lies at +8; its elements and their names
    // are the title's, alive for the call.
    D3D12_INPUT_LAYOUT_DESC layout;
    std::memcpy(&layout, at + 8, sizeof layout);
    if (layout.pInputElementDescs == nullptr) return;
    put_u32(data, layout.NumElements);
    for (u32 i = 0; i < layout.NumElements; ++i) {
      D3D12_INPUT_ELEMENT_DESC e;
      std::memcpy(&e, reinterpret_cast<const u8*>(layout.pInputElementDescs) + usize{i} * sizeof e, sizeof e);
      const usize len = std::strlen(e.SemanticName);
      put_u32(data, static_cast<u32>(len));
      data.insert(data.end(), e.SemanticName, e.SemanticName + len);
      for (const u32 field : {e.SemanticIndex, static_cast<u32>(e.Format), e.InputSlot, e.AlignedByteOffset,
                              static_cast<u32>(e.InputSlotClass), e.InstanceDataStepRate})
        put_u32(data, field);
    }
  } else {
    // The caller's subobject; its data begins at +4.
    if (size > 4) data.assign(at + 4, at + size);
  }
  put_u32(*state_, kind);
  put_u32(*state_, static_cast<u32>(data.size()));
  state_->insert(state_->end(), data.begin(), data.end());
}

std::vector<u8> Record::body() const {
  std::vector<u8> body{count_};
  body.insert(body.end(), shaders_.begin(), shaders_.end());
  body.push_back(state_ ? u8{1} : u8{0});
  if (state_) body.insert(body.end(), state_->begin(), state_->end());
  return body;
}

void detail::note_in(Catalog& s, std::string_view key, const Record& record,
                     std::span<const std::shared_ptr<Shader>> shaders) {
  std::lock_guard lock(s.noted_mu);
  Noted& noted = noted_of(s);
  if (noted.keys.emplace(key).second) {
    noted.fresh.emplace_back(std::string(key), record.body());
    for (const auto& shader : shaders)
      if (noted.shaders.insert(shader->hash).second) noted.fresh_shaders.push_back(shader);
  }
}
void detail::note_quad_in(Catalog& s, std::string_view key) {
  std::lock_guard lock(s.noted_mu);
  Noted& noted = noted_of(s);
  if (noted.quads.emplace(key).second) noted.fresh_quads.emplace_back(key);
}
void detail::note_drawn_in(Catalog& s, std::string_view key, bool again) {
  std::lock_guard lock(s.noted_mu);
  Noted& noted = noted_of(s);
  if (noted.drawn.emplace(key).second || again) noted.fresh_drawn.emplace_back(key);
}
void detail::note_hot_in(Catalog& s, std::string_view key, u64 wait_ms, u64 count) {
  std::lock_guard lock(s.noted_mu);
  Noted& noted = noted_of(s);
  (void)note_hot_into(noted.fresh_hot, key, wait_ms, count);
}
bool detail::record_hot(std::vector<HotEntry>& entries, std::string_view key, u64 wait_ms, u64 count,
                        usize max_entries) {
  return record_hot_into(entries, key, wait_ms, count, max_entries);
}
std::vector<HotEntry> detail::parse_hot(std::string_view text, usize max_entries) {
  return parse_hot_text(text, max_entries);
}
std::string detail::format_hot(std::span<const HotEntry> entries) { return format_hot_entries(entries); }
std::vector<HotEntry> detail::read_hot(const Path& dir, usize max_entries) {
  const auto bytes = pipeline::detail::read_file(dir / kHotFile);
  if (!bytes) return {};
  return parse_hot_text({reinterpret_cast<const char*>(bytes->data()), bytes->size()}, max_entries);
}

void note(std::string_view key, const Record& record, std::span<const std::shared_ptr<Shader>> shaders) {
  if (!blobs::dir()) return;
  detail::note_in(state(), key, record, shaders);
}

void note_quad(std::string_view key) {
  if (!blobs::dir()) return;
  detail::note_quad_in(state(), key);
}

void note_drawn(std::string_view key) {
  if (!blobs::dir()) return;
  detail::note_drawn_in(state(), key);
}

void note_hot(std::string_view key, u64 wait_ms) {
  if (!blobs::dir()) return;
  detail::note_hot_in(state(), key, wait_ms);
}

bool waiting() {
  detail::Catalog& s = state();
  std::lock_guard lock(s.noted_mu);
  return s.noted && (!s.noted->fresh.empty() || !s.noted->fresh_shaders.empty() || !s.noted->fresh_quads.empty() ||
                     !s.noted->fresh_drawn.empty() || !s.noted->fresh_hot.empty());
}

std::optional<std::expected<Saved, std::string>> save() {
  const auto dir = blobs::dir();
  if (!dir) return std::nullopt;
  detail::Catalog& s = state();
  std::lock_guard disk_lock(s.disk_mu);
  return save_to(*dir, s, nullptr);
}

std::optional<std::expected<Saved, std::string>> detail::save_in(Catalog& s, const Path& dir,
                                                                 const AppendShaders* write_shaders) {
  std::lock_guard disk_lock(s.disk_mu);
  return save_to(dir, s, write_shaders);
}

bool seed(ListedRead read) {
  const auto dir = blobs::dir();
  if (!dir) return false;
  return detail::seed_into(state(), *dir, std::move(read));
}

// Only into an empty index: one a save read already is newer, and one being
// read (the lock taken) is left to that reading.
bool detail::seed_into(Catalog& s, const Path& dir, ListedRead read) {
  std::unique_lock lock(s.disk_mu, std::try_to_lock);
  if (!lock.owns_lock() || s.disk) return false;
  auto seeded = Disk::seeded(dir, std::move(read));
  if (!seeded) return false;
  s.disk = std::move(*seeded);
  return true;
}

bool detail::seeded(Catalog& s) {
  std::lock_guard lock(s.disk_mu);
  return s.disk && s.disk->seed.has_value();
}

Keys quads() {
  const auto dir = blobs::dir();
  if (!dir) return {};
  return read_key_file(*dir, kQuadsFile);
}

Keys drawn() {
  const auto dir = blobs::dir();
  if (!dir) return {};
  const auto bytes = pipeline::detail::read_file(*dir / kDrawnFile);
  if (!bytes) return {};
  return detail::drawn_index(*bytes).first;
}

std::vector<HotEntry> hot() {
  const auto dir = blobs::dir();
  if (!dir) return {};
  return detail::read_hot(*dir);
}

// make::key_of gives 32 hex digits. Only a short hex tail is a torn key; whole
// keys without a line's end are kept, and unfamiliar records left as they are.
std::pair<Keys, usize> detail::drawn_index(std::span<const u8> bytes) {
  usize start = bytes.size();
  while (start > 0 && bytes[start - 1] != '\n') --start;
  const auto tail = bytes.subspan(start);
  const auto is_hex = [](u8 c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
  };
  const bool partial = !tail.empty() && tail.size() < 32 && std::ranges::all_of(tail, is_hex);
  const usize whole = partial ? start : bytes.size();
  return {lines_of({reinterpret_cast<const char*>(bytes.data()), whole}), whole};
}

u64 detail::short_hash(const std::array<u8, 32>& full) noexcept {
  u64 v = 0;
  for (usize i = 0; i < 8; ++i) v = v << 8 | full[i];
  return v;
}

std::array<char, 16> detail::hex_u64(u64 v) noexcept {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::array<char, 16> out{};
  for (usize i = 0; i < 16; ++i) out[i] = kDigits[(v >> (60 - 4 * i)) & 15];
  return out;
}

ListedShaders::ListedShaders(std::span<const u8> bytes) {
  whole_ = visit_shaders(bytes, [&](const std::array<u8, 32>& full, std::span<const u8> container) {
    entries_.insert_or_assign(detail::short_hash(full), Entry{full, container, nullptr});
  });
}

Keys ListedShaders::hashes() const {
  Keys out;
  for (const auto& [_, entry] : entries_) out.insert(pipeline::detail::hex(std::span<const u8>(entry.full).first(8)));
  return out;
}

std::shared_ptr<Shader> ListedShaders::resolve(std::string_view stage, u64 short_hash) {
  const auto at = entries_.find(short_hash);
  if (at == entries_.end()) return nullptr;
  Entry& entry = at->second;
  if (entry.held == nullptr) entry.held = pipeline::detail::shader_hashed(stage, entry.bytes, entry.full);
  return entry.held;
}

std::pair<std::shared_ptr<const GraphicsState>, std::string_view> GraphicsStates::get(std::span<const u8> raw) {
  const std::string_view key(reinterpret_cast<const char*>(raw.data()), raw.size());
  auto at = states_.find(key);
  if (at == states_.end()) {
    auto built = decode_graphics_state(raw);
    std::string described = built->describe();
    at = states_.emplace(std::string(key), std::pair(std::move(built), std::move(described))).first;
  }
  return {at->second.first, at->second.second};
}

std::pair<std::shared_ptr<const GraphicsState>, std::string_view> Listed::graphics_cached(
    GraphicsStates& cache) const {
  if (!state) return {nullptr, std::string_view()};
  return cache.get(*state);
}

std::shared_ptr<const GraphicsState> Listed::graphics() const {
  return state ? decode_graphics_state(*state) : nullptr;
}

std::string Listed::key_cached(GraphicsStates& cache) const { return key_with(graphics_cached(cache).second); }

std::string Listed::key() const {
  const auto g = graphics();
  return key_with(g != nullptr ? g->describe() : std::string());
}

std::string Listed::key_with(std::string_view described) const {
  std::vector<std::array<char, 16>> hexes;
  hexes.reserve(shaders.size());
  for (const auto& [_, hash] : shaders) hexes.push_back(detail::hex_u64(hash));
  std::vector<std::pair<std::string_view, std::string_view>> named;
  named.reserve(shaders.size());
  for (usize i = 0; i < shaders.size(); ++i)
    named.emplace_back(shaders[i].first, std::string_view(hexes[i].data(), 16));
  return make::key_of_described(named, described);
}

u64 visit_listed(std::span<const u8> bytes, const std::function<void(const Listed&)>& visit) {
  if (!starts_with(bytes, kTag)) return 0;
  Reader at{bytes.subspan(kTag.size())};
  u64 whole = kTag.size();
  for (;;) {
    const auto len = at.word();
    const auto body = len ? at.bytes(*len) : std::nullopt;
    const auto record = body ? listed(*body) : std::nullopt;
    if (!record) break;
    whole += 4 + u64{*len};
    visit(*record);
  }
  return whole;
}

std::expected<ListedRead, std::string> read_listed(
    const Path& dir, const std::function<std::shared_ptr<make::Pending>(std::shared_ptr<make::Pending>)>& hand) {
  auto stored_file = read_fingerprinted(dir / kShadersFile);
  if (!stored_file) return std::unexpected(std::move(stored_file.error()));
  ListedShaders stored(stored_file->first);
  auto list = read_fingerprinted(dir / kFile);
  if (!list) return std::unexpected(std::move(list.error()));
  ListedRead read;
  GraphicsStates states;
  read.index->whole = visit_listed(list->first, [&](const Listed& record) {
    Shaders shaders;
    shaders.reserve(record.shaders.size());
    for (const auto& [stage, hash] : record.shaders) {
      auto shader = stored.resolve(stage, hash);
      if (shader == nullptr) break;
      shaders.push_back(std::move(shader));
    }
    const auto [graphics, described] = record.graphics_cached(states);
    if (shaders.size() != record.shaders.size()) {
      read.index->keys.insert(record.key_with(described));
      ++read.without_shader;
      return;
    }
    // A container first resolved under another stage keeps that stage.
    bool same = true;
    for (usize i = 0; i < shaders.size(); ++i) same = same && shaders[i]->stage == record.shaders[i].first;
    const auto p = hand(make::Pending::described(std::move(shaders), graphics, described));
    read.index->keys.insert(same ? p->key() : record.key_with(described));
  });
  read.index->shaders = stored.hashes();
  read.index->shaders_whole = stored.whole();
  read.index->fingerprints = SeedFingerprints{list->second, stored_file->second};
  return read;
}

namespace detail {

std::pair<std::vector<Listed>, u64> parse(std::span<const u8> bytes) {
  std::vector<Listed> records;
  const u64 whole = visit_listed(bytes, [&](const Listed& record) { records.push_back(record); });
  return {std::move(records), whole};
}

std::pair<std::unordered_map<std::string, std::vector<u8>>, u64> parse_shaders(std::span<const u8> bytes) {
  std::unordered_map<std::string, std::vector<u8>> stored;
  const u64 whole = visit_shaders(bytes, [&](const std::array<u8, 32>& full, std::span<const u8> container) {
    stored.insert_or_assign(pipeline::detail::hex(std::span<const u8>(full).first(8)),
                            std::vector<u8>(container.begin(), container.end()));
  });
  return {std::move(stored), whole};
}

std::shared_ptr<Catalog> make_catalog() { return std::make_shared<Catalog>(); }

void reset() {
  Catalog& s = state();
  std::scoped_lock lock(s.disk_mu, s.noted_mu);
  s.noted.reset();
  s.disk.reset();
}

}  // namespace detail

}  // namespace larp::gpu::pipeline::created
