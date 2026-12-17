// rt.rs's Ready (gpu/rt_ready.h): constants, the HLSL texts, barriers, buffers, passes, the pool's passes and the
// empty top level over stand-in calls (the tables and the pool are put back after).
#include "larp/gpu/rt_ready.h"

#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <vector>

#include "check.h"
#include "larp/gpu/rt_show.h"

using namespace larp;
namespace rt = larp::gpu::rt;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

u64 g_next = 1;
std::vector<std::string> g_seen;
rt::HostRef obj() { return rt::HostRef(reinterpret_cast<void*>(static_cast<usize>(g_next++ << 4)), [](void*) {}); }
u64 id(const rt::HostRef& r) { return reinterpret_cast<usize>(r.get()) >> 4; }

rt::ReadyCalls stand_ins() {
  rt::ReadyCalls c;
  c.host_device = [] { return obj(); };
  c.heaps_buffer = [](const rt::HostRef&, u64 size, u32) { return size > (u64{1} << 30) ? nullptr : obj(); };
  c.committed = [](const rt::HostRef&, u64 width, u32) -> std::expected<rt::HostRef, std::string> {
    if (width > (u64{1} << 40)) return std::unexpected(std::string("no memory"));
    return obj();
  };
  c.compile = [](std::string_view source) {
    rt::Compiled k;
    k.failed = source.empty();
    if (!k.failed) k.code = obj();
    return k;
  };
  c.root_signature = [](const rt::HostRef&, std::span<const rt::RootParam> ps) -> rt::HostRef {
    g_seen.push_back(std::to_string(ps.size()));
    return obj();
  };
  c.pipeline = [](const rt::HostRef&, const rt::HostRef&, const rt::HostRef&) -> std::expected<rt::HostRef, std::string> {
    return obj();
  };
  c.prebuild = [](const rt::HostRef&, const rt::Inputs& in, rt::PrebuildInfo& info) {
    info.result = in.type == 0 ? 1000 : 0;
    info.scratch = 10;
  };
  c.new_list = [] { return obj(); };
  c.list4 = [](const rt::HostRef&) { return obj(); };
  c.build = [](const rt::HostRef&, const rt::BuildDesc& d) {
    g_seen.push_back("build " + std::to_string(d.dest) + " " + std::to_string(d.scratch));
  };
  c.execute = [](const rt::HostRef&) { g_seen.push_back("execute"); };
  return c;
}

}  // namespace

TEST(gpu_rt_ready_constants_and_texts) {
  static_assert(rt::kCountDwords == 4372 && rt::kCountsDwords == 8516 && rt::kPositionCountsAt == 8500);
  static_assert(rt::kCountsBytes == 34064 && shader::emit::sites::kRtCounts * sizeof(u32) == 1024);
  CK(rt::decoded_indices(0) == 0 && rt::decoded_indices(1) == 256 && rt::decoded_indices(42) == 256 &&
     rt::decoded_indices(43) == 512);
  const std::string_view texts[] = {rt::kDecode, rt::kPositions, rt::kInstances, rt::kTriangles, rt::kCopy};
  const usize sizes[] = {1920, 970, 1719, 3653, 521};
  for (usize k = 0; k < 5; ++k) {
    CK(texts[k].size() == sizes[k]);
    CK(texts[k].starts_with("\ncbuffer C : register(b0)") && texts[k].ends_with("}\n"));
    CK(texts[k].find("[numthreads(64, 1, 1)]") != std::string_view::npos);
  }
  // Upstream larp #2004: quantised positions map NaN, +/-Inf or |coord| > 1e10 to quiet NaN for DXR.
  CK(rt::kPositions.contains("0x7FFFFFFFu") && rt::kPositions.contains("0x501502F9u") &&
     rt::kPositions.contains("uint3(0x7FC00000u, 0x7FC00000u, 0x7FC00000u)") &&
     rt::kPositions.contains("outb.Store3(12u * v, u);"));
  const rt::Barrier all = rt::uav_barrier();
  CK(all.type == rt::kBarrierUav && all.flags == 0 && all.resource == nullptr);
  const rt::HostRef r = obj();
  CK(rt::uav_barrier_for(r).resource == r.get());
}

TEST(gpu_rt_ready_instance_counter_compiler_fallback) {
  const auto saved = rt::ready_calls();
  auto calls = stand_ins();
  static rt::Compiled (*compiler)(std::string_view) = nullptr;
  calls.compile = [](std::string_view source) { return rt::detail::compile_compatible(source, compiler); };
  const auto instances = [] { return rt::pass(obj(), "instances", rt::kInstances, rt::kInstancesRoot); };
  const auto reject = [](std::string_view source) {
    g_seen.emplace_back(source);
    rt::Compiled r;
    r.failed = true;
    r.errors = source == rt::kInstances ? "original error" : "other error";
    return r;
  };
  calls.said_compile = [](const char*, const std::string& error) { g_seen.push_back(error); };

  // A compiler accepting the original sees just that source. The root signature has seven parameters.
  g_seen.clear();
  compiler = [](std::string_view source) {
    g_seen.emplace_back(source);
    return stand_ins().compile(source);
  };
  rt::set_ready_calls(calls);
  CK(instances().has_value());
  CK(g_seen.size() == 2 && g_seen[0] == rt::kInstances && g_seen[1] == "7");

  // Reject the raw atomic, but accept the indexed form. Only the miss counter has a different view.
  g_seen.clear();
  compiler = [](std::string_view source) {
    g_seen.emplace_back(source);
    return stand_ins().compile(source == rt::kInstances ? std::string_view() : source);
  };
  rt::set_ready_calls(calls);
  CK(instances().has_value());
  CK(g_seen.size() == 3 && g_seen[0] == rt::kInstances && g_seen[2] == "7");
  if (g_seen.size() == 3) {
    const std::string_view retry = g_seen[1];
    CK(retry.contains("RWStructuredBuffer<uint> misses : register(u1);"));
    CK(retry.contains("InterlockedAdd(misses[0], 1u, was);") && !retry.contains("misses.InterlockedAdd"));
    CK(retry.contains("RWByteAddressBuffer outb : register(u0);"));
    CK(retry.contains("RWByteAddressBuffer arrayb : register(u2);"));
    // Also compile the alternate source on the host when its HLSL compiler is available.
    const auto native = rt::real_ready_calls();
    if (native.compile && native.compile(rt::kCopy).code) {
      const auto indexed = native.compile(retry);
      CK(!indexed.failed && indexed.code);
    }
  }

  // A second rejection reports the first failure. Other passes get no retry.
  g_seen.clear();
  compiler = reject;
  rt::set_ready_calls(calls);
  CK(!instances());
  CK(g_seen.size() == 3 && g_seen[0] == rt::kInstances && g_seen[2] == "original error");
  g_seen.clear();
  CK(!rt::pass(obj(), "copy", rt::kCopy, rt::kCopyRoot));
  CK(g_seen.size() == 2 && g_seen[0] == rt::kCopy && g_seen[1] == "other error");
  rt::set_ready_calls(saved);
  compiler = nullptr;
}

TEST(gpu_rt_ready_buffers_passes_empty) {
  const rt::ReadyCalls saved = rt::ready_calls();
  const rt::PoolCalls saved_pool = rt::pool_calls();
  rt::set_ready_calls(stand_ins());
  rt::PoolCalls p;
  p.gpu = [](const rt::HostRef& b) { return id(b) << 26; };
  rt::set_pool_calls(p);
  g_seen.clear();
  CK(rt::buffer(100, rt::kStateUnordered, "a") != nullptr);
  CK(rt::buffer(u64{1} << 41, rt::kStateUnordered, "b") == nullptr);
  const u64 before = rt::c(rt::kCNoMemory).load();
  CK(rt::buffer(u64{1} << 41, rt::kStateUnordered, "c") == nullptr && rt::c(rt::kCNoMemory).load() == before + 1);
  const std::optional<rt::Pass> ps = rt::pass(obj(), "t", rt::kTriangles, rt::kTrianglesRoot);
  CK(ps.has_value() && g_seen.back() == "5");
  CK(!rt::pass(obj(), "t", std::string_view(), rt::kCopyRoot).has_value());
  const rt::HostRef empty = rt::make_empty(obj());
  CK(empty != nullptr && g_seen.back() == "execute");
  CK(g_seen[g_seen.size() - 2].starts_with("build " + std::to_string(id(empty) << 26) + " "));
  // No sparse: the pool is made whole (a buffer) and set.
  const std::optional<rt::Copies> copies = rt::make_copies(obj(), u64{1} << 20);
  CK(copies.has_value() && copies->gpu == id(copies->pool) << 26);
  CK(rt::with_pool([](const rt::Pool* pool) { return pool != nullptr && pool->size == (u64{1} << 20); }));
  rt::set_pool(std::nullopt);
  CK(rt::ready() == nullptr && rt::made() == nullptr);  // hooked null: not made
  rt::set_ready_calls(saved);
  rt::set_pool_calls(saved_pool);
}

TEST(gpu_rt_ready_counts_placement_and_fallback) {
  const auto saved = rt::ready_calls();
  const auto saved_pool = rt::pool_calls();
  const auto saved_map = rt::map_calls();
  const u64 saved_tier = rt::tier().load();
  std::optional<rt::Pool> previous;
  {
    const std::scoped_lock held(rt::pool_lock());
    previous.swap(rt::pool_now());
  }

  static std::array<u8, rt::kCountsBytes + 2> bytes;
  static std::weak_ptr<void> card, shared;
  static std::optional<bool> reported;
  static const rt::Ready* visible;
  static u64 address, width;
  static int card_asks, shared_asks;
  address = 0x1'0020'0000;
  width = rt::kCountsBytes;
  rt::MapCalls m;
  m.made = [] { return visible; };
  rt::set_map_calls(m);
  rt::PoolCalls p;
  p.width = [](const rt::HostRef&) { return width; };
  p.gpu = [](const rt::HostRef& b) -> u64 {
    if (b == card.lock()) return address;
    if (b == shared.lock()) return 0x2'0030'0000;
    return id(b) << 26;
  };
  auto c = stand_ins();
  c.raytracing_tier = [](const rt::HostRef&) -> std::optional<i32> { return rt::kTier11; };
  c.device5 = [](const rt::HostRef&) { return obj(); };
  c.said_card_counts = [](bool ok) { reported = ok; };
  c.card_buffer = [](u64 size) -> rt::ReadyCalls::MappedUav {
    ++card_asks;
    CK(size == rt::kCountsBytes);
    auto b = obj();
    card = b;
    return std::pair{b, bytes.data() + 1};
  };
  c.shared_buffer = [](u64 size) -> rt::ReadyCalls::MappedUav {
    ++shared_asks;
    CK(size == rt::kCountsBytes && card.expired() && bytes[1] == 0xab);
    auto b = obj();
    shared = b;
    return std::pair{b, bytes.data() + 1};
  };
  // The opt-in is ignored when diagnostics need a readable mapping.
  const auto check = [&](std::optional<bool> expected, bool succeeds = true) {
    if (shader::emit::sites::counted()) expected.reset();
    bytes.fill(0xab);
    reported.reset();
    card_asks = shared_asks = 0;
    rt::set_ready_calls(c);
    rt::set_pool_calls(p);
    auto ready = rt::make_ready();
    CK(reported == expected && ready.has_value() == succeeds);
    const bool on_card = expected.value_or(false);
    CK(card_asks == (expected.has_value() && c.card_buffer ? 1 : 0));
    CK(shared_asks == (!on_card && c.shared_buffer ? 1 : 0));
    CK(bytes.front() == 0xab && bytes.back() == 0xab);
    if (ready) {
      CK(std::all_of(bytes.begin() + 1, bytes.end() - 1, [](u8 b) { return b == 0; }));
      CK(ready->counts == (on_card ? card : shared).lock());
      visible = &*ready;
      CK(rt::counters() == (on_card ? address : 0x2'0030'0000));
      CK(rt::uav_barrier_for(ready->counts).resource == ready->counts.get());
      visible = nullptr;
    }
    ready.reset();
    CK(card.expired() && shared.expired() && !rt::counters());
  };
  check(std::nullopt);
  c.counts_on_card = [] { return false; };
  check(std::nullopt);
  c.counts_on_card = [] { return true; };
  check(true);
  for (const u64 invalid : {u64{0}, u64{0x1004}, ~u64{15}}) {
    address = invalid;
    check(false);
  }
  address = 0x1'0020'0000;
  --width;
  check(false);
  ++width;
  const auto get_width = p.width;
  p.width = nullptr;
  check(false);
  p.width = get_width;
  const auto get_gpu = p.gpu;
  p.gpu = nullptr;
  check(false, false);
  p.gpu = get_gpu;
  const auto new_list = c.new_list;
  c.new_list = nullptr;  // Empty top level fails after initialization. Release the selected mapping.
  check(true, false);
  c.new_list = new_list;
  c.card_buffer = nullptr;
  check(false);
  c.card_buffer = [](u64) -> rt::ReadyCalls::MappedUav {
    ++card_asks;
    return std::nullopt;
  };
  check(false);
  c.card_buffer = [](u64) -> rt::ReadyCalls::MappedUav {
    ++card_asks;
    auto b = obj();
    card = b;
    return std::pair{b, static_cast<u8*>(nullptr)};
  };
  check(false);
  c.card_buffer = [](u64) -> rt::ReadyCalls::MappedUav {
    ++card_asks;
    return std::pair{rt::HostRef{}, bytes.data() + 1};
  };
  check(false);
  c.shared_buffer = nullptr;
  check(false, false);

  rt::set_pool(std::move(previous));
  rt::tier().store(saved_tier);
  rt::set_map_calls(saved_map);
  rt::set_pool_calls(saved_pool);
  rt::set_ready_calls(saved);
}
