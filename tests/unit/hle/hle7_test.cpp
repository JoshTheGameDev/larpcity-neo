// DirectStorage through its method tables, as the title calls it: files
// under the current directory, memory sources, zlib streams built by hand
// (stored blocks), status entries in queue order, and the result store.
#include <windows.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

#include "check.h"
#include "larp/core/crc32.h"
#include "larp/hle/modules/dstorage.h"
#include "larp/hle/modules/dstorage/store.h"

using namespace larp;
namespace ds = larp::hle::dstorage;
using ds::Hresult;

namespace {

void** vt(void* obj) { return *static_cast<void***>(obj); }

template <class F>
F slot(void* obj, usize i) {
  return reinterpret_cast<F>(vt(obj)[i]);
}

void* factory() {
  void* f = nullptr;
  CHECK(ds::DStorageGetFactory(&ds::kFactory, &f) == 0);
  return f;
}

void* status_array(void* f, u32 capacity) {
  void* a = nullptr;
  using Fn = Hresult (*)(void*, u32, const char*, const ds::Guid*, void**);
  CHECK(slot<Fn>(f, 5)(f, capacity, "test", nullptr, &a) == 0);
  return a;
}

void* make_queue(void* f, u16 capacity, i8 priority = 0) {
  ds::QueueDesc d{};
  d.capacity = capacity;
  d.priority = priority;
  d.name = "test queue";
  void* q = nullptr;
  using Fn = Hresult (*)(void*, const ds::QueueDesc*, const ds::Guid*, void**);
  CHECK(slot<Fn>(f, 10)(f, &d, nullptr, &q) == 0);
  return q;
}

void* open_file(void* f, const std::filesystem::path& p) {
  void* file = nullptr;
  using Fn = Hresult (*)(void*, const wchar_t*, const ds::Guid*, void**);
  const Hresult hr = slot<Fn>(f, 4)(f, p.c_str(), nullptr, &file);
  CHECK(hr == 0);
  return file;
}

void enqueue(void* q, const ds::Request& r) { slot<void (*)(void*, const ds::Request*)>(q, 3)(q, &r); }
void enqueue_status(void* q, void* a, u32 i) { slot<void (*)(void*, void*, u32)>(q, 4)(q, a, i); }
void submit(void* q) { slot<void (*)(void*)>(q, 6)(q); }
void close_queue(void* q) { slot<void (*)(void*)>(q, 8)(q); }
u32 release(void* o) { return slot<u32 (*)(void*)>(o, 2)(o); }
bool complete(void* a, u32 i) { return slot<bool (*)(void*, u32)>(a, 3)(a, i); }
Hresult result(void* a, u32 i) { return slot<Hresult (*)(void*, u32)>(a, 4)(a, i); }

Hresult wait(void* a, u32 i) {
  for (int k = 0; k < 5000 && !complete(a, i); ++k) Sleep(1);
  return result(a, i);
}

// A zlib stream of stored blocks (no compression), with its Adler-32.
std::vector<u8> zlib_stored(std::span<const u8> data) {
  std::vector<u8> s = {0x78, 0x01};
  usize at = 0;
  do {
    const usize n = std::min<usize>(data.size() - at, 65535);
    const bool last = at + n == data.size();
    s.push_back(last ? 1 : 0);
    s.push_back(static_cast<u8>(n));
    s.push_back(static_cast<u8>(n >> 8));
    s.push_back(static_cast<u8>(~n));
    s.push_back(static_cast<u8>(~n >> 8));
    s.insert(s.end(), data.begin() + static_cast<std::ptrdiff_t>(at), data.begin() + static_cast<std::ptrdiff_t>(at + n));
    at += n;
  } while (at < data.size());
  u32 a = 1, b = 0;
  for (const u8 x : data) {
    a = (a + x) % 65521;
    b = (b + a) % 65521;
  }
  const u32 adler = b << 16 | a;
  for (int k = 3; k >= 0; --k) s.push_back(static_cast<u8>(adler >> (k * 8)));
  return s;
}

std::vector<u8> pattern(usize n, u32 seed) {
  std::vector<u8> v(n);
  for (u8& b : v) {
    seed = seed * 1'664'525u + 1'013'904'223u;
    b = static_cast<u8>(seed >> 24);
  }
  return v;
}

std::filesystem::path test_dir() {
  std::error_code ec;
  const auto d = check::work_dir() / "larp-dstorage-test";
  std::filesystem::create_directories(d, ec);
  return d;
}

ds::Request plain(void* file, u64 offset, u32 size, void* dst) {
  ds::Request r{};
  r.source = file;
  r.offset = offset;
  r.source_size = size;
  r.destination = dst;
  r.destination_size = size;
  return r;
}

}  // namespace

TEST(dstorage_factory_and_unknown_interface) {
  void* out = nullptr;
  const ds::Guid other{1, 2, 3, {4, 5, 6, 7, 8, 9, 10, 11}};
  CHECK(ds::DStorageGetFactory(&other, &out) == ds::kNoInterface);
  CHECK(ds::DStorageGetFactory(nullptr, &out) == ds::kNoInterface);
  CHECK(factory() != nullptr);
}

TEST(dstorage_factory_opens_unicode_names_and_preserves_missing_file_error) {
  void* f = factory();
  const auto dir = test_dir();
  const auto path = dir / L"source-\u03a9-\u8bfb.bin";
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.put('x');
    CHECK(out.good());
  }
  void* file = open_file(f, path);
  CHECK(file != nullptr);
  release(file);

  const auto missing = dir / L"missing-\u8bfb.bin";
  using Fn = Hresult (*)(void*, const wchar_t*, const ds::Guid*, void**);
  void* out = nullptr;
  CHECK(slot<Fn>(f, 4)(f, missing.c_str(), nullptr, &out) == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND));
  CHECK(out == nullptr);
}

TEST(dstorage_reads_files_and_memory_with_zlib_in_queue_order) {
  void* f = factory();
  const auto dir = test_dir();
  const auto data = pattern(300'000, 7);
  const auto packed = zlib_stored(data);
  const auto path = dir / L"source.bin";
  {
    std::ofstream o(path, std::ios::binary | std::ios::trunc);
    o.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    o.write(reinterpret_cast<const char*>(packed.data()), static_cast<std::streamsize>(packed.size()));
  }
  void* file = open_file(f, path);
  void* q = make_queue(f, 64);
  void* a = status_array(f, 4);
  std::vector<u8> plain_out(data.size()), zlib_file_out(data.size()), zlib_mem_out(data.size() + 100);
  // A plain read, a zlib read from the file, and one from memory whose
  // stream ends short of the destination (allowed).
  enqueue(q, plain(file, 0, static_cast<u32>(data.size()), plain_out.data()));
  ds::Request z = plain(file, data.size(), static_cast<u32>(packed.size()), zlib_file_out.data());
  z.options = ds::kZlib;
  z.destination_size = static_cast<u32>(data.size());
  enqueue(q, z);
  ds::Request m{};
  m.options = ds::kZlib | ds::kMemorySource;
  m.source = packed.data();
  m.source_size = static_cast<u32>(packed.size());
  m.destination = zlib_mem_out.data();
  m.destination_size = static_cast<u32>(zlib_mem_out.size());
  enqueue(q, m);
  enqueue_status(q, a, 0);
  // Nothing starts before Submit.
  CHECK(result(a, 0) == static_cast<Hresult>(0x8000000Au));  // E_PENDING
  submit(q);
  CHECK(wait(a, 0) == 0);
  CHECK(plain_out == data);
  CHECK(zlib_file_out == data);
  CHECK(std::memcmp(zlib_mem_out.data(), data.data(), data.size()) == 0);

  // A bad stream fails its status entry with ERROR_INVALID_DATA; the next
  // entry, after a good read, is success again.
  std::vector<u8> bad = packed;
  bad[bad.size() - 1] ^= 1;  // the Adler-32
  ds::Request b = m;
  b.source = bad.data();
  enqueue(q, b);
  enqueue_status(q, a, 1);
  enqueue(q, m);
  enqueue_status(q, a, 2);
  submit(q);
  CHECK(wait(a, 1) == ds::kInvalidData);
  CHECK(wait(a, 2) == 0);

  // A source that runs past the file's end: ERROR_HANDLE_EOF.
  enqueue(q, plain(file, data.size() + packed.size() - 10, 100, plain_out.data()));
  enqueue_status(q, a, 3);
  submit(q);
  CHECK(wait(a, 3) == ds::kEndOfFile);
  CHECK(!ds::destination_in_flight(reinterpret_cast<uptr>(plain_out.data()), plain_out.size()));

  // Out-of-range status index: ignored; result of a bad index: E_INVALIDARG.
  enqueue_status(q, a, 99);
  CHECK(result(a, 99) == static_cast<Hresult>(0x80070057u));
  close_queue(q);
  release(q);
  release(a);
  release(file);
}

TEST(dstorage_zlib_file_retry_recovers_only_bounded_exact_file_blocks) {
  void* f = factory();
  const auto dir = test_dir();
  const std::vector<u8> data = {'r', 'e', 'c', 'o', 'v', 'e', 'r'};
  const auto packed = zlib_stored(data);
  const auto path = dir / L"retry-source.bin";
  {
    std::ofstream o(path, std::ios::binary | std::ios::trunc);
    o.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    o.write(reinterpret_cast<const char*>(packed.data()), static_cast<std::streamsize>(packed.size()));
  }
  void* file = open_file(f, path);
  REQUIRE(file != nullptr);
  ds::Request request{};
  request.options = ds::kZlib;
  request.source = file;
  request.offset = data.size();
  request.source_size = static_cast<u32>(packed.size());
  request.destination_size = static_cast<u32>(data.size());
  std::vector<u8> out(data.size(), 0xCC);
  CHECK(ds::detail::retry_zlib_file_block_for_tests(request, out, ds::kInvalidData));
  CHECK(out == data);

  std::vector<u8> unchanged(data.size(), 0xCC);
  request.destination_size -= 1;
  CHECK(!ds::detail::retry_zlib_file_block_for_tests(request, unchanged, ds::kInvalidData));
  CHECK(unchanged == std::vector<u8>(data.size(), 0xCC));
  request.destination_size = static_cast<u32>(data.size());
  request.options |= ds::kMemorySource;
  CHECK(!ds::detail::retry_zlib_file_block_for_tests(request, unchanged, ds::kInvalidData));
  request.options = ds::kZlib;
  CHECK(!ds::detail::retry_zlib_file_block_for_tests(request, unchanged, larp::hle::xgameruntime::kOk));
  release(file);
  release(f);
}

TEST(dstorage_zero_read_diagnostic_is_opt_in_file_only_and_bounded) {
  ds::Request request{};
  request.options = ds::kZlib;
  request.source = reinterpret_cast<void*>(1);
  const std::array<u8, 4> zero{};
  const std::array<u8, 4> nonzero{0, 0, 1, 0};
  CHECK(ds::detail::all_zero_zlib_file_source_for_tests(request, zero, true));
  CHECK(!ds::detail::all_zero_zlib_file_source_for_tests(request, zero, false));
  CHECK(!ds::detail::all_zero_zlib_file_source_for_tests(request, nonzero, true));
  CHECK(!ds::detail::all_zero_zlib_file_source_for_tests(request, {}, true));
  request.options |= ds::kMemorySource;
  CHECK(!ds::detail::all_zero_zlib_file_source_for_tests(request, zero, true));
  request.options = ds::kBcpack;
  CHECK(!ds::detail::all_zero_zlib_file_source_for_tests(request, zero, true));
  request.options = ds::kZlib;
  std::vector<u8> oversized((1u << 20) + 1, 0);
  CHECK(!ds::detail::all_zero_zlib_file_source_for_tests(request, oversized, true));
}

TEST(dstorage_unsupported_requests_fail_and_close_drops_unsubmitted) {
  void* f = factory();
  void* q = make_queue(f, 8, 1);
  void* a = status_array(f, 2);
  u8 dst[16] = {};
  ds::Request page{};
  page.options = ds::kPageDestination | ds::kMemorySource;
  page.source = dst;
  page.source_size = 4;
  page.destination = dst;
  page.destination_size = 4;
  enqueue(q, page);
  enqueue_status(q, a, 0);
  ds::Request odd = page;
  odd.options = ds::kMemorySource | (u64{1} << 5);  // a further transform
  enqueue(q, odd);
  enqueue_status(q, a, 1);
  submit(q);
  CHECK(wait(a, 0) == static_cast<Hresult>(0x80004001u));  // E_NOTIMPL
  CHECK(wait(a, 1) == static_cast<Hresult>(0x80004001u));
  // Not submitted, then closed: the entry stays pending and the array's
  // reference is given back (release reaches 0 below without a crash).
  ds::Request ok = page;
  ok.options = ds::kMemorySource;
  enqueue(q, ok);
  void* a2 = status_array(f, 1);
  enqueue_status(q, a2, 0);
  close_queue(q);
  CHECK(result(a2, 0) == static_cast<Hresult>(0x8000000Au));
  release(q);
  release(a);
  CHECK(release(a2) == 0);
}

namespace {

// RedactedMule's #233 repro: either test can be the first user of this
// process's store. Check the real off -> open transition exactly once. The
// runner supplies a fresh work directory and the two tests use distinct keys.
struct ProcessStore {
  const std::filesystem::path dir = test_dir() / L"store";
  bool ready = false;

  ProcessStore() {
    namespace st = ds::store;
    const st::FileId id{};
    ds::Request probe{};
    probe.options = u64{7} << 1;  // BCPack, independent of the zlib-only switch.
    REQUIRE(!st::Wanted::of(probe, &id));
    std::error_code ec;
    const bool created = std::filesystem::create_directory(dir, ec);
    REQUIRE(created);
    st::open(dir);
    REQUIRE(st::detail::wait_idle(5000));
    REQUIRE(st::Wanted::of(probe, &id).has_value());
    ready = true;
  }
};

const ProcessStore& process_store() {
  static const ProcessStore store;
  return store;
}

}  // namespace

TEST(dstorage_store_keys_and_round_trip) {
  namespace st = ds::store;
  const auto& store = process_store();
  REQUIRE(store.ready);
  const auto& dir = store.dir;
  // FNV-1a and the key's layout, as the Rust's.
  CHECK(st::detail::fnv({}) == 0xcbf2'9ce4'8422'2325ull);
  const u8 a = 'a';
  CHECK(st::detail::fnv(std::span<const u8>(&a, 1)) == 0xaf63'dc4c'8601'ec8cull);
  st::FileId id;
  id.path = "x:\\data\\pack.bin";
  id.path_hash = 1;
  id.size = 2;
  id.time = 3;
  ds::Request r{};
  r.options = ds::kZlib | (u64{7} << 1);
  r.offset = 4;
  r.source_size = 5;
  r.intermediate_size = 6;
  r.destination_size = 7;
  const auto key = st::detail::key_of(id, r);
  u64 w[4];
  u32 sm[4];
  std::memcpy(w, key.data(), 32);
  std::memcpy(sm, key.data() + 32, 16);
  CHECK(w[0] == 1 && w[1] == 2 && w[2] == 3 && w[3] == 4);
  CHECK(sm[0] == 5 && sm[1] == 6 && sm[2] == 7 && sm[3] == (ds::kZlib | (u64{7} << 1)));
  r.options = u64{7} << 1;  // no zlib: no intermediate size in the key
  std::memcpy(sm, st::detail::key_of(id, r).data() + 32, 16);
  CHECK(sm[1] == 0);
  CHECK(st::detail::identity() == st::detail::identity());

  // The open store accepts a BCPack request from a known file. It rejects
  // a memory source, an unknown file and a plain read.
  CHECK(st::Wanted::of(r, &id).has_value());
  CHECK(!st::Wanted::of(r, nullptr));
  ds::Request mem = r;
  mem.options |= ds::kMemorySource;
  CHECK(!st::Wanted::of(mem, &id));
  ds::Request raw = r;
  raw.options = 0;
  CHECK(!st::Wanted::of(raw, &id));

  // keep / put / get: the bytes come back, checked.
  const auto bytes = pattern(70'000, 3);
  const auto wanted = st::Wanted::of(r, &id);
  REQUIRE(wanted.has_value());
  CHECK(!wanted->get());  // not stored yet
  auto kept = wanted->keep(bytes);
  REQUIRE(kept.has_value());
  wanted->put(std::move(*kept));
  REQUIRE(st::detail::wait_idle(5000));
  const auto stored = wanted->get();
  REQUIRE(stored.has_value());
  CHECK(std::ranges::equal(stored->bytes(), bytes));
  // The same key again is a duplicate: still one entry, same bytes.
  auto again = wanted->keep(bytes);
  REQUIRE(again.has_value());
  wanted->put(std::move(*again));
  REQUIRE(st::detail::wait_idle(5000));
  CHECK(wanted->get().has_value());
  // The files carry the store's magic.
  std::ifstream data(dir / L"data-cpp.bin", std::ios::binary);
  char magic[13] = {};
  data.read(magic, 13);
  CHECK(std::string_view(magic, 13) == "larp dstorage");
}

// ---- a handle of its own for each read (LARP_DSTORAGE_WORKER_HANDLES) and
// zlib-only results in the store (LARP_DSTORAGE_STORE_ZLIB)

#include "larp/hle/perf_switch.h"

namespace {

struct ForcedSwitch {
  larp::hle::perfsw::Switch& s;
  ForcedSwitch(larp::hle::perfsw::Switch& which, bool on) : s(which) { s.force(on); }
  ~ForcedSwitch() { s.force(std::nullopt); }
};

std::filesystem::path write_pattern(const wchar_t* name, const std::vector<u8>& data) {
  const auto path = test_dir() / name;
  std::ofstream o(path, std::ios::binary | std::ios::trunc);
  o.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
  return path;
}

// `threads` readers over `file` at once, each its own offsets: whether every
// read gave the file's bytes.
bool read_everywhere(void* file, const std::vector<u8>& data, int threads) {
  std::atomic<int> wrong{0};
  std::vector<std::thread> pool;
  for (int t = 0; t < threads; ++t) {
    pool.emplace_back([&, t] {
      std::vector<u8> out(48 * 1024);
      u32 seed = 1000 + static_cast<u32>(t);
      for (int k = 0; k < 150; ++k) {
        seed = seed * 1'664'525u + 1'013'904'223u;
        const usize size = 1 + (seed >> 8) % out.size();
        const usize offset = (seed >> 3) % (data.size() - size);
        if (ds::detail::read_for_tests(file, offset, std::span<u8>(out.data(), size)) != 0 ||
            std::memcmp(out.data(), data.data() + offset, size) != 0)
          wrong.fetch_add(1);
      }
    });
  }
  for (std::thread& t : pool) t.join();
  return wrong.load() == 0;
}

}  // namespace

TEST(dstorage_reads_take_a_handle_of_their_own_only_where_the_drive_does_not_seek) {
  const auto data = pattern(3 * 1024 * 1024 + 123, 21);
  const auto path = write_pattern(L"handles.bin", data);
  {
    // The old path, by the switch: one handle, whatever the drive.
    const ForcedSwitch off(larp::hle::perfsw::dstorage_worker_handles, false);
    void* file = ds::detail::open_file_for_tests(path, false);
    REQUIRE(file != nullptr);
    CHECK(!ds::detail::side_by_side_for_tests(file));
    CHECK(read_everywhere(file, data, 6));
    CHECK(ds::detail::readers_for_tests(file) == 0);
    ds::detail::release_file_for_tests(file);
  }
  const ForcedSwitch on(larp::hle::perfsw::dstorage_worker_handles, true);
  // A drive that seeks, and one nothing is known of: the old path.
  for (const std::optional<bool> seeks : {std::optional<bool>(true), std::optional<bool>()}) {
    void* file = ds::detail::open_file_for_tests(path, seeks);
    REQUIRE(file != nullptr);
    CHECK(!ds::detail::side_by_side_for_tests(file));
    CHECK(read_everywhere(file, data, 4));
    CHECK(ds::detail::readers_for_tests(file) == 0);
    ds::detail::release_file_for_tests(file);
  }
  // A drive known not to seek: the same bytes (the oracle is the file), from
  // handles of the reads' own, kept for the next read and no more of them
  // than there were readers at once.
  {
    void* file = ds::detail::open_file_for_tests(path, false);
    REQUIRE(file != nullptr);
    CHECK(ds::detail::side_by_side_for_tests(file));
    std::vector<u8> first(4096);
    CHECK(ds::detail::read_for_tests(file, 77, first) == 0);
    CHECK(std::memcmp(first.data(), data.data() + 77, first.size()) == 0);
    CHECK(ds::detail::readers_for_tests(file) == 1);
    CHECK(read_everywhere(file, data, 6));
    const usize handles = ds::detail::readers_for_tests(file);
    CHECK(handles >= 1 && handles <= 6);
    CHECK(read_everywhere(file, data, 6));
    CHECK(ds::detail::readers_for_tests(file) <= 6);
    // Past the end is still the end.
    std::vector<u8> past(100);
    CHECK(ds::detail::read_for_tests(file, data.size() - 10, past) == ds::kEndOfFile);
    ds::detail::release_file_for_tests(file);
  }
  // A file that cannot be opened again (not shared for reading): the reads
  // go through the one handle and still give the bytes.
  {
    void* file = ds::detail::open_file_for_tests(path, false, false);
    REQUIRE(file != nullptr);
    CHECK(read_everywhere(file, data, 4));
    CHECK(!ds::detail::side_by_side_for_tests(file));
    CHECK(ds::detail::readers_for_tests(file) == 0);
    ds::detail::release_file_for_tests(file);
  }
  // As the title opens it: whatever this drive is, the bytes are the file's,
  // and the drive's answer decides the path.
  {
    void* file = ds::detail::open_file_as_the_title_for_tests(path);
    REQUIRE(file != nullptr);
    const std::optional<bool> seeks = ds::detail::seek_penalty_for_tests(path);
    CHECK(ds::detail::side_by_side_for_tests(file) == (seeks == false));
    CHECK(read_everywhere(file, data, 6));
    ds::detail::release_file_for_tests(file);
  }
  // The handles are closed with the file: it can be removed.
  std::error_code ec;
  CHECK(std::filesystem::remove(path, ec));
}

// zlib-only requests: with the switch off they are inflated every time and
// the store is not touched (the old path); with it on the result is kept,
// the next read is the store's, and the bytes are the same three times.
TEST(dstorage_zlib_only_results_are_kept_only_when_asked_and_are_the_same_bytes) {
  namespace st = ds::store;
  const auto& store = process_store();
  REQUIRE(store.ready);
  const auto& dir = store.dir;
  // The rule alone.
  using st::detail::Interest;
  using st::detail::wanted_in;
  CHECK(wanted_in(true, ds::kZlib, true, false) == Interest::None);
  CHECK(wanted_in(true, ds::kZlib, true, true) == Interest::Wanted);
  CHECK(wanted_in(false, ds::kZlib, true, true) == Interest::None);
  CHECK(wanted_in(true, ds::kZlib | ds::kMemorySource, true, true) == Interest::MemorySource);
  CHECK(wanted_in(true, ds::kZlib, false, true) == Interest::UnknownFile);
  CHECK(wanted_in(true, 0, true, true) == Interest::None);
  for (const bool zlib_too : {false, true}) {
    CHECK(wanted_in(true, ds::kBcpack, true, zlib_too) == Interest::Wanted);
    CHECK(wanted_in(true, ds::kBcpack | ds::kZlib, true, zlib_too) == Interest::Wanted);
  }

  void* f = factory();
  // A file of this run's own (its identity is its path, size and time).
  const auto data = pattern(400'000 + GetTickCount() % 1000, GetCurrentProcessId());
  const auto packed = zlib_stored(data);
  const auto path = write_pattern(L"zlib-only.bin", packed);
  void* file = open_file(f, path);
  void* q = make_queue(f, 16);
  void* a = status_array(f, 4);
  ds::Request z = plain(file, 0, static_cast<u32>(packed.size()), nullptr);
  z.options = ds::kZlib;
  z.destination_size = static_cast<u32>(data.size());
  const auto read = [&](u32 index) {
    std::vector<u8> out(data.size(), 0xEE);
    ds::Request r = z;
    r.destination = out.data();
    enqueue(q, r);
    enqueue_status(q, a, index);
    submit(q);
    CHECK(wait(a, index) == 0);
    CHECK(st::detail::wait_idle(5000));
    return out;
  };
  const auto store_bytes = [&] {
    std::error_code e;
    const auto n = std::filesystem::file_size(dir / L"data-cpp.bin", e);
    return e ? std::uintmax_t{0} : n;
  };
  const auto before = store_bytes();
  std::vector<u8> off_bytes;
  {
    const ForcedSwitch off(larp::hle::perfsw::dstorage_store_zlib, false);
    off_bytes = read(0);
    CHECK(store_bytes() == before);
  }
  CHECK(off_bytes == data);
  {
    const ForcedSwitch on(larp::hle::perfsw::dstorage_store_zlib, true);
    const std::vector<u8> first = read(1);  // inflated, then kept
    const auto kept = store_bytes();
    CHECK(kept >= before + data.size());
    const std::vector<u8> second = read(2);  // the store's
    CHECK(store_bytes() == kept);
    CHECK(first == off_bytes);
    CHECK(second == off_bytes);
  }
  {
    // Off again: the stored result is not used and nothing is added.
    const ForcedSwitch off(larp::hle::perfsw::dstorage_store_zlib, false);
    const auto kept = store_bytes();
    CHECK(read(3) == off_bytes);
    CHECK(store_bytes() == kept);
  }
  close_queue(q);
  release(q);
  release(a);
  release(file);
}
