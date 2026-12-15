// host.rs's Host::present (host.rs 16951-17224): the logic, on ShowCalls and host_present.h.
#include "larp/gpu/host_show.h"

#include <algorithm>
#include <atomic>
#include <format>
#include <mutex>
#include <string>

#include "larp/gpu/host.h"
#include "larp/gpu/host_present.h"
#include "larp/gpu/host_pure.h"

namespace larp::gpu::host {

namespace {

ShowCalls& table() {
  static ShowCalls calls = detail::real_show_calls();
  return calls;
}

template <class F>
void keep(F& to, F from) {
  if (from) to = from;
}

const ShowCalls& calls() { return table(); }

void say(Level level, std::string_view text) {
  if (present_calls().log) present_calls().log(level, text);
}

// host.rs's WHY_SYNC (host_flights.h's): a settle before the swap chain's buffers are made again.
constexpr usize kWhySync = 2;

void settle_now() {
  if (calls().settle_now) calls().settle_now(kWhySync);
}
bool before_resize() {
  return !calls().dlssfg_before_resize || calls().dlssfg_before_resize();
}
void resizing() {
  if (calls().slfg_resizing) calls().slfg_resizing();
}
bool slfg_live() { return calls().slfg_live && calls().slfg_live(); }
bool capture_wanted(u64 frame) { return calls().capture_wanted && calls().capture_wanted(frame); }
bool capture_listed(u64 frame) { return calls().capture_listed && calls().capture_listed(frame); }
std::optional<ReadBack> read_back(const Host& host, ID3D12GraphicsCommandList* list, ID3D12Resource* texture) {
  if (!calls().capture_read_back) return std::nullopt;
  return calls().capture_read_back(host, list, texture);
}

std::string size_text(std::pair<u32, u32> s) { return std::format("({}, {})", s.first, s.second); }

void retire_slot_ring(std::array<std::shared_ptr<HudlessSlot>, kHudlessRingSize>& ring, usize& next, u32& width,
                      u32& height, i32& format, const ShowCalls& c) {
  std::optional<u64> done;
  std::vector<ID3D12Resource*> in_flight;
  for (auto& entry : ring) {
    if (entry && entry.use_count() == 1 && entry->flown != 0 && entry->resource != nullptr && c.retire) {
      if (!done) done = c.finished ? c.finished() : ~u64{0};
      if (entry->flown > *done) {
        in_flight.push_back(std::exchange(entry->resource, nullptr));
      }
    }
    entry.reset();
  }
  if (!in_flight.empty()) c.retire(std::move(in_flight));
  next = 0;
  width = 0;
  height = 0;
  format = 0;
}

std::shared_ptr<HudlessSlot> acquire_slot(const Host& host, const ShowCalls& c, const PresentCalls& pc,
                                          std::array<std::shared_ptr<HudlessSlot>, kHudlessRingSize>& ring,
                                          usize& next, u32& ring_w, u32& ring_h, i32& ring_fmt, u32 width,
                                          u32 height, i32 slot_format, std::atomic<bool>& warned,
                                          std::string_view label) {
  if (!c.hudless_create) return nullptr;
  if (ring_w != width || ring_h != height || ring_fmt != slot_format) {
    retire_slot_ring(ring, next, ring_w, ring_h, ring_fmt, c);
    ring_w = width;
    ring_h = height;
    ring_fmt = slot_format;
  }
  const u64 done = c.finished ? c.finished() : ~u64{0};
  std::optional<usize> free_idx;
  for (usize offset = 0; offset < kHudlessRingSize; ++offset) {
    const usize idx = (next + offset) % kHudlessRingSize;
    const auto& entry = ring[idx];
    if (!entry || (entry.use_count() == 1 && entry->flown <= done)) {
      free_idx = idx;
      break;
    }
  }
  if (!free_idx) {
    if (!warned.exchange(true, std::memory_order_relaxed)) {
      say(Level::Warn,
          std::format("present: {} ring exhausted ({} slots in flight; said once)", label, kHudlessRingSize));
    }
    return nullptr;
  }
  const usize idx = *free_idx;
  if (!ring[idx]) {
    ID3D12Resource* const tex =
        c.hudless_create(host, width, height, slot_format, static_cast<i32>(slfg::kInputState));
    if (tex == nullptr) return nullptr;
    auto made = std::make_shared<HudlessSlot>();
    made->resource = tex;
    made->release = pc.release;
    ring[idx] = std::move(made);
  }
  next = (idx + 1) % kHudlessRingSize;
  return ring[idx];
}

// A plane laid over the first: its host texture, the format it is read in, its size.
struct Plane {
  const resource::HostTexture* texture;
  i32 viewed;
  u32 width;
  u32 height;
};

}  // namespace

void set_show_calls(const ShowCalls& c) {
  ShowCalls& t = table();
  t = detail::real_show_calls();
  keep(t.desc, c.desc);
  keep(t.native_output, c.native_output);
  keep(t.print_line, c.print_line);
  keep(t.for_planes, c.for_planes);
  keep(t.exposure_active, c.exposure_active);
  keep(t.aspect_viewport, c.aspect_viewport);
  keep(t.settle_now, c.settle_now);
  keep(t.dlssfg_before_resize, c.dlssfg_before_resize);
  keep(t.dlssfg_present, c.dlssfg_present);
  keep(t.slfg_resizing, c.slfg_resizing);
  keep(t.slfg_live, c.slfg_live);
  keep(t.slfg_hudless_enabled, c.slfg_hudless_enabled);
  keep(t.slfg_ui_recomp_enabled, c.slfg_ui_recomp_enabled);
  keep(t.slfg_before_present, c.slfg_before_present);
  keep(t.slfg_after_present, c.slfg_after_present);
  keep(t.hudless_create, c.hudless_create);
  keep(t.hudless_presented, c.hudless_presented);
  keep(t.resize_buffers, c.resize_buffers);
  keep(t.back_index, c.back_index);
  keep(t.back_buffer, c.back_buffer);
  keep(t.present, c.present);
  keep(t.capture_wanted, c.capture_wanted);
  keep(t.capture_listed, c.capture_listed);
  keep(t.capture_read_back, c.capture_read_back);
  keep(t.capture_save_read_back, c.capture_save_read_back);
  keep(t.late, c.late);
  keep(t.finished, c.finished);
  keep(t.list_reset, c.list_reset);
  keep(t.command_list, c.command_list);
  keep(t.cardzones_layer, c.cardzones_layer);
  keep(t.cardzones_layer_close, c.cardzones_layer_close);
  keep(t.bracket, c.bracket);
  keep(t.record_textures, c.record_textures);
  keep(t.barrier, c.barrier);
  keep(t.copy_resource, c.copy_resource);
  keep(t.planes_record, c.planes_record);
  keep(t.clear_rtv, c.clear_rtv);
  keep(t.overlay_shown, c.overlay_shown);
  keep(t.overlay_record, c.overlay_record);
  keep(t.retire, c.retire);
  keep(t.execute_own, c.execute_own);
  keep(t.execute, c.execute);
  keep(t.reflex_presenting, c.reflex_presenting);
  keep(t.reflex_claim_frame, c.reflex_claim_frame);
  keep(t.reflex_submit_end, c.reflex_submit_end);
  keep(t.reflex_present_start, c.reflex_present_start);
  keep(t.reflex_present_end, c.reflex_present_end);
  keep(t.now_ns, c.now_ns);
  keep(t.present_ahead, c.present_ahead);
  keep(t.meter_frame, c.meter_frame);
}
const ShowCalls& show_calls() { return table(); }

void drop_presenter(Host& host) {
  const std::lock_guard held(host.presenter.lock);
  delete static_cast<Presenter*>(std::exchange(host.presenter.value, nullptr));
}

void detail::retire_hudless_ring(Presenter& p, const ShowCalls& c) {
  retire_slot_ring(p.hudless_ring, p.hudless_next, p.hudless_width, p.hudless_height, p.hudless_format, c);
  retire_slot_ring(p.ui_ring, p.ui_next, p.ui_width, p.ui_height, p.ui_format, c);
}

std::optional<bool> present(Host& host, const resource::HostTexture& shown,
                            std::span<const std::shared_ptr<resource::HostTexture>> over_in, u64 frame) {
  const ShowCalls& c = calls();
  const PresentCalls& pc = present_calls();
  ID3D12Resource* const texture = shown.texture;
  const ShownDesc desc = c.desc(texture);
  const std::optional<i32> picked = swap_format(desc.format);
  if (!picked) {
    say(Level::Warn, std::format("present: a picture of this format cannot be presented format={}", desc.format));
    return std::nullopt;
  }
  const i32 format = *picked;
  // The planes laid over the first, each with the format it is read in: its own as the window has it.
  std::vector<Plane> over;
  for (const std::shared_ptr<resource::HostTexture>& plane : over_in) {
    const ShownDesc of = c.desc(plane->texture);
    const std::optional<i32> viewed = swap_format(of.format);
    if (!viewed) {
      static std::atomic<bool> once{false};
      if (!once.exchange(true, std::memory_order_relaxed)) {
        say(Level::Warn, std::format("present: a plane of this format is not shown (said once) format={}", of.format));
      }
      continue;
    }
    over.push_back(Plane{plane.get(), *viewed, static_cast<u32>(of.width), of.height});
  }
  const std::pair<u32, u32> own{static_cast<u32>(desc.width), desc.height};
  std::vector<std::pair<u32, u32>> sizes;
  for (const Plane& p : over) sizes.emplace_back(p.width, p.height);
  const auto [width, height] = c.for_planes(own, sizes);
  if (c.native_output && c.native_output() == own) {
    static std::once_flag first;
    std::call_once(first, [&] {
      if (c.print_line) {
        c.print_line(std::format("resolution     title presented a {}x{} primary plane", own.first, own.second));
      }
    });
  }
  // The first plane is copied where it has the picture's size and no exposure adjustment is active; otherwise it is
  // drawn through `planes`.
  const bool whole = own == std::pair{width, height} && !c.exposure_active() && !c.aspect_viewport({width, height});
  if (!over.empty()) {
    static std::atomic<bool> once{false};
    if (!once.exchange(true, std::memory_order_relaxed)) {
      std::string planes = "[";
      for (usize i = 0; i < over.size(); ++i) {
        if (i != 0) planes += ", ";
        planes += size_text({over[i].width, over[i].height});
      }
      planes += "]";
      say(Level::Debug, std::format("present: the title presents more than one plane; the later ones are blended over "
                                    "the first first={} over={} picture={} frame={}",
                                    size_text(own), planes, size_text({width, height}), frame));
    }
  }
  const std::lock_guard held(host.presenter.lock);
  void*& slot_of = host.presenter.value;
  // The window the swap chain was made for can be destroyed after it (#1325): make the swap chain again for the
  // title's current window.
  if (auto* p = static_cast<Presenter*>(slot_of); p != nullptr && !window_alive(p->hwnd)) {
    say(Level::Warn, std::format("swap chain: its window was destroyed; making it again for the title's current "
                                 "window hwnd={} frame={}",
                                 static_cast<const void*>(p->hwnd), frame));
    // As before a resize: nothing of ours still holds a back buffer.
    settle_now();
    if (!before_resize()) return std::nullopt;
    resizing();
    g_shown_in.store(0, std::memory_order_release);
    delete p;
    slot_of = nullptr;
  }
  if (slot_of == nullptr) {
    auto made = make_presenter(host, width, height, format);
    if (!made) {
      say(Level::Warn, std::format("swap chain: not made error={}", error_text(made.error())));
      return std::nullopt;
    }
    slot_of = made->release();
  }
  Presenter& p = *static_cast<Presenter*>(slot_of);
  if (p.width != width || p.height != height || p.format != format) {
    // Presents sent ahead hold back buffers until they have run.
    settle_now();
    if (!before_resize()) return std::nullopt;
    resizing();
    const u32 count = buffers();
    const u32 flags = swap_chain_flags();
    const std::expected<void, WinError> resized = c.resize_buffers(p.swap_chain, count, width, height, format, flags);
    if (resized) {
      p.width = width;
      p.height = height;
      p.format = format;
      detail::retire_hudless_ring(p, c);
      g_output_size.store(u64{width} << 32 | height, std::memory_order_relaxed);
      pc.hdr_apply_swap_chain(p.swap_chain, format);
      say(Level::Info, std::format("swap chain: buffers made again for another size or format width={} height={} "
                                   "format={} frame={}",
                                   width, height, format, frame));
      pc.log_video_memory(host, "right after the swap chain's buffers were made again");
    } else {
      say(Level::Warn, std::format("swap chain: not resized error={} width={} height={}", error_text(resized.error()),
                                   width, height));
      return std::nullopt;
    }
  }
  // Frame generation shows the frame itself, behind the frames it generates before it, unless the frame is read
  // back at once.
  const bool read_now = capture_wanted(frame) || capture_listed(frame);
  std::vector<Laid> laid;
  for (const Plane& plane : over) laid.emplace_back(plane.texture, plane.viewed);
  // Streamline's frame generation: the swap chain is its own and generates at our present.
  const bool streamline = slfg_live();
  if (!streamline && c.dlssfg_present &&
      c.dlssfg_present(host, p.swap_chain, shown, laid, {own.first, own.second}, {width, height}, format, read_now)) {
    const u64 claimed = c.reflex_claim_frame ? c.reflex_claim_frame() : 0;
    if (claimed != 0) {
      if (c.reflex_submit_end) c.reflex_submit_end(claimed);
      if (c.reflex_present_start) c.reflex_present_start(claimed);
      if (c.reflex_present_end) c.reflex_present_end(claimed);
    }
    c.meter_frame(p.meter, p.hwnd);
    return false;
  }
  const bool want_sl_hudless = streamline && c.slfg_hudless_enabled && c.slfg_hudless_enabled();
  struct TitleHudlessGuard {
    ID3D12Resource* resource = nullptr;
    void (*release)(void*) = nullptr;
    ~TitleHudlessGuard() {
      if (resource != nullptr && release != nullptr) release(resource);
    }
  };
  TitleHudlessGuard title_hudless{
      (want_sl_hudless && c.hudless_presented) ? c.hudless_presented(shown.texture) : nullptr, pc.release};
  const u32 index = c.back_index(p.swap_chain);
  const std::expected<ID3D12Resource*, WinError> got = c.back_buffer(p.swap_chain, index);
  if (!got) return std::nullopt;
  ID3D12Resource* const back = *got;
  const u64 claimed = c.reflex_claim_frame ? c.reflex_claim_frame() : 0;
  const u64 reflex_frame = claimed != 0 ? claimed : (c.reflex_presenting ? c.reflex_presenting() : 0);
  // Sent ahead unless the frame is to be read back at once: then a list of its own, one whose last flight has
  // finished or a new one.
  u64 air = 0;
  std::optional<usize> slot;
  if (c.late() && !read_now) {
    const u64 finished = c.finished();
    air = static_cast<u64>(std::ranges::count_if(p.ahead, [&](const auto& a) { return a.second > finished; }));
    const auto free = std::ranges::find_if(p.ahead, [&](const auto& a) { return a.second <= finished; });
    if (free != p.ahead.end()) {
      slot = static_cast<usize>(free - p.ahead.begin());
    } else if (pc.new_list) {
      if (auto list = pc.new_list(host)) {
        pc.list_close(*list);
        p.ahead.emplace_back(*list, 0);
        slot = p.ahead.size() - 1;
      }
    }
  }
  std::optional<bool> overlay_cached;
  const auto is_overlay_shown = [&]() {
    if (!overlay_cached) overlay_cached = c.overlay_shown();
    return *overlay_cached;
  };
  const auto acquire_hudless = [&]() -> std::shared_ptr<HudlessSlot> {
    static std::atomic<bool> ring_warned{false};
    return acquire_slot(host, c, pc, p.hudless_ring, p.hudless_next, p.hudless_width, p.hudless_height,
                        p.hudless_format, width, height, format, ring_warned, "HUD-less");
  };
  const auto acquire_ui = [&](i32 ui_format) -> std::shared_ptr<HudlessSlot> {
    static std::atomic<bool> ui_ring_warned{false};
    return acquire_slot(host, c, pc, p.ui_ring, p.ui_next, p.ui_width, p.ui_height, p.ui_format, width, height,
                        ui_format, ui_ring_warned, "UI");
  };
  list::HostList* const copy = slot ? p.ahead[*slot].first : p.copy;
  c.list_reset(copy);
  ID3D12GraphicsCommandList* const list = c.command_list(copy);
  // Its card time under its own name; it goes with the submission made of it below.
  c.cardzones_layer(list, false, "layer: the present's copy");
  const u32 reads = whole ? kAccessCopySource : kAccessShaderResource;
  auto [read, unread] = c.bracket(shown, reads);
  for (const Plane& plane : over) {
    auto [there, from] = c.bracket(*plane.texture, kAccessShaderResource);
    read.insert(read.end(), there.begin(), there.end());
    unread.insert(unread.end(), from.begin(), from.end());
  }
  c.record_textures(list, read);
  // The picture: the first plane, then the others over it. With planes drawn, a saved frame is read from the
  // picture.
  const bool drawn = !whole || !over.empty();
  i32 state = kBackPresent;
  const auto to = [&](i32 next) {
    if (state == next) return;
    c.barrier(list, Transition{back, static_cast<u32>(state), static_cast<u32>(next)});
    state = next;
  };
  if (whole) {
    to(kBackCopyDest);
    c.copy_resource(list, back, texture);
  } else {
    to(kBackRenderTarget);
    (void)c.planes_record(host, list, back, {width, height}, format, texture, format, false, false);
  }
  std::shared_ptr<HudlessSlot> hudless_slot;
  bool title_hudless_used = false;
  if (want_sl_hudless) {
    if (title_hudless.resource != nullptr) {
      hudless_slot = acquire_hudless();
      if (hudless_slot) {
        if (whole) {
          c.barrier(list, Transition{title_hudless.resource, static_cast<u32>(kBackCopyDest),
                                     static_cast<u32>(kBackCopySource)});
          c.barrier(list,
                    Transition{hudless_slot->resource, slfg::kInputState, static_cast<u32>(kBackCopyDest)});
          c.copy_resource(list, hudless_slot->resource, title_hudless.resource);
          c.barrier(list,
                    Transition{hudless_slot->resource, static_cast<u32>(kBackCopyDest), slfg::kInputState});
          c.barrier(list, Transition{title_hudless.resource, static_cast<u32>(kBackCopySource),
                                     static_cast<u32>(kBackCopyDest)});
        } else {
          c.barrier(list, Transition{title_hudless.resource, static_cast<u32>(kBackCopyDest),
                                     static_cast<u32>(kBackPixelShaderResource)});
          c.barrier(list,
                    Transition{hudless_slot->resource, slfg::kInputState, static_cast<u32>(kBackRenderTarget)});
          (void)c.planes_record(host, list, hudless_slot->resource, {width, height}, format,
                                title_hudless.resource, format, false, false);
          c.barrier(list,
                    Transition{hudless_slot->resource, static_cast<u32>(kBackRenderTarget), slfg::kInputState});
          c.barrier(list, Transition{title_hudless.resource, static_cast<u32>(kBackPixelShaderResource),
                                     static_cast<u32>(kBackCopyDest)});
        }
        title_hudless_used = true;
      }
    } else if (!over.empty() || is_overlay_shown()) {
      hudless_slot = acquire_hudless();
      if (hudless_slot) {
        to(kBackCopySource);
        c.barrier(list,
                  Transition{hudless_slot->resource, slfg::kInputState, static_cast<u32>(kBackCopyDest)});
        c.copy_resource(list, hudless_slot->resource, back);
        c.barrier(list,
                  Transition{hudless_slot->resource, static_cast<u32>(kBackCopyDest), slfg::kInputState});
      }
    }
  }
  std::shared_ptr<HudlessSlot> ui_slot;
  const i32 ui_format = (format == 24 || format == 10) ? 10 : 28;
  const bool want_sl_ui = want_sl_hudless && c.slfg_ui_recomp_enabled && c.slfg_ui_recomp_enabled();
  if (!over.empty()) {
    to(kBackRenderTarget);
    for (const Plane& plane : over) {
      (void)c.planes_record(host, list, back, {width, height}, format, plane.texture->texture, plane.viewed, true,
                            false);
    }
    if (want_sl_ui && hudless_slot && !title_hudless_used) {
      ui_slot = acquire_ui(ui_format);
      if (ui_slot) {
        c.barrier(list, Transition{ui_slot->resource, slfg::kInputState, static_cast<u32>(kBackRenderTarget)});
        if (c.clear_rtv) c.clear_rtv(host, list, ui_slot->resource);
        for (const Plane& plane : over) {
          (void)c.planes_record(host, list, ui_slot->resource, {width, height}, ui_format, plane.texture->texture,
                                plane.viewed, true, true);
        }
        c.barrier(list, Transition{ui_slot->resource, static_cast<u32>(kBackRenderTarget), slfg::kInputState});
        static std::atomic<bool> ui_logged_once{false};
        if (!ui_logged_once.exchange(true, std::memory_order_relaxed)) {
          say(Level::Info, std::format("Streamline UI plane capture active: format={} planes={} size={}x{}",
                                       ui_format, over.size(), width, height));
        }
      }
    }
  }
  if (!want_sl_ui && p.ui_width != 0) {
    retire_slot_ring(p.ui_ring, p.ui_next, p.ui_width, p.ui_height, p.ui_format, c);
  }
  std::optional<ReadBack> capture;
  if (capture_wanted(frame)) {
    if (drawn) {
      to(kBackCopySource);
      capture = read_back(host, list, back);
    } else {
      capture = read_back(host, list, texture);
    }
  }
  const bool overlay_shown = is_overlay_shown();
  const auto [to_overlay, to_present] = present_back_end_transitions(state, overlay_shown);
  if (to_overlay) c.barrier(list, Transition{back, static_cast<u32>(to_overlay->first), static_cast<u32>(to_overlay->second)});
  // The layer's panel over the frame, if one shows.
  std::optional<std::vector<ID3D12Resource*>> overlay;
  if (overlay_shown) overlay = c.overlay_record(host, list, back, format, width, height);
  c.record_textures(list, unread);
  if (to_present) c.barrier(list, Transition{back, static_cast<u32>(to_present->first), static_cast<u32>(to_present->second)});
  c.cardzones_layer_close(list);
  pc.list_close(copy);
  u64 flown = 0;
  if (slot) {
    std::vector<usize> textures{reinterpret_cast<usize>(&shown)};
    for (const Plane& plane : over) textures.push_back(reinterpret_cast<usize>(plane.texture));
    flown = c.execute_own ? c.execute_own(host, copy, textures) : 0;
    p.ahead[*slot].second = flown;
  } else if (c.execute) {
    c.execute(host, copy);
  }
  if (c.reflex_submit_end) c.reflex_submit_end(reflex_frame);
  if (hudless_slot) hudless_slot->flown = flown;
  if (ui_slot) ui_slot->flown = flown;
  if (title_hudless_used && c.retire) {
    c.retire(std::vector<ID3D12Resource*>{std::exchange(title_hudless.resource, nullptr)});
  }
  // Until the list that copies from it has run.
  if (overlay && c.retire) c.retire(std::move(*overlay));
  if (capture && c.capture_save_read_back) c.capture_save_read_back(frame, *capture);
  {
    const i64 called = c.now_ns();
    if (streamline && c.slfg_before_present) {
      slfg::HudlessTag hudless_tag;
      if (hudless_slot) {
        hudless_tag.resource = hudless_slot->resource;
        hudless_tag.size = {width, height};
        hudless_tag.format = static_cast<u32>(format);
        hudless_tag.keep = std::move(hudless_slot);
      }
      slfg::UiTag ui_tag;
      if (ui_slot) {
        ui_tag.resource = ui_slot->resource;
        ui_tag.size = {width, height};
        ui_tag.format = static_cast<u32>(ui_format);
        ui_tag.keep = std::move(ui_slot);
      }
      c.slfg_before_present(reflex_frame, {width, height}, static_cast<u32>(format), std::move(hudless_tag),
                            std::move(ui_tag));
    }
    if (c.reflex_present_start) c.reflex_present_start(reflex_frame);
    presented(c.present(p.swap_chain, 0, present_flags()));
    if (streamline && c.slfg_after_present) c.slfg_after_present();
    if (c.reflex_present_end) c.reflex_present_end(reflex_frame);
    if (flown != 0) c.present_ahead(flown, air, c.now_ns() - called);
  }
  if (pc.release) pc.release(back);
  c.meter_frame(p.meter, p.hwnd);
  return false;
}

}  // namespace larp::gpu::host
