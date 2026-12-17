//! What the app's heap events (`apps/larp/heap_events.cpp`, the port of the
//! Rust app's `heap_events.rs`) tell the feed, beyond the scalar calls in
//! `lib.rs` (`larp_rs_heapfeed_{hooked, on, transient_pool, flipped}`,
//! `larp_rs_reflex_frame_built`). Declared in
//! `include/larp/ffi/gpu_rust_heap.h`; the two files are kept in step by hand.

use larp_gpu::heapfeed::{self, Event};

/// `heapfeed::written`. `event` is the `Event`'s number in its declaration's
/// order (0 WriteBack, 1 Flip, 2 TransientRelease, 3 TransientKick,
/// 4 TransientRetired, 5 Material, 6 RecordPool, 7 InstanceLists, 8 Layer);
/// a number above them tells nothing.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_heapfeed_written(address: usize, len: usize, event: u8) {
    let event = match event {
        0 => Event::WriteBack,
        1 => Event::Flip,
        2 => Event::TransientRelease,
        3 => Event::TransientKick,
        4 => Event::TransientRetired,
        5 => Event::Material,
        6 => Event::RecordPool,
        7 => Event::InstanceLists,
        8 => Event::Layer,
        _ => return,
    };
    heapfeed::written(address, len, event);
}

/// A range `[from, to)` of title memory.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct HeapRange {
    pub from: usize,
    pub to: usize,
}

/// `heapfeed::cards_own`: `count` ranges at `ranges`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_heapfeed_cards_own(ranges: *const HeapRange, count: usize) {
    forward_cards_own(ranges, count, heapfeed::cards_own);
}

fn forward_cards_own(
    ranges: *const HeapRange,
    count: usize,
    set_ranges: impl FnOnce(&[(usize, usize)]),
) {
    // SAFETY: the caller supplies the readable range when its extent is representable.
    let ranges = unsafe { crate::ffi_slice(ranges, count) }.unwrap_or(&[]);
    let own: Vec<(usize, usize)> = ranges.iter().map(|r| (r.from, r.to)).collect();
    set_ranges(&own);
}

/// A named part of the heap's title memory (`heapfeed::Region`). The name's
/// bytes are UTF-8 and live as long as the process (a literal of the
/// caller's): the feed keeps the reference.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct HeapRegion {
    pub name: *const u8,
    pub name_len: usize,
    pub from: usize,
    pub to: usize,
}

/// `heapfeed::regions`: `count` regions at `regions`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_heapfeed_regions(regions: *const HeapRegion, count: usize) {
    // SAFETY: the caller supplies the readable region when its extent is representable.
    let regions = unsafe { crate::ffi_slice(regions, count) }.unwrap_or(&[]);
    let named: Vec<heapfeed::Region> = regions
        .iter()
        .map(|r| {
            let name: &'static str = if r.name.is_null() {
                ""
            } else {
                // SAFETY: by the contract, `name_len` bytes that are never
                // freed; text that is not UTF-8 gets no name.
                unsafe { crate::ffi_slice(r.name, r.name_len) }
                    .and_then(|bytes| std::str::from_utf8(bytes).ok())
                    .unwrap_or("")
            };
            heapfeed::Region { name, from: r.from, to: r.to }
        })
        .collect();
    heapfeed::regions(&named);
}

/// `tableslots::table` (a diagnostics build of the library): `place` 0 the
/// bind, 1 a hit record; `count` slots at `slots`.
#[cfg(feature = "diagnostics")]
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_tableslots_table(
    place: usize,
    material: usize,
    table: usize,
    base: u64,
    slots: *const u32,
    count: usize,
) {
    // SAFETY: the caller supplies the readable slots when their extent is representable.
    let slots = unsafe { crate::ffi_slice(slots, count) }.unwrap_or(&[]);
    larp_gpu::tableslots::table(place, material, table, base, slots);
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ffi_slice_rejects_null_and_unrepresentable_ranges() {
        assert!(unsafe { crate::ffi_slice::<HeapRange>(std::ptr::null(), 0) }.unwrap().is_empty());
        assert!(unsafe { crate::ffi_slice::<HeapRange>(std::ptr::null(), 1) }.is_none());
        assert!(unsafe {
            crate::ffi_slice::<HeapRange>(std::ptr::NonNull::dangling().as_ptr(), usize::MAX)
        }
        .is_none());

        let valid = [HeapRange { from: 4, to: 8 }];
        let got = unsafe { crate::ffi_slice(valid.as_ptr(), valid.len()) }.unwrap();
        assert_eq!(got[0].from, 4);
        assert_eq!(got[0].to, 8);
    }

    #[test]
    fn null_cards_own_ranges_with_nonzero_count_forward_an_empty_set() {
        let mut forwarded = None;
        forward_cards_own(std::ptr::null(), 1, |ranges| forwarded = Some(ranges.to_vec()));
        assert_eq!(forwarded, Some(Vec::new()));
    }
}
