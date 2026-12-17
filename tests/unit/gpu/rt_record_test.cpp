// rt.rs's recording of host structure builds (gpu/rt_record.h, rt-7): ARRAYS and arrays_end, instance_array (one
// array per name, a larger build's new one counted, the record ended without room), transition barriers, post_build
// (none without a host, counted without memory, zeroed), record_jobs doing nothing without a List4, write_copies'
// constants, and install_record() filling only its entries. On stand-ins; every table and the map are put back. The
// refdiff mode gpu-rt-record runs these against the Rust's lines.
#include "larp/gpu/rt_record.h"

#include <array>
#include <cstring>
#include <string>
#include <vector>

#include "check.h"

using namespace larp;
namespace rt = larp::gpu::rt;
namespace ls = larp::gpu::list;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

rt::HostRef res(u64 id) { return rt::HostRef(std::shared_ptr<void>(), reinterpret_cast<void*>(id)); }

bool g_room = true;
u64 g_next_at = 0;
std::vector<std::vector<u32>> g_constants;
std::vector<u64> g_uavs;

rt::JobCalls job_stand_ins() {
  rt::JobCalls c;
  c.allocate = [](u64 len, u64 triangles, bool array) -> std::shared_ptr<rt::Range> {
    if (!g_room) return nullptr;
    const u64 at = g_next_at;
    g_next_at += 0x1000;
    return std::make_shared<rt::Range>(at, len, triangles, array);
  };
  c.constants = [](const ls::HostList*, u32, std::span<const u32> v, u32) {
    g_constants.emplace_back(v.begin(), v.end());
  };
  c.root_uav = [](const ls::HostList*, u32, u64 gpu) { g_uavs.push_back(gpu); };
  return c;
}

void clear_arrays() {
  const std::scoped_lock held(rt::arrays_lock());
  rt::arrays_now().clear();
}

}  // namespace

TEST(gpu_rt_record_arrays_end_takes_the_names_in_range) {
  clear_arrays();
  {
    const std::scoped_lock held(rt::arrays_lock());
    for (const u64 at : {0x100, 0x200, 0x300}) rt::arrays_now()[at] = std::make_shared<rt::Range>(at, 16, 0, true);
  }
  rt::arrays_end(0x200, 0x100);
  {
    const std::scoped_lock held(rt::arrays_lock());
    CK(rt::arrays_now().size() == 2 && rt::arrays_now().count(0x200) == 0);
  }
  // A length of 0 takes the one name at `at`.
  rt::arrays_end(0x100, 0);
  {
    const std::scoped_lock held(rt::arrays_lock());
    CK(rt::arrays_now().size() == 1 && rt::arrays_now().count(0x300) == 1);
  }
  clear_arrays();
}

TEST(gpu_rt_record_instance_array_one_a_name) {
  const rt::JobCalls saved_jobs = rt::job_calls();
  const rt::RecordCalls saved_record = rt::record_calls();
  rt::set_job_calls(job_stand_ins());
  rt::RecordCalls r;
  r.range_given = [](u64) -> std::optional<u64> { return 0x400; };
  rt::set_record_calls(r);
  clear_arrays();
  {
    rt::TopAsks& asks = rt::top_asks();
    const std::scoped_lock held(asks.lock);
    asks.by_size.clear();
    asks.by_size[0x400] = 5;
    asks.by_size[0x800] = 50;
  }
  g_room = true;
  rt::Job job;
  job.top = true;
  job.dest = 0x5000;
  job.count = 2;
  // The largest count asked for a size that fits the range given: 5 instances.
  const std::shared_ptr<rt::Range> a = rt::instance_array(job);
  CK(a != nullptr && a->len() == 20 && a->array());
  // Again: the same array; a larger build gets a new one (counted).
  CK(rt::instance_array(job) == a);
  const u64 moved = rt::pos(rt::kXArraysMoved).load();
  job.count = 9;
  const std::shared_ptr<rt::Range> b = rt::instance_array(job);
  CK(b != nullptr && b != a && b->len() == 36 && rt::pos(rt::kXArraysMoved).load() == moved + 1);
  // No room: none.
  g_room = false;
  job.dest = 0x6000;
  CK(rt::instance_array(job) == nullptr);
  g_room = true;
  clear_arrays();
  {
    rt::TopAsks& asks = rt::top_asks();
    const std::scoped_lock held(asks.lock);
    asks.by_size.clear();
  }
  rt::set_job_calls(saved_jobs);
  rt::set_record_calls(saved_record);
}

TEST(gpu_rt_record_transition_barrier) {
  const rt::Barrier b = rt::transition_barrier(res(7), rt::kStateUnorderedAccess, rt::kStateCopySource);
  CK(b.type == rt::kBarrierTransition && b.resource == reinterpret_cast<void*>(7));
  CK(rt::transition_states(b) == std::pair<u32, u32>(rt::kStateUnorderedAccess, rt::kStateCopySource));
  CK(static_cast<u32>(b.rest[0]) == rt::kAllSubresources);
}

TEST(gpu_rt_record_post_build) {
  const rt::RecordCalls saved = rt::record_calls();
  static std::array<u64, 4> data{1, 2, 3, 4};
  rt::RecordCalls r;
  // No host: none, not counted.
  const u64 no_memory = rt::c(rt::kCNoMemory).load();
  rt::set_record_calls(r);
  CK(rt::post_build(4) == nullptr && rt::c(rt::kCNoMemory).load() == no_memory);
  // No memory: counted.
  r.has_host = [] { return true; };
  r.shared_scratch = [](u64) -> std::optional<std::pair<rt::HostRef, u8*>> { return std::nullopt; };
  rt::set_record_calls(r);
  CK(rt::post_build(4) == nullptr && rt::c(rt::kCNoMemory).load() == no_memory + 1);
  // Made: zeroed.
  r.shared_scratch = [](u64 size) -> std::optional<std::pair<rt::HostRef, u8*>> {
    if (size != 24) return std::nullopt;
    return std::pair<rt::HostRef, u8*>(res(9), reinterpret_cast<u8*>(data.data()));
  };
  rt::set_record_calls(r);
  const std::shared_ptr<rt::PostBuild> p = rt::post_build(3);
  CK(p != nullptr && p->resource.get() == reinterpret_cast<void*>(9));
  CK(data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 4);
  rt::set_record_calls(saved);
}

TEST(gpu_rt_record_nothing_without_a_list4) {
  const rt::JobCalls saved = rt::job_calls();
  rt::JobCalls j;
  j.list4 = [](const ls::HostList*) -> void* { return nullptr; };
  rt::set_job_calls(j);
  std::vector<rt::Job> jobs(1);
  CK(!rt::record_jobs(rt::Ready{}, nullptr, std::move(jobs), false));
  rt::set_job_calls(saved);
}

TEST(gpu_rt_record_write_copies_constants) {
  const rt::JobCalls saved = rt::job_calls();
  rt::set_job_calls(job_stand_ins());
  g_constants.clear();
  g_uavs.clear();
  rt::Job job;
  rt::GeometryDesc g;
  g.vertex_format = 6;
  g.vertex_stride = 12;
  g.vertex_count = 9;
  g.vertex_start = 0x10004;
  g.index_format = 0;
  job.geometries.push_back(g);
  std::vector<rt::Job> jobs;
  jobs.push_back(job);
  rt::Copies copies;
  copies.gpu = 0x40000;
  const std::vector<std::pair<usize, std::shared_ptr<rt::Range>>> writes{
      {0, std::make_shared<rt::Range>(0x100, 64, 3, false)}};
  const u64 written = rt::pos(rt::kXWritten).load();
  rt::write_copies(copies, nullptr, jobs, writes);
  CK(g_constants.size() == 1 && g_constants[0].size() == 16);
  // 3 triangles (no index buffer), first 0, geometry 0 of 1, R32G32B32_FLOAT, stride 12, 9 vertices, the vertices'
  // bias 4, no index (its view the vertices'), no transform, one group of 64.
  const std::vector<u32> want{3, 0, 0, 1, 6, 12, 9, 4, 0, 4, 0, 4, 64, 0, 0, 0};
  CK(g_constants[0] == want);
  CK(g_uavs.size() == 1 && g_uavs[0] == 0x40100);
  CK(rt::pos(rt::kXWritten).load() == written + 1);
  rt::set_job_calls(saved);
}

// Upstream larp #5464.
TEST(gpu_rt_record_an_update_keeps_the_builds_flags_and_geometry) {
  rt::GeometryDesc g;
  g.vertex_format = 6;
  g.vertex_count = 9;
  g.index_format = 57;
  g.index_count = 12;
  const auto of = [](const rt::GeometryDesc& d) { return rt::geometry_signature(false, 1, {&d, 1}); };
  const u64 built = of(g);
  // Other addresses are what an update is for.
  rt::GeometryDesc moved = g;
  moved.vertex_start = 0x1000;
  moved.index_buffer = 0x2000;
  moved.vertex_stride = 24;
  CK(of(moved) == built);
  const auto changed = [&](auto&& change) {
    rt::GeometryDesc d = g;
    change(d);
    return of(d) != built;
  };
  CK(changed([](auto& d) { d.flags = 1; }) && changed([](auto& d) { d.vertex_format = 2; }));
  CK(changed([](auto& d) { d.vertex_count = 10; }) && changed([](auto& d) { d.index_format = 42; }));
  CK(changed([](auto& d) { d.index_count = 15; }) && changed([](auto& d) { d.transform3x4 = 0x3000; }));
  CK(rt::geometry_signature(true, 4, {}) != rt::geometry_signature(true, 5, {}));

  rt::Structure s;
  s.updatable = true;
  s.build_flags = 0x5;
  s.geometry = built;
  CK(rt::update_compatible(s, false, 0x25, built));
  CK(!rt::update_compatible(s, true, 0x25, built));
  CK(!rt::update_compatible(s, false, 0x29, built));
  CK(!rt::update_compatible(s, false, 0x25, built + 1));
  s.updatable = false;
  CK(!rt::update_compatible(s, false, 0x25, built));
}

TEST(gpu_rt_record_a_structure_of_sanitized_positions_is_never_updated) {
  CK(rt::built_updatable(0x1, false));
  CK(!rt::built_updatable(0x1, true));
  CK(!rt::built_updatable(0, false));
  rt::GeometryDesc g;
  g.vertex_format = 16;
  g.vertex_count = 9;
  g.index_format = 57;
  g.index_count = 12;
  const u64 sig = rt::geometry_signature(false, 1, {&g, 1});
  rt::Structure s;
  s.build_flags = 0x5;
  s.geometry = sig;
  s.updatable = rt::built_updatable(0x5, true);
  CK(!rt::update_compatible(s, false, 0x25, sig));
  s.updatable = rt::built_updatable(0x5, false);
  CK(rt::update_compatible(s, false, 0x25, sig));
}

TEST(gpu_rt_record_builds_wait_only_where_their_bytes_meet) {
  rt::Writing w;
  CK(!w.needs_barrier({0x1000, 0x2000}, {0x10000, 0x11000}));
  CK(!w.needs_barrier({0x2000, 0x3000}, {0x11000, 0x12000}));
  // Scratch that meets: a barrier, and what came before it no longer counts.
  CK(w.needs_barrier({0x1800, 0x2800}, {0x12000, 0x13000}));
  CK(w.scratch.size() == 1 && w.dest.size() == 1);
  CK(!w.needs_barrier({0x1000, 0x1800}, {0x10000, 0x11000}));
  // A destination that meets.
  CK(w.needs_barrier({0x4000, 0x5000}, {0x12800, 0x13800}));
}

namespace {
// What record_jobs told the list, in order: 'b' a UAV barrier alone, 'B' a full build, 'U' an update in place.
std::string g_said;
std::string said_of(std::vector<rt::Job> jobs) {
  g_said.clear();
  (void)rt::record_jobs(rt::Ready{}, nullptr, std::move(jobs), false);
  return g_said;
}
}  // namespace

TEST(gpu_rt_record_updates_of_another_shape_are_built_in_full) {
  const rt::JobCalls jobs_saved = rt::job_calls();
  const rt::RecordCalls record_saved = rt::record_calls();
  std::optional<rt::Map> map_saved;
  rt::with_map([&](std::optional<rt::Map>& m) { map_saved.swap(m); });
  rt::JobCalls j;
  j.list4 = [](const ls::HostList*) -> void* { return &g_said; };
  j.barriers = [](void*, std::span<const rt::Barrier>) { g_said += 'b'; };
  rt::set_job_calls(j);
  rt::RecordCalls r;
  static u64 room;
  room = 0x1000;
  r.build_room = [](u64, const rt::HostRef&) { return room; };
  r.build = [](void*, const rt::BuildDesc& d, const rt::PostbuildDesc*) {
    g_said += (d.inputs.flags & 0x20) != 0 && d.source == d.dest ? 'U' : d.source == 0 ? 'B' : '?';
  };
  rt::set_record_calls(r);

  const auto job = [](u64 dest, u32 flags, u32 vertices, u64 scratch) {
    rt::Job b;
    b.dest = dest;
    b.flags = flags;
    b.count = 1;
    rt::GeometryDesc g;
    g.vertex_format = 6;
    g.vertex_count = vertices;
    b.geometries.push_back(g);
    b.info = {0x1000, 0x100, 0x80};
    b.block = res(7);
    b.scratch = std::pair<u64, u64>{scratch, 0x100};
    return b;
  };
  // Each call: a barrier, its builds, a barrier.
  CK(said_of({job(0x10000, 0x1, 9, 0x100)}) == "bBb");
  CK(said_of({job(0x10000, 0x21, 9, 0x100)}) == "bUb");
  CK(said_of({job(0x10000, 0x21, 9, 0x100)}) == "bUb");
  // Other counts, then other flags, than it was last built with: in full, and updates of that go on.
  CK(said_of({job(0x10000, 0x21, 12, 0x100)}) == "bBb");
  CK(said_of({job(0x10000, 0x21, 12, 0x100)}) == "bUb");
  CK(said_of({job(0x10000, 0x25, 12, 0x100)}) == "bBb");
  // A standing 42,112-byte structure can take an update, but its replacement
  // requiring 64,896 bytes must not touch the adjacent structure.
  room = 42112;
  auto compact = job(0x50000, 1, 9, 0x100);
  compact.info.result = room;
  CK(said_of({compact}) == "bBb");
  auto next = job(0x50000 + room, 1, 9, 0x200);
  CK(said_of({next}) == "bBb");
  auto update = job(0x50000, 0x21, 9, 0x100);
  update.info.result = 64896;
  CK(said_of({update}) == "bUb");
  update.geometries.front().vertex_count = 12;
  const u64 refused = rt::c(rt::kCLarger).load();
  CK(said_of({update}).empty());
  CK(rt::with_map_read([&](const std::optional<rt::Map>& m) {
    return m && !m->contains(compact.dest) && m->contains(next.dest);
  }));
  compact.span = std::pair<rt::Held, u64>{res(8), room - 1};
  CK(said_of({compact}).empty());
  compact.span->second = room + 1;
  --room;
  CK(said_of({compact}).empty());
  ++room;
  CK(said_of({compact}) == "bBb");
  room = 0;
  CK(said_of({next}).empty());
  CK(rt::c(rt::kCLarger).load() == refused + 4);
  room = 0x1000;
  // Two builds of a call apart, on one scratch, and to one place.
  CK(said_of({job(0x20000, 0x1, 9, 0x100), job(0x30000, 0x1, 9, 0x200)}) == "bBBb");
  CK(said_of({job(0x20000, 0x1, 9, 0x100), job(0x30000, 0x1, 9, 0x180)}) == "bBbBb");
  CK(said_of({job(0x20000, 0x1, 9, 0x100), job(0x20000, 0x21, 9, 0x200)}) == "bBbUb");

  rt::with_map([&](std::optional<rt::Map>& m) { map_saved.swap(m); });
  rt::set_record_calls(record_saved);
  rt::set_job_calls(jobs_saved);
}

TEST(gpu_rt_record_quantised_positions_are_never_updated) {
  const rt::JobCalls jobs_saved = rt::job_calls();
  const rt::RecordCalls record_saved = rt::record_calls();
  std::optional<rt::Map> map_saved;
  rt::with_map([&](std::optional<rt::Map>& m) { map_saved.swap(m); });
  rt::JobCalls j;
  j.list4 = [](const ls::HostList*) -> void* { return &g_said; };
  j.barriers = [](void*, std::span<const rt::Barrier>) { g_said += 'b'; };
  rt::set_job_calls(j);
  static std::vector<std::pair<u32, u64>> seen;
  rt::RecordCalls r;
  static u64 room;
  room = 0x1000;
  r.build_room = [](u64, const rt::HostRef&) { return room; };
  r.buffer = [](u64, u32, const char*) { return res(9); };
  r.gpu = [](const rt::HostRef&) { return u64{0x90000}; };
  r.build = [](void*, const rt::BuildDesc& d, const rt::PostbuildDesc*) {
    seen.emplace_back(static_cast<u32>(d.inputs.flags), d.source);
    g_said += (d.inputs.flags & 0x20) != 0 ? 'U' : d.source == 0 ? 'B' : '?';
  };
  rt::set_record_calls(r);
  const auto job = [](u64 dest, u32 flags, bool quantised) {
    rt::Job b;
    b.dest = dest;
    b.flags = flags;
    b.count = 1;
    rt::GeometryDesc g;
    g.vertex_format = 6;
    g.vertex_count = 9;
    g.index_format = 57;
    g.index_count = 12;
    b.geometries.push_back(g);
    if (quantised) b.positions.push_back(rt::Positions{0, {0x1000, 0}, 9, 12});
    b.info = {0x1000, 0x100, 0x80};
    b.block = res(7);
    b.scratch = std::pair<u64, u64>{0x100, 0x100};
    return b;
  };
  const auto build_at = [&](usize at) {
    CK(seen.size() == at + 1 && seen[at].first == 0x1 && seen[at].second == 0);
  };
  seen.clear();
  CK(said_of({job(0x10000, 0x1, false)}) == "bBb");
  build_at(0);
  CK(said_of({job(0x10000, 0x21, true)}) == "bBb");
  build_at(1);
  seen.clear();
  CK(said_of({job(0x20000, 0x1, true)}) == "bBb");
  build_at(0);
  CK(said_of({job(0x20000, 0x21, true)}) == "bBb");
  build_at(1);
  CK(said_of({job(0x20000, 0x21, true)}) == "bBb");
  build_at(2);
  rt::with_map([&](std::optional<rt::Map>& m) { map_saved.swap(m); });
  rt::set_record_calls(record_saved);
  rt::set_job_calls(jobs_saved);
}

TEST(gpu_rt_record_install_fills_its_entries) {
  const rt::JobCalls saved_jobs = rt::job_calls();
  const rt::PoolCalls saved_pool = rt::pool_calls();
  rt::JobCalls j;
  j.scratch = [](const ls::HostList*, u64) -> std::optional<std::pair<u64, u8*>> { return std::nullopt; };
  rt::set_job_calls(j);
  rt::set_pool_calls(rt::PoolCalls{});
  rt::install_record();
  CK(rt::job_calls().record_jobs != nullptr && rt::job_calls().scratch == j.scratch);
  CK(rt::job_calls().find == nullptr && rt::pool_calls().arrays_end != nullptr && rt::pool_calls().end_at == nullptr);
  rt::set_job_calls(saved_jobs);
  rt::set_pool_calls(saved_pool);
}

TEST(gpu_rt_record_scratch_pool_reuses_after_list_reset_and_isolates_inflight) {
  const rt::JobCalls jobs_saved = rt::job_calls();
  const rt::RecordCalls record_saved = rt::record_calls();
  std::optional<rt::Map> map_saved;
  rt::with_map([&](std::optional<rt::Map>& m) { map_saved.swap(m); });

  struct FakeList {
    std::vector<std::shared_ptr<void>> held;
    std::vector<u64> scratch_addrs;
  };
  static std::vector<u64> g_alloc_sizes;
  static u64 g_next_buf_id;
  g_alloc_sizes.clear();
  g_next_buf_id = 1;

  rt::JobCalls j;
  j.list4 = [](const ls::HostList* l) -> void* { return const_cast<ls::HostList*>(l); };
  j.barriers = [](void*, std::span<const rt::Barrier>) {};
  rt::set_job_calls(j);

  rt::RecordCalls r;
  r.buffer = [](u64 size, u32, const char*) -> rt::HostRef {
    g_alloc_sizes.push_back(size);
    return res(0x10000 + g_next_buf_id++);
  };
  r.gpu = [](const rt::HostRef& b) -> u64 { return reinterpret_cast<u64>(b.get()) * 0x1000; };
  r.build_room = [](u64, const rt::HostRef&) { return u64{0x1000}; };
  r.build = [](void* l4, const rt::BuildDesc& d, const rt::PostbuildDesc*) {
    reinterpret_cast<FakeList*>(l4)->scratch_addrs.push_back(d.inputs.flags == 0 ? d.scratch : d.scratch);
  };
  r.hold_scratch = [](const ls::HostList* l, std::shared_ptr<void> token) {
    reinterpret_cast<FakeList*>(const_cast<ls::HostList*>(l))->held.push_back(std::move(token));
  };
  rt::set_record_calls(r);

  const auto make_rehydrate_job = [](u64 dest, u64 scratch_need) {
    rt::Job b;
    b.dest = dest;
    b.flags = 1;
    b.count = 1;
    rt::GeometryDesc g;
    g.vertex_format = 6;
    g.vertex_count = 9;
    b.geometries.push_back(g);
    b.info = {0x1000, scratch_need, 0x80};
    b.block = res(7);
    return b;
  };

  FakeList list1, list2, list3;
  const auto* h1 = reinterpret_cast<const ls::HostList*>(&list1);
  const auto* h2 = reinterpret_cast<const ls::HostList*>(&list2);
  const auto* h3 = reinterpret_cast<const ls::HostList*>(&list3);

  // Concurrent in-flight lists get distinct scratch buffers.
  (void)rt::record_jobs(rt::Ready{}, h1, {make_rehydrate_job(0x10000, 1024)}, true);
  (void)rt::record_jobs(rt::Ready{}, h2, {make_rehydrate_job(0x20000, 1024)}, true);
  REQUIRE(list1.scratch_addrs.size() == 1 && list2.scratch_addrs.size() == 1);
  CK(list1.scratch_addrs[0] != list2.scratch_addrs[0]);
  CK(g_alloc_sizes.size() == 2 && g_alloc_sizes[0] == 65536 && g_alloc_sizes[1] == 65536);

  // Resetting list1 returns its buffer to the pool; list3 reuses it without allocating.
  list1.held.clear();
  (void)rt::record_jobs(rt::Ready{}, h3, {make_rehydrate_job(0x30000, 4096)}, true);
  REQUIRE(list3.scratch_addrs.size() == 1);
  CK(list3.scratch_addrs[0] == list1.scratch_addrs[0]);
  CK(g_alloc_sizes.size() == 2);

  // Larger request allocates next power of two; pool caps at 12 retained entries.
  FakeList list4, list5, list6;
  (void)rt::record_jobs(rt::Ready{}, reinterpret_cast<const ls::HostList*>(&list4),
                        {make_rehydrate_job(0x40000, 100000)}, true);
  (void)rt::record_jobs(rt::Ready{}, reinterpret_cast<const ls::HostList*>(&list5),
                        {make_rehydrate_job(0x50000, 200000)}, true);
  (void)rt::record_jobs(rt::Ready{}, reinterpret_cast<const ls::HostList*>(&list6),
                        {make_rehydrate_job(0x60000, 400000)}, true);
  CK(g_alloc_sizes.size() == 5);
  CK(g_alloc_sizes[2] == 131072 && g_alloc_sizes[3] == 262144 && g_alloc_sizes[4] == 524288);
  list2.held.clear();
  list3.held.clear();
  list4.held.clear();
  list5.held.clear();
  list6.held.clear();

  // All 5 buffers (512K, 256K, 128K, 64K, 64K) are retained within the 12-entry cap.
  // Requesting 512K reuses without allocation.
  const usize allocs_before = g_alloc_sizes.size();
  (void)rt::record_jobs(rt::Ready{}, h1, {make_rehydrate_job(0x10000, 450000)}, true);
  CK(g_alloc_sizes.size() == allocs_before);
  list1.held.clear();

  rt::with_map([&](std::optional<rt::Map>& m) { map_saved.swap(m); });
  rt::set_record_calls(record_saved);
  rt::set_job_calls(jobs_saved);
}

TEST(gpu_rt_record_give_sizes_skips_redundant_uav_barriers) {
  const rt::JobCalls jobs_saved = rt::job_calls();
  const rt::RecordCalls record_saved = rt::record_calls();

  static std::vector<std::vector<i32>> g_barrier_calls;
  static bool g_regions_owned = false;
  static u64 g_copy_count = 0;

  rt::JobCalls j;
  j.find = [](u64 at, u64 len) -> std::optional<rt::Copy> {
    rt::Copy c;
    c.start = at;
    c.len = len;
    return c;
  };
  rt::set_job_calls(j);

  rt::RecordCalls r;
  r.list_barriers = [](const ls::HostList*, std::span<const rt::Barrier> barriers) {
    std::vector<i32> types;
    types.reserve(barriers.size());
    for (const rt::Barrier& b : barriers) types.push_back(b.type);
    g_barrier_calls.push_back(std::move(types));
  };
  r.regions_owned = [](usize, usize) { return g_regions_owned; };
  r.copy_buffer = [](const rt::Copy&) { return res(11); };
  r.copy_region = [](const ls::HostList*, const rt::HostRef&, u64, const rt::HostRef&, u64, u64) { ++g_copy_count; };
  r.hold_scratch = [](const ls::HostList*, std::shared_ptr<void>) {};
  rt::set_record_calls(r);

  rt::Job job;
  job.flags = rt::kAllowCompaction;
  job.posts = {0x9000};
  const std::vector<rt::Job> jobs{job};
  rt::BuildEntry entry;
  entry.job = 0;
  entry.slot = 0;
  const std::vector<rt::BuildEntry> descs{entry};

  // Case 1: post == nullptr -> 0 barrier calls.
  g_barrier_calls.clear();
  g_copy_count = 0;
  rt::give_sizes(nullptr, nullptr, jobs, descs);
  CK(g_barrier_calls.empty() && g_copy_count == 0);

  // Case 2: post != nullptr with regions_owned == true -> 1 barrier call (transition only, no UAV barrier).
  static std::array<u64, 2> post_data{};
  auto post = std::make_shared<rt::PostBuild>(rt::PostBuild{res(10), reinterpret_cast<u8*>(post_data.data())});
  g_barrier_calls.clear();
  g_copy_count = 0;
  g_regions_owned = true;
  rt::give_sizes(nullptr, post, jobs, descs);
  CK(g_copy_count == 0);
  REQUIRE(g_barrier_calls.size() == 1 && g_barrier_calls[0].size() == 1);
  CK(g_barrier_calls[0][0] == rt::kBarrierTransition);

  // Case 3: post != nullptr with copy_region -> 2 barrier calls (transition before copy, UAV barrier after copy).
  g_barrier_calls.clear();
  g_copy_count = 0;
  g_regions_owned = false;
  rt::give_sizes(nullptr, post, jobs, descs);
  CK(g_copy_count == 1);
  REQUIRE(g_barrier_calls.size() == 2 && g_barrier_calls[0].size() == 1 && g_barrier_calls[1].size() == 1);
  CK(g_barrier_calls[0][0] == rt::kBarrierTransition && g_barrier_calls[1][0] != rt::kBarrierTransition);

  rt::set_record_calls(record_saved);
  rt::set_job_calls(jobs_saved);
}

TEST(gpu_rt_record_uav_pool_reuses_decoded_and_instance_buffers) {
  const rt::JobCalls jobs_saved = rt::job_calls();
  const rt::RecordCalls record_saved = rt::record_calls();
  std::optional<rt::Map> map_saved;
  rt::with_map([&](std::optional<rt::Map>& m) { map_saved.swap(m); });

  struct FakeList {
    std::vector<std::shared_ptr<void>> held;
  };
  static std::vector<std::pair<std::string, u32>> g_allocs;
  static std::vector<u8> g_scratch_mem(4096);
  static u64 g_next_id = 1;
  g_allocs.clear();
  g_next_id = 1;
  clear_arrays();

  rt::JobCalls j = job_stand_ins();
  j.list4 = [](const ls::HostList* l) -> void* { return const_cast<ls::HostList*>(l); };
  j.barriers = [](void*, std::span<const rt::Barrier>) {};
  j.scratch = [](const ls::HostList*, u64) -> std::optional<std::pair<u64, u8*>> {
    return std::pair<u64, u8*>{0x80000, g_scratch_mem.data()};
  };
  rt::set_job_calls(j);

  rt::RecordCalls r;
  r.buffer = [](u64, u32 state, const char* what) -> rt::HostRef {
    g_allocs.emplace_back(what ? what : "", state);
    return res(0x20000 + g_next_id++);
  };
  r.gpu = [](const rt::HostRef& b) -> u64 { return reinterpret_cast<u64>(b.get()) * 0x100; };
  r.hold_scratch = [](const ls::HostList* l, std::shared_ptr<void> token) {
    reinterpret_cast<FakeList*>(const_cast<ls::HostList*>(l))->held.push_back(std::move(token));
  };
  rt::set_record_calls(r);

  auto make_jobs = [] {
    rt::Job blas;
    blas.dest = 0x10000;
    blas.flags = 1;
    rt::GeometryDesc g;
    g.vertex_format = 6;
    g.vertex_count = 3;
    blas.geometries.push_back(g);
    blas.decodes.push_back(rt::Decode{0, {0x1000, 0}, 4, false, 64});

    rt::Job tlas;
    tlas.top = true;
    tlas.dest = 0x20000;
    tlas.count = 8;
    tlas.array = std::make_shared<rt::Range>(0, 64, 0, true);
    tlas.instances = {0x2000, 0};
    return std::vector<rt::Job>{std::move(blas), std::move(tlas)};
  };

  FakeList list1, list2;
  (void)rt::record_jobs(rt::Ready{}, reinterpret_cast<const ls::HostList*>(&list1), make_jobs(), false);
  REQUIRE(g_allocs.size() == 2);
  CK(g_allocs[0].first == "ray tracing decoded inputs" && g_allocs[0].second == rt::kStateCommon);
  CK(g_allocs[1].first == "ray tracing instances" && g_allocs[1].second == rt::kStateCommon);
  CK(list1.held.size() == 2);

  // Retiring list1 returns both pooled buffers; list2 reuses them with zero new allocations.
  list1.held.clear();
  (void)rt::record_jobs(rt::Ready{}, reinterpret_cast<const ls::HostList*>(&list2), make_jobs(), false);
  CK(g_allocs.size() == 2);
  list2.held.clear();
  clear_arrays();

  rt::with_map([&](std::optional<rt::Map>& m) { map_saved.swap(m); });
  rt::set_record_calls(record_saved);
  rt::set_job_calls(jobs_saved);
}
