// host.rs's texture sends ahead of a submission (host_texsends.cpp, gpu-host-15b2) on stand-in calls: the mip handles'
// upload and card copy in one list, each texture moved once to the copy state it needs and back to its resting
// state, the handle's slots made again behind them; a drain's uploads of one texture twice moving it once each way,
// its upload buffers retired and the released texture's slot lingered and made null once its submission finished;
// object uploads bracketed once per texture; no list said through fail (a stand-in that returns); card_ready made
// once; the real table filled and fill_texsends_hooks setting shadow's card_ready. Every table is put back.
#include "larp/gpu/host_texsends.h"

#include <windows.h>
#include <unknwn.h>

#include <algorithm>
#include <format>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "check.h"
#include "larp/gpu/host_list.h"
#include "larp/gpu/host_report.h"
#include "larp/gpu/host_retire.h"
#include "larp/gpu/shadow_lookup.h"
#include "larp/gpu/texevents_slots.h"

using namespace larp;
namespace ho = larp::gpu::host;
namespace ls = larp::gpu::list;
namespace te = larp::gpu::texevents;
namespace mips = larp::gpu::mips;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

std::vector<std::string> g_said;
int g_next = 1;
bool g_no_list = false;
int g_card_works = 0;
std::vector<std::unique_ptr<std::string>> g_lists;
std::vector<mips::Op> g_ops;
std::optional<te::Drained> g_drained;
std::vector<std::pair<u64, ho::HostedRef>> g_lingered;
std::vector<te::ObjectUpload> g_objects;

void say(std::string s) { g_said.push_back(std::move(s)); }
const std::string& name(const void* p) { return *static_cast<const std::string*>(p); }

struct Lease final : ls::HeldLease {
  void closed() noexcept override {}
};

// Textures and buffers: names. A registry texture: its texture, whether it had a drain, its resting state.
std::string g_t1 = "T1", g_t2 = "T2";
ID3D12Resource* res(std::string& s) { return reinterpret_cast<ID3D12Resource*>(&s); }
// Upload buffers: counted COM fakes (ResourceRef adds and releases references), never let go.
struct Buf final : IUnknown {
  explicit Buf(const char* n) : name(n) {}
  std::string name;
  ULONG refs = 1;
  ULONG adds = 0;
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override {
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override {
    ++adds;
    return ++refs;
  }
  ULONG STDMETHODCALLTYPE Release() override { return --refs; }
};
Buf g_b1("B1"), g_b2("B2");
ID3D12Resource* buf(Buf& b) {
  b.AddRef();
  return reinterpret_cast<ID3D12Resource*>(static_cast<IUnknown*>(&b));
}
const std::string& bname(const void* p) {
  return static_cast<Buf*>(static_cast<IUnknown*>(const_cast<void*>(p)))->name;
}
struct FakeHosted {
  std::string* tex;
  bool ready;
  u32 rest;
};
FakeHosted g_h1{&g_t1, false, 0xc0}, g_h2{&g_t2, true, 0xc0};
ho::HostedRef hosted(FakeHosted& f) {
  return ho::HostedRef(reinterpret_cast<te::Hosted*>(&f), [](te::Hosted*) {});
}
FakeHosted* of(const ho::HostedRef& h) { return reinterpret_cast<FakeHosted*>(h.get()); }
std::string hname(const ho::HostedRef& h) { return *of(h)->tex; }

ho::ListsCalls lists() {
  ho::ListsCalls c;
  c.closed_list = [](usize, ID3D12Device*) -> std::expected<ID3D12GraphicsCommandList*, ho::WinError> {
    if (g_no_list) return std::unexpected(ho::error_from_hresult(static_cast<i32>(0x80004005u)));
    g_lists.push_back(std::make_unique<std::string>(std::format("L{}", g_next++)));
    return reinterpret_cast<ID3D12GraphicsCommandList*>(g_lists.back().get());
  };
  c.open = [](usize, ID3D12GraphicsCommandList*) -> std::expected<std::unique_ptr<ls::HeldLease>, ho::WinError> {
    return std::make_unique<Lease>();
  };
  c.cast_command_list = [](ID3D12GraphicsCommandList* l) -> std::expected<ID3D12CommandList*, ho::WinError> {
    return reinterpret_cast<ID3D12CommandList*>(l);
  };
  c.close = [](ID3D12GraphicsCommandList*) -> std::expected<void, ho::WinError> { return {}; };
  c.create_fence = [](ID3D12Device*) -> ID3D12Fence* { return nullptr; };
  c.layer = [](ID3D12GraphicsCommandList*, bool, const char*) {};
  c.layer_close = [](ID3D12GraphicsCommandList*) {};
  c.made_at = [](const char*, u64) {};
  c.release = [](void*) {};
  c.add_ref = [](void*) {};
  c.log = [](Level, std::string_view t) { say(std::format("log {}", t)); };
  return c;
}

ho::SendCalls sends() {
  ho::SendCalls c;
  c.graphics_send = [](ho::Host&, usize kind, const std::function<bool(const ho::Touch&)>&) {
    say(std::format("graphics_send {}", kind));
  };
  c.execute = [](void* queue, ID3D12CommandList* l) { say(std::format("execute {} {}", name(queue), name(l))); };
  c.now = [] { return u64{0}; };
  c.fail = [](std::string what) { say("fail " + what); };
  return c;
}

ho::TexSendCalls texsends() {
  ho::TexSendCalls c;
  c.mips_submission = [] {};
  c.mips_take = [] { return std::exchange(g_ops, {}); };
  c.mips_sent = [](u64 handle) { say(std::format("mips sent {}", handle)); };
  c.mips_remade = [](u64) {};
  c.tex_take = [] { return std::exchange(g_drained, std::nullopt); };
  c.tex_due = [] { return std::vector<u64>{}; };
  c.lingered = [](u64 finished) {
    say(std::format("lingered {}", finished));
    return std::exchange(g_lingered, {});
  };
  c.linger = [](u64 handle, ho::HostedRef h, u64 number) {
    say(std::format("linger {} {} {}", handle, hname(h), number));
    g_lingered.emplace_back(handle, std::move(h));
  };
  c.tex_nulled = [] { say("nulled"); };
  c.shader_read = []() -> u32 { return 0xc0; };
  c.take_objects = [] { return std::exchange(g_objects, {}); };
  c.handle_sent = [](u64 handle, const ho::HostedRef& h) { say(std::format("handle_sent {} {}", handle, hname(h))); };
  c.slots_showing = [](u64 handle) { return std::vector<u64>{handle + 1}; };
  c.hosted_texture = [](const ho::HostedRef& h) { return res(*of(h)->tex); };
  c.hosted_made = [](const ho::HostedRef& h) { return res(*of(h)->tex); };
  c.hosted_ready = [](const ho::HostedRef& h) { return of(h)->ready; };
  c.hosted_rest = [](const ho::HostedRef& h) { return of(h)->rest; };
  c.hosted_drained = [](const ho::HostedRef& h) { of(h)->ready = true; };
  c.hosted_set_sent = [](const ho::HostedRef& h, u64 number) { say(std::format("sent {} {}", hname(h), number)); };
  c.upload_copies = [](const te::Upload&) -> std::optional<std::vector<std::pair<u32, ho::Footprint>>> {
    return std::vector<std::pair<u32, ho::Footprint>>{{0, ho::Footprint{}}};
  };
  c.mirror_now = [](u64 handle) { say(std::format("mirror {}", handle)); };
  c.unmake_shown = [](u64 handle, ID3D12Resource* t) {
    say(std::format("unmake {} {}", handle, name(t)));
    return true;
  };
  c.remake = [](u64 slot) { say(std::format("remake {}", slot)); };
  c.slot_nulled = [](u64) {};
  c.host_texture = [](const larp::gpu::resource::HostTexture&) { return res(g_t1); };
  c.bracket = [](const larp::gpu::resource::HostTexture&) {
    say("bracket");
    return std::pair<std::vector<larp::gpu::barriers::Texture>, std::vector<larp::gpu::barriers::Texture>>{
        std::vector<larp::gpu::barriers::Texture>(1), std::vector<larp::gpu::barriers::Texture>(1)};
  };
  c.record_textures = [](ID3D12GraphicsCommandList* l, std::span<const larp::gpu::barriers::Texture> b) {
    say(std::format("record {} {}", name(l), b.size()));
  };
  c.transitions = [](ID3D12GraphicsCommandList* l, std::span<const ho::Transition> b) {
    std::string s = "barriers " + name(l);
    for (const ho::Transition& t : b) s += std::format(" {}:{:x}>{:x}", name(t.resource), t.before, t.after);
    say(s);
  };
  c.copy_from_buffer = [](ID3D12GraphicsCommandList* l, ID3D12Resource* t, u32 sub, ID3D12Resource* b,
                          const ho::Footprint&) { say(std::format("copy {} {}[{}] <- {}", name(l), name(t), sub, bname(b))); };
  c.copy_texture = [](ID3D12GraphicsCommandList* l, ID3D12Resource* to, u32 to_sub, ID3D12Resource* from,
                      u32 from_sub) {
    say(std::format("copy {} {}[{}] <- {}[{}]", name(l), name(to), to_sub, name(from), from_sub));
  };
  c.retire_buffer = [](te::ResourceRef b) {
    say(std::format("retire {}", bname(b.get())));
  };
  c.retire_host = [](std::shared_ptr<larp::gpu::resource::HostTexture>) { say("retire host"); };
  c.make_card_work = [](ho::Host&) -> std::expected<ho::CardWork, ho::WinError> {
    ++g_card_works;
    return ho::CardWork{};
  };
  return c;
}

std::string g_graphics = "G", g_compute = "K";

// Runs `body` on the stand-ins with a host of names; the pools, the clock and the tables put back after.
template <class F>
void with_stand_ins(F&& body) {
  const ho::ListsCalls saved_lists = ho::lists_calls();
  const ho::SendCalls saved_sends = ho::send_calls();
  const ho::TexSendCalls saved_tex = ho::texsend_calls();
  ho::set_lists_calls(lists());
  ho::set_send_calls(sends());
  ho::set_texsend_calls(texsends());
  ho::detail::reset_card_clock();
  g_said.clear();
  g_next = 1;
  ho::Host host;
  host.queues = {&g_graphics, &g_compute};
  body(host);
  host.queues = {nullptr, nullptr};
  {
    ho::ListPools& p = ho::list_pools();
    std::vector<ho::SmallList> kept = std::move(p.small_lists);
    p.small_lists.clear();
  }
  ho::detail::reset_card_clock();
  ho::set_lists_calls(saved_lists);
  ho::set_send_calls(saved_sends);
  ho::set_texsend_calls(saved_tex);
  g_lists.clear();
}

}  // namespace

TEST(gpu_host_texsends_large_mip_copy_round_trip) {
  g_no_list = false;
  for (const usize count : {2u, 32u, 33u, 65u, 513u}) {
    with_stand_ins([count](ho::Host& host) {
      std::vector<std::string> names(count);
      std::vector<FakeHosted> items(count);
      std::vector<std::string> expected{"graphics_send 2"};
      for (usize i = 0; i < count; ++i) {
        names[i] = std::to_string(i);
        items[i] = {&names[i], true, 0xc0};
      }
      for (usize i = 0; i < count; ++i) {
        const usize j = (i + 1) % count;
        mips::Op copy;
        copy.kind = mips::Op::Kind::Copy;
        copy.from = hosted(items[i]);
        copy.into = hosted(items[j]);
        copy.subresources = {{0, 1}};
        g_ops.push_back(std::move(copy));
        expected.push_back(std::format("barriers L1 {}:{}>800 {}:{}>400", i, i == 0 ? "c0" : "400", j,
                                       j == 0 ? "800" : "c0"));
        expected.push_back(std::format("copy L1 {}[1] <- {}[0]", j, i));
      }
      std::string rest = "barriers L1 0:400>c0";
      for (usize i = 1; i < count; ++i) rest += std::format(" {}:800>c0", i);
      expected.push_back(std::move(rest));
      expected.push_back("execute G L1");
      ho::mips_send(host, 4);
      CK(g_said == expected);
    });
  }
}

TEST(gpu_host_texsends_mips_one_list) {
  g_no_list = false;
  g_h1.ready = false;
  g_h2.ready = true;
  with_stand_ins([](ho::Host& host) {
    mips::Op up;
    up.kind = mips::Op::Kind::Upload;
    up.into = hosted(g_h1);
    up.buffer = te::ResourceRef::adopt(buf(g_b1));
    up.copies = {{2, ho::Footprint{}}};
    mips::Op copy;
    copy.kind = mips::Op::Kind::Copy;
    copy.from = hosted(g_h1);
    copy.into = hosted(g_h2);
    copy.subresources = {{0, 1}};
    mips::Op shows;
    shows.kind = mips::Op::Kind::Shows;
    shows.handle = 7;
    shows.into = hosted(g_h2);
    g_ops.push_back(std::move(up));
    g_ops.push_back(std::move(copy));
    g_ops.push_back(std::move(shows));
    ho::mips_send(host, 4);
    const std::vector<std::string> want{"graphics_send 2", "copy L1 T1[2] <- B1", "barriers L1 T1:400>800 T2:c0>400",
                                       "copy L1 T2[1] <- T1[0]", "barriers L1 T1:800>c0 T2:400>c0", "execute G L1",
                                       "sent T2 4", "handle_sent 7 T2", "mips sent 7", "retire B1", "remake 8"};
    CK(g_said == want);
    CK(g_h1.ready && ho::list_pools().small_lists.size() == 1 && ho::list_pools().small_lists[0].number == 4);
  });
}

TEST(gpu_host_texsends_drain_and_linger) {
  g_no_list = false;
  g_h1.ready = true;
  with_stand_ins([](ho::Host& host) {
    te::Drained d;
    d.unbind.emplace_back(9, hosted(g_h2));
    for (int i = 0; i < 2; ++i) {
      te::Upload u;
      u.hosted = hosted(g_h1);
      u.from = te::ResourceRef::adopt(buf(i == 0 ? g_b1 : g_b2));
      d.uploads.push_back(std::move(u));
    }
    d.mirrors = {11};
    g_drained = std::move(d);
    ho::retirement().finished.store(0);
    ho::texture_send(host, 3);
    const std::vector<std::string> want{"linger 9 T2 3",     "graphics_send 1", "barriers L1 T1:c0>400",
                                       "copy L1 T1[0] <- B1", "copy L1 T1[0] <- B2", "barriers L1 T1:400>c0",
                                       "execute G L1",       "sent T1 3",       "retire B1",
                                       "retire B2",          "mirror 11",       "lingered 0",
                                       "unmake 9 T2",        "nulled"};
    CK(g_said == want);
  });
}

TEST(gpu_host_texsends_objects_and_no_list) {
  with_stand_ins([](ho::Host& host) {
    // Two uploads into one host copy: bracketed once. (A fake host copy: never read but through the stand-ins.)
    static int fake_host = 0;
    auto host_copy = std::shared_ptr<larp::gpu::resource::HostTexture>(
        reinterpret_cast<larp::gpu::resource::HostTexture*>(&fake_host), [](larp::gpu::resource::HostTexture*) {});
    for (int i = 0; i < 2; ++i) {
      te::ObjectUpload u;
      u.host = host_copy;
      u.buffer = te::ResourceRef::adopt(buf(i == 0 ? g_b1 : g_b2));
      u.copies = {{static_cast<u32>(i), ho::Footprint{}}};
      g_objects.push_back(std::move(u));
    }
    ho::object_send(host, 6);
    const std::vector<std::string> want{"graphics_send 3", "bracket",        "record L1 1", "copy L1 T1[0] <- B1",
                                       "copy L1 T1[1] <- B2", "record L1 1", "execute G L1", "retire B1",
                                       "retire host",      "retire B2",      "retire host"};
    CK(g_said == want);
    g_said.clear();
    g_no_list = true;
    mips::Op shows;
    shows.kind = mips::Op::Kind::Shows;
    shows.handle = 1;
    shows.into = hosted(g_h1);
    g_ops.push_back(std::move(shows));
    ho::mips_send(host, 2);
    CK(g_said.size() == 3 && g_said[2] == "fail no host list for the mip handles' copies");
    g_no_list = false;
  });
}

TEST(gpu_host_texsends_card_ready_once) {
  with_stand_ins([](ho::Host& host) {
    ho::detail::reset_card_ready();
    g_card_works = 0;
    CK(ho::card_ready(host) && ho::card_ready(host) && g_card_works == 1);
    CK(ho::card_work_there());
    {
      ho::CardWorkSlot& slot = ho::card_work();
      std::lock_guard lock(slot.mu);
      slot.work.reset();
    }
    ho::detail::reset_card_ready();
  });
}

TEST(gpu_host_texsends_real_and_hooks) {
  const ho::TexSendCalls r = ho::real_texsend_calls();
  CK(r.tex_take != nullptr && r.mips_take != nullptr && r.take_objects != nullptr && r.hosted_texture != nullptr &&
     r.bracket != nullptr && r.transitions != nullptr && r.copy_from_buffer != nullptr &&
     r.copy_textures_async != nullptr && r.copy_textures_async_enabled != nullptr && r.copy_barrier != nullptr &&
     r.retire_buffer != nullptr && r.make_card_work != nullptr && r.slot_nulled != nullptr);
  const auto saved = larp::gpu::shadow::lookup_hooks();
  ho::fill_texsends_hooks();
  CK(larp::gpu::shadow::lookup_hooks().card_ready != nullptr);
  larp::gpu::shadow::set_lookup_hooks(saved);
}

namespace {

struct BatchProbe {
  ho::Retirement retirement;
  std::vector<std::string> widths, buffers;
  std::vector<u64> handles, remade;
  std::weak_ptr<te::Hosted> shown;
  bool saturate = false;
  BatchProbe() {
    retirement.started.store(4);
    retirement.release_held = [] { return false; };
  }
};
BatchProbe* g_probe = nullptr;

void install_batch(BatchProbe& probe) {
  g_probe = &probe;
  auto calls = texsends();
  calls.buffer_width = [](ID3D12Resource* b) -> u64 {
    if (!b) {
      CK(false);
      return 0;
    }
    g_probe->widths.push_back(bname(b));
    if (g_probe->saturate) return ~u64{0};
    return bname(b) == "B1" ? 32 : 12;
  };
  calls.retire_buffers = [](std::vector<te::ResourceRef> buffers, usize bytes) {
    for (const auto& b : buffers) g_probe->buffers.push_back(b ? bname(b.get()) : "null");
    g_probe->retirement.retire_release(bytes, ho::Retired(std::move(buffers)));
    say("batch");
  };
  calls.slots_showing_batch = [](std::span<const u64> handles) {
    CK(!g_probe->shown.expired());
    g_probe->handles.assign(handles.begin(), handles.end());
    const std::map<u64, std::vector<std::pair<u64, int>>> slots{{7, {{11, 0}, {12, 0}}}, {8, {{12, 0}, {13, 0}}}};
    return te::detail::collect_slots_showing(handles, slots);
  };
  calls.mips_remade = [](u64 count) { g_probe->remade.push_back(count); };
  calls.remake = [](u64 slot) {
    CK(!g_probe->shown.expired());
    say(std::format("remake {}", slot));
  };
  ho::set_texsend_calls(calls);
}

void add_upload(Buf* b, u32 sub) {
  mips::Op op;
  op.kind = mips::Op::Kind::Upload;
  op.into = hosted(g_h1);
  if (b) op.buffer = te::ResourceRef::adopt(buf(*b));
  op.copies = {{sub, ho::Footprint{}}};
  g_ops.push_back(std::move(op));
}

void add_show(u64 handle) {
  mips::Op op;
  op.kind = mips::Op::Kind::Shows;
  op.handle = handle;
  op.into = hosted(g_h1);
  g_ops.push_back(std::move(op));
}

void check_retirement(BatchProbe& probe, usize bytes) {
  CK(probe.widths == std::vector<std::string>{"B1", "B2"});
  CK(probe.buffers == probe.widths);
  const auto& held = probe.retirement.retired_release;
  CK(held.size() == 1 && held[0].bytes == bytes && held[0].at == 4);
  probe.retirement.bury(3);
  CK(g_b1.refs == 2 && g_b2.refs == 2);
  probe.retirement.bury(4);
  CK(g_b1.refs == 1 && g_b2.refs == 1);
  g_probe = nullptr;
}

}  // namespace

TEST(gpu_host_texsends_shared_arena_retirement_counts) {
  constexpr u32 uploads = 512;
  for (const bool batch : {false, true}) {
    g_no_list = false;
    g_h1.ready = false;
    with_stand_ins([&](ho::Host& host) {
      BatchProbe probe;
      install_batch(probe);
      if (!batch) {
        auto calls = texsends();
        calls.retire_buffer = [](te::ResourceRef b) { g_probe->retirement.retire(ho::Retired(std::move(b))); };
        ho::set_texsend_calls(calls);
      }
      for (u32 i = 0; i < uploads; ++i) add_upload(&g_b1, i);
      const ULONG adds = g_b1.adds;
      ho::mips_send(host, 4);
      CK(std::count_if(g_said.begin(), g_said.end(), [](const auto& line) { return line.starts_with("copy "); }) ==
         uploads);
      CK(g_b1.adds - adds == (batch ? 0u : uploads));
      CK(probe.retirement.retired.size() == (batch ? 0u : uploads));
      CK(probe.retirement.retired_release.size() == (batch ? 1u : 0u));
      CK(probe.widths.size() == (batch ? 1u : 0u));
      probe.retirement.bury(3);
      CK(g_b1.refs == 1u + (batch ? 1u : uploads));
      probe.retirement.bury(4);
      CK(g_b1.refs == 1);
      g_probe = nullptr;
    });
  }
}

TEST(gpu_host_texsends_batch_mips_lifetime_and_order) {
  g_h1.ready = false;
  with_stand_ins([](ho::Host& host) {
    BatchProbe probe;
    install_batch(probe);
    add_upload(&g_b1, 2);
    add_upload(&g_b2, 4);
    add_upload(nullptr, 5);
    add_upload(&g_b1, 6);
    add_show(7);
    probe.shown = g_ops.back().into;
    add_show(8);
    add_show(7);
    const ULONG adds = g_b1.adds + g_b2.adds;
    ho::mips_send(host, 4);
    CK(g_b1.adds + g_b2.adds == adds);
    CK(probe.shown.expired());
    CK(probe.handles == std::vector<u64>{7, 8, 7});
    CK(probe.remade == std::vector<u64>{3});
    CK(g_said == std::vector<std::string>{
        "graphics_send 2", "copy L1 T1[2] <- B1", "copy L1 T1[4] <- B2", "copy L1 T1[6] <- B1",
        "barriers L1 T1:400>c0", "execute G L1", "sent T1 4", "handle_sent 7 T1", "mips sent 7",
        "sent T1 4", "handle_sent 8 T1", "mips sent 8", "sent T1 4", "handle_sent 7 T1", "mips sent 7",
        "batch", "remake 11", "remake 12", "remake 13"});
    check_retirement(probe, 44);
  });
}

TEST(gpu_host_texsends_batch_drain_saturates_and_keeps_copy_order) {
  g_h1.ready = true;
  with_stand_ins([](ho::Host& host) {
    BatchProbe probe;
    probe.saturate = true;
    install_batch(probe);
    te::Drained d;
    for (Buf* b : std::vector<Buf*>{&g_b1, &g_b1, nullptr, &g_b2, &g_b2}) {
      te::Upload u;
      u.hosted = hosted(g_h1);
      if (b) u.from = te::ResourceRef::adopt(buf(*b));
      d.uploads.push_back(std::move(u));
    }
    d.mirrors = {11};
    const ULONG adds = g_b1.adds + g_b2.adds;
    ho::texture_drain(host, 4, std::move(d));
    CK(g_b1.adds + g_b2.adds == adds);
    CK(g_said == std::vector<std::string>{
        "graphics_send 1", "barriers L1 T1:c0>400", "copy L1 T1[0] <- B1", "copy L1 T1[0] <- B1",
        "copy L1 T1[0] <- B2", "copy L1 T1[0] <- B2", "barriers L1 T1:400>c0", "execute G L1",
        "sent T1 4", "batch", "mirror 11"});
    check_retirement(probe, ~usize{0});
  });
}

TEST(gpu_host_texsends_batch_failed_close_releases_without_publication) {
  g_h1.ready = false;
  with_stand_ins([](ho::Host& host) {
    BatchProbe probe;
    install_batch(probe);
    auto failing = lists();
    failing.close = [](ID3D12GraphicsCommandList*) -> std::expected<void, ho::WinError> {
      return std::unexpected(ho::error_from_hresult(static_cast<i32>(0x80004005u)));
    };
    ho::set_lists_calls(failing);
    add_upload(&g_b1, 0);
    add_upload(&g_b1, 1);
    add_show(7);
    probe.shown = g_ops.back().into;
    ho::mips_send(host, 4);
    CK(!g_said.empty() && g_said.back().starts_with("fail the mip handles' copies"));
    CK(!g_h1.ready && probe.shown.expired() && probe.handles.empty() && probe.remade.empty());
    CK(probe.buffers.empty() && probe.widths.empty() && probe.retirement.retired_release.empty());
    CK(g_b1.refs == 1);
    g_probe = nullptr;
  });
}

TEST(gpu_host_texsends_legacy_callbacks_keep_repeated_events) {
  with_stand_ins([](ho::Host& host) {
    auto calls = texsends();
    const auto real = ho::real_texsend_calls();
    calls.slots_showing_batch = real.slots_showing_batch;
    calls.retire_buffers = real.retire_buffers;
    calls.mips_remade = [](u64 count) { say(std::format("remade {}", count)); };
    ho::set_texsend_calls(calls);
    CK(!ho::texsend_calls().slots_showing_batch && !ho::texsend_calls().retire_buffers);
    g_h1.ready = false;
    add_upload(&g_b1, 0);
    add_upload(&g_b1, 1);
    add_show(7);
    add_show(7);
    ho::mips_send(host, 4);
    CK(g_said == std::vector<std::string>{
        "graphics_send 2", "copy L1 T1[0] <- B1", "copy L1 T1[1] <- B1", "barriers L1 T1:400>c0", "execute G L1",
        "sent T1 4", "handle_sent 7 T1", "mips sent 7", "sent T1 4", "handle_sent 7 T1", "mips sent 7",
        "retire B1", "retire B1", "remade 1", "remake 8", "remade 1", "remake 8"});
    CK(g_b1.refs == 1);
  });
}

TEST(host_texsends_collect_slots_showing_skips_repeats_and_missing) {
  std::map<u64, std::vector<std::pair<u64, int>>> by_address;
  by_address[0x1000] = {{11, 0}, {12, 0}};
  by_address[0x2000] = {{12, 0}, {13, 0}};
  by_address[0x3000] = {{14, 0}};
  const std::vector<u64> addresses{0x1000, 0x9999, 0x2000, 0x1000};
  CHECK((te::detail::collect_slots_showing(addresses, by_address) == std::vector<u64>{11, 12, 13}));
  CHECK(te::detail::collect_slots_showing(std::span<const u64>{}, by_address).empty());
}

TEST(gpu_host_texsends_merged_mips_and_drain_one_list) {
  g_no_list = false;
  g_h1.ready = false;
  g_h2.ready = true;
  with_stand_ins([](ho::Host& host) {
    mips::Op up;
    up.kind = mips::Op::Kind::Upload;
    up.into = hosted(g_h1);
    up.buffer = te::ResourceRef::adopt(buf(g_b1));
    up.copies = {{2, ho::Footprint{}}};
    mips::Op shows;
    shows.kind = mips::Op::Kind::Shows;
    shows.handle = 7;
    shows.into = hosted(g_h1);
    g_ops.push_back(std::move(up));
    g_ops.push_back(std::move(shows));

    te::Drained d;
    d.unbind.emplace_back(9, hosted(g_h2));
    te::Upload u1;
    u1.hosted = hosted(g_h1);
    u1.from = te::ResourceRef::adopt(buf(g_b2));
    d.uploads.push_back(std::move(u1));
    te::Upload u2;
    u2.hosted = hosted(g_h2);
    u2.from = te::ResourceRef::adopt(buf(g_b1));
    d.uploads.push_back(std::move(u2));
    d.mirrors = {11};
    g_drained = std::move(d);

    ho::retirement().finished.store(0);
    ho::PendingPreludeLists pending;
    {
      const ho::ScopedPreludeLists scope(&pending);
      ho::texture_send(host, 5);
    }
    const std::vector<std::string> want{
        "linger 9 T2 5",
        "graphics_send 2",
        "copy L1 T1[2] <- B1",
        "barriers L1 T1:400>c0",
        "barriers L1 T1:c0>400 T2:c0>400",
        "copy L1 T1[0] <- B2",
        "copy L1 T2[0] <- B1",
        "barriers L1 T1:400>c0 T2:400>c0",
        "sent T1 5",
        "handle_sent 7 T1",
        "mips sent 7",
        "sent T1 5",
        "sent T2 5",
        "retire B1",
        "retire B2",
        "retire B1",
        "remake 8",
        "mirror 11",
        "lingered 0",
        "unmake 9 T2",
        "nulled",
    };
    CK(pending.raw.size() == 1);
    CK(g_said == want);
    CK(g_h1.ready && ho::list_pools().small_lists.size() == 1 && ho::list_pools().small_lists[0].number == 5);
  });
}

TEST(gpu_host_texsends_scoped_prelude_defers_execution) {
  g_no_list = false;
  g_h1.ready = true;
  with_stand_ins([](ho::Host& host) {
    ho::ListsCalls lc = ho::lists_calls();
    lc.layer = [](ID3D12GraphicsCommandList* l, bool ahead, const char*) {
      say(std::format("layer {} ahead={}", name(l), ahead ? 1 : 0));
    };
    lc.release = [](void* p) {
      if (p != nullptr) say(std::format("release {}", name(p)));
    };
    ho::set_lists_calls(lc);

    static int fake_host = 0;
    auto host_copy = std::shared_ptr<larp::gpu::resource::HostTexture>(
        reinterpret_cast<larp::gpu::resource::HostTexture*>(&fake_host), [](larp::gpu::resource::HostTexture*) {});
    te::ObjectUpload ou;
    ou.host = host_copy;
    ou.buffer = te::ResourceRef::adopt(buf(g_b1));
    ou.copies = {{0, ho::Footprint{}}};
    g_objects.push_back(std::move(ou));

    te::Drained d;
    te::Upload tu;
    tu.hosted = hosted(g_h1);
    tu.from = te::ResourceRef::adopt(buf(g_b2));
    d.uploads.push_back(std::move(tu));
    g_drained = std::move(d);

    {
      ho::PendingPreludeLists pending;
      {
        const ho::ScopedPreludeLists scope(&pending);
        ho::object_send(host, 9);
        ho::texture_send(host, 9);
      }
      REQUIRE(pending.raw.size() == 2);
      CK(name(pending.raw[0]) == "L1" && name(pending.raw[1]) == "L2");
      for (const std::string& entry : g_said) {
        CK(!entry.starts_with("execute "));
      }
      CK(std::ranges::find(g_said, "layer L1 ahead=0") != g_said.end());
      CK(std::ranges::find(g_said, "layer L2 ahead=0") != g_said.end());
      CK(ho::list_pools().small_lists.size() == 2);
    }
    CK(std::ranges::find(g_said, "release L1") != g_said.end());
    CK(std::ranges::find(g_said, "release L2") != g_said.end());
  });
}

TEST(gpu_host_texsends_copy_textures_async_batches_splits_and_falls_back) {
  g_no_list = false;
  static bool g_async_answer = true;
  static std::vector<std::vector<ho::TextureBufferCopy>> g_batches;
  g_batches.clear();
  g_async_answer = true;
  with_stand_ins([](ho::Host& host) {
    static int fake_host1 = 1;
    static int fake_host2 = 2;
    auto host_copy1 = std::shared_ptr<larp::gpu::resource::HostTexture>(
        reinterpret_cast<larp::gpu::resource::HostTexture*>(&fake_host1), [](larp::gpu::resource::HostTexture*) {});
    auto host_copy2 = std::shared_ptr<larp::gpu::resource::HostTexture>(
        reinterpret_cast<larp::gpu::resource::HostTexture*>(&fake_host2), [](larp::gpu::resource::HostTexture*) {});

    ho::TexSendCalls tc = ho::texsend_calls();
    tc.host_texture = [](const larp::gpu::resource::HostTexture& h) {
      return &h == reinterpret_cast<const larp::gpu::resource::HostTexture*>(&fake_host2) ? res(g_t2) : res(g_t1);
    };
    tc.copy_textures_async = [](ID3D12GraphicsCommandList*, std::span<const ho::TextureBufferCopy> copies) -> bool {
      g_batches.emplace_back(copies.begin(), copies.end());
      return g_async_answer;
    };
    ho::set_texsend_calls(tc);

    // 1. Disjoint destination textures in Enhanced-Barrier object_send batch into one copy_textures_async call.
    for (int i = 0; i < 2; ++i) {
      te::ObjectUpload u;
      u.host = i == 0 ? host_copy1 : host_copy2;
      u.buffer = te::ResourceRef::adopt(buf(i == 0 ? g_b1 : g_b2));
      u.copies = {{0, ho::Footprint{}}};
      g_objects.push_back(std::move(u));
    }
    ho::object_send(host, 10);
    REQUIRE(g_batches.size() == 1);
    REQUIRE(g_batches[0].size() == 2);
    CK(g_batches[0][0].dst_texture == res(g_t1) && g_batches[0][0].dst_subresource == 0);
    CK(g_batches[0][1].dst_texture == res(g_t2) && g_batches[0][1].dst_subresource == 0);
    for (const std::string& s : g_said) CK(s.rfind("copy ", 0) != 0);

    // 2a. Repeated dst_texture across different subresources (0 and 1) splits immediately before batching.
    g_batches.clear();
    g_said.clear();
    {
      te::ObjectUpload c1;
      c1.host = host_copy1;
      c1.buffer = te::ResourceRef::adopt(buf(g_b1));
      c1.copies = {{0, ho::Footprint{}}, {1, ho::Footprint{}}};
      g_objects.push_back(std::move(c1));
    }
    ho::object_send(host, 11);
    CK(g_batches.empty());
    CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L2 T1[0] <- B1"; }));
    CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L2 T1[1] <- B1"; }));

    // 2b. (T1[0], T2[0], T1[1]) flushes {T1[0], T2[0]} as an async batch, leaving T1[1] on copy_from_buffer.
    g_batches.clear();
    g_said.clear();
    {
      te::ObjectUpload a;
      a.host = host_copy1;
      a.buffer = te::ResourceRef::adopt(buf(g_b1));
      a.copies = {{0, ho::Footprint{}}};
      g_objects.push_back(std::move(a));
      te::ObjectUpload b;
      b.host = host_copy2;
      b.buffer = te::ResourceRef::adopt(buf(g_b2));
      b.copies = {{0, ho::Footprint{}}};
      g_objects.push_back(std::move(b));
      te::ObjectUpload c;
      c.host = host_copy1;
      c.buffer = te::ResourceRef::adopt(buf(g_b2));
      c.copies = {{1, ho::Footprint{}}};
      g_objects.push_back(std::move(c));
    }
    ho::object_send(host, 12);
    REQUIRE(g_batches.size() == 1);
    CK(g_batches[0].size() == 2);
    CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L3 T1[1] <- B2"; }));

    // 3. Single copy bypasses copy_textures_async and calls copy_from_buffer directly.
    g_batches.clear();
    g_said.clear();
    {
      te::ObjectUpload s1;
      s1.host = host_copy1;
      s1.buffer = te::ResourceRef::adopt(buf(g_b1));
      s1.copies = {{0, ho::Footprint{}}};
      g_objects.push_back(std::move(s1));
    }
    ho::object_send(host, 13);
    CK(g_batches.empty());
    CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L4 T1[0] <- B1"; }));

    // 4. Returning false from copy_textures_async falls back to copy_from_buffer in order.
    g_batches.clear();
    g_said.clear();
    g_async_answer = false;
    for (int i = 0; i < 2; ++i) {
      te::ObjectUpload f;
      f.host = i == 0 ? host_copy1 : host_copy2;
      f.buffer = te::ResourceRef::adopt(buf(i == 0 ? g_b1 : g_b2));
      f.copies = {{0, ho::Footprint{}}};
      g_objects.push_back(std::move(f));
    }
    ho::object_send(host, 14);
    CK(g_batches.size() == 1);
    CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L5 T1[0] <- B1"; }));
    CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L5 T2[0] <- B2"; }));
  });
}

TEST(gpu_host_texsends_mips_upload_before_copy_without_barriers) {
  g_no_list = false;
  const FakeHosted saved_h1 = g_h1;
  const FakeHosted saved_h2 = g_h2;
  g_h1 = {&g_t1, false, 0xc0};
  g_h2 = {&g_t2, true, 0x800};
  static int g_async_calls = 0;
  g_async_calls = 0;
  with_stand_ins([](ho::Host& host) {
    ho::TexSendCalls tc = ho::texsend_calls();
    tc.copy_textures_async = [](ID3D12GraphicsCommandList*, std::span<const ho::TextureBufferCopy>) -> bool {
      ++g_async_calls;
      return true;
    };
    ho::set_texsend_calls(tc);

    mips::Op up;
    up.kind = mips::Op::Kind::Upload;
    up.into = hosted(g_h1);
    up.buffer = te::ResourceRef::adopt(buf(g_b1));
    up.copies = {{2, ho::Footprint{}}};
    mips::Op copy;
    copy.kind = mips::Op::Kind::Copy;
    copy.from = hosted(g_h2);
    copy.into = hosted(g_h1);
    copy.subresources = {{0, 1}};
    g_ops.push_back(std::move(up));
    g_ops.push_back(std::move(copy));

    ho::mips_send(host, 4);
    CK(g_async_calls == 0);
    const std::vector<std::string> want{
        "graphics_send 2",
        "copy L1 T1[2] <- B1",
        "copy L1 T1[1] <- T2[0]",
        "barriers L1 T1:400>c0",
        "execute G L1",
        "retire B1",
    };
    CK(g_said == want);
  });
  g_h1 = saved_h1;
  g_h2 = saved_h2;
}

TEST(gpu_host_texsends_legacy_barrier_paths_skip_async_texture_batch) {
  g_no_list = false;
  const FakeHosted saved_h1 = g_h1;
  const FakeHosted saved_h2 = g_h2;
  g_h1 = {&g_t1, true, 0xc0};
  g_h2 = {&g_t2, true, 0xc0};
  static int g_async_calls = 0;
  g_async_calls = 0;
  with_stand_ins([](ho::Host& host) {
    ho::TexSendCalls tc = ho::texsend_calls();
    tc.copy_textures_async = [](ID3D12GraphicsCommandList*, std::span<const ho::TextureBufferCopy>) -> bool {
      ++g_async_calls;
      return true;
    };
    ho::set_texsend_calls(tc);

    // 1. texture_drain with disjoint textures T1 and T2.
    {
      te::Drained d;
      te::Upload u1;
      u1.hosted = hosted(g_h1);
      u1.from = te::ResourceRef::adopt(buf(g_b1));
      d.uploads.push_back(std::move(u1));
      te::Upload u2;
      u2.hosted = hosted(g_h2);
      u2.from = te::ResourceRef::adopt(buf(g_b2));
      d.uploads.push_back(std::move(u2));
      ho::texture_drain(host, 1, std::move(d));
      CK(g_async_calls == 0);
      CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L1 T1[0] <- B1"; }));
      CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L1 T2[0] <- B2"; }));
    }

    // 2. mips_send (record_mips_ops) with disjoint textures T1 and T2.
    g_said.clear();
    {
      mips::Op up1;
      up1.kind = mips::Op::Kind::Upload;
      up1.into = hosted(g_h1);
      up1.buffer = te::ResourceRef::adopt(buf(g_b1));
      up1.copies = {{0, ho::Footprint{}}};
      mips::Op up2;
      up2.kind = mips::Op::Kind::Upload;
      up2.into = hosted(g_h2);
      up2.buffer = te::ResourceRef::adopt(buf(g_b2));
      up2.copies = {{1, ho::Footprint{}}};
      g_ops.push_back(std::move(up1));
      g_ops.push_back(std::move(up2));
      ho::mips_send(host, 2);
      CK(g_async_calls == 0);
      CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L2 T1[0] <- B1"; }));
      CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L2 T2[1] <- B2"; }));
    }

    // 3. mips_and_tex_send (ScopedPreludeLists) with disjoint textures T1 and T2.
    g_said.clear();
    {
      mips::Op up;
      up.kind = mips::Op::Kind::Upload;
      up.into = hosted(g_h1);
      up.buffer = te::ResourceRef::adopt(buf(g_b1));
      up.copies = {{2, ho::Footprint{}}};
      g_ops.push_back(std::move(up));

      te::Drained d;
      te::Upload u1;
      u1.hosted = hosted(g_h1);
      u1.from = te::ResourceRef::adopt(buf(g_b2));
      d.uploads.push_back(std::move(u1));
      te::Upload u2;
      u2.hosted = hosted(g_h2);
      u2.from = te::ResourceRef::adopt(buf(g_b1));
      d.uploads.push_back(std::move(u2));
      g_drained = std::move(d);

      ho::PendingPreludeLists pending;
      {
        const ho::ScopedPreludeLists scope(&pending);
        ho::texture_send(host, 3);
      }
      CK(g_async_calls == 0);
      CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L3 T1[2] <- B1"; }));
      CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L3 T1[0] <- B2"; }));
      CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L3 T2[0] <- B1"; }));
    }
  });
  g_h1 = saved_h1;
  g_h2 = saved_h2;
}

TEST(gpu_host_texsends_split_async_copy_emits_copy_barrier_and_around_copy_dest) {
  g_no_list = false;
  static std::vector<std::vector<ho::TextureBufferCopy>> g_batches;
  g_batches.clear();
  with_stand_ins([](ho::Host& host) {
    static int fake_host1 = 1;
    static int fake_host2 = 2;
    auto host_copy1 = std::shared_ptr<larp::gpu::resource::HostTexture>(
        reinterpret_cast<larp::gpu::resource::HostTexture*>(&fake_host1), [](larp::gpu::resource::HostTexture*) {});
    auto host_copy2 = std::shared_ptr<larp::gpu::resource::HostTexture>(
        reinterpret_cast<larp::gpu::resource::HostTexture*>(&fake_host2), [](larp::gpu::resource::HostTexture*) {});

    ho::TexSendCalls tc = ho::texsend_calls();
    tc.host_texture = [](const larp::gpu::resource::HostTexture& h) {
      return &h == reinterpret_cast<const larp::gpu::resource::HostTexture*>(&fake_host2) ? res(g_t2) : res(g_t1);
    };
    tc.copy_textures_async = [](ID3D12GraphicsCommandList* l, std::span<const ho::TextureBufferCopy> copies) -> bool {
      g_batches.emplace_back(copies.begin(), copies.end());
      say(std::format("async {} {}", name(l), copies.size()));
      return true;
    };
    tc.copy_barrier = [](ID3D12GraphicsCommandList* l) { say("copy_barrier " + name(l)); };
    ho::set_texsend_calls(tc);

    // (T1[0], T2[0], T1[1]): flushing the async {T1[0], T2[0]} batch must emit copy_barrier before T1[1].
    {
      te::ObjectUpload a;
      a.host = host_copy1;
      a.buffer = te::ResourceRef::adopt(buf(g_b1));
      a.copies = {{0, ho::Footprint{}}};
      g_objects.push_back(std::move(a));
      te::ObjectUpload b;
      b.host = host_copy2;
      b.buffer = te::ResourceRef::adopt(buf(g_b2));
      b.copies = {{0, ho::Footprint{}}};
      g_objects.push_back(std::move(b));
      te::ObjectUpload c;
      c.host = host_copy1;
      c.buffer = te::ResourceRef::adopt(buf(g_b2));
      c.copies = {{1, ho::Footprint{}}};
      g_objects.push_back(std::move(c));
    }
    ho::object_send(host, 20);
    REQUIRE(g_batches.size() == 1 && g_batches[0].size() == 2);
    const std::vector<std::string> want_split{
        "graphics_send 3", "bracket", "bracket", "record L1 2", "async L1 2",
        "copy_barrier L1", "copy L1 T1[1] <- B2", "record L1 2", "execute G L1",
        "retire B1", "retire host", "retire B2", "retire host", "retire B2", "retire host"};
    CK(g_said == want_split);

    // (T1[0], T1[1]): single-item legacy flush before same-resource split must still emit copy_barrier
    // because subsequent copies may batch into CopyTextureRegions.
    g_batches.clear();
    g_said.clear();
    {
      te::ObjectUpload c1;
      c1.host = host_copy1;
      c1.buffer = te::ResourceRef::adopt(buf(g_b1));
      c1.copies = {{0, ho::Footprint{}}, {1, ho::Footprint{}}};
      g_objects.push_back(std::move(c1));
    }
    ho::object_send(host, 21);
    CK(g_batches.empty());
    CK(std::ranges::count(g_said, std::string("copy_barrier L2")) == 1);
  });

  // Verify around_copy_dest emits same-layout sync barriers for COMMON/COPY_DEST and delegates non-holding layouts.
  namespace br = larp::gpu::barriers;
  ID3D12Resource* const fake_tex = res(g_t1);
  for (const u32 common_layout : {br::kLayoutCommon, u32{18}}) {
    const auto [there, back] = br::detail::around_copy_dest(fake_tex, br::kWhole, common_layout);
    CK(there.sync == (std::array<u32, 2>{br::kSyncAll, br::kSyncCopy}));
    CK(there.access == (std::array<u32, 2>{br::kAccessCommon, br::kAccessCopyDest}));
    CK(there.layout == (std::array<u32, 2>{common_layout, common_layout}));
    CK(back.sync == (std::array<u32, 2>{br::kSyncCopy, br::kSyncAll}));
    CK(back.access == (std::array<u32, 2>{br::kAccessCopyDest, br::kAccessCommon}));
    CK(back.layout == (std::array<u32, 2>{common_layout, common_layout}));
  }
  for (const u32 copy_layout : {br::kLayoutCopyDest, u32{23}}) {
    const auto [there, back] = br::detail::around_copy_dest(fake_tex, br::kWhole, copy_layout);
    CK(there.sync == (std::array<u32, 2>{br::kSyncCopy, br::kSyncCopy}));
    CK(there.access == (std::array<u32, 2>{br::kAccessCopyDest, br::kAccessCopyDest}));
    CK(there.layout == (std::array<u32, 2>{copy_layout, copy_layout}));
    CK(back.sync == (std::array<u32, 2>{br::kSyncCopy, br::kSyncCopy}));
    CK(back.access == (std::array<u32, 2>{br::kAccessCopyDest, br::kAccessCopyDest}));
    CK(back.layout == (std::array<u32, 2>{copy_layout, copy_layout}));
  }
  const auto [rt_there, rt_back] = br::detail::around_copy_dest(fake_tex, br::kWhole, br::kLayoutRenderTarget);
  CK(rt_there.layout == (std::array<u32, 2>{br::kLayoutRenderTarget, br::kLayoutCopyDest}));
  CK(rt_back.layout == (std::array<u32, 2>{br::kLayoutCopyDest, br::kLayoutRenderTarget}));
}

TEST(gpu_host_texsends_aliased_host_texture_resources_bracket_once) {
  g_no_list = false;
  with_stand_ins([](ho::Host& host) {
    static int fake_host1 = 1;
    static int fake_host2 = 2;
    auto alias1 = std::shared_ptr<larp::gpu::resource::HostTexture>(
        reinterpret_cast<larp::gpu::resource::HostTexture*>(&fake_host1), [](larp::gpu::resource::HostTexture*) {});
    auto alias2 = std::shared_ptr<larp::gpu::resource::HostTexture>(
        reinterpret_cast<larp::gpu::resource::HostTexture*>(&fake_host2), [](larp::gpu::resource::HostTexture*) {});
    // Default texsends() maps both HostTexture aliases to the same underlying ID3D12Resource* (res(g_t1)).
    for (int i = 0; i < 2; ++i) {
      te::ObjectUpload u;
      u.host = i == 0 ? alias1 : alias2;
      u.buffer = te::ResourceRef::adopt(buf(i == 0 ? g_b1 : g_b2));
      u.copies = {{static_cast<u32>(i), ho::Footprint{}}};
      g_objects.push_back(std::move(u));
    }
    ho::object_send(host, 22);
    CK(std::ranges::count(g_said, std::string("bracket")) == 1);
    CK(std::ranges::find(g_said, std::string("record L1 1")) != g_said.end());
  });
}

TEST(gpu_host_texsends_object_send_coalesces_duplicate_subresources_and_retires_all) {
  g_no_list = false;
  with_stand_ins([](ho::Host& host) {
    static int fake_host = 1;
    auto host_copy = std::shared_ptr<larp::gpu::resource::HostTexture>(
        reinterpret_cast<larp::gpu::resource::HostTexture*>(&fake_host), [](larp::gpu::resource::HostTexture*) {});
    for (int i = 0; i < 2; ++i) {
      te::ObjectUpload u;
      u.host = host_copy;
      u.buffer = te::ResourceRef::adopt(buf(i == 0 ? g_b1 : g_b2));
      u.copies = {{0, ho::Footprint{}}};
      g_objects.push_back(std::move(u));
    }
    ho::object_send(host, 23);
    const std::vector<std::string> want{
        "graphics_send 3", "bracket",   "record L1 1", "copy L1 T1[0] <- B2", "record L1 1",
        "execute G L1",    "retire B1", "retire host", "retire B2",          "retire host",
    };
    CK(g_said == want);
  });
}

TEST(gpu_host_texsends_object_send_legacy_to_async_split_emits_copy_barrier) {
  g_no_list = false;
  static std::vector<std::vector<ho::TextureBufferCopy>> g_batches;
  g_batches.clear();
  with_stand_ins([](ho::Host& host) {
    static int fake_host1 = 1;
    static int fake_host2 = 2;
    auto host_copy1 = std::shared_ptr<larp::gpu::resource::HostTexture>(
        reinterpret_cast<larp::gpu::resource::HostTexture*>(&fake_host1), [](larp::gpu::resource::HostTexture*) {});
    auto host_copy2 = std::shared_ptr<larp::gpu::resource::HostTexture>(
        reinterpret_cast<larp::gpu::resource::HostTexture*>(&fake_host2), [](larp::gpu::resource::HostTexture*) {});

    ho::TexSendCalls tc = ho::texsend_calls();
    tc.host_texture = [](const larp::gpu::resource::HostTexture& h) {
      return &h == reinterpret_cast<const larp::gpu::resource::HostTexture*>(&fake_host2) ? res(g_t2) : res(g_t1);
    };
    tc.copy_textures_async = [](ID3D12GraphicsCommandList* l, std::span<const ho::TextureBufferCopy> copies) -> bool {
      g_batches.emplace_back(copies.begin(), copies.end());
      say(std::format("async {} {}", name(l), copies.size()));
      return true;
    };
    tc.copy_barrier = [](ID3D12GraphicsCommandList* l) { say("copy_barrier " + name(l)); };
    ho::set_texsend_calls(tc);

    {
      te::ObjectUpload a;
      a.host = host_copy1;
      a.buffer = te::ResourceRef::adopt(buf(g_b1));
      a.copies = {{0, ho::Footprint{}}};
      g_objects.push_back(std::move(a));

      te::ObjectUpload b;
      b.host = host_copy1;
      b.buffer = te::ResourceRef::adopt(buf(g_b2));
      b.copies = {{1, ho::Footprint{}}};
      g_objects.push_back(std::move(b));

      te::ObjectUpload c;
      c.host = host_copy2;
      c.buffer = te::ResourceRef::adopt(buf(g_b1));
      c.copies = {{0, ho::Footprint{}}};
      g_objects.push_back(std::move(c));
    }
    ho::object_send(host, 24);
    REQUIRE(g_batches.size() == 1 && g_batches[0].size() == 2);
    CK(g_batches[0][0].dst_texture == res(g_t1) && g_batches[0][0].dst_subresource == 1);
    CK(g_batches[0][1].dst_texture == res(g_t2) && g_batches[0][1].dst_subresource == 0);
    const std::vector<std::string> want{
        "graphics_send 3", "bracket",     "bracket",     "record L1 2", "copy L1 T1[0] <- B1",
        "copy_barrier L1", "async L1 2",  "record L1 2", "execute G L1",
        "retire B1",       "retire host", "retire B2",   "retire host", "retire B1", "retire host",
    };
    CK(g_said == want);
  });
}

TEST(gpu_host_texsends_async_disabled_fast_path_skips_batch_and_copy_barrier) {
  g_no_list = false;
  static int g_async_calls = 0;
  g_async_calls = 0;
  with_stand_ins([](ho::Host& host) {
    static int fake_host1 = 1;
    static int fake_host2 = 2;
    auto host_copy1 = std::shared_ptr<larp::gpu::resource::HostTexture>(
        reinterpret_cast<larp::gpu::resource::HostTexture*>(&fake_host1), [](larp::gpu::resource::HostTexture*) {});
    auto host_copy2 = std::shared_ptr<larp::gpu::resource::HostTexture>(
        reinterpret_cast<larp::gpu::resource::HostTexture*>(&fake_host2), [](larp::gpu::resource::HostTexture*) {});

    ho::TexSendCalls tc = ho::texsend_calls();
    tc.host_texture = [](const larp::gpu::resource::HostTexture& h) {
      return &h == reinterpret_cast<const larp::gpu::resource::HostTexture*>(&fake_host2) ? res(g_t2) : res(g_t1);
    };
    tc.copy_textures_async = [](ID3D12GraphicsCommandList*, std::span<const ho::TextureBufferCopy>) -> bool {
      ++g_async_calls;
      return true;
    };
    tc.copy_textures_async_enabled = [](ID3D12GraphicsCommandList*) -> bool { return false; };
    tc.copy_barrier = [](ID3D12GraphicsCommandList* l) { say("copy_barrier " + name(l)); };
    ho::set_texsend_calls(tc);

    {
      te::ObjectUpload a;
      a.host = host_copy1;
      a.buffer = te::ResourceRef::adopt(buf(g_b1));
      a.copies = {{0, ho::Footprint{}}};
      g_objects.push_back(std::move(a));

      te::ObjectUpload b;
      b.host = host_copy1;
      b.buffer = te::ResourceRef::adopt(buf(g_b2));
      b.copies = {{1, ho::Footprint{}}};
      g_objects.push_back(std::move(b));

      te::ObjectUpload c;
      c.host = host_copy2;
      c.buffer = te::ResourceRef::adopt(buf(g_b1));
      c.copies = {{0, ho::Footprint{}}};
      g_objects.push_back(std::move(c));
    }
    ho::object_send(host, 25);
    CK(g_async_calls == 0);
    const std::vector<std::string> want{
        "graphics_send 3",   "bracket",           "bracket",           "record L1 2",
        "copy L1 T1[0] <- B1", "copy L1 T1[1] <- B2", "copy L1 T2[0] <- B1", "record L1 2",
        "execute G L1",      "retire B1",         "retire host",       "retire B2",
        "retire host",       "retire B1",         "retire host",
    };
    CK(g_said == want);
  });
}

TEST(gpu_host_texsends_async_shared_src_buffer_splits_with_copy_barrier) {
  g_no_list = false;
  static int g_async_calls = 0;
  g_async_calls = 0;
  with_stand_ins([](ho::Host& host) {
    static int fake_host1 = 1;
    static int fake_host2 = 2;
    auto host_copy1 = std::shared_ptr<larp::gpu::resource::HostTexture>(
        reinterpret_cast<larp::gpu::resource::HostTexture*>(&fake_host1), [](larp::gpu::resource::HostTexture*) {});
    auto host_copy2 = std::shared_ptr<larp::gpu::resource::HostTexture>(
        reinterpret_cast<larp::gpu::resource::HostTexture*>(&fake_host2), [](larp::gpu::resource::HostTexture*) {});

    ho::TexSendCalls tc = ho::texsend_calls();
    tc.host_texture = [](const larp::gpu::resource::HostTexture& h) {
      return &h == reinterpret_cast<const larp::gpu::resource::HostTexture*>(&fake_host2) ? res(g_t2) : res(g_t1);
    };
    tc.copy_textures_async = [](ID3D12GraphicsCommandList*, std::span<const ho::TextureBufferCopy>) -> bool {
      ++g_async_calls;
      return true;
    };
    tc.copy_textures_async_enabled = [](ID3D12GraphicsCommandList*) -> bool { return true; };
    tc.copy_barrier = [](ID3D12GraphicsCommandList* l) { say("copy_barrier " + name(l)); };
    ho::set_texsend_calls(tc);

    {
      te::ObjectUpload a;
      a.host = host_copy1;
      a.buffer = te::ResourceRef::adopt(buf(g_b1));
      a.copies = {{0, ho::Footprint{}}};
      g_objects.push_back(std::move(a));

      te::ObjectUpload b;
      b.host = host_copy2;
      b.buffer = te::ResourceRef::adopt(buf(g_b1));
      b.copies = {{0, ho::Footprint{}}};
      g_objects.push_back(std::move(b));
    }
    ho::object_send(host, 26);
    CK(g_async_calls == 0);
    const std::vector<std::string> want{
        "graphics_send 3", "bracket",     "bracket",           "record L1 2", "copy L1 T1[0] <- B1",
        "copy_barrier L1", "copy L1 T2[0] <- B1", "record L1 2", "execute G L1",
        "retire B1",       "retire host", "retire B1",         "retire host",
    };
    CK(g_said == want);
  });
}

TEST(gpu_host_texsends_async_distinct_buffers_and_textures_batch) {
  g_no_list = false;
  static std::vector<std::vector<ho::TextureBufferCopy>> g_batches;
  g_batches.clear();
  with_stand_ins([](ho::Host& host) {
    static int fake_host1 = 1;
    static int fake_host2 = 2;
    auto host_copy1 = std::shared_ptr<larp::gpu::resource::HostTexture>(
        reinterpret_cast<larp::gpu::resource::HostTexture*>(&fake_host1), [](larp::gpu::resource::HostTexture*) {});
    auto host_copy2 = std::shared_ptr<larp::gpu::resource::HostTexture>(
        reinterpret_cast<larp::gpu::resource::HostTexture*>(&fake_host2), [](larp::gpu::resource::HostTexture*) {});

    ho::TexSendCalls tc = ho::texsend_calls();
    tc.host_texture = [](const larp::gpu::resource::HostTexture& h) {
      return &h == reinterpret_cast<const larp::gpu::resource::HostTexture*>(&fake_host2) ? res(g_t2) : res(g_t1);
    };
    tc.copy_textures_async = [](ID3D12GraphicsCommandList* l, std::span<const ho::TextureBufferCopy> copies) -> bool {
      g_batches.emplace_back(copies.begin(), copies.end());
      say(std::format("async {} {}", name(l), copies.size()));
      return true;
    };
    tc.copy_textures_async_enabled = [](ID3D12GraphicsCommandList*) -> bool { return true; };
    tc.copy_barrier = [](ID3D12GraphicsCommandList* l) { say("copy_barrier " + name(l)); };
    ho::set_texsend_calls(tc);

    {
      te::ObjectUpload a;
      a.host = host_copy1;
      a.buffer = te::ResourceRef::adopt(buf(g_b1));
      a.copies = {{0, ho::Footprint{}}};
      g_objects.push_back(std::move(a));

      te::ObjectUpload b;
      b.host = host_copy2;
      b.buffer = te::ResourceRef::adopt(buf(g_b2));
      b.copies = {{0, ho::Footprint{}}};
      g_objects.push_back(std::move(b));
    }
    ho::object_send(host, 27);
    REQUIRE(g_batches.size() == 1 && g_batches[0].size() == 2);
    CK(g_batches[0][0].dst_texture == res(g_t1) && g_batches[0][0].dst_subresource == 0 &&
       g_batches[0][0].src_buffer == buf(g_b1));
    CK(g_batches[0][1].dst_texture == res(g_t2) && g_batches[0][1].dst_subresource == 0 &&
       g_batches[0][1].src_buffer == buf(g_b2));
    const std::vector<std::string> want{
        "graphics_send 3", "bracket",     "bracket",     "record L1 2", "async L1 2",
        "record L1 2",     "execute G L1", "retire B1",   "retire host", "retire B2",
        "retire host",
    };
    CK(g_said == want);
  });
}

TEST(gpu_host_texsends_async_reject_reason_covers_all_guards) {
  std::string t1 = "T1", t2 = "T2", b1 = "B1", b2 = "B2";
  const auto make_copy = [](ID3D12Resource* dst, ID3D12Resource* src, u32 format, u32 width = 64, u32 height = 64,
                            u32 depth = 1) {
    ho::TextureBufferCopy c{};
    c.dst_texture = dst;
    c.src_buffer = src;
    c.src_footprint.format = format;
    c.src_footprint.width = width;
    c.src_footprint.height = height;
    c.src_footprint.depth = depth;
    c.src_footprint.row_pitch = 256;
    return c;
  };

  {
    const ho::TextureBufferCopy valid[] = {
        make_copy(res(t1), res(b1), 61),
        make_copy(res(t2), res(b2), 41),
    };
    CK(ho::detail::async_texture_copy_reject_reason(valid, false).empty());
    CK(ho::detail::async_texture_copy_reject_reason(valid, true) == "poolheap_alias_active");
  }
  {
    const ho::TextureBufferCopy null_dst[] = {
        make_copy(nullptr, res(b1), 61),
        make_copy(res(t2), res(b2), 41),
    };
    CK(ho::detail::async_texture_copy_reject_reason(null_dst, false) == "null_resource");

    const ho::TextureBufferCopy null_src[] = {
        make_copy(res(t1), res(b1), 61),
        make_copy(res(t2), nullptr, 41),
    };
    CK(ho::detail::async_texture_copy_reject_reason(null_src, false) == "null_resource");
  }
  {
    const ho::TextureBufferCopy zero_w[] = {make_copy(res(t1), res(b1), 61, 0, 64, 1)};
    CK(ho::detail::async_texture_copy_reject_reason(zero_w, false) == "zero_extent");

    const ho::TextureBufferCopy zero_h[] = {make_copy(res(t1), res(b1), 61, 64, 0, 1)};
    CK(ho::detail::async_texture_copy_reject_reason(zero_h, false) == "zero_extent");

    const ho::TextureBufferCopy zero_d[] = {make_copy(res(t1), res(b1), 61, 64, 64, 0)};
    CK(ho::detail::async_texture_copy_reject_reason(zero_d, false) == "zero_extent");
  }
  {
    const ho::TextureBufferCopy a8[] = {
        make_copy(res(t1), res(b1), 61),
        make_copy(res(t2), res(b2), 65),
    };
    CK(ho::detail::async_texture_copy_reject_reason(a8, false) == "a8_unorm_format");
  }
  {
    const ho::TextureBufferCopy shared_dst[] = {
        make_copy(res(t1), res(b1), 61),
        make_copy(res(t1), res(b2), 41),
    };
    CK(ho::detail::async_texture_copy_reject_reason(shared_dst, false) == "shared_dst_texture");
  }
  {
    const ho::TextureBufferCopy shared_src[] = {
        make_copy(res(t1), res(b1), 61),
        make_copy(res(t2), res(b1), 41),
    };
    CK(ho::detail::async_texture_copy_reject_reason(shared_src, false) == "shared_src_buffer");
  }
}
