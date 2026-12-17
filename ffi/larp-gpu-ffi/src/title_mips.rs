//! `larp_gpu::mips` for the app's mip-streaming replacements
//! (`apps/larp/mips.cpp`, the port of the Rust front end's `mips.rs`):
//! handles for the ranges the title asks its allocator for, their reads,
//! views and plain images. Declared in `include/larp/ffi/gpu_rust_mips.h`.
//!
//! Structures go by pointer with a C layout; an `Option` is a flag; bytes the
//! layer hands out (an image, a memory's start) come with a token that keeps
//! them alive until `larp_rs_mips_bytes_free`.

use larp_gpu::mips;

/// `mips::Range`. `kind`: 0 whole, 1 in place.
#[repr(C)]
pub struct MipRange {
    kind: u8,
    cpu_read: bool,
    shifted: bool,
    has_content: bool,
    first: u32,
    texinfo: usize,
    class: u64,
    size: u64,
    desc: [u32; 14],
    content_path: u32,
    content_index: u32,
}

/// `mips::hand_out`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_mips_hand_out(range: *const MipRange) -> u64 {
    if range.is_null() {
        return 0;
    }
    // SAFETY: the caller's range, readable for the call.
    let r = unsafe { &*range };
    mips::hand_out(&mips::Range {
        kind: if r.kind == 0 { mips::Kind::Whole } else { mips::Kind::InPlace },
        texinfo: r.texinfo,
        class: r.class,
        desc: r.desc,
        first: r.first,
        size: r.size,
        cpu_read: r.cpu_read,
        shifted: r.shifted,
        content: r.has_content.then_some(mips::Content { path: r.content_path, index: r.content_index }),
    })
}

/// `mips::Loaded`.
#[repr(C)]
pub struct MipLoaded {
    texture: usize,
    memory: usize,
    size: u64,
    desc: [u32; 14],
    /// The start of the placed bytes kept for the title's row reader (the
    /// release's `row_prefix_len`; nothing is kept with the pinned source).
    row_prefix_len: usize,
}

/// `mips::hand_out_loaded`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_mips_hand_out_loaded(loaded: *const MipLoaded) -> u64 {
    if loaded.is_null() {
        return 0;
    }
    // SAFETY: the caller's structure, readable for the call.
    let l = unsafe { &*loaded };
    mips::hand_out_loaded(&mips::Loaded {
        texture: l.texture,
        desc: l.desc,
        memory: l.memory,
        size: l.size,
        #[cfg(feature = "release-src")]
        row_prefix_len: l.row_prefix_len,
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_mips_is_handle(value: u64) -> bool {
    mips::is_handle(value)
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_mips_is_loaded(handle: u64) -> bool {
    mips::is_loaded(handle)
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_mips_set_levels(handle: u64, first: u32) {
    mips::set_levels(handle, first);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_mips_wants_reads(handle: u64) -> bool {
    mips::wants_reads(handle)
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_mips_not_read(len: u64) {
    mips::not_read(len);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_mips_read_into(handle: u64, offset: u64, len: u64) -> *mut u8 {
    mips::read_into(handle, offset, len)
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_mips_issued(handle: u64) {
    mips::issued(handle);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_mips_reads_pending(handle: u64) -> bool {
    mips::reads_pending(handle)
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_mips_release(handle: u64) {
    mips::release(handle);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_mips_field_names(handle: u64, names: bool) {
    mips::field_names(handle, names);
}

/// `mips::view`: the console's resource description (14 dwords) and view
/// description (16 dwords), and the title's descriptor slot.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_mips_view(resource: *const u32, desc: *const u32, slot: u64) {
    // SAFETY: by the caller, as `mips::view`.
    unsafe { mips::view(resource.cast(), desc.cast(), slot) };
}

/// Bytes of the layer's (`mips::CpuImage`, or `mips::memory_start`'s) and
/// what keeps them: `token` goes back once, to `larp_rs_mips_bytes_free`.
/// The measures are an image's (0 for a memory's start).
#[repr(C)]
pub struct MipBytes {
    token: *mut std::ffi::c_void,
    at: *const u8,
    len: usize,
    width: u32,
    height: u32,
    depth: u32,
    row_bytes: u32,
    rows: u32,
}

enum Kept {
    Image(#[allow(dead_code)] std::sync::Arc<[u8]>),
    Bytes(#[allow(dead_code)] Vec<u8>),
}

unsafe fn give_image(image: Option<mips::CpuImage>, out: *mut MipBytes) -> bool {
    if out.is_null() {
        return false;
    }
    let Some(image) = image else { return false };
    let given = MipBytes {
        token: std::ptr::null_mut(),
        at: image.bytes.as_ptr(),
        len: image.bytes.len(),
        width: image.width,
        height: image.height,
        depth: image.depth,
        row_bytes: image.row_bytes,
        rows: image.rows,
    };
    let token = Box::into_raw(Box::new(Kept::Image(image.bytes)));
    // SAFETY: the caller's structure, writable.
    unsafe { out.write(MipBytes { token: token.cast(), ..given }) };
    true
}

/// `mips::cpu_image`: false for none.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_mips_cpu_image(handle: u64, out: *mut MipBytes) -> bool {
    if out.is_null() {
        return false;
    }
    unsafe { give_image(mips::cpu_image(handle), out) }
}

/// `mips::level_image`: false for none.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_mips_level_image(handle: u64, level: u32, out: *mut MipBytes) -> bool {
    if out.is_null() {
        return false;
    }
    unsafe { give_image(mips::level_image(handle, level), out) }
}

/// `mips::memory_start`: false for none.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_mips_memory_start(handle: u64, len: usize, out: *mut MipBytes) -> bool {
    if out.is_null() {
        return false;
    }
    let Some(bytes) = mips::memory_start(handle, len) else { return false };
    let (at, len) = (bytes.as_ptr(), bytes.len());
    let token = Box::into_raw(Box::new(Kept::Bytes(bytes)));
    // SAFETY: the caller's structure, writable.
    unsafe { out.write(MipBytes { token: token.cast(), at, len, width: 0, height: 0, depth: 0, row_bytes: 0, rows: 0 }) };
    true
}

/// `mips::placed_row_prefix` (the release's): the bytes kept at the hand-out
/// while the texture has never shown a resource object; false for none, and
/// always with the pinned source, which keeps none.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_mips_placed_row_prefix(handle: u64, len: usize, out: *mut MipBytes) -> bool {
    if out.is_null() {
        return false;
    }
    #[cfg(feature = "release-src")]
    {
        let Some(bytes) = mips::placed_row_prefix(handle, len) else { return false };
        let (at, len) = (bytes.as_ptr(), bytes.len());
        let token = Box::into_raw(Box::new(Kept::Image(bytes)));
        // SAFETY: the caller's structure, writable.
        unsafe { out.write(MipBytes { token: token.cast(), at, len, width: 0, height: 0, depth: 0, row_bytes: 0, rows: 0 }) };
        true
    }
    #[cfg(not(feature = "release-src"))]
    {
        let _ = (handle, len, out);
        false
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_mips_bytes_free(token: *mut std::ffi::c_void) {
    if !token.is_null() {
        // SAFETY: a token one of the functions above made, given back once.
        drop(unsafe { Box::from_raw(token.cast::<Kept>()) });
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn null_mip_structures_are_refused() {
        assert_eq!(unsafe { larp_rs_mips_hand_out(std::ptr::null()) }, 0);
        assert_eq!(unsafe { larp_rs_mips_hand_out_loaded(std::ptr::null()) }, 0);
        let desc = [0u32; 16];
        unsafe { larp_rs_mips_view(std::ptr::null(), std::ptr::null(), 0) };
        unsafe { larp_rs_mips_view(desc.as_ptr(), std::ptr::null(), 0) };
        unsafe { larp_rs_mips_view(std::ptr::null(), desc.as_ptr(), 0) };
    }

    #[test]
    fn null_mip_outputs_are_refused() {
        assert!(!unsafe { larp_rs_mips_cpu_image(0, std::ptr::null_mut()) });
        assert!(!unsafe { larp_rs_mips_level_image(0, 0, std::ptr::null_mut()) });
        assert!(!unsafe { larp_rs_mips_memory_start(0, 0, std::ptr::null_mut()) });
        assert!(!unsafe { larp_rs_mips_placed_row_prefix(0, 0, std::ptr::null_mut()) });
    }
}
