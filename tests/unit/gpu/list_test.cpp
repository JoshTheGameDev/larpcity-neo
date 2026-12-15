// Command allocators and lists through the device's and their own tables:
// the objects and what a list does with no host; the recording, its cuts at
// memory-value waits and bottom-of-pipe writes and what a submission takes
// (with stand-ins for the host lists and the draw state); and, where the
// host has a D3D12 device, the copies, clears and barriers recorded on real
// command lists of the host's System32 d3d12.dll, run and read back.
#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cstring>
#include <format>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "check.h"
#include "larp/gpu/device.h"
#include "larp/gpu/list.h"
#include "larp/gpu/perf_flags.h"
#include "larp/gpu/pix.h"
#include "larp/gpu/query.h"
#include "larp/gpu/queue.h"
#include "larp/gpu/resource.h"
#include "larp/gpu/signature.h"

using namespace larp;
namespace ob = larp::gpu::object;
namespace li = larp::gpu::list;
namespace qu = larp::gpu::queue;
namespace rs = larp::gpu::resource;
namespace sg = larp::gpu::signature;
namespace qy = larp::gpu::query;
namespace fm = larp::gpu::formats;

namespace {
template <class F>
F at(ob::This o, usize slot) {
  return reinterpret_cast<F>(o->table()[slot]);
}
using Query = ob::Hresult (*)(ob::This, const ob::Iid*, ob::This*);
using Release = u32 (*)(ob::This);
using CreateAllocator = ob::Hresult (*)(ob::This, u32, const ob::Iid*, ob::This*);
using CreateList = ob::Hresult (*)(ob::This, u32, u32, ob::This, ob::This, const ob::Iid*, ob::This*);
using CreateListX = ob::Hresult (*)(ob::This, const li::ListDesc*, ob::This, ob::This, const ob::Iid*, ob::This*);
using CreateCommitted = ob::Hresult (*)(ob::This, const rs::HeapProperties*, u32, const rs::ResourceDesc*, u32,
                                        const void*, const ob::Iid*, ob::This*);
using CreateQueryHeap = ob::Hresult (*)(ob::This, const qy::Desc*, const ob::Iid*, ob::This*);
using CreateSignature = ob::Hresult (*)(ob::This, const sg::Desc*, ob::This, const ob::Iid*, ob::This*);
using CreateQueue = ob::Hresult (*)(ob::This, const qu::Desc*, const ob::Iid*, ob::This*);
using Reset = ob::Hresult (*)(ob::This, ob::This, ob::This);
using ResetX = ob::Hresult (*)(ob::This, ob::This, ob::This, u32);
using Plain = ob::Hresult (*)(ob::This);
using Draw = void (*)(ob::This, u32, u32, u32, u32);
using DrawIndexed = void (*)(ob::This, u32, u32, u32, i32, u32);
using Dispatch = void (*)(ob::This, u32, u32, u32);
using DispatchX = void (*)(ob::This, u32, u32, u32, u32);
using DispatchMeshX = void (*)(ob::This, u32, u64, u64, u64);
using One = void (*)(ob::This, u32);
using Table = void (*)(ob::This, u32, u64);
using Constant = void (*)(ob::This, u32, u32, u32);
using Constants = void (*)(ob::This, u32, u32, const u32*, u32);
using Targets = void (*)(ob::This, u32, const u64*, i32, const u64*);
using Write32 = void (*)(ob::This, u64, u32, u32, u32);
using Write64 = void (*)(ob::This, u64, u64, u32, u32);
// The 32-bit wait (address, comparison, reference, mask, flags) and the
// 64-bit one (address, comparison, reference, flags).
using Wait32 = void (*)(ob::This, u64, u32, u32, u32, u32);
using Wait64 = void (*)(ob::This, u64, u32, u64, u32);
using Sync = void (*)(ob::This, u32, u32, u64, u64);
using Indirect = void (*)(ob::This, ob::This, u32, ob::This, u64, ob::This, u64);
using ResolveQueries = void (*)(ob::This, ob::This, u32, u32, u32, ob::This, u64);
using CopyBuffer = void (*)(ob::This, ob::This, u64, ob::This, u64, u64);
using CopyTexture = void (*)(ob::This, const li::CopyLocation*, u32, u32, u32, const li::CopyLocation*,
                             const std::array<u32, 6>*);
using CopyResource = void (*)(ob::This, ob::This, ob::This);
using CopyMemory_ = void (*)(ob::This, u64, u64, u64, u32);
using BarrierFn = u32 (*)(ob::This, u32, const li::Barrier*);
using ClearRtv = void (*)(ob::This, u64, const std::array<f32, 4>*, u32, const li::Rect*);
using AllocateUpload = u8* (*)(ob::This, u32, u32);
using Execute = void (*)(ob::This, u32, const ob::This*);

using Kept = std::pair<usize, u64>;
using Use = std::pair<ob::This, u32>;

constexpr rs::HeapProperties kDefault = {1, 0, 0, 1, 1};
constexpr rs::HeapProperties kUpload = {2, 0, 0, 1, 1};

u32 drop(ob::This o) { return at<Release>(o, 2)(o); }
ob::This device() { return gpu::device::device(); }

ob::This make_allocator() {
  ob::This a = nullptr;
  at<CreateAllocator>(device(), 9)(device(), 0, &li::kAllocatorIids[0], &a);
  return a;
}
ob::This make_list(ob::This allocator, ob::This pipeline = nullptr) {
  ob::This l = nullptr;
  at<CreateList>(device(), 12)(device(), 1, 0, allocator, pipeline, &li::kListIids[6], &l);
  return l;
}
// A title buffer (memory of ours) and its bytes.
ob::This make_buffer(u64 bytes) {
  rs::ResourceDesc d{};
  d.dimension = fm::kBuffer;
  d.width = bytes;
  d.height = 1;
  d.depth_or_array_size = 1;
  d.mip_levels = 1;
  d.sample_count = 1;
  d.layout = 1;
  ob::This b = nullptr;
  at<CreateCommitted>(device(), 27)(device(), &kUpload, 0, &d, 0, nullptr, &rs::kResourceIids[0], &b);
  return b;
}
u8* bytes_of(ob::This buffer) { return rs::buffer_bytes(buffer)->first; }
ob::This make_signature(u32 stride, std::span<const std::array<u32, 4>> arguments) {
  const sg::Desc desc{stride, static_cast<u32>(arguments.size()), arguments.data(), 0};
  ob::This s = nullptr;
  at<CreateSignature>(device(), 41)(device(), &desc, nullptr, &sg::kSignatureIids[0], &s);
  return s;
}
u64 address_of(const void* p) { return reinterpret_cast<u64>(p); }

// ---- Stand-ins for the host's lists and the draw state ----

struct FakeHost {
  int id = 0;
  bool open = false, touched = false, ends = false, title = false;
  int barriers_noted = 0, pix_depth = 0;
  int opens = 0, closes = 0, resets = 0, releases = 0;
  u64 scratch = 0;
  std::optional<li::Repeat> mark;
  std::vector<std::string> log;
  std::vector<std::tuple<u8*, qu::Written, usize>> writes;
  struct Copy {
    u8* dst;
    const u8* src;
    usize len;
    li::StepFrom from;
  };
  std::vector<Copy> copies, fills;
  struct Back {
    ID3D12Resource* buffer;
    u8* dst;
    std::array<usize, 3> rows;
  };
  std::vector<Back> backs;
  std::vector<std::function<void()>> work;
  std::vector<std::shared_ptr<qy::Answers>> answers;
  // On a real device.
  ID3D12CommandAllocator* allocator = nullptr;
  ID3D12GraphicsCommandList* commands = nullptr;
  std::vector<ID3D12Resource*> kept;
};
struct FakeState {
  int id = 0;
  std::vector<std::string> log;
};
FakeHost* fh(const li::HostList* l) { return const_cast<FakeHost*>(reinterpret_cast<const FakeHost*>(l)); }
li::HostList* as_host(FakeHost* h) { return reinterpret_cast<li::HostList*>(h); }
FakeState* fs(li::RecordState* s) { return reinterpret_cast<FakeState*>(s); }
FakeHost* host_of(ob::This list) { return fh(li::host_list(list)); }
// (The state's lock is let go when the expression ends.)
FakeState* state_of(ob::This list) { return fs(li::state_of(list)->state); }

ID3D12Device* g_dev = nullptr;
ID3D12Device10* g_dev10 = nullptr;
ID3D12CommandQueue* g_queue = nullptr;

struct Seen {
  int hosts_made = 0, closed_made = 0, hosts_dropped = 0, states_made = 0, states_dropped = 0;
  bool host = true, late = false, fail_lists = false, indirect_runs = true;
  int discards = 0;
  ob::This bound = nullptr;
  u64 piece = 0, owned = 0;
  int refused_writes = 0, sync_waits = 0;
  std::vector<li::Refused> refused;
  std::vector<std::array<u64, 4>> transitions;
  std::vector<std::pair<ob::This, u32>> uses;
  u32 groups = 0;
  std::vector<std::string> executed;
  ob::This target = nullptr;
};
Seen g;

FakeHost* new_host(bool open) {
  auto* const h = new FakeHost;
  h->id = g.hosts_made + g.closed_made;
  h->open = open;
  if (g_dev != nullptr) {
    g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                  reinterpret_cast<void**>(&h->allocator));
    g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, h->allocator, nullptr,
                             __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&h->commands));
    if (!open) h->commands->Close();
  }
  return h;
}
void let_kept_go(FakeHost* h) {
  for (ID3D12Resource* r : h->kept) r->Release();
  h->kept.clear();
  for (const auto& b : h->backs) b.buffer->Release();
  h->backs.clear();
}

std::string hex(u64 v) { return std::format("{:#x}", v); }

li::ListHooks standin() {
  li::ListHooks h;
  h.host = [] { return g.host; };
  h.host_late = [] { return g.late; };
  h.host_new_list = [](std::string* error) -> li::HostList* {
    if (g.fail_lists) {
      *error = "no list today";
      return nullptr;
    }
    FakeHost* const made = new_host(true);
    ++g.hosts_made;
    return as_host(made);
  };
  h.host_new_closed_list = []() -> li::HostList* {
    if (g.fail_lists) return nullptr;
    FakeHost* const made = new_host(false);
    ++g.closed_made;
    return as_host(made);
  };
  h.host_list_drop = [](li::HostList* l) {
    ++g.hosts_dropped;
    FakeHost* const that = fh(l);
    let_kept_go(that);
    if (that->commands != nullptr) that->commands->Release();
    if (that->allocator != nullptr) that->allocator->Release();
    delete that;
  };
  h.host_list_commands = [](const li::HostList* l) { return fh(l)->commands; };
  h.host_list_open = [](const li::HostList* l) {
    fh(l)->open = true;
    ++fh(l)->opens;
    if (fh(l)->commands != nullptr) {
      fh(l)->allocator->Reset();
      fh(l)->commands->Reset(fh(l)->allocator, nullptr);
    }
  };
  h.host_list_close = [](const li::HostList* l) {
    fh(l)->open = false;
    ++fh(l)->closes;
    if (fh(l)->commands != nullptr) fh(l)->commands->Close();
  };
  h.host_list_reset = [](const li::HostList* l) {
    FakeHost* const that = fh(l);
    that->open = true;
    that->touched = that->ends = false;
    ++that->resets;
    that->writes.clear();
    that->copies.clear();
    that->fills.clear();
    that->work.clear();
    let_kept_go(that);
    if (that->commands != nullptr) {
      that->allocator->Reset();
      that->commands->Reset(that->allocator, nullptr);
    }
  };
  h.host_list_release = [](const li::HostList* l) {
    ++fh(l)->releases;
    fh(l)->touched = fh(l)->ends = false;
    fh(l)->writes.clear();
    let_kept_go(fh(l));
  };
  h.host_list_untouched = [](const li::HostList* l) { return !fh(l)->touched; };
  h.host_list_mark_title = [](li::HostList* l) { fh(l)->title = true; };
  h.host_list_noted_barrier = [](const li::HostList* l) { ++fh(l)->barriers_noted; };
  h.host_list_pix_set_marker = [](const li::HostList* l, std::string_view name) {
    fh(l)->log.push_back("pix marker " + std::string(name));
  };
  h.host_list_pix_begin_event = [](const li::HostList* l, std::string_view name) {
    fh(l)->log.push_back("pix begin " + std::string(name));
    ++fh(l)->pix_depth;
  };
  h.host_list_pix_end_event = [](const li::HostList* l) {
    fh(l)->log.push_back("pix end");
    --fh(l)->pix_depth;
  };
  h.dlssfg_discard_recording = [](ob::This) { ++g.discards; };
  h.host_list_scratch_kept = [](const li::HostList* l) { return fh(l)->scratch; };
  h.host_list_end_at_write = [](const li::HostList* l) { fh(l)->ends = true; };
  h.host_list_ends_at_write = [](const li::HostList* l) { return fh(l)->ends; };
  h.host_list_mark = [](const li::HostList* l, li::Repeat repeat) { fh(l)->mark = repeat; };
  h.host_list_keep = [](const li::HostList* l, ID3D12Resource* object) {
    object->AddRef();
    fh(l)->kept.push_back(object);
  };
  h.host_list_defer_copy = [](const li::HostList* l, u8* dst, const u8* src, usize len, li::StepFrom from) {
    fh(l)->touched = true;
    fh(l)->copies.push_back({dst, src, len, from});
  };
  h.host_list_defer_fill = [](const li::HostList* l, u8* dst, const u8* src, usize len, li::StepFrom from) {
    fh(l)->touched = true;
    fh(l)->fills.push_back({dst, src, len, from});
  };
  h.host_list_defer_read_back = [](const li::HostList* l, ID3D12Resource* buffer, u8* dst, std::array<usize, 3> rows) {
    fh(l)->touched = true;
    fh(l)->backs.push_back({buffer, dst, rows});
  };
  h.host_list_defer_write = [](const li::HostList* l, u8* dst, qu::Written what, usize bytes) {
    fh(l)->touched = true;
    fh(l)->writes.emplace_back(dst, what, bytes);
  };
  h.host_list_defer = [](const li::HostList* l, std::function<void()> work) {
    fh(l)->touched = true;
    fh(l)->work.push_back(std::move(work));
  };
  h.host_list_hold_answers = [](const li::HostList* l, std::shared_ptr<qy::Answers> answers) {
    fh(l)->answers.push_back(std::move(answers));
  };
  h.host_list_uses = [](const li::HostList*, ob::This resource, const std::shared_ptr<rs::HostTexture>&, u32 wanted) {
    g.uses.emplace_back(resource, wanted);
    return false;
  };

  h.draw_state_new = []() -> li::RecordState* {
    auto* const s = new FakeState;
    s->id = g.states_made++;
    return reinterpret_cast<li::RecordState*>(s);
  };
  h.draw_state_drop = [](li::RecordState* s) {
    ++g.states_dropped;
    delete fs(s);
  };
  h.draw_set_pipeline = [](li::RecordState* s, ob::This p) { fs(s)->log.push_back("pipeline " + hex(address_of(p))); };
  h.draw_tables_done = [](li::RecordState* s) { fs(s)->log.push_back("tables done"); };
  h.draw_clear = [](li::RecordState* s) { fs(s)->log.push_back("clear"); };
  h.draw_replay = [](li::RecordState* s, const li::HostList* l) {
    fs(s)->log.push_back(std::format("replay on {}", fh(l)->id));
  };
  h.draw_reset = [](li::RecordState* s, ob::This p) { fs(s)->log.push_back("reset " + hex(address_of(p))); };
  h.draw_upload_block = [](li::RecordState* s, u64 where, u64 len) {
    fs(s)->log.push_back(std::format("block {} {}", where % 64, len));
  };
  h.draw_set_topology = [](li::RecordState* s, const li::HostList*, u32 t) {
    fs(s)->log.push_back(std::format("topology {}", t));
  };
  h.draw_set_viewports = [](li::RecordState* s, const li::HostList*, std::span<const li::Viewport> v) {
    fs(s)->log.push_back(std::format("viewports {} {}", v.size(), v.empty() ? 0.f : v.back().width));
  };
  h.draw_set_scissors = [](li::RecordState* s, const li::HostList*, std::span<const li::Rect> r) {
    fs(s)->log.push_back(std::format("scissors {}", r.size()));
  };
  h.draw_set_blend_factor = [](li::RecordState* s, const li::HostList*, const std::array<f32, 4>* f) {
    fs(s)->log.push_back(f != nullptr ? std::format("blend {}", (*f)[3]) : std::string("blend none"));
  };
  h.draw_set_stencil_ref = [](li::RecordState* s, const li::HostList*, u32 r) {
    fs(s)->log.push_back(std::format("stencil {}", r));
  };
  h.draw_set_depth_bounds = [](li::RecordState* s, const li::HostList*, f32 lo, f32 hi) {
    fs(s)->log.push_back(std::format("bounds {} {}", lo, hi));
  };
  h.draw_set_quad_mask = [](li::RecordState* s, u64 m) { fs(s)->log.push_back("quad " + hex(m)); };
  h.draw_set_heaps = [](li::RecordState* s, std::span<const ob::This> heaps) {
    fs(s)->log.push_back(std::format("heaps {}", heaps.size()));
  };
  h.draw_set_table = [](li::RecordState* s, bool compute, u32 slot, u64 handle) {
    fs(s)->log.push_back(std::format("table {} {} {:#x}", compute ? 'c' : 'g', slot, handle));
  };
  h.draw_set_constants = [](li::RecordState* s, bool compute, u32 slot, std::span<const u32> values, u32 offset) {
    std::string v;
    for (const u32 x : values) v += std::format("{},", x);
    fs(s)->log.push_back(std::format("constants {} {} [{}] {}", compute ? 'c' : 'g', slot, v, offset));
  };
  h.draw_set_view = [](li::RecordState* s, bool compute, u32 slot, u64 address, u64 size) {
    fs(s)->log.push_back(std::format("view {} {} {:#x} {}", compute ? 'c' : 'g', slot, address, size));
  };
  h.draw_set_index_buffer = [](li::RecordState* s, const li::IndexView* v) {
    fs(s)->log.push_back(v != nullptr ? std::format("index {:#x} {} {}", v->address, v->size, v->format)
                                      : std::string("index none"));
  };
  h.draw_clear_vertex_buffers = [](li::RecordState* s, u32 start, u32 count) {
    fs(s)->log.push_back(std::format("clear vertices {} {}", start, count));
  };
  h.draw_set_vertex_buffers = [](li::RecordState* s, u32 start, std::span<const li::VertexView> v) {
    fs(s)->log.push_back(std::format("vertices {} {} {}", start, v.size(), v.empty() ? 0u : v.back().stride));
  };
  h.draw_set_targets = [](li::RecordState* s, const li::HostList*, std::span<const u64> handles, u64 depth) {
    std::string v;
    for (const u64 x : handles) v += std::format("{:#x},", x);
    fs(s)->log.push_back(std::format("targets [{}] {:#x}", v, depth));
  };
  h.draw_draw = [](li::RecordState* s, const li::HostList* l, u32 a, u32 b, u32 c, u32 d) {
    fh(l)->touched = true;
    fs(s)->log.push_back(std::format("draw {} {} {} {}", a, b, c, d));
  };
  h.draw_draw_indexed = [](li::RecordState* s, const li::HostList* l, u32 a, u32 b, u32 c, i32 base, u32 d) {
    fh(l)->touched = true;
    fs(s)->log.push_back(std::format("indexed {} {} {} {} {}", a, b, c, base, d));
  };
  h.draw_dispatch = [](li::RecordState* s, const li::HostList* l, u32 x, u32 y, u32 z, bool threads) {
    fh(l)->touched = true;
    fs(s)->log.push_back(std::format("dispatch {} {} {} {}", x, y, z, threads ? "threads" : "groups"));
  };
  h.draw_dispatch_mesh = [](li::RecordState* s, const li::HostList* l, u32 x) {
    fh(l)->touched = true;
    fs(s)->log.push_back(std::format("mesh {}", x));
  };
  h.draw_execute_indirect = [](li::RecordState* s, const li::HostList*, u32 kind, u32 stride, u32 max, u64 arguments,
                               std::optional<u64> count) {
    fs(s)->log.push_back(std::format("indirect {} {} {} {} {}", kind, stride, max, arguments % 4096,
                                     count ? std::to_string(*count % 4096) : std::string("none")));
    return g.indirect_runs;
  };
  h.draw_queried = [](li::RecordState* s, const li::HostList*, bool ran) {
    fs(s)->log.push_back(std::format("queried {}", ran));
  };

  h.query_begin = [](const li::HostList* l, ob::This, u32 kind, u32 index) {
    fh(l)->log.push_back(std::format("begin {} {}", kind, index));
  };
  h.query_end = [](const li::HostList* l, ob::This, u32 kind, u32 index) {
    fh(l)->log.push_back(std::format("end {} {}", kind, index));
  };
  h.query_hand_over = [](const li::HostList* l) -> void* {
    fh(l)->log.push_back("hand over");
    return reinterpret_cast<void*>(uptr{0x77} + static_cast<uptr>(fh(l)->id));
  };
  h.query_take_over = [](const li::HostList* l, void* open) {
    fh(l)->log.push_back("take over " + hex(address_of(open)));
  };
  h.barriers_title_transition = [](const li::HostList*, usize resource, u32 sub, u32 before, u32 after) {
    g.transitions.push_back({u64{resource}, sub, before, after});
  };
  h.barriers_wait = [](const li::HostList* l, li::Wait wait) {
    fh(l)->log.push_back(std::format("wait {}", static_cast<int>(wait)));
  };
  h.barriers_sync_wait = [](const li::HostList* l) {
    ++g.sync_waits;
    fh(l)->log.push_back("sync wait");
  };
  h.barriers_title_groups = [](const li::HostList*, u32 count, const u8*) {
    g.groups += count;
    return true;
  };
  h.regions_touches_owned = [](usize where, usize) { return g.owned != 0 && where == g.owned; };
  h.regions_refused = [](li::Refused kind, usize, usize) { g.refused.push_back(kind); };
  h.pieces_holds = [](u64 where, u64) { return g.piece != 0 && where == g.piece; };
  h.pieces_refused_list_write = [](u64, u64) { ++g.refused_writes; };
  h.pipeline_bound = [](ob::This p) { g.bound = p; };
  h.rootsize_bound = [](bool compute, bool uav, u32 slot, u64) -> std::optional<u64> {
    if (uav) return std::nullopt;
    return u64{compute ? 100u : 200u} + slot;
  };
  h.cardzones_own_start = [](const li::HostList* l) { fh(l)->log.push_back("own start"); };
  return h;
}

bool same(const std::vector<std::string>& log, std::initializer_list<const char*> want) {
  bool ok = log.size() == want.size();
  usize i = 0;
  for (const char* w : want) {
    if (i < log.size() && log[i] != w) ok = false;
    ++i;
  }
  if (!ok) {
    std::printf("  got:");
    for (const auto& s : log) std::printf(" [%s]", s.c_str());
    std::printf("\n");
  }
  return ok;
}
std::vector<std::string> take(std::vector<std::string>& log) { return std::exchange(log, {}); }
std::vector<int> ids(const std::vector<const li::HostList*>& hosts) {
  std::vector<int> out;
  for (const li::HostList* h : hosts) out.push_back(fh(h)->id);
  return out;
}
}  // namespace

TEST(gpu_list_objects_with_no_host) {
  gpu::device::detail::reset_newer();
  li::set_list_hooks({});
  li::detail::reset();
  const ob::This dev = device();
  const ob::Iid unknown = ob::guid(9, 9, 9, {});

  // Allocators: any of their interfaces, a reset that frees nothing.
  ob::This allocator = nullptr;
  CHECK(at<CreateAllocator>(dev, 9)(dev, 0, &unknown, &allocator) == ob::kNoInterface && allocator == nullptr);
  CHECK(at<CreateAllocator>(dev, 9)(dev, 0, &li::kAllocatorIids[0], nullptr) == ob::kFalse);
  CHECK(at<CreateAllocator>(dev, 9)(dev, 3, &li::kAllocatorIids[0], &allocator) == ob::kOk);
  REQUIRE(allocator != nullptr);
  for (const ob::Iid& iid : li::kAllocatorIids) {
    ob::This same_one = nullptr;
    CHECK(at<Query>(allocator, 0)(allocator, &iid, &same_one) == ob::kOk && same_one == allocator);
    drop(allocator);
  }
  ob::This none = allocator;
  CHECK(at<Query>(allocator, 0)(allocator, &li::kListIids[0], &none) == ob::kNoInterface && none == nullptr);
  CHECK(at<Plain>(allocator, 8)(allocator) == ob::kOk);
  CHECK(at<Plain>(allocator, 9)(allocator) == ob::kOk);
  CHECK(at<Plain>(allocator, 10)(allocator) == ob::kNotImpl);

  // Lists: the layout the title's inlined code reads, every list interface.
  ob::This list = nullptr;
  CHECK(at<CreateList>(dev, 12)(dev, 1, 2, nullptr, nullptr, &li::kListIids[0], &list) == ob::kInvalidArg);
  CHECK(at<CreateList>(dev, 12)(dev, 1, 2, allocator, nullptr, &unknown, &list) == ob::kNoInterface);
  CHECK(at<CreateList>(dev, 12)(dev, 1, 2, allocator, nullptr, &li::kListIids[0], nullptr) == ob::kFalse);
  CHECK(at<CreateList>(dev, 12)(dev, 1, 2, allocator, nullptr, &li::kListIids[7], &list) == ob::kOk);
  REQUIRE(list != nullptr);
  const u8* const raw = reinterpret_cast<const u8*>(list);
  u32 kind = 0;
  std::memcpy(&kind, raw + 0x10, 4);
  CHECK(kind == 2 && at<u32 (*)(ob::This)>(list, 8)(list) == 2);
  bool zero = true;
  for (usize i = 0x18; i < 0x960; ++i) zero = zero && raw[i] == 0;
  CHECK(zero);  // the put pointer and every limit, and what the title's inline code keeps
  for (const ob::Iid& iid : li::kListIids) {
    ob::This same_one = nullptr;
    CHECK(at<Query>(list, 0)(list, &iid, &same_one) == ob::kOk && same_one == list);
    drop(list);
  }
  CHECK(at<Query>(list, 0)(list, &li::kAllocatorIids[0], &none) == ob::kNoInterface);
  CHECK(li::host_list(list) == nullptr && li::host_list(nullptr) == nullptr);
  CHECK(!li::state_of(list) && !li::recording(list) && !li::recording(allocator) && !li::recording(nullptr));
  CHECK(li::host_lists_of(list).empty() && li::host_lists_of(nullptr).empty() && !li::cut_list(nullptr));

  ob::This list_x = nullptr;
  const li::ListDesc desc{1, 0, 1, 16};
  CHECK(at<CreateListX>(dev, 73)(dev, nullptr, allocator, nullptr, &li::kListIids[6], &list_x) == ob::kInvalidArg);
  CHECK(at<CreateListX>(dev, 73)(dev, &desc, nullptr, nullptr, &li::kListIids[6], &list_x) == ob::kInvalidArg);
  CHECK(at<CreateListX>(dev, 73)(dev, &desc, allocator, nullptr, &li::kListIids[6], &list_x) == ob::kOk);
  REQUIRE(list_x != nullptr);
  CHECK(at<u32 (*)(ob::This)>(list_x, 8)(list_x) == 1);
  CHECK(drop(list_x) == 0);

  // Close and reset; the methods that record do nothing with no host.
  CHECK(at<Plain>(list, 9)(list) == ob::kOk);
  CHECK(at<Reset>(list, 10)(list, nullptr, nullptr) == ob::kInvalidArg);
  CHECK(at<Reset>(list, 10)(list, allocator, nullptr) == ob::kOk);
  CHECK(at<ResetX>(list, 137)(list, nullptr, nullptr, 0) == ob::kInvalidArg);
  CHECK(at<ResetX>(list, 137)(list, allocator, nullptr, 7) == ob::kOk);
  at<Draw>(list, 12)(list, 3, 1, 0, 0);
  at<DrawIndexed>(list, 13)(list, 3, 1, 0, -1, 0);
  at<Dispatch>(list, 14)(list, 1, 1, 1);
  at<DispatchX>(list, 78)(list, 1, 1, 1, 1 << 5);
  at<Dispatch>(list, 127)(list, 1, 1, 1);
  at<DispatchMeshX>(list, 98)(list, 1, 0, 0, 0);
  at<One>(list, 20)(list, 4);
  at<Table>(list, 35)(list, 0, 0x1000);
  at<Targets>(list, 50)(list, 0, nullptr, 0, nullptr);
  at<Sync>(list, 129)(list, 0, 0, 0, 0);
  at<Sync>(list, 130)(list, 0, 0, 0, 0);
  at<void (*)(ob::This)>(list, 33)(list);  // ignored state
  CHECK(at<u64 (*)(ob::This, u64, u64)>(list, 99)(list, 1, 2) == 0);
  CHECK(at<BarrierFn>(list, 26)(list, 0, nullptr) == 0);
  CHECK(at<Plain>(list, 11)(list) == ob::kNotImpl && at<Plain>(list, 148)(list) == ob::kNotImpl);

  // Bottom-of-pipe writes are made at once: nothing runs later.
  u64 word = ~u64{0};
  at<Write32>(list, 69)(list, address_of(&word), 0x1234'5678, 0, 0);
  CHECK(word == 0xffff'ffff'1234'5678);
  at<Write64>(list, 70)(list, address_of(&word), 0x1'0000'0002, 0, 0);
  CHECK(word == 0x1'0000'0002);
  at<Write64>(list, 70)(list, address_of(&word), 5, 0, 2);
  CHECK(word != 5 && word != 0);  // the system's clock
  at<Write64>(list, 70)(list, 0, 5, 0, 0);
  at<Write32>(list, 69)(list, 0, 5, 0, 0);
  // A wait is noted and cuts nothing.
  at<Wait32>(list, 71)(list, address_of(&word), 3, 1, 0xFFFF'FFFFu, 0);
  at<Wait64>(list, 72)(list, 0, 3, 1, 0);
  CHECK(!li::cut_list(list));

  // Query results: occlusion answers of a heap of ours, plausible values otherwise; nothing outside the buffer.
  const ob::This buffer = make_buffer(4096);
  REQUIRE(buffer != nullptr);
  u8* const data = bytes_of(buffer);
  std::memset(data, 0xaa, 4096);
  const qy::Desc heap_desc{qy::kHeapOcclusion, 8, 0};
  ob::This heap = nullptr;
  CHECK(at<CreateQueryHeap>(dev, 39)(dev, &heap_desc, &qy::kHeapIids[0], &heap) == ob::kOk);
  REQUIRE(heap != nullptr);
  const auto qword = [data](usize offset) {
    u64 v = 0;
    std::memcpy(&v, data + offset, 8);
    return v;
  };
  at<ResolveQueries>(list, 30)(list, heap, qy::kOcclusion, 6, 4, buffer, 16);  // clipped to the heap's 8
  CHECK(qword(8) == 0xaaaa'aaaa'aaaa'aaaa && qword(16) == qy::kOld && qword(24) == qy::kOld);
  CHECK(qword(32) == 0xaaaa'aaaa'aaaa'aaaa);
  at<ResolveQueries>(list, 30)(list, heap, qy::kOcclusion, 0, 8, buffer, 4096 - 56);  // would not fit
  CHECK(qword(4096 - 56) == 0xaaaa'aaaa'aaaa'aaaa);
  at<ResolveQueries>(list, 30)(list, heap, qy::kBinaryOcclusion, 0, 2, buffer, 64);
  CHECK(qword(64) == 1 && qword(72) == 1 && qword(80) == 0xaaaa'aaaa'aaaa'aaaa);
  at<ResolveQueries>(list, 30)(list, nullptr, qy::kOcclusion, 0, 1, buffer, 96);  // not a heap the layer answers
  CHECK(qword(96) == u64{1} << 20);
  at<ResolveQueries>(list, 30)(list, heap, qy::kPipelineStatistics, 0, 2, buffer, 128);
  bool zeros = true;
  for (usize i = 0; i < 22; ++i) zeros = zeros && qword(128 + i * 8) == 0;
  CHECK(zeros && qword(128 + 176) == 0xaaaa'aaaa'aaaa'aaaa);
  at<ResolveQueries>(list, 30)(list, heap, 9, 0, 1, buffer, 512);
  CHECK(qword(512) == 0 && qword(520) == 0 && qword(528) == 0xaaaa'aaaa'aaaa'aaaa);
  at<ResolveQueries>(list, 30)(list, heap, qy::kPipelineStatistics, 0, 2, buffer, 4096 - 168);  // 176 bytes: no room
  CHECK(qword(4096 - 168) == 0xaaaa'aaaa'aaaa'aaaa);
  at<ResolveQueries>(list, 30)(list, heap, qy::kBinaryOcclusion, 0, 1, nullptr, 0);  // no buffer
  at<ResolveQueries>(list, 30)(list, heap, qy::kTimestamp, 0, 1, buffer, 1024);
  CHECK(qword(1024) != 0xaaaa'aaaa'aaaa'aaaa);

  // An indirect execution with no host to run it is counted as dropped, once said per signature.
  const std::array<u32, 4> draw_argument = {0, 0, 0, 0};
  const ob::This signature = make_signature(16, std::span(&draw_argument, 1));
  REQUIRE(signature != nullptr);
  CHECK(li::take_indirect() == 0);
  at<Indirect>(list, 59)(list, signature, 4, buffer, 0, nullptr, 0);
  at<Indirect>(list, 59)(list, signature, 4, buffer, 0, nullptr, 0);
  at<Indirect>(list, 59)(list, nullptr, 4, buffer, 0, nullptr, 0);  // no signature: nothing
  CHECK(li::take_indirect() == 2 && li::take_indirect() == 0);

  // Newer titles' lists (a device made as ID3D12Device11): every slot from 0x1d8 on two later, and
  // three methods of their own.
  const auto* const older = list->table();
  u32 version = gpu::device::kCheckedVersion;
  ob::This newer_device = nullptr;
  CHECK(gpu::device::create(nullptr, &version, &gpu::device::kLevelIids[8], &newer_device) == ob::kOk);
  ob::This newer = make_list(allocator);
  REQUIRE(newer != nullptr);
  const auto* const table = newer->table();
  CHECK(table != older && table[58] == older[58] && table[61] == older[59] && table[62] == older[60]);
  CHECK(table[59] != older[59] && table[139] == older[137] && table[132] == older[130] && table[52] == older[52]);
  CHECK(table[142] != older[142] && table[146] != older[146] && table[148] != older[148]);
  // list.rs's old_and_newer_list_marker_slots_match_title_layout: SetMarker, BeginEvent and EndEvent at
  // 0x1c0..0x1d0 in both; InsertGpuMarker and InsertTimingMarker at 0x1d8 and 0x1e0 in newer lists only.
  for (const usize slot : {56u, 57u, 58u}) CHECK(table[slot] == older[slot] && older[slot] != older[55]);
  CHECK(older[56] != older[57] && older[57] != older[58] && table[60] != older[60] && table[59] != table[60]);
  at<void (*)(ob::This, u8, const void*, u32)>(newer, 59)(newer, 1, nullptr, 0);  // no PIX module: nothing
  at<void (*)(ob::This, u8)>(newer, 60)(newer, 1);
  CHECK(at<ResetX>(newer, 139)(newer, allocator, nullptr, 0) == ob::kOk);
  // Memory of the list's until its reset: zeroed, aligned, the CPU's to write.
  u8* const block = at<AllocateUpload>(newer, 148)(newer, 100, 64);
  REQUIRE(block != nullptr);
  CHECK(address_of(block) % 64 == 0 && block[0] == 0 && block[99] == 0);
  std::memset(block, 0x5a, 100);
  u8* const tiny = at<AllocateUpload>(newer, 148)(newer, 1, 0);
  CHECK(tiny != nullptr && tiny != block && address_of(tiny) % 16 == 0);
  CHECK(at<AllocateUpload>(newer, 148)(newer, 8, 48) == nullptr);  // not a power of two
  CHECK(at<AllocateUpload>(newer, 148)(nullptr, 8, 16) == nullptr);
  CHECK(at<AllocateUpload>(newer, 148)(newer, 0, 4096) != nullptr);
  at<void (*)(ob::This, u64)>(newer, 142)(newer, 0xffff);
  at<void (*)(ob::This, u32, const u8*)>(newer, 146)(newer, 0, nullptr);
  CHECK(at<Reset>(newer, 10)(newer, allocator, nullptr) == ob::kOk);  // the blocks go
  CHECK(drop(newer) == 0);
  gpu::device::detail::reset_newer();
  drop(newer_device);

  CHECK(drop(signature) == 0 && drop(heap) == 0 && drop(buffer) == 0);
  CHECK(drop(list) == 0 && drop(allocator) == 0);
}

TEST(gpu_list_guarded_recording) {
  gpu::device::detail::reset_newer();
  li::detail::reset();
  g = {};
  auto hooks = standin();
  hooks.descriptor_dsv_record = [](u64 handle, ob::This*, D3D12_DEPTH_STENCIL_VIEW_DESC*, bool*) {
    g.executed.push_back(hex(handle));
    return false;
  };
  li::set_list_hooks(hooks);
  const ob::This allocator = make_allocator();
  REQUIRE(allocator != nullptr);
  const ob::This list = make_list(allocator);
  REQUIRE(list != nullptr && host_of(list) != nullptr);
  FakeHost* const host = host_of(list);
  const ob::This a = make_buffer(64), b = make_buffer(64);
  REQUIRE(a != nullptr && b != nullptr);

  // A whole-buffer self-copy is a no-op. Moving a range within a buffer
  // and copying to a different buffer still reach the deferred copy path.
  at<CopyResource>(list, 17)(list, a, a);
  CHECK(!host->touched && host->copies.empty());
  at<CopyBuffer>(list, 15)(list, a, 32, a, 0, 32);
  at<CopyResource>(list, 17)(list, b, a);
  REQUIRE(host->copies.size() == 2);
  CHECK(host->copies[0].src == bytes_of(a) && host->copies[0].dst == bytes_of(a) + 32 && host->copies[0].len == 32);
  CHECK(host->copies[1].src == bytes_of(a) && host->copies[1].dst == bytes_of(b) && host->copies[1].len == 64);

  // No depth or stencil plane means no descriptor lookup.
  using ClearDsv = void (*)(ob::This, u64, u32, f32, u8, u32, const li::Rect*);
  const auto clear = at<ClearDsv>(list, 51);
  clear(list, 1, 0, 1.f, 0, 0, nullptr);
  clear(list, 2, 4, 1.f, 0, 0, nullptr);
  clear(list, 3, 1, 1.f, 0, 0, nullptr);
  clear(list, 4, 2, 1.f, 0, 0, nullptr);
  CHECK(same(take(g.executed), {"0x3", "0x4"}));

  const qy::Desc desc{qy::kHeapOcclusion, 4, 0};
  ob::This heap = nullptr;
  REQUIRE(at<CreateQueryHeap>(device(), 39)(device(), &desc, &qy::kHeapIids[0], &heap) == ob::kOk);
  const auto resolve = at<ResolveQueries>(list, 30);
  resolve(list, heap, qy::kOcclusion, 0, 0, b, 0);
  resolve(list, heap, qy::kOcclusion, 4, 1, b, 0);
  resolve(list, heap, qy::kOcclusion, 0, 1, b, 4);
  resolve(list, heap, qy::kOcclusion, 0, 2, b, 56);
  resolve(list, heap, qy::kOcclusion, 0, 1, b, ~u64{0} - 7);
  resolve(list, heap, qy::kTimestamp, 0, 1, b, 4);
  resolve(list, heap, qy::kPipelineStatistics, 0, 1, b, 0);
  CHECK(host->writes.empty() && host->answers.empty());
  // The last two answers exactly fit, even though the request extends
  // beyond the heap. Their backing must survive the title releasing it.
  resolve(list, heap, qy::kOcclusion, 2, ~u32{0}, b, 48);
  CHECK(drop(heap) == 0);
  REQUIRE(host->answers.size() == 1 && host->writes.size() == 2);
  CHECK(std::get<0>(host->writes[0]) == bytes_of(b) + 48 && std::get<0>(host->writes[1]) == bytes_of(b) + 56);
  CHECK(std::get<1>(host->writes[1]).kind == qu::Written::Kind::Answer);
  CHECK(std::get<1>(host->writes[1]).value == host->answers[0]->answer(3));

  const std::array<u32, 4> draw = {0, 0, 0, 0};
  const ob::This signature = make_signature(16, std::span(&draw, 1));
  const ob::This short_stride = make_signature(12, std::span(&draw, 1));
  REQUIRE(signature != nullptr && short_stride != nullptr);
  FakeState* const state = state_of(list);
  (void)take(state->log);
  const auto indirect = at<Indirect>(list, 59);
  indirect(list, signature, 0, a, 0, nullptr, 0);
  CHECK(state->log.empty() && li::take_indirect() == 0);
  indirect(list, short_stride, 1, a, 0, nullptr, 0);
  indirect(list, signature, 2, a, 36, nullptr, 0);
  indirect(list, signature, 2, a, 2, nullptr, 0);
  indirect(list, signature, 1, a, ~u64{0} - 3, nullptr, 0);
  indirect(list, signature, 2, a, 32, b, 64);
  indirect(list, signature, 2, a, 32, b, 2);
  CHECK(state->log.empty() && li::take_indirect() == 6);
  indirect(list, signature, 2, a, 32, b, 60);
  const auto expected = std::format("indirect 0 16 2 {} {}", address_of(bytes_of(a) + 32) % 4096,
                                    address_of(bytes_of(b) + 60) % 4096);
  CHECK(same(take(state->log), {expected.c_str(), "queried true"}));
  CHECK(li::take_indirect() == 0);
  CHECK(drop(list) == 0 && drop(allocator) == 0);
  CHECK(drop(short_stride) == 0 && drop(signature) == 0 && drop(a) == 0 && drop(b) == 0);
  li::detail::reset();
  li::set_list_hooks({});
}

TEST(gpu_list_upload_arena) {
  li::detail::reset();
  g = {};
  li::set_list_hooks(standin());
  u32 version = gpu::device::kCheckedVersion;
  ob::This newer_device = nullptr;
  REQUIRE(gpu::device::create(nullptr, &version, &gpu::device::kLevelIids[8], &newer_device) == ob::kOk);
  const ob::This allocator = make_allocator();
  REQUIRE(allocator != nullptr);
  const ob::This list = make_list(allocator);
  REQUIRE(list != nullptr);
  const auto upload = at<AllocateUpload>(list, 148);
  const auto filled = [](const u8* p, usize n, u8 byte) {
    return std::all_of(p, p + n, [byte](u8 b) { return b == byte; });
  };

  // A half-chunk fits. Empty, oversized and over-aligned requests must leave the cursor alone.
  u8* const first = upload(list, 32768, 4096);
  REQUIRE(first != nullptr);
  CHECK(address_of(first) % 4096 == 0 && filled(first, 32768, 0));
  std::memset(first, 0x11, 32768);
  u8* const empty = upload(list, 0, 4096);
  u8* const other = upload(list, 0, 4096);
  REQUIRE(empty != nullptr && other != nullptr);
  CHECK(empty != other && address_of(empty) % 4096 == 0 && address_of(other) % 4096 == 0);
  u8* const large = upload(list, 32769, 64);
  u8* const wide = upload(list, 16, 8192);
  REQUIRE(large != nullptr && wide != nullptr);
  CHECK(address_of(large) % 64 == 0 && filled(large, 32769, 0));
  CHECK(address_of(wide) % 8192 == 0 && filled(wide, 16, 0));
  std::memset(large, 0x22, 32769);
  std::memset(wide, 0x33, 16);
  u8* const next = upload(list, 128, 4096);
  REQUIRE(next != nullptr);
  CHECK(address_of(next) == address_of(first) + 32768 && next != empty && next != other);
  CHECK(filled(next, 128, 0));
  std::memset(next, 0x44, 128);

  // This crosses 64 KiB. Keep both chunks and the standalone blocks alive with the submission.
  u8* const fresh = upload(list, 32768, 4096);
  REQUIRE(fresh != nullptr);
  CHECK(address_of(fresh) % 4096 == 0 && filled(fresh, 32768, 0));
  std::memset(fresh, 0x55, 32768);
  CHECK(same(take(state_of(list)->log),
             {"pipeline 0x0", "block 0 32768", "block 0 0", "block 0 0", "block 0 32769",
              "block 0 16", "block 0 128", "block 0 32768"}));
  CHECK(at<Plain>(list, 9)(list) == ob::kOk);
  qu::Taken taken = li::detach(std::span(&list, 1));
  REQUIRE(li::hosts_of(taken).size() == 1);
  CHECK(at<Reset>(list, 10)(list, allocator, nullptr) == ob::kOk);
  u8* const again = upload(list, 128, 4096);
  REQUIRE(again != nullptr);
  CHECK(address_of(again) % 4096 == 0 && filled(again, 128, 0));
  std::memset(again, 0x66, 128);
  CHECK(filled(first, 32768, 0x11) && filled(large, 32769, 0x22) && filled(wide, 16, 0x33));
  CHECK(filled(next, 128, 0x44) && filled(fresh, 32768, 0x55));
  li::recycle(std::move(taken));
  CHECK(filled(again, 128, 0x66));

  CHECK(drop(list) == 0 && drop(allocator) == 0);
  li::detail::reset();
  li::set_list_hooks({});
  gpu::device::detail::reset_newer();
  drop(newer_device);
}

TEST(gpu_list_split_abandoned_tail_keeps_slots_and_uploads) {
  gpu::device::detail::reset_newer();
  li::detail::reset();
  g = {};
  li::set_list_hooks(standin());
  u32 version = gpu::device::kCheckedVersion;
  ob::This newer_device = nullptr;
  REQUIRE(gpu::device::create(nullptr, &version, &gpu::device::kLevelIids[8], &newer_device) == ob::kOk);
  const ob::This allocator = make_allocator();
  REQUIRE(allocator != nullptr);
  const ob::This list = make_list(allocator);
  REQUIRE(list != nullptr);
  FakeState* const recorded = state_of(list);
  const auto upload = at<AllocateUpload>(list, 148);
  u8* const bytes = upload(list, 128, 64);
  REQUIRE(bytes != nullptr);
  std::memset(bytes, 0x37, 128);
  u32 value = 0;
  for (u32 i = 1; i <= 3; ++i) {
    at<Draw>(list, 12)(list, i, 1, 0, 0);
    if (i < 3) at<Wait32>(list, 73)(list, address_of(&value), 3, i, 0xFFFF'FFFFu, 0);
  }
  CHECK(at<Plain>(list, 9)(list) == ob::kOk);
  auto parts = li::detach_parts(std::span(&list, 1));
  REQUIRE(parts.size() == 3);
  CHECK(at<Reset>(list, 10)(list, allocator, nullptr) == ob::kOk);
  CHECK(state_of(list) != recorded);
  u8* const fresh = upload(list, 128, 64);
  REQUIRE(fresh != nullptr);
  std::memset(fresh, 0x69, 128);

  // Two issued submissions still own the old recording when queue
  // destruction drops the blocked tail. Only the first fence lands.
  (void)take(recorded->log);
  parts.back().taken = qu::Taken{};
  REQUIRE(g.states_dropped == 0 && li::detail::spare_states() == 0);
  li::recycle(std::move(parts.front().taken));
  REQUIRE(g.states_dropped == 0 && li::detail::spare_states() == 0);
  CHECK(recorded->log.empty());
  CHECK(std::all_of(bytes, bytes + 128, [](u8 b) { return b == 0x37; }));
  li::recycle(std::move(parts[1].taken));
  REQUIRE(g.states_dropped == 0 && li::detail::spare_states() == 1);
  CHECK(same(take(recorded->log), {"clear"}));
  CHECK(fresh[0] == 0x69);
  CHECK(drop(list) == 0 && drop(allocator) == 0);
  li::detail::reset();
  CHECK(g.hosts_made + g.closed_made == g.hosts_dropped && g.states_made == g.states_dropped);
  li::set_list_hooks({});
  gpu::device::detail::reset_newer();
  drop(newer_device);
}

TEST(gpu_list_split_bundled_recordings_retire_independently) {
  gpu::device::detail::reset_newer();
  li::detail::reset();
  g = {};
  li::set_list_hooks(standin());
  const ob::This allocator = make_allocator();
  REQUIRE(allocator != nullptr);
  const ob::This a = make_list(allocator), b = make_list(allocator);
  REQUIRE(a != nullptr && b != nullptr);
  u32 value = 0;
  const ob::This pair[] = {a, b};
  for (const auto list : pair) {
    at<Draw>(list, 12)(list, 1, 1, 0, 0);
    at<Wait32>(list, 71)(list, address_of(&value), 3, 1, 0xFFFF'FFFFu, 0);
    at<Draw>(list, 12)(list, 2, 1, 0, 0);
    CHECK(at<Plain>(list, 9)(list) == ob::kOk);
  }
  FakeState* const first = state_of(a);
  FakeState* const second = state_of(b);
  (void)take(first->log);
  (void)take(second->log);
  auto parts = li::detach_parts(pair);
  REQUIRE(parts.size() == 3 && li::hosts_of(parts[1].taken).size() == 2);
  // The middle submission holds A's tail and B's head. Releasing it
  // early must not recycle A while its first submission is still live.
  li::recycle(std::move(parts[1].taken));
  REQUIRE(g.states_dropped == 0 && li::detail::spare_states() == 0);
  li::recycle(std::move(parts[2].taken));
  REQUIRE(g.states_dropped == 0 && li::detail::spare_states() == 1);
  CHECK(first->log.empty() && same(take(second->log), {"clear"}));
  parts.clear();  // A's only remaining owner is discarded, not pooled.
  CHECK(g.states_dropped == 1 && li::detail::spare_states() == 1);
  CHECK(drop(a) == 0 && drop(b) == 0 && drop(allocator) == 0);
  li::detail::reset();
  CHECK(g.hosts_made + g.closed_made == g.hosts_dropped && g.states_made == g.states_dropped);
  li::set_list_hooks({});
}

TEST(gpu_list_split_queue_drop_races_fence_recycle) {
  gpu::device::detail::reset_newer();
  li::detail::reset();
  g = {};
  li::set_list_hooks(standin());
  const ob::This allocator = make_allocator();
  REQUIRE(allocator != nullptr);
  u32 value = 0;
  for (int i = 0; i < 16; ++i) {
    const ob::This list = make_list(allocator);
    REQUIRE(list != nullptr);
    at<Draw>(list, 12)(list, 1, 1, 0, 0);
    at<Wait32>(list, 71)(list, address_of(&value), 3, 1, 0xFFFF'FFFFu, 0);
    at<Draw>(list, 12)(list, 2, 1, 0, 0);
    CHECK(at<Plain>(list, 9)(list) == ob::kOk);
    auto parts = li::detach_parts(std::span(&list, 1));
    REQUIRE(parts.size() == 2);
    const int before = g.states_dropped;
    constexpr auto reuse = gpu::perf_flags::Flag::OptListReuse;
    gpu::perf_flags::detail::force(reuse, i % 2 != 0);
    std::barrier start(2);
    std::thread cancel([&] {
      start.arrive_and_wait();
      parts[1].taken = qu::Taken{};
    });
    start.arrive_and_wait();
    li::recycle(std::move(parts[0].taken));
    cancel.join();
    gpu::perf_flags::detail::force(reuse, std::nullopt);
    // Whichever owner finishes last, the recording is either destroyed
    // once or cleared and available for reuse once.
    CHECK(g.states_dropped - before + static_cast<int>(li::detail::spare_states()) == 1);
    CHECK(drop(list) == 0);
    li::detail::reset();
    CHECK(g.hosts_made + g.closed_made == g.hosts_dropped && g.states_made == g.states_dropped);
  }
  CHECK(drop(allocator) == 0);
  li::set_list_hooks({});
}

TEST(gpu_list_recording_cuts_and_submissions) {
  gpu::device::detail::reset_newer();
  li::detail::reset();
  g = {};
  li::set_list_hooks(standin());
  const ob::This allocator = make_allocator();
  REQUIRE(allocator != nullptr);
  const ob::Object pipeline_object{nullptr}, other_pipeline{nullptr};
  const ob::This pipeline = &pipeline_object;
  const std::string p = hex(address_of(pipeline));

  // A list is made with a host list, open, and a draw state that has its first pipeline.
  const ob::This list = make_list(allocator, pipeline);
  REQUIRE(list != nullptr);
  FakeHost* const h0 = host_of(list);
  REQUIRE(h0 != nullptr);
  CHECK(h0->open && g.hosts_made == 1 && g.states_made == 1 && li::recording(list) && !li::recording(allocator));
  CHECK(same(take(state_of(list)->log), {("pipeline " + p).c_str()}));
  CHECK(li::host_lists_of(list) == std::vector<const li::HostList*>{li::host_list(list)});

  // The title's state reaches the draw state as it is passed.
  const li::Viewport two_viewports[2] = {{0, 0, 1, 1, 0, 1}, {0, 0, 640, 360, 0, 1}};
  const li::Rect rect{0, 0, 4, 4};
  const std::array<f32, 4> factor = {0, 0, 0, 0.5f};
  const ob::This two_heaps[2] = {allocator, allocator};
  const u32 values[3] = {1, 2, 3};
  const li::IndexView index{0x4000, 12, 57};
  const li::VertexView vertices[2] = {{0x5000, 64, 16}, {0x6000, 64, 24}};
  u64 nine[9];
  for (u64 i = 0; i < 9; ++i) nine[i] = 0x9000 + i;
  const u64 first_target = 0x10000, depth = 0x7700;
  at<One>(list, 20)(list, 4);
  at<void (*)(ob::This, u32, const li::Viewport*)>(list, 21)(list, 2, two_viewports);
  at<void (*)(ob::This, u32, const li::Rect*)>(list, 22)(list, 1, &rect);
  at<void (*)(ob::This, u32, const li::Rect*)>(list, 22)(list, 3, nullptr);
  at<void (*)(ob::This, const std::array<f32, 4>*)>(list, 23)(list, &factor);
  at<void (*)(ob::This, const std::array<f32, 4>*)>(list, 23)(list, nullptr);
  at<One>(list, 24)(list, 7);
  at<void (*)(ob::This, f32, f32)>(list, 68)(list, 0.25f, 0.75f);
  at<void (*)(ob::This, u32, const ob::This*)>(list, 32)(list, 2, two_heaps);
  at<void (*)(ob::This)>(list, 33)(list);
  at<void (*)(ob::This)>(list, 34)(list);
  at<Table>(list, 35)(list, 3, 0x1000);
  at<Table>(list, 36)(list, 4, 0x2000);
  at<Constant>(list, 37)(list, 1, 42, 2);
  at<Constant>(list, 38)(list, 1, 43, 3);
  at<Constants>(list, 39)(list, 2, 3, values, 5);
  at<Constants>(list, 40)(list, 2, 3, nullptr, 6);
  at<Table>(list, 41)(list, 4, 0xabc0);
  at<Table>(list, 42)(list, 5, 0xabd0);
  at<Table>(list, 43)(list, 6, 0xabe0);
  at<Table>(list, 44)(list, 7, 0xabf0);
  at<Table>(list, 45)(list, 8, 0xac00);
  at<Table>(list, 46)(list, 9, 0xac10);
  at<void (*)(ob::This, const li::IndexView*)>(list, 47)(list, &index);
  at<void (*)(ob::This, const li::IndexView*)>(list, 47)(list, nullptr);
  at<void (*)(ob::This, u32, u32, const li::VertexView*)>(list, 48)(list, 1, 2, vertices);
  at<void (*)(ob::This, u32, u32, const li::VertexView*)>(list, 48)(list, 3, 4, nullptr);
  at<Targets>(list, 50)(list, 3, &first_target, 1, &depth);
  at<Targets>(list, 50)(list, 9, nine, 0, nullptr);
  at<Targets>(list, 50)(list, 9, &first_target, 1, nullptr);
  at<Targets>(list, 50)(list, 2, nullptr, 1, &depth);
  CHECK(same(take(state_of(list)->log),
             {"topology 4", "viewports 2 640", "scissors 1", "scissors 0", "blend 0.5", "blend none", "stencil 7",
              "bounds 0.25 0.75", "heaps 2", "table c 3 0x1000", "table g 4 0x2000", "constants c 1 [42,] 2",
              "constants g 1 [43,] 3", "constants c 2 [1,2,3,] 5", "constants g 2 [] 6", "view c 4 0xabc0 0",
              "view g 5 0xabd0 0", "view c 6 0xabe0 106", "view g 7 0xabf0 207", "view c 8 0xac00 0",
              "view g 9 0xac10 0", "index 0x4000 12 57", "index none", "vertices 1 2 24", "clear vertices 3 4",
              "targets [0x10000,0x10080,0x10100,] 0x7700",
              "targets [0x9000,0x9001,0x9002,0x9003,0x9004,0x9005,0x9006,0x9007,0x9008,] 0x0",
              "targets [0x10000,0x10080,0x10100,0x10180,0x10200,0x10280,0x10300,0x10380,0x10400,] 0x0",
              "targets [] 0x7700"}));
  CHECK(!h0->touched);

  // Draws and dispatches, counted.
  at<Draw>(list, 12)(list, 3, 1, 0, 0);
  at<DrawIndexed>(list, 13)(list, 6, 2, 1, -2, 3);
  at<Dispatch>(list, 14)(list, 1, 2, 3);
  at<DispatchX>(list, 78)(list, 8, 8, 1, 1 << 5);
  at<DispatchX>(list, 78)(list, 8, 8, 1, 1 << 15);
  at<Dispatch>(list, 127)(list, 5, 1, 1);
  at<DispatchMeshX>(list, 98)(list, 6, 0, 0, 0);
  at<DispatchMeshX>(list, 98)(list, 6, 0, 0x1000, 0);  // indirect: dropped
  at<void (*)(ob::This, ob::This)>(list, 25)(list, &other_pipeline);
  CHECK(same(take(state_of(list)->log),
             {"draw 3 1 0 0", "indexed 6 2 1 -2 3", "dispatch 1 2 3 groups", "dispatch 8 8 1 threads",
              "dispatch 8 8 1 groups", "mesh 5", "mesh 6", ("pipeline " + hex(address_of(&other_pipeline))).c_str()}));
  CHECK(g.bound == &other_pipeline && h0->touched);

  // Indirect execution: one argument, its records in a buffer; the console's single-pass dispatch runs as a
  // dispatch; what the draw state does not run is counted.
  const ob::This buffer = make_buffer(4096);
  REQUIRE(buffer != nullptr);
  const u64 buffer_at = address_of(bytes_of(buffer)) % 4096;
  const std::array<u32, 4> single = {105, 0, 0, 0}, plain_draw = {0, 0, 0, 0};
  const std::array<u32, 4> two[2] = {{0, 0, 0, 0}, {1, 0, 0, 0}};
  const ob::This s_single = make_signature(12, std::span(&single, 1));
  const ob::This s_draw = make_signature(16, std::span(&plain_draw, 1));
  const ob::This s_two = make_signature(36, two);
  (void)li::take_indirect();
  at<Indirect>(list, 59)(list, s_single, 7, buffer, 16, nullptr, 0);
  at<Indirect>(list, 59)(list, s_draw, 4, buffer, 32, buffer, 8);
  g.indirect_runs = false;
  at<Indirect>(list, 59)(list, s_draw, 4, buffer, 32, buffer, 8);
  at<Indirect>(list, 59)(list, s_two, 4, buffer, 0, nullptr, 0);     // two arguments
  at<Indirect>(list, 59)(list, s_draw, 4, nullptr, 0, nullptr, 0);   // arguments in no buffer
  g.indirect_runs = true;
  CHECK(same(take(state_of(list)->log),
             {std::format("indirect 2 12 7 {} none", (buffer_at + 16) % 4096).c_str(),
              std::format("indirect 0 16 4 {} {}", (buffer_at + 32) % 4096, (buffer_at + 8) % 4096).c_str(),
              "queried true",
              std::format("indirect 0 16 4 {} {}", (buffer_at + 32) % 4096, (buffer_at + 8) % 4096).c_str(),
              "queried false"}));
  CHECK(li::take_indirect() == 3);

  // Queries and barrier groups go to their parts with the host list.
  at<void (*)(ob::This, ob::This, u32, u32)>(list, 28)(list, nullptr, 0, 5);
  at<void (*)(ob::This, ob::This, u32, u32)>(list, 29)(list, nullptr, 0, 5);
  CHECK(same(take(h0->log), {"begin 0 5", "end 0 5"}));

  // Reset: the host list opens again, the state takes the pipeline.
  CHECK(at<Reset>(list, 10)(list, allocator, pipeline) == ob::kOk);
  CHECK(h0->resets == 1 && !h0->touched && same(take(h0->log), {"own start"}));
  CHECK(same(take(state_of(list)->log), {("reset " + p).c_str()}));

  // A wait before any work cuts nothing: it stands before the host list.
  u32 value32 = 0;
  u64 value64 = 0;
  at<Wait32>(list, 71)(list, address_of(&value32), 3, 5, 0xFFFF'FFFFu, 0);
  CHECK(li::cut_list(list) && host_of(list) == h0 && g.hosts_made == 1 && h0->closes == 0);
  // A wait after work cuts the list: the host list so far is closed and kept, a new one takes what the title
  // set so far and its open queries.
  at<Draw>(list, 12)(list, 3, 1, 0, 0);
  at<Wait64>(list, 72)(list, address_of(&value64), 7, 9, 0);
  FakeHost* const h1 = host_of(list);
  CHECK(h1 != h0 && h1->open && g.hosts_made == 2 && h0->closes == 1 && !h0->open);
  CHECK(same(take(h0->log), {"hand over"}) && same(take(h1->log), {"take over 0x77"}));
  CHECK(same(take(state_of(list)->log), {"draw 3 1 0 0", "replay on 1"}));
  CHECK(ids(li::host_lists_of(list)) == std::vector<int>({0, 1}));
  // A wait right after another joins it.
  at<Wait32>(list, 71)(list, address_of(&value32), 3, 6, 0xFFFF'FFFFu, 0);
  CHECK(host_of(list) == h1 && g.hosts_made == 2);
  at<Draw>(list, 12)(list, 1, 1, 0, 0);
  CHECK(at<Plain>(list, 9)(list) == ob::kOk && h1->closes == 1);
  // Its tables' slots stay with it until both submissions have finished.
  const ob::This named[3] = {list, nullptr, list};
  li::tables_done(named);
  FakeState* const state0 = state_of(list);
  CHECK(same(take(state0->log), {"draw 1 1 0 0"}));

  // The submission takes it part by part: an entry begins at every part with waits.
  std::vector<qu::Part> parts = li::detach_parts(named);
  REQUIRE(parts.size() == 2);
  CHECK(parts[0].waits.size() == 1 && parts[0].waits[0].address == address_of(&value32) && parts[0].waits[0].mask == 0xFFFF'FFFFu);
  CHECK(parts[0].waits[0].comparison == 3 && parts[0].waits[0].reference == 5);
  CHECK(ids(li::hosts_of(parts[0].taken)) == std::vector<int>({0}) && parts[0].taken.order() == std::vector<usize>{0});
  CHECK(parts[1].waits.size() == 2 && !parts[1].waits[0].mask && parts[1].waits[1].reference == 6);
  CHECK(ids(li::hosts_of(parts[1].taken)) == std::vector<int>({1}) && parts[1].taken.order() == std::vector<usize>{0});
  // The list is left a closed host list and a state for its next reset.
  FakeHost* const h2 = host_of(list);
  CHECK(h2 != h1 && !h2->open && g.closed_made == 1 && g.states_made == 2 && state_of(list) != state0);
  CHECK(!li::cut_list(list) && li::host_lists_of(list).size() == 1);
  CHECK(h0->mark.has_value() && !h0->mark->syncs && !h0->mark->again && !h0->mark->worked && !h1->mark);
  // Once run, the host lists are given back and kept, and the state cleared and kept.
  li::recycle(std::move(parts[0].taken));
  CHECK(li::detail::idle() == Kept(1, 0) && li::detail::spare_states() == 0 && h0->releases == 1);
  h1->scratch = 4096;
  li::recycle(std::move(parts[1].taken));
  CHECK(li::detail::idle() == Kept(2, 4096) && li::detail::spare_states() == 1);
  CHECK(same(take(state0->log), {"clear"}) && g.hosts_dropped == 0 && g.states_dropped == 0);
  li::recycle(qu::Taken());
  parts.clear();

  // The next cut takes one of them, opened, and makes none; a reset lets the parts not submitted go.
  CHECK(at<Reset>(list, 10)(list, allocator, nullptr) == ob::kOk && h2->open);
  at<Draw>(list, 12)(list, 1, 1, 0, 0);
  at<Wait32>(list, 71)(list, address_of(&value32), 3, 5, 0xFFFF'FFFFu, 0);
  CHECK(host_of(list) == h1 && h1->opens == 1 && g.hosts_made == 2 && li::detail::idle().first == 1);
  CHECK(li::detail::idle().second == 0 && li::cut_list(list));
  CHECK(at<Reset>(list, 10)(list, allocator, nullptr) == ob::kOk);
  CHECK(g.hosts_dropped == 1 && !li::cut_list(list) && li::host_lists_of(list).size() == 1);  // h2 went

  // Lists without waits: each taken once however often it is named; a list submitted again with no reset is
  // marked so, with whether its first submission did work, and with the title's waits for earlier work.
  const ob::This second = make_list(allocator);
  REQUIRE(second != nullptr);
  FakeHost* const m0 = host_of(second);
  at<Draw>(second, 12)(second, 1, 1, 0, 0);
  at<Sync>(second, 130)(second, 0, 0, 0, 0);
  CHECK(g.sync_waits == 1 && same(take(m0->log), {"sync wait"}));
  at<Plain>(second, 9)(second);
  const ob::This both[4] = {second, list, nullptr, second};
  li::tables_done(both);
  CHECK(same(take(state_of(second)->log), {"pipeline 0x0", "draw 1 1 0 0", "tables done", "tables done"}));
  qu::Taken taken = li::detach(both);
  CHECK(li::hosts_of(taken).size() == 2 && li::hosts_of(taken)[0] == as_host(m0) && li::hosts_of(taken)[1] == as_host(h1));
  CHECK(taken.order() == std::vector<usize>({0, 1, 0}));
  CHECK(m0->mark && m0->mark->syncs && !m0->mark->again && !m0->mark->worked);
  CHECK(h1->mark && !h1->mark->syncs && !h1->mark->again);
  CHECK(li::detail::idle().first == 0 && li::detail::spare_states() == 0);  // the spare ones were taken
  FakeHost* const m1 = host_of(second);
  CHECK(m1 != m0 && !m1->touched);
  qu::Taken again = li::detach(std::span(both, 1));
  CHECK(li::hosts_of(again).size() == 1 && li::hosts_of(again)[0] == as_host(m1));
  CHECK(m1->mark && m1->mark->syncs && m1->mark->again && m1->mark->worked);
  // A host list that keeps more scratch than the idle ones may is let go.
  m1->scratch = li::detail::kIdleMostBytes + 1;
  const int dropped = g.hosts_dropped;
  li::recycle(std::move(again));
  CHECK(g.hosts_dropped == dropped + 1 && li::detail::idle().first == 0);
  // Taken lists nobody runs are let go with what they hold.
  { const qu::Taken gone = std::move(taken); }
  CHECK(g.hosts_dropped == dropped + 3);

  // Bottom-of-pipe writes into memory a wait has named end their host list, where submissions are sent ahead.
  g.late = true;
  u64 slot = 0, other = 0;
  const ob::This writer = make_list(allocator);
  REQUIRE(writer != nullptr);
  FakeHost* const w0 = host_of(writer);
  at<Wait64>(writer, 72)(writer, address_of(&slot), 7, 1, 0);  // names the slot
  at<Draw>(writer, 12)(writer, 1, 1, 0, 0);
  at<Write64>(writer, 70)(writer, address_of(&other), 4, 0, 0);  // not waited for: where it stands
  CHECK(host_of(writer) == w0 && w0->writes.size() == 1 && !w0->ends);
  at<Write64>(writer, 70)(writer, address_of(&slot), 5, 0, 0);
  FakeHost* const w1 = host_of(writer);
  CHECK(w1 != w0 && w0->ends && w0->closes == 1 && w0->writes.size() == 2 && w1->writes.empty() && w1->open);
  CHECK(std::get<0>(w0->writes[1]) == reinterpret_cast<u8*>(&slot) && std::get<1>(w0->writes[1]).value == 5);
  CHECK(std::get<2>(w0->writes[1]) == 8);
  // Nothing recorded since: the next such write joins the part before.
  at<Write32>(writer, 69)(writer, address_of(&slot) + 4, 6, 0, 0);
  CHECK(host_of(writer) == w1 && w0->writes.size() == 3 && std::get<2>(w0->writes[2]) == 4 && w1->writes.empty());
  // Clocks are never waited for; a write at a piece's address is refused; one into memory the GPU owns is said.
  at<Write64>(writer, 70)(writer, address_of(&slot), 0, 0, 1);
  CHECK(w1->writes.size() == 1 && std::get<1>(w1->writes[0]).kind == qu::Written::Kind::GpuTimestamp);
  g.piece = address_of(&other);
  at<Write64>(writer, 70)(writer, address_of(&other), 4, 0, 0);
  CHECK(g.refused_writes == 1 && w1->writes.size() == 1);
  g.piece = 0;
  g.owned = address_of(&other);
  at<Write32>(writer, 69)(writer, address_of(&other), 4, 0, 0);
  CHECK(g.refused == std::vector<li::Refused>{li::Refused::Write} && w1->writes.size() == 2);
  g.owned = 0;
  at<Write64>(writer, 70)(writer, address_of(&slot), 7, 0, 0);  // after work again: ends this one too
  CHECK(host_of(writer) != w1 && w1->ends && w1->writes.size() == 3);
  // Without submissions sent ahead nothing is in the air to wait behind.
  g.late = false;
  FakeHost* const w2 = host_of(writer);
  at<Draw>(writer, 12)(writer, 1, 1, 0, 0);
  at<Write64>(writer, 70)(writer, address_of(&slot), 8, 0, 0);
  CHECK(host_of(writer) == w2 && w2->writes.size() == 1 && !w2->ends);
  // The wait stands before the first part; the parts without waits join its entry, in order.
  CHECK(li::cut_list(writer));
  std::vector<qu::Part> written = li::detach_parts(std::span(&writer, 1));
  REQUIRE(written.size() == 1);
  CHECK(written[0].waits.size() == 1 && li::hosts_of(written[0].taken).size() == 3);
  CHECK(li::hosts_of(written[0].taken)[0] == as_host(w0) && li::hosts_of(written[0].taken)[2] == as_host(w2));
  CHECK(written[0].taken.order() == std::vector<usize>({0, 1, 2}));
  written.clear();

  // Through a queue: the lists before the first that waits run at once, the rest when the value is there.
  li::detail::reset();
  qu::set_queue_hooks({});
  li::install();
  qu::QueueHooks queue_hooks = qu::queue_hooks();
  CHECK(queue_hooks.list_cut == &li::cut_list && queue_hooks.list_recycle == &li::recycle);
  queue_hooks.host = [] { return true; };
  queue_hooks.host_execute = [](std::span<const ob::This> lists) {
    std::string s = "run";
    for (const ob::This l : lists)
      for (const li::HostList* h : li::host_lists_of(l)) s += std::format(" {}", fh(h)->id);
    g.executed.push_back(s);
  };
  queue_hooks.host_execute_taken = [](const qu::Taken& t) {
    std::string s = "taken";
    const auto hosts = li::hosts_of(t);
    for (const usize place : t.order()) s += std::format(" {}", fh(hosts[place])->id);
    g.executed.push_back(s);
  };
  qu::set_queue_hooks(queue_hooks);
  const qu::Desc queue_desc{0, 0, 0, 1};
  ob::This queue = nullptr;
  at<CreateQueue>(device(), 8)(device(), &queue_desc, &qu::kQueueIids[0], &queue);
  REQUIRE(queue != nullptr);
  CHECK(at<Reset>(list, 10)(list, allocator, nullptr) == ob::kOk);
  CHECK(at<Reset>(second, 10)(second, allocator, nullptr) == ob::kOk);
  at<Draw>(list, 12)(list, 1, 1, 0, 0);
  value32 = 0;
  at<Wait32>(second, 71)(second, address_of(&value32), 3, 1, 0xFFFF'FFFFu, 0);
  at<Draw>(second, 12)(second, 1, 1, 0, 0);
  const int list_host = host_of(list)->id, second_host = host_of(second)->id;
  (void)take(state_of(list)->log);
  const ob::This submitted[2] = {list, second};
  at<Execute>(queue, 10)(queue, 2, submitted);
  CHECK(same(take(g.executed), {std::format("run {}", list_host).c_str()}));
  CHECK(same(take(state_of(list)->log), {"tables done"}));
  CHECK(host_of(second)->id != second_host && li::detail::idle().first == 0);
  value32 = 1;
  qu::release_held(false, qu::Releaser::Queue);
  for (int i = 0; i < 200 && li::detail::idle().first == 0; ++i) Sleep(5);
  CHECK(same(take(g.executed), {std::format("taken {}", second_host).c_str()}));
  CHECK(li::detail::idle().first == 1 && li::detail::spare_states() == 1);
  CHECK(drop(queue) == 0);
  qu::set_queue_hooks({});

  // Lists failing to come: a new list has no host side and records nothing; a submission takes nothing.
  g.fail_lists = true;
  li::detail::reset();
  const ob::This bare = make_list(allocator);
  REQUIRE(bare != nullptr);
  CHECK(li::host_list(bare) == nullptr && !li::state_of(bare));
  at<Draw>(bare, 12)(bare, 1, 1, 0, 0);
  CHECK(drop(bare) == 0);
  FakeHost* const kept = host_of(list);
  const qu::Taken nothing = li::detach(std::span(&list, 1));
  CHECK(li::hosts_of(nothing).empty() && nothing.order().empty() && host_of(list) == kept);
  // A wait with no host list to go on in stands before the part it was recorded in.
  at<Wait32>(list, 71)(list, address_of(&value32), 3, 1, 0xFFFF'FFFFu, 0);
  CHECK(host_of(list) == kept && li::cut_list(list) && li::host_lists_of(list).size() == 1);
  g.fail_lists = false;

  CHECK(drop(s_single) == 0 && drop(s_draw) == 0 && drop(s_two) == 0 && drop(buffer) == 0);
  CHECK(drop(writer) == 0 && drop(second) == 0 && drop(list) == 0 && drop(allocator) == 0);
  li::detail::reset();
  CHECK(g.hosts_made + g.closed_made == g.hosts_dropped && g.states_made == g.states_dropped);
  li::set_list_hooks({});
  (void)li::take_indirect();
}

// What legacy aliasing and unordered access barriers name is held by the list, and by a barrier that is recorded
// only (list::legacy_barrier; upstream larp #4011). Resources 1-4: a depth texture with a colour twin, a texture of
// the layer's own, a title texture, one the host does not have.
TEST(gpu_list_legacy_barriers_hold_what_they_name) {
  const auto twin = std::make_shared<rs::Twin>();
  const std::shared_ptr<rs::HostTexture> owned(reinterpret_cast<rs::HostTexture*>(usize{0x200}), [](rs::HostTexture*) {});
  const auto as = [](usize n) { return reinterpret_cast<ob::This>(n); };
  std::vector<std::shared_ptr<void>> held;
  const auto named = [&](u32 kind, usize first, u64 second) {
    return li::legacy_barrier(
        li::Barrier{kind, 7, as(first), second, 9},
        [&](ob::This r, bool prefer_twin) -> std::optional<li::LegacyNamed> {
          const usize n = reinterpret_cast<usize>(r);
          if (n == 1 && prefer_twin) return li::LegacyNamed{as(0x100), twin, nullptr};
          if (n == 2) return li::LegacyNamed{as(0x200), nullptr, owned};
          if (n == 4) return std::nullopt;
          return li::LegacyNamed{};
        },
        [&](const std::shared_ptr<rs::Twin>& t) { held.push_back(t); },
        [&](std::shared_ptr<rs::HostTexture> t) { held.push_back(std::move(t)); });
  };
  // Unordered access: the twin, the layer's own, every resource for a title texture's and for none.
  auto b = named(2, 1, 0);
  CHECK((b && b->kind == 2 && b->flags == 7 && b->last == 9 && b->first == as(0x100)));
  CHECK((held.size() == 1 && held[0] == twin));
  b = named(2, 2, 0);
  CHECK((b && b->first == as(0x200) && held.size() == 2 && held[1] == owned));
  b = named(2, 3, 0);
  CHECK((b && b->first == nullptr && held.size() == 2));
  b = named(2, 0, 0);
  CHECK((b && b->first == nullptr && held.size() == 2));
  CHECK((!named(2, 4, 0) && held.size() == 2));
  // Aliasing: both sides, a depth texture's twin not named; nothing held where one side is refused.
  b = named(1, 2, 2);
  CHECK((b && b->first == as(0x200) && b->second == 0x200 && held.size() == 4));
  b = named(1, 1, 3);
  CHECK((b && b->first == nullptr && b->second == 0 && held.size() == 4));
  CHECK((!named(1, 2, 4) && !named(1, 4, 2) && held.size() == 4));
  b = named(1, 0, 0);
  CHECK((b && b->first == nullptr && b->second == 0 && held.size() == 4));
  // No other kind is one.
  CHECK((!named(0, 2, 0) && !named(3, 2, 0) && held.size() == 4));
}

// ---- Through the host's d3d12.dll ----

namespace {
// The host's device, if this machine has one with enhanced barriers.
bool host_device() {
  const HMODULE module = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (module == nullptr) return false;
  using Create = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
  const auto create = reinterpret_cast<Create>(reinterpret_cast<void*>(GetProcAddress(module, "D3D12CreateDevice")));
  if (create == nullptr) return false;
  if (FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&g_dev))))
    return false;
  D3D12_FEATURE_DATA_D3D12_OPTIONS12 options{};
  D3D12_COMMAND_QUEUE_DESC queue_desc{};
  queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  if (FAILED(g_dev->QueryInterface(__uuidof(ID3D12Device10), reinterpret_cast<void**>(&g_dev10))) ||
      FAILED(g_dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options, sizeof options)) ||
      !options.EnhancedBarriersSupported ||
      FAILED(g_dev->CreateCommandQueue(&queue_desc, __uuidof(ID3D12CommandQueue),
                                       reinterpret_cast<void**>(&g_queue)))) {
    if (g_dev10 != nullptr) g_dev10->Release();
    g_dev->Release();
    g_dev = nullptr;
    g_dev10 = nullptr;
    return false;
  }
  return true;
}

ID3D12Resource* host_buffer(u64 bytes, D3D12_HEAP_TYPE heap_type, D3D12_RESOURCE_STATES state,
                            D3D12_RESOURCE_FLAGS flags) {
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = heap_type;
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  desc.Width = bytes == 0 ? 1 : bytes;
  desc.Height = 1;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  desc.Flags = flags;
  ID3D12Resource* buffer = nullptr;
  g_dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, __uuidof(ID3D12Resource),
                                 reinterpret_cast<void**>(&buffer));
  return buffer;
}

ID3D12DescriptorHeap* g_views = nullptr;

// Where each host texture is in the list being recorded, for the barriers a use needs.
struct Where {
  D3D12_BARRIER_LAYOUT layout;
  D3D12_BARRIER_SYNC sync;
  D3D12_BARRIER_ACCESS access;
};
std::map<ID3D12Resource*, Where> g_where;

// HostList::uses, as far as these commands need it: the texture is moved to the layout the use wants.
bool real_uses(const li::HostList* l, ob::This resource, const std::shared_ptr<rs::HostTexture>& copy, u32 wanted) {
  g.uses.emplace_back(resource, wanted);
  Where to{};
  switch (wanted) {
    case 0x4: to = {D3D12_BARRIER_LAYOUT_RENDER_TARGET, D3D12_BARRIER_SYNC_RENDER_TARGET, D3D12_BARRIER_ACCESS_RENDER_TARGET}; break;
    case 0x400: to = {D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_ACCESS_COPY_DEST}; break;
    case 0x800: to = {D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_ACCESS_COPY_SOURCE}; break;
    default: return false;
  }
  const auto found = g_where.find(copy->texture);
  const Where from = found != g_where.end()
                         ? found->second
                         : Where{static_cast<D3D12_BARRIER_LAYOUT>(copy->layouts()[0].second), D3D12_BARRIER_SYNC_NONE,
                                 D3D12_BARRIER_ACCESS_NO_ACCESS};
  g_where[copy->texture] = to;
  if (from.layout == to.layout && from.access == to.access) return false;
  D3D12_TEXTURE_BARRIER barrier{};
  barrier.SyncBefore = from.sync;
  barrier.SyncAfter = to.sync;
  barrier.AccessBefore = from.access;
  barrier.AccessAfter = to.access;
  barrier.LayoutBefore = from.layout;
  barrier.LayoutAfter = to.layout;
  barrier.pResource = copy->texture;
  barrier.Subresources.IndexOrFirstMipLevel = 0xffff'ffff;
  D3D12_BARRIER_GROUP group{};
  group.Type = D3D12_BARRIER_TYPE_TEXTURE;
  group.NumBarriers = 1;
  group.pTextureBarriers = &barrier;
  ID3D12GraphicsCommandList7* list7 = nullptr;
  if (FAILED(fh(l)->commands->QueryInterface(__uuidof(ID3D12GraphicsCommandList7), reinterpret_cast<void**>(&list7))))
    return false;
  list7->Barrier(1, &group);
  list7->Release();
  return true;
}

// Runs a taken host list as the host does: the fills before, the list, then what it left for after.
bool run(FakeHost* h) {
  for (const auto& f : h->fills) std::memcpy(f.dst, f.src, f.len);
  ID3D12CommandList* const lists[1] = {h->commands};
  g_queue->ExecuteCommandLists(1, lists);
  ID3D12Fence* fence = nullptr;
  if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence))))
    return false;
  g_queue->Signal(fence, 1);
  const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  fence->SetEventOnCompletion(1, event);
  const bool done = WaitForSingleObject(event, 20'000) == WAIT_OBJECT_0;
  CloseHandle(event);
  fence->Release();
  if (!done) return false;
  for (const auto& c : h->copies) std::memmove(c.dst, c.src, c.len);
  for (const auto& w : h->work) w();
  for (const auto& b : h->backs) {
    const auto [row, rows, pitch] = b.rows;
    const usize host_pitch = (row + 255) & ~usize{255};
    void* mapped = nullptr;
    if (FAILED(b.buffer->Map(0, nullptr, &mapped))) return false;
    for (usize r = 0; r < rows; ++r) std::memcpy(b.dst + r * pitch, static_cast<const u8*>(mapped) + r * host_pitch, row);
    b.buffer->Unmap(0, nullptr);
  }
  for (const auto& [dst, what, bytes] : h->writes) what.write(dst, bytes);
  return g_dev->GetDeviceRemovedReason() == S_OK;
}

ob::This make_texture(u32 width, u32 height, u32 flags, u32 format = 28) {
  rs::ResourceDesc d{};
  d.dimension = fm::kTexture2d;
  d.width = width;
  d.height = height;
  d.depth_or_array_size = 1;
  d.mip_levels = 1;
  d.format = format;
  d.sample_count = 1;
  d.flags = flags;
  ob::This t = nullptr;
  at<CreateCommitted>(device(), 27)(device(), &kDefault, 0, &d, 0, nullptr, &rs::kResourceIids[0], &t);
  return t;
}
}  // namespace

TEST(gpu_list_copies_and_clears_through_host_d3d12) {
  if (!host_device()) {
    std::printf("  (no host D3D12 device with enhanced barriers: recorded commands not tested)\n");
    return;
  }
  gpu::device::detail::reset_newer();
  li::detail::reset();
  g = {};
  g_where.clear();
  rs::ResourceHooks resource_hooks;
  resource_hooks.host_device = [] { return g_dev; };
  resource_hooks.host_device10 = [] { return g_dev10; };
  resource_hooks.host_uav_buffer = [](u64 bytes) {
    return host_buffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  };
  resource_hooks.host_retire = [](std::shared_ptr<void> object) { object.reset(); };
  rs::set_resource_hooks(resource_hooks);

  D3D12_DESCRIPTOR_HEAP_DESC views_desc{};
  views_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  views_desc.NumDescriptors = 1;
  REQUIRE(SUCCEEDED(g_dev->CreateDescriptorHeap(&views_desc, __uuidof(ID3D12DescriptorHeap),
                                                reinterpret_cast<void**>(&g_views))));

  li::ListHooks hooks = standin();
  hooks.host_list_uses = &real_uses;
  hooks.host_uav_buffer = resource_hooks.host_uav_buffer;
  hooks.host_read_back_buffer = [](u64 bytes) {
    return host_buffer(bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
  };
  hooks.host_list_upload = [](const li::HostList* l, u64 size, ID3D12Resource** buffer, u8** data) {
    ID3D12Resource* const made =
        host_buffer(size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
    if (made == nullptr) return false;
    void* mapped = nullptr;
    if (FAILED(made->Map(0, nullptr, &mapped))) {
      made->Release();
      return false;
    }
    // (One reference is the list's, one the caller's.)
    made->AddRef();
    fh(l)->kept.push_back(made);
    *buffer = made;
    *data = static_cast<u8*>(mapped);
    return true;
  };
  hooks.descriptor_rtv_record = [](u64 handle, ob::This* resource, D3D12_RENDER_TARGET_VIEW_DESC*, bool* has_desc) {
    if (handle != 0x5000) return false;
    *resource = g.target;
    *has_desc = false;
    return true;
  };
  hooks.host_rtv = [](u32, ID3D12Resource* texture, const D3D12_RENDER_TARGET_VIEW_DESC* desc) -> usize {
    const D3D12_CPU_DESCRIPTOR_HANDLE handle = g_views->GetCPUDescriptorHandleForHeapStart();
    g_dev->CreateRenderTargetView(texture, desc, handle);
    return handle.ptr;
  };
  li::set_list_hooks(hooks);

  const ob::This allocator = make_allocator();
  const ob::This list = make_list(allocator);
  REQUIRE(list != nullptr && host_of(list) != nullptr && host_of(list)->commands != nullptr);

  // The title's memory: a buffer with 16 x 16 texels at 256 bytes a row, and one to read back into.
  const ob::This source = make_buffer(65536);
  const ob::This back = make_buffer(65536);
  REQUIRE(source != nullptr && back != nullptr);
  u8* const texels = bytes_of(source) + 512;
  for (usize row = 0; row < 16; ++row)
    for (usize i = 0; i < 64; ++i) texels[row * 256 + i] = static_cast<u8>(row * 16 + i + 1);
  std::memset(bytes_of(back), 0xee, 65536);
  const ob::This filled = make_texture(16, 16, 0);
  const ob::This target = make_texture(16, 16, 0x1);
  const ob::This cleared = make_texture(16, 16, 0x1);
  REQUIRE(filled != nullptr && target != nullptr && cleared != nullptr);
  g.target = cleared;

  FakeHost* const host = host_of(list);
  const auto copy_texture = at<CopyTexture>(list, 16);
  {
    // Exercise the texture guards with a real host texture. Observe the
    // record-time uses without sending self-copies to the driver.
    auto probe = standin();
    probe.host_list_commands = [](const li::HostList*) -> ID3D12GraphicsCommandList* { return nullptr; };
    probe.texture_host_written = [](ob::This) { g.executed.emplace_back("write"); };
    li::set_list_hooks(probe);
    const li::CopyLocation tile{target, 0, {}};
    const std::array<u32, 6> left{0, 0, 0, 8, 8, 1};
    at<CopyResource>(list, 17)(list, target, target);
    copy_texture(list, &tile, 0, 0, 0, &tile, nullptr);
    copy_texture(list, &tile, 4, 4, 0, &tile, &left);
    CHECK(g.uses.empty() && g.executed.empty());
    copy_texture(list, &tile, 8, 0, 0, &tile, &left);
    CHECK(g.uses == (std::vector<Use>{{target, 0x800}, {target, 0x400}}));
    CHECK(same(take(g.executed), {"write"}));
    g.uses.clear();
    li::set_list_hooks(hooks);
  }
  // Buffer to texture: through an upload buffer of the list's, filled at the submission.
  const li::CopyLocation from_buffer{source, 1, {512, 28, 16, 16, 1, 256}};
  const li::CopyLocation to_filled{filled, 0, {}};
  copy_texture(list, &to_filled, 0, 0, 0, &from_buffer, nullptr);
  CHECK(host->fills.size() == 1 && host->fills[0].src == texels && host->fills[0].len == 256 * 15 + 64);
  CHECK(host->fills[0].from == li::StepFrom::FillFootprint && host->kept.size() == 1);
  CHECK(g.uses == (std::vector<std::pair<ob::This, u32>>{{filled, 0x400}}) && rs::host_wrote(filled));
  // A footprint outside its buffer is not copied.
  const li::CopyLocation outside{source, 1, {65536 - 256, 28, 16, 16, 1, 256}};
  copy_texture(list, &to_filled, 0, 0, 0, &outside, nullptr);
  copy_texture(list, nullptr, 0, 0, 0, &from_buffer, nullptr);
  copy_texture(list, &to_filled, 0, 0, 0, nullptr, nullptr);
  CHECK(host->fills.size() == 1);
  // Texture to texture.
  at<CopyResource>(list, 17)(list, target, filled);
  CHECK(g.uses.size() == 3 && g.uses[1] == Use(target, 0x400));
  CHECK(g.uses[2] == Use(filled, 0x800) && rs::host_wrote(target));
  // Texture to buffer, a read back: into a buffer of the host's, then to the title's rows at their own pitch.
  const li::CopyLocation from_target{target, 0, {}};
  const li::CopyLocation to_back{back, 1, {1024, 28, 16, 16, 1, 64}};
  copy_texture(list, &to_back, 0, 0, 0, &from_target, nullptr);
  REQUIRE(host->backs.size() == 1);
  CHECK(host->backs[0].dst == bytes_of(back) + 1024 && host->backs[0].rows == (std::array<usize, 3>{64, 16, 64}));
  copy_texture(list, &to_back, 1, 0, 0, &from_target, nullptr);  // a corner other than the footprint's
  const li::CopyLocation past{back, 1, {65536 - 64, 28, 16, 16, 1, 64}};
  copy_texture(list, &past, 0, 0, 0, &from_target, nullptr);     // outside the buffer
  CHECK(host->backs.size() == 1);
  // A clear of a target, read back through the console's copy with flags; a box of the source.
  const std::array<f32, 4> colour = {1, 0, 1, 1};
  at<ClearRtv>(list, 52)(list, 0x5000, &colour, 0, nullptr);
  at<ClearRtv>(list, 52)(list, 0x5000, nullptr, 0, nullptr);
  at<ClearRtv>(list, 52)(list, 0x6000, &colour, 0, nullptr);  // no view recorded there
  const li::CopyLocation from_cleared{cleared, 0, {}};
  const li::CopyLocation to_back_2{back, 1, {8192, 28, 4, 2, 1, 16}};
  const std::array<u32, 6> box = {4, 4, 0, 8, 6, 1};
  at<void (*)(ob::This, const li::CopyLocation*, u32, u32, u32, const li::CopyLocation*, const std::array<u32, 6>*,
              u32)>(list, 83)(list, &to_back_2, 0, 0, 0, &from_cleared, &box, 1);
  REQUIRE(host->backs.size() == 2);
  CHECK(host->backs[1].rows == (std::array<usize, 3>{16, 2, 16}));
  // The layer's own copy of a level into a block of its own.
  ID3D12Resource* const block =
      host_buffer(4096, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
  REQUIRE(block != nullptr);
  CHECK(li::copy_into_block(list, target, 0, block, {0, 28, 16, 16, 1, 256}));
  CHECK(!li::copy_into_block(list, source, 0, block, {0, 28, 16, 16, 1, 256}));
  CHECK(!li::copy_into_block(nullptr, target, 0, block, {0, 28, 16, 16, 1, 256}));
  // Legacy barriers: a texture's transition goes to the texture barriers, a buffer's waits for every
  // shader write, an aliasing barrier of everything goes as it is.
  const li::Barrier barriers[4] = {
      {0, 0, filled, (u64{0x400} << 32) | 2, 0x800},
      {0, 1, target, 0, 0x4},  // the first half of a split one
      {0, 0, source, 0, 0x8},
      {1, 0, nullptr, 0, 0},
  };
  CHECK(at<BarrierFn>(list, 26)(list, 4, barriers) == 0);
  CHECK(g.transitions == (std::vector<std::array<u64, 4>>{{address_of(filled), 2, 0x400, 0x800}}));
  const li::Barrier unordered{2, 0, cleared, 0, 0};
  CHECK(at<BarrierFn>(list, 26)(list, 1, &unordered) == 0);
  CHECK(at<BarrierFn>(list, 26)(list, 1, nullptr) == 0);
  // Buffer copies and memory copies are made in title memory at the submission, inside the buffers only.
  at<CopyBuffer>(list, 15)(list, back, 16384, source, 512, 256);
  at<CopyBuffer>(list, 15)(list, back, 65536 - 8, source, 0, 16);
  at<CopyBuffer>(list, 15)(list, back, 0, source, ~u64{0}, 16);
  at<CopyBuffer>(list, 15)(list, filled, 0, source, 0, 16);
  REQUIRE(host->copies.size() == 1);
  CHECK(host->copies[0].dst == bytes_of(back) + 16384 && host->copies[0].from == li::StepFrom::CopyRegion);
  u8* const reserved = static_cast<u8*>(VirtualAlloc(nullptr, 65536, MEM_RESERVE, PAGE_NOACCESS));
  at<CopyMemory_>(list, 60)(list, address_of(bytes_of(back) + 20480), address_of(texels), 64, 0);
  at<CopyMemory_>(list, 60)(list, address_of(reserved), address_of(texels), 64, 0);  // not committed: skipped
  at<CopyMemory_>(list, 60)(list, 0, address_of(texels), 64, 0);
  CHECK(host->work.size() == 2);
  at<CopyResource>(list, 17)(list, filled, source);  // a texture and a buffer: nothing
  CHECK(host->copies.size() == 1);
  // Query answers land when the list has run, held by it until then.
  const qy::Desc heap_desc{qy::kHeapOcclusion, 4, 0};
  ob::This heap = nullptr;
  at<CreateQueryHeap>(device(), 39)(device(), &heap_desc, &qy::kHeapIids[0], &heap);
  REQUIRE(heap != nullptr);
  at<ResolveQueries>(list, 30)(list, heap, qy::kOcclusion, 1, 2, back, 24576);
  CHECK(host->answers.size() == 1 && host->writes.size() == 2);
  u64 stamp = 0;
  at<Write64>(list, 70)(list, address_of(&stamp), 0, 0, 2);
  CHECK(stamp == 0 && host->writes.size() == 3);

  // Submitted: taken from the title's list, run on the host's queue, and what it left done after.
  CHECK(at<Plain>(list, 9)(list) == ob::kOk);
  qu::Taken taken = li::detach(std::span(&list, 1));
  REQUIRE(li::hosts_of(taken).size() == 1 && li::hosts_of(taken)[0] == as_host(host) && host_of(list) != host);
  REQUIRE(run(host));
  const u8* const got = bytes_of(back);
  bool rows_same = true;
  for (usize row = 0; row < 16; ++row) rows_same = rows_same && std::memcmp(got + 1024 + row * 64, texels + row * 256, 64) == 0;
  CHECK(rows_same && got[1023] == 0xee && got[1024 + 16 * 64] == 0xee);
  const u8 magenta[4] = {0xff, 0x00, 0xff, 0xff};
  bool cleared_same = true;
  for (usize i = 0; i < 8; ++i) cleared_same = cleared_same && std::memcmp(got + 8192 + i * 4, magenta, 4) == 0;
  CHECK(cleared_same && got[8192 + 32] == 0xee);
  void* mapped = nullptr;
  REQUIRE(SUCCEEDED(block->Map(0, nullptr, &mapped)));
  bool block_same = true;
  for (usize row = 0; row < 16; ++row)
    block_same = block_same && std::memcmp(static_cast<const u8*>(mapped) + row * 256, texels + row * 256, 64) == 0;
  CHECK(block_same);
  block->Unmap(0, nullptr);
  CHECK(std::memcmp(got + 16384, texels, 256) == 0 && std::memcmp(got + 20480, texels, 64) == 0);
  u64 answers[2] = {};
  std::memcpy(answers, got + 24576, 16);
  CHECK(answers[0] == qy::kOld && answers[1] == qy::kOld && stamp != 0);
  // Run, it is given back and kept; the title's reset opens the list's new host list.
  li::recycle(std::move(taken));
  CHECK(li::detail::idle().first == 1 && host->kept.empty() && host->backs.empty());
  CHECK(at<Reset>(list, 10)(list, allocator, nullptr) == ob::kOk && host_of(list)->open);
  // Tight sub-rect footprint near end of buffer must not drop (RGBA8 and BC1), while OOB drops safely.
  const ob::This bc1 = make_texture(64, 64, 0, 71);
  REQUIRE(bc1 != nullptr);
  FakeHost* const tight_host = host_of(list);
  tight_host->fills.clear();
  std::memset(bytes_of(source) + 65536 - 512, 0x3c, 512);
  const li::CopyLocation tight_rgba_src{source, 1, {65536 - 512, 28, 16, 16, 1, 256}};
  const std::array<u32, 6> box_rgba{0, 0, 0, 16, 2, 1};
  copy_texture(list, &to_filled, 0, 0, 0, &tight_rgba_src, &box_rgba);
  REQUIRE(tight_host->fills.size() == 1);
  CHECK(tight_host->fills[0].len == 256 + 16 * 4);
  const li::CopyLocation to_bc1{bc1, 0, {}};
  const li::CopyLocation tight_bc1_src{source, 1, {65536 - 512, 71, 64, 64, 1, 256}};
  const std::array<u32, 6> box_bc1{0, 0, 0, 16, 8, 1};
  copy_texture(list, &to_bc1, 0, 0, 0, &tight_bc1_src, &box_bc1);
  REQUIRE(tight_host->fills.size() == 2);
  CHECK(tight_host->fills[1].len == 256 + (64 / 4) * 8);
  const std::array<u32, 6> box_oob{0, 0, 0, 16, 16, 1};
  copy_texture(list, &to_filled, 0, 0, 0, &tight_rgba_src, &box_oob);
  CHECK(tight_host->fills.size() == 2);
  CHECK(at<Plain>(list, 9)(list) == ob::kOk);
  qu::Taken tight_taken = li::detach(std::span(&list, 1));
  REQUIRE(run(tight_host));
  li::recycle(std::move(tight_taken));
  CHECK(g_dev->GetDeviceRemovedReason() == S_OK);
  CHECK(drop(bc1) == 0);

  // Unaligned CPU-staged footprints (row_pitch not a multiple of 256) are repitched to 256-byte rows.
  CHECK(at<Reset>(list, 10)(list, allocator, nullptr) == ob::kOk && host_of(list)->open);
  FakeHost* const repitch_host = host_of(list);
  repitch_host->fills.clear();
  repitch_host->backs.clear();
  u8* const unaligned_rgba = bytes_of(source) + 2048;
  for (usize row = 0; row < 16; ++row) {
    for (usize i = 0; i < 64; ++i) unaligned_rgba[row * 64 + i] = static_cast<u8>((row * 37 + i + 3) & 0xff);
  }
  const li::CopyLocation unaligned_rgba_src{source, 1, {2048, 28, 16, 16, 1, 64}};
  copy_texture(list, &to_filled, 0, 0, 0, &unaligned_rgba_src, nullptr);
  REQUIRE(repitch_host->fills.size() == 16);
  for (usize row = 0; row < 16; ++row) {
    CHECK(repitch_host->fills[row].len == 64);
    CHECK(repitch_host->fills[row].src == unaligned_rgba + row * 64);
    CHECK(repitch_host->fills[row].dst == repitch_host->fills[0].dst + row * 256);
    CHECK(repitch_host->fills[row].from == li::StepFrom::FillFootprint);
  }
  const li::CopyLocation to_back_rgba_repitch{back, 1, {32768, 28, 16, 16, 1, 64}};
  const li::CopyLocation from_filled{filled, 0, {}};
  copy_texture(list, &to_back_rgba_repitch, 0, 0, 0, &from_filled, nullptr);

  const ob::This r8 = make_texture(32, 8, 0, 61);
  REQUIRE(r8 != nullptr);
  u8* const unaligned_r8 = bytes_of(source) + 4096;
  std::memset(unaligned_r8, 0xaa, 8 * 128);
  for (usize row = 0; row < 8; ++row) {
    for (usize i = 0; i < 32; ++i) unaligned_r8[row * 128 + i] = static_cast<u8>((row * 29 + i + 11) & 0xff);
  }
  const li::CopyLocation unaligned_r8_src{source, 1, {4096, 61, 32, 8, 1, 128}};
  const li::CopyLocation to_r8{r8, 0, {}};
  copy_texture(list, &to_r8, 0, 0, 0, &unaligned_r8_src, nullptr);
  REQUIRE(repitch_host->fills.size() == 24);
  for (usize row = 0; row < 8; ++row) {
    const auto& f = repitch_host->fills[16 + row];
    CHECK(f.len == 32);
    CHECK(f.src == unaligned_r8 + row * 128);
    CHECK(f.dst == repitch_host->fills[16].dst + row * 256);
    CHECK(f.from == li::StepFrom::FillFootprint);
  }
  const li::CopyLocation to_back_r8_repitch{back, 1, {40960, 61, 32, 8, 1, 32}};
  const li::CopyLocation from_r8{r8, 0, {}};
  copy_texture(list, &to_back_r8_repitch, 0, 0, 0, &from_r8, nullptr);

  CHECK(at<Plain>(list, 9)(list) == ob::kOk);
  qu::Taken repitch_taken = li::detach(std::span(&list, 1));
  REQUIRE(run(repitch_host));
  bool rgba_repitch_ok = true;
  for (usize row = 0; row < 16; ++row) {
    rgba_repitch_ok = rgba_repitch_ok && std::memcmp(got + 32768 + row * 64, unaligned_rgba + row * 64, 64) == 0;
  }
  CHECK(rgba_repitch_ok);
  bool r8_repitch_ok = true;
  for (usize row = 0; row < 8; ++row) {
    r8_repitch_ok = r8_repitch_ok && std::memcmp(got + 40960 + row * 32, unaligned_r8 + row * 128, 32) == 0;
  }
  CHECK(r8_repitch_ok);
  CHECK(g_dev->GetDeviceRemovedReason() == S_OK);
  li::recycle(std::move(repitch_taken));
  CHECK(drop(r8) == 0);

  VirtualFree(reserved, 0, MEM_RELEASE);
  block->Release();
  CHECK(drop(heap) == 0 && drop(list) == 0 && drop(allocator) == 0);
  li::detail::reset();
  CHECK(g.hosts_made + g.closed_made == g.hosts_dropped);
  CHECK(drop(filled) == 0 && drop(target) == 0 && drop(cleared) == 0 && drop(source) == 0 && drop(back) == 0);
  g_views->Release();
  g_views = nullptr;
  g_queue->Release();
  g_queue = nullptr;
  g_dev10->Release();
  g_dev10 = nullptr;
  g_dev->Release();
  g_dev = nullptr;
  rs::set_resource_hooks({});
  li::set_list_hooks({});
}

// list.rs's replay_open_pix_restores_scopes_across_cut_and_end_at_write and
// list_event_cap_keeps_open_events_and_host_pix_depth_in_sync, through the
// lists' own slots.
TEST(gpu_list_pix_events_follow_the_title_list) {
  gpu::device::detail::reset_newer();
  li::detail::reset();
  g = {};
  li::set_list_hooks(standin());
  gpu::pix::PixHooks p;
  p.enabled = [] { return true; };
  p.forward_enabled = [] { return true; };
  p.decode_marker_ptr = [](gpu::pix::EventKind kind, u32, const void* data, u32 size) {
    gpu::pix::DecodedMarker m;
    m.kind = kind;
    m.name.assign(static_cast<const char*>(data), size);
    return std::optional(m);
  };
  gpu::pix::set_pix_hooks(p);
  using Marker = void (*)(ob::This, u32, const void*, u32);
  const auto named = [](ob::This list, usize slot, const char* name) {
    at<Marker>(list, slot)(list, 0, name, static_cast<u32>(std::strlen(name)));
  };
  const auto end = [](ob::This list) { at<void (*)(ob::This)>(list, 58)(list); };
  // What a host list was told after a cut: the queries taken over from `from`, then `rest`.
  const auto continued = [](FakeHost* host, const FakeHost* from, std::initializer_list<const char*> rest) {
    std::vector<std::string> log = take(host->log);
    if (log.empty() || log[0] != "take over " + hex(0x77 + static_cast<u64>(from->id))) return false;
    log.erase(log.begin());
    return same(log, rest);
  };

  const ob::This allocator = make_allocator();
  const ob::This list = make_list(allocator);
  REQUIRE(allocator != nullptr && list != nullptr);
  FakeHost* const h0 = host_of(list);
  REQUIRE(h0 != nullptr);
  CHECK(h0->title);  // a host list made for a title list is marked as one
  named(list, 57, "Frame");
  named(list, 57, "Shadows");
  named(list, 56, "Here");
  CHECK(same(take(h0->log), {"pix begin Frame", "pix begin Shadows", "pix marker Here"}));
  // A cut: the events open on the title list are begun again on the host list that continues it.
  u32 value = 0;
  at<Draw>(list, 12)(list, 3, 1, 0, 0);
  at<Wait32>(list, 71)(list, address_of(&value), 3, 1, 0xFFFF'FFFFu, 0);
  FakeHost* const h1 = host_of(list);
  REQUIRE(h1 != h0);
  CHECK(h1->title && continued(h1, h0, {"pix begin Frame", "pix begin Shadows"}));
  end(list);
  CHECK(same(take(h1->log), {"pix end"}));
  // And at a bottom-of-pipe write a queue may wait for.
  g.late = true;
  at<Draw>(list, 12)(list, 3, 1, 0, 0);
  at<Write32>(list, 69)(list, address_of(&value), 1, 0, 0);
  FakeHost* const h2 = host_of(list);
  REQUIRE(h2 != h1);
  CHECK(h1->ends && continued(h2, h1, {"pix begin Frame"}));
  end(list);
  end(list);  // none open: not passed on
  CHECK(same(take(h2->log), {"pix end"}) && h2->pix_depth == 0);

  // The limit: the events over it are counted, not begun, and their ends taken first.
  const usize limit = gpu::pix::kMaxListEventDepth;
  for (usize i = 0; i < limit + 2; ++i) named(list, 57, "Deep");
  CHECK(h2->pix_depth == static_cast<int>(limit) && h2->log.size() == limit);
  end(list);
  end(list);
  CHECK(h2->pix_depth == static_cast<int>(limit) && h2->log.size() == limit);
  end(list);
  CHECK(h2->pix_depth == static_cast<int>(limit) - 1 && h2->log.back() == "pix end");
  // A reset forgets the open events (the host list's own reset ends its scopes).
  const int discards = g.discards;
  CHECK(at<Reset>(list, 10)(list, allocator, nullptr) == ob::kOk && g.discards == discards + 1);
  FakeHost* const h3 = host_of(list);
  h3->log.clear();
  h3->pix_depth = 0;
  end(list);
  CHECK(h3->log.empty());
  at<Draw>(list, 12)(list, 3, 1, 0, 0);
  at<Wait32>(list, 71)(list, address_of(&value), 3, 1, 0xFFFF'FFFFu, 0);
  CHECK(host_of(list) != h3 && continued(host_of(list), h3, {}));

  // Not forwarded: nothing reaches the host list, and nothing is kept.
  p.forward_enabled = [] { return false; };
  gpu::pix::set_pix_hooks(p);
  named(list, 57, "Quiet");
  CHECK(host_of(list)->log.empty());
  CHECK(drop(list) == 0 && g.discards == discards + 2 && drop(allocator) == 0);
  gpu::pix::set_pix_hooks({});
  li::detail::reset();
  li::set_list_hooks({});
}

// Concurrent list::state_of() reader while the owner thread actively records
// via with_state(), plus ownership handoff across Close() -> Reset() onto a
// second thread.
TEST(gpu_list_state_of_concurrent_reader_and_close_reset_handoff) {
  static std::atomic<int> in_state{0};
  static std::atomic<int> overlaps{0};
  in_state.store(0, std::memory_order_relaxed);
  overlaps.store(0, std::memory_order_relaxed);

  li::ListHooks hooks = standin();
  hooks.draw_draw = [](li::RecordState* s, const li::HostList*, u32 v, u32 i, u32 fv, u32 fi) {
    if (in_state.fetch_add(1, std::memory_order_relaxed) != 0) overlaps.fetch_add(1, std::memory_order_relaxed);
    fs(s)->log.push_back(std::format("draw {} {} {} {}", v, i, fv, fi));
    in_state.fetch_sub(1, std::memory_order_relaxed);
  };
  li::set_list_hooks(hooks);

  const ob::This allocator = make_allocator();
  const ob::This list = make_list(allocator);
  REQUIRE(allocator != nullptr && list != nullptr);

  // Rendezvous throughout both phases, so neither reader can miss a phase.
  constexpr int kDraws = 2'000;
  std::barrier phase(2);
  std::atomic<bool> monotonic_ok{true};
  const auto inspect = [&] {
    usize prev = 0;
    for (int i = 0; i < kDraws; ++i) {
      if (i % 100 == 0) phase.arrive_and_wait();
      if (std::optional<li::Recording> r = li::state_of(list)) {
        if (in_state.fetch_add(1, std::memory_order_relaxed) != 0) overlaps.fetch_add(1, std::memory_order_relaxed);
        const usize n = fs(r->state)->log.size();
        if (n < prev) monotonic_ok.store(false, std::memory_order_relaxed);
        prev = n;
        in_state.fetch_sub(1, std::memory_order_relaxed);
      } else {
        monotonic_ok.store(false, std::memory_order_relaxed);
      }
    }
  };
  const auto record = [&](u32 vertices) {
    for (int i = 0; i < kDraws; ++i) {
      if (i % 100 == 0) phase.arrive_and_wait();
      at<Draw>(list, 12)(list, vertices, 1, 0, 0);
    }
  };
  std::thread reader(inspect);
  record(3);
  reader.join();
  CHECK(state_of(list)->log.size() == static_cast<usize>(kDraws) + 1);
  CHECK(at<Plain>(list, 9)(list) == ob::kOk);

  // Reset on another thread. Its first rendezvous is after reset.
  ob::Hresult reset_status{};
  std::thread worker([&] {
    reset_status = at<Reset>(list, 10)(list, allocator, nullptr);
    record(6);
  });
  inspect();
  worker.join();
  CHECK(reset_status == ob::kOk);
  CHECK(at<Plain>(list, 9)(list) == ob::kOk);
  CHECK(monotonic_ok.load());
  CHECK(overlaps.load() == 0);
  // Previous (kDraws + 1) entries + 1 "reset 0x0" entry + kDraws draw entries.
  CHECK(state_of(list)->log.size() == static_cast<usize>(kDraws) * 2 + 2);
  CHECK(drop(list) == 0 && drop(allocator) == 0);
  li::detail::reset();
  li::set_list_hooks({});
}
