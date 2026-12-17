// host.rs's HostList (host_list.cpp) on stand-ins: uses and what they count, the layer's own textures moved for a use
// and back before the close, the twins' copies (refused for a range with a stencil plane, said once; the plane's pass
// outside the queries), the title's barrier entries and the layouts they leave. The host textures are real over a
// stand-in resource. The Rust has no tests here. Every test puts back what it changed.
#include "larp/core/hash.h"
#include "larp/gpu/copyback.h"
#include "larp/gpu/aggregate_return.h"
#include "larp/gpu/host_list.h"
#include "larp/gpu/object.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d12.h>

#include <array>
#include <atomic>
#include <barrier>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "check.h"

using namespace larp;
namespace ho = larp::gpu::host;
namespace ls = larp::gpu::list;
namespace rs = larp::gpu::resource;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

class Fake final : public ID3D12Resource {
 public:
  explicit Fake(std::array<u32, 3> shape) : shape_(shape) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override {
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG left = --refs_;
    if (left == 0) delete this;
    return left;
  }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void** out) override {
    *out = nullptr;
    return E_NOINTERFACE;
  }
  HRESULT STDMETHODCALLTYPE Map(UINT, const D3D12_RANGE*, void**) override { return E_NOTIMPL; }
  void STDMETHODCALLTYPE Unmap(UINT, const D3D12_RANGE*) override {}
  LARP_AGGREGATE_FORWARD(D3D12_RESOURCE_DESC)
  D3D12_RESOURCE_DESC STDMETHODCALLTYPE GetDesc() LARP_AGGREGATE_OVERRIDE {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = 4;
    d.Height = 4;
    d.DepthOrArraySize = static_cast<UINT16>(shape_[1]);
    d.MipLevels = static_cast<UINT16>(shape_[0]);
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return d;
  }
  D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE GetGPUVirtualAddress() override { return 0; }
  HRESULT STDMETHODCALLTYPE WriteToSubresource(UINT, const D3D12_BOX*, const void*, UINT, UINT) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE ReadFromSubresource(void*, UINT, UINT, UINT, const D3D12_BOX*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetHeapProperties(D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS*) override { return E_NOTIMPL; }

 private:
  ~Fake() = default;
  std::array<u32, 3> shape_;
  ULONG refs_ = 1;
};

std::shared_ptr<rs::HostTexture> texture(std::optional<u32> rest, std::array<u32, 3> shape = {1, 1, 1}) {
  return rs::detail::texture_for_tests(new Fake(shape), 0, rest);
}

std::vector<std::string> g_said;
bool g_reuse = false;
bool g_barrier_on_stack = false;

bool stack_address(const void* p) {
  ULONG_PTR low = 0, high = 0;
  GetCurrentThreadStackLimits(&low, &high);
  const auto at = reinterpret_cast<ULONG_PTR>(p);
  return at >= low && at < high;
}

void stand_ins() {
  g_said.clear();
  g_barrier_on_stack = false;
  ho::HostListCalls c;
  c.resource_barrier = [](ID3D12GraphicsCommandList*, std::span<const ho::Transition> barriers) {
    for (const ho::Transition& t : barriers) g_said.push_back(std::format("barrier {:#x}->{:#x}", t.before, t.after));
    g_barrier_on_stack = !barriers.empty() && stack_address(barriers.data());
  };
  c.opt_list_reuse = [] { return g_reuse; };
  c.deferred_wrote = [](const ls::HostList&, usize resource, const std::shared_ptr<rs::HostTexture>&) {
    g_said.push_back(std::format("wrote {:#x}", resource));
  };
  c.warn = [](std::string_view, const std::array<u32, 6>&) { g_said.push_back("warn"); };
  c.query_outside = [](const ls::HostList&, const std::function<void()>& f) {
    g_said.push_back("outside");
    f();
  };
  c.depth_written = [](const rs::HostTexture&) { return std::array<gpu::barriers::Texture, 2>{}; };
  c.record_textures = [](ID3D12GraphicsCommandList*, std::span<const gpu::barriers::Texture>) {
    g_said.push_back("textures");
  };
  c.record_twin_copy = [](ID3D12GraphicsCommandList*, const std::shared_ptr<rs::HostTexture>&,
                          const std::shared_ptr<rs::Twin>&, const std::array<u32, 6>&, bool colour) {
    g_said.push_back(colour ? "copy in" : "copy out");
  };
  c.record_plane_pass = [](ID3D12GraphicsCommandList*, ID3D12Resource*, ID3D12Resource*) { g_said.push_back("pass"); };
  ho::set_host_list_calls(c);
  ho::detail::reset_list_said();
}

void put_back() {
  ho::set_host_list_calls(ho::HostListCalls{});
  ho::detail::reset_list_said();
}

}  // namespace

TEST(gpu_water_readback_matches_the_host_texture_that_supplied_the_footprint) {
  namespace cb = larp::gpu::copyback;
  struct Restore {
    cb::CopybackCalls saved = cb::copyback_calls();
    ~Restore() {
      cb::detail::reset_buffers();
      cb::set_copyback_calls(saved);
    }
  } restore;
  cb::detail::reset_buffers();
  static std::weak_ptr<rs::HostTexture> selected;
  static std::array<u8, 1024> mapped;
  static ID3D12Resource* recorded;
  recorded = nullptr;
  cb::CopybackCalls calls;
  calls.is_resource = [](usize) { return true; };
  calls.texture = [](usize) -> std::optional<cb::TextureFacts> {
    return cb::TextureFacts{4, 1, std::pair<bool, u64>{true, 256}};
  };
  calls.host_copy_made = [](usize) { return selected.lock(); };
  calls.host_present = [] { return true; };
  calls.shape = [](const rs::HostTexture&) { return cb::CopyShape{}; };
  calls.footprints = [](const rs::HostTexture& source, u32 sub) {
    CHECK(selected.lock().get() == &source && sub == 0);
    return cb::Footprints{{0, 28, 4, 4, 1, 256}, 4, 3 * 256 + 16};
  };
  calls.create_readback = [](u64 size) -> ID3D12Resource* {
    CHECK(size == mapped.size());
    return new Fake({1, 1, 1});
  };
  calls.map = [](ID3D12Resource*) { return mapped.data(); };
  calls.zero = [](u8* data, usize size) {
    CHECK(data == mapped.data() && size == mapped.size());
    mapped.fill(0);
  };
  calls.committed = [](ID3D12Resource*) {};
  calls.add_ref = [](ID3D12Resource* b) { b->AddRef(); };
  calls.release = [](ID3D12Resource* b) { b->Release(); };
  calls.retire = calls.release;
  calls.debug = [](std::string_view) {};
  calls.copy_region = [](ID3D12GraphicsCommandList*, ID3D12Resource*, const rs::PlacedFootprint& fp,
                         ID3D12Resource* source) {
    CHECK(fp.offset == 0 && fp.format == 28 && fp.width == 4 && fp.height == 4);
    CHECK(fp.depth == 1 && fp.row_pitch == 256);
    recorded = source;
  };
  cb::set_copyback_calls(calls);

  // Distinct host textures can have identical descriptions and the same reused title key.
  gpu::object::Object token(nullptr);
  const usize id = reinterpret_cast<usize>(&token);
  const auto old = texture(std::nullopt);
  const auto current = texture(std::nullopt);
  ls::HostList previous, fresh;
  previous.note_wrote(id, old);
  fresh.note_wrote(id, current);
  selected = old;
  REQUIRE(cb::texture_buffer(id, cb::Case::WaterTarget).has_value());
  cb::forget(id);
  selected = current;
  REQUIRE(cb::texture_buffer(id, cb::Case::WaterTarget).has_value());

  const ls::HostList* stale[] = {&previous};
  auto work = cb::written(stale);
  REQUIRE(work.size() == 1);
  CHECK(work.front().second == current);  // first copy survives a stale write
  cb::record(nullptr, work);
  CHECK(recorded == current->texture);
  CHECK(cb::written(stale).empty());

  // No first copy is pending. The current write in a single list must
  // survive an old write on either side, even when the layouts match.
  ls::HostList reused;
  (void)reused.uses(&token, old, 0x8);
  (void)reused.uses(&token, current, 0x8);
  (void)reused.uses(&token, current, 0x8);
  (void)reused.uses(&token, old, 0x8);
  const ls::HostList* same[] = {&reused};
  CHECK(cb::written(same) == work);
  reused.release();
  CHECK(cb::written(same).empty());

  const ls::HostList* mixed[] = {&previous, &fresh, &fresh};
  work = cb::written(mixed);
  REQUIRE(work.size() == 1 && work.front().second == current);
  const cb::Work wrong[] = {{work.front().first, old}};
  cb::not_recorded(wrong);
  CHECK(cb::written({}).empty());
  cb::not_recorded(work);
  CHECK(cb::written(stale) == work);
  cb::forget(id);
  cb::not_recorded(work);
  CHECK(cb::written(mixed).empty());
}

TEST(gpu_host_list_keeps_one_strong_write_per_key_and_distinct_live_alternatives) {
  ls::HostList list;
  const auto first = texture(std::nullopt);
  const auto next = texture(std::nullopt);
  const auto third = texture(std::nullopt);
  list.note_wrote(1, first);
  list.note_wrote(1, next);
  list.note_wrote(1, next);
  list.note_wrote(1, third);
  list.note_wrote(1, first);
  list.note_wrote(2, first);
  list.note_wrote(2, next);
  list.note_wrote(1, texture(std::nullopt));  // expires before the snapshot
  CHECK(list.deferred_empty());  // Write tracking alone does not enqueue deferred work.
  CHECK(first.use_count() == 3 && next.use_count() == 1 && third.use_count() == 1);
  {
    const auto primary = list.wrote();
    REQUIRE(primary.size() == 2);
    CHECK(primary[0].second == first && primary[1].second == first);
    const auto all = list.wrote_for_copyback();
    REQUIRE(all.size() == 5);
    const auto count = [&](usize id, const std::shared_ptr<rs::HostTexture>& copy) {
      usize n = 0;
      for (const auto& [key, source] : all) {
        if (key == id && source == copy) ++n;
      }
      return n;
    };
    CHECK(count(1, first) == 1 && count(1, next) == 1 && count(1, third) == 1);
    CHECK(count(2, first) == 1 && count(2, next) == 1);
  }
  list.release();
  CHECK(list.wrote().empty() && list.wrote_for_copyback().empty());
  CHECK(first.use_count() == 1 && next.use_count() == 1 && third.use_count() == 1);
}

TEST(gpu_host_list_uses_counts) {
  stand_ins();
  ls::HostList list;
  const auto t = texture(std::nullopt);
  const auto r = reinterpret_cast<gpu::object::This>(usize{0x40});
  CK(list.untouched());
  CK(list.uses(r, t, 0x80));         // first: a read
  CK(!list.uses(r, t, 0x40));        // another read: the same class
  CK(list.uses(r, t, 0x8));          // a write after a read (unordered access, which its flags allow)
  CK(list.texture_writes() == 1);
  CK(list.uses_key().second == 2);
  CK(g_said == std::vector<std::string>{"wrote 0x40"});
  CK(!list.untouched());
  CK(!list.skippable_after_steps());
  put_back();
}

TEST(gpu_host_list_own_moved_and_back) {
  stand_ins();
  ls::HostList list;
  const auto own = texture(0x80u);
  (void)list.uses(reinterpret_cast<gpu::object::This>(usize{1}), own, 0x8);
  (void)list.uses(reinterpret_cast<gpu::object::This>(usize{1}), own, 0x8);  // already there
  CK(list.away.size() == 1);
  list.own_back();
  CK((g_said == std::vector<std::string>{"barrier 0x80->0x8", "wrote 0x1", "wrote 0x1", "barrier 0x8->0x80"}));
  CK(list.away.empty());
  g_reuse = true;
  g_said.clear();
  list.own_back();  // nothing out of rest: not even looked at
  CK(g_said.empty());
  g_reuse = false;
  put_back();
}

TEST(gpu_host_list_own_back_barriers_use_stack_for_small_batches) {
  stand_ins();
  ls::HostList list;
  const auto own = texture(0x80u);
  (void)list.uses(reinterpret_cast<gpu::object::This>(usize{1}), own, 0x8);
  g_said.clear();
  list.own_back();
  CK(g_barrier_on_stack);
  CK((g_said == std::vector<std::string>{"barrier 0x8->0x80"}));

  // Beyond the stack capacity the batch falls back to the heap and keeps every transition.
  for (u32 i = 0; i < 9; ++i) {
    const auto t = texture(0x80u);
    (void)list.uses(reinterpret_cast<gpu::object::This>(usize{1}), t, 0x8);
  }
  g_said.clear();
  list.own_back();
  CK(!g_barrier_on_stack);
  u32 barriers = 0;
  for (const std::string& said : g_said) {
    if (said == "barrier 0x8->0x80") ++barriers;
  }
  CK(barriers == 9);
  put_back();
}

TEST(gpu_host_list_twins) {
  stand_ins();
  ls::HostList list;
  const auto depth = texture(std::nullopt);
  auto twin = std::make_shared<rs::Twin>();
  rs::g_twins[0].fetch_add(1, std::memory_order_relaxed);
  twin->colour = texture(0x8u);
  twin->plane = texture(0x8u);
  twin->through = new Fake({1, 1, 1});
  const std::array<u32, 6> range = {0, 1, 0, 1, 0, 1};
  list.twin_out(depth, twin, range);
  list.twin_in(depth, twin, range);
  CK((g_said == std::vector<std::string>{"warn"}));  // said once
  CK(list.twins.empty());
  g_said.clear();
  list.twin_out(depth, twin, gpu::barriers::kWhole);
  CK(list.twins.size() == 1);
  const auto* named_depth = list.named.find(static_cast<usize>(reinterpret_cast<uptr>(depth.get())));
  CK(named_depth != nullptr && named_depth->write);
  CK((g_said == std::vector<std::string>{"barrier 0x8->0x800", "copy out", "barrier 0x800->0x8", "outside",
                                          "textures", "barrier 0x8->0x80", "pass", "barrier 0x80->0x8", "textures"}));
  CK(list.pass_state_left());
  CK(!list.pass_state_left());
  put_back();
}

TEST(gpu_host_list_stated_layouts) {
  stand_ins();
  ls::HostList list;
  const auto one = texture(std::nullopt);
  const auto mips = texture(std::nullopt, {2, 1, 1});
  list.stated(one, gpu::barriers::kWhole, 5, true);
  list.stated(mips, {1, 0, 0, 0, 0, 0}, 3, false);
  CK(list.layout_now(*one) == std::optional<u32>(5));
  CK(list.layout_now(*mips) == std::nullopt);
  CK(one->layouts()[0].second == 0);
  list.layouts_submitted();
  CK(one->layouts()[0].second == 5);
  CK(mips->layouts().size() == 2 && mips->layouts()[1].second == 3);
  CK(list.named.size() == 2);
  list.mark(ls::Repeat{true, false, true});
  CK(list.repeat().syncs && !list.repeat().again && list.repeat().worked);
  list.mark_hudless(7);
  CK(list.take_hudless() == 7 && list.hudless() == 0);
  put_back();
}

TEST(gpu_host_pipeline_name_index) {
  stand_ins();
  ls::HostList list;
  list.used_pipeline("p");
  list.used_pipeline("p");
  list.used_pipeline("q");
  list.used_pipeline("p");
  std::set<std::string, std::less<>> expected{"p", "q"};
  CK(list.pipeline_names() == expected && list.pipeline_hashes.empty());
  for (usize i = 0; i < 6; ++i) {
    const auto name = std::format("short-{}", i);
    list.used_pipeline(name);
    expected.insert(name);
  }
  list.used_pipeline("p");
  CK(list.pipeline_hashes.empty());
  for (usize i = 0; i < 300; ++i) {
    auto name = std::format("long pipeline name with a shared prefix {}", i);
    list.used_pipeline(name);
    expected.insert(name);
    name.clear();
  }
  for (const auto& name : expected) list.used_pipeline(name);
  CK(list.pipeline_hashes.size() == expected.size() && list.pipeline_names() == expected);
  const std::string other = "collision";
  const u64 h = fast64(std::span<const u8>(reinterpret_cast<const u8*>(other.data()), other.size()));
  list.pipeline_hashes.try_emplace(h, usize{0});
  list.used_pipeline(other);
  list.used_pipeline(other);
  expected.insert(other);
  const auto snapshot = list.pipeline_names();
  CK(list.pipelines.size() == expected.size() && snapshot == expected);
  list.release();
  CK(list.pipelines.empty() && list.pipeline_hashes.empty());
  list.used_pipeline("p");
  CK(list.pipelines.size() == 1 && list.pipeline_hashes.empty());
  CK(list.pipeline_names().contains("p") && snapshot == expected);

  // Large one-off lists must not pin their name storage through later resets.
  list.pipelines.reserve(ho::kKeepBytes / sizeof(std::string) + 1);
  list.pipeline_hashes.reserve(ho::kKeepBytes / sizeof(usize));
  list.release();
  CK(list.pipelines.capacity() == 0 && list.pipeline_hashes.capacity() == 0);
  put_back();
}

// Two recording callers can compete for the same field. Both must exclude
// each other and an inspector even when the recording thread changes.
TEST(gpu_owner_mutex_excludes_concurrent_reader_and_non_owner) {
  gpu::OwnerMutex mu;
  std::barrier start(3);
  std::atomic<int> in_cs{0};
  std::atomic<u64> overlaps{0};
  std::atomic<u64> torn_reads{0};
  u64 state_a = 0;
  u64 state_b = 0;

  std::thread reader([&] {
    start.arrive_and_wait();
    for (int i = 0; i < 40'000; ++i) {
      std::lock_guard lock(mu);
      if (in_cs.fetch_add(1, std::memory_order_relaxed) != 0) overlaps.fetch_add(1, std::memory_order_relaxed);
      if (state_a != state_b) torn_reads.fetch_add(1, std::memory_order_relaxed);
      in_cs.fetch_sub(1, std::memory_order_relaxed);
    }
  });

  std::thread non_owner([&] {
    start.arrive_and_wait();
    for (int i = 0; i < 40'000; ++i) {
      gpu::OwnerMutex::OwnerGuard lock(mu);
      if (in_cs.fetch_add(1, std::memory_order_relaxed) != 0) overlaps.fetch_add(1, std::memory_order_relaxed);
      ++state_a;
      ++state_b;
      in_cs.fetch_sub(1, std::memory_order_relaxed);
    }
  });

  start.arrive_and_wait();
  for (int i = 0; i < 40'000; ++i) {
    gpu::OwnerMutex::OwnerGuard lock(mu);
    if (in_cs.fetch_add(1, std::memory_order_relaxed) != 0) overlaps.fetch_add(1, std::memory_order_relaxed);
    ++state_a;
    ++state_b;
    in_cs.fetch_sub(1, std::memory_order_relaxed);
  }
  reader.join();
  non_owner.join();

  CK(overlaps.load() == 0);
  CK(torn_reads.load() == 0);
  CK(state_a == state_b && state_a == 80'000);
}

// HostList concurrent second reader during active recording and ownership
// handoff across close() -> reset() onto a second thread.
TEST(gpu_host_list_concurrent_reader_and_ownership_handoff) {
  struct NoopLease final : ls::HeldLease {
    void closed() noexcept override {}
  };
  ho::HostListCalls c;
  c.open_allocator = [](ID3D12GraphicsCommandList*) -> std::expected<std::unique_ptr<ls::HeldLease>, std::string> {
    return std::make_unique<NoopLease>();
  };
  c.close = [](ID3D12GraphicsCommandList*) -> std::optional<std::string> { return std::nullopt; };
  c.opt_list_reuse = [] { return false; };
  ho::set_host_list_calls(c);

  ls::HostList list;
  const auto tex_a = texture(std::nullopt);
  const auto tex_b = texture(std::nullopt);
  gpu::object::Object res_a(nullptr);
  gpu::object::Object res_b(nullptr);

  // Thread A opens and records while Thread B concurrently inspects wrote(),
  // uses_key(), layout_now(), and pipelines under OwnerMutex.
  list.open();

  std::barrier phase(2);
  std::thread reader([&] {
    for (int i = 0; i < 2'000; ++i) {
      if (i % 100 == 0) phase.arrive_and_wait();
      (void)list.wrote();
      (void)list.uses_key();
      (void)list.layout_now(*tex_a);
      {
        std::lock_guard lock(list.pipelines_mu);
        (void)list.pipelines.size();
      }
    }
  });

  for (int i = 0; i < 2'000; ++i) {
    if (i % 100 == 0) phase.arrive_and_wait();
    (void)list.uses(&res_a, tex_a, (i & 1) ? 0x8u : 0x80u);
    list.stated(tex_a, gpu::barriers::kWhole, static_cast<u32>(i & 7), (i & 1) != 0);
    list.used_pipeline((i & 1) ? "p0" : "p1");
  }
  reader.join();
  CK(list.pipelines.size() == 2);

  // Move recording to the worker after close. The first barrier follows reset.
  list.close();

  std::thread worker([&] {
    list.reset();
    for (int i = 0; i < 2'000; ++i) {
      if (i % 100 == 0) phase.arrive_and_wait();
      (void)list.uses(&res_b, tex_b, (i & 1) ? 0x8u : 0x80u);
      list.used_pipeline("p2");
    }
    list.close();
  });

  for (int i = 0; i < 2'000; ++i) {
    if (i % 100 == 0) phase.arrive_and_wait();
    (void)list.wrote();
    (void)list.uses_key();
    std::lock_guard lock(list.pipelines_mu);
    (void)list.pipelines.size();
  }
  worker.join();

  CK(list.pipelines.size() == 1 && list.pipeline_names().contains("p2"));
  put_back();
}
