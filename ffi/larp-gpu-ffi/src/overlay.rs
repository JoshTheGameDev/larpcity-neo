//! The layer's panel in the middle of the output, for the C++ settings menu
//! (src/hle/settings_menu.cpp, the Rust's larp-hle settings/menu.rs):
//! `overlay::show` and `overlay::hide`. Declared in
//! `include/larp/ffi/gpu_rust_runtime.h`.

use larp_gpu::overlay::{self, Band, Panel, Row, Span, Tone};

/// A span of a row: `len` bytes of UTF-8 at `text`, at `column` of the
/// panel's grid. `tone`: 0 heading, 1 text, 2 dim, 3 value, 4 fixed, 5 now,
/// 6 later (anything else is drawn as text).
#[repr(C)]
pub struct OverlaySpan {
    pub text: *const u8,
    pub len: usize,
    pub column: u16,
    pub tone: u8,
}

/// A row: `count` spans at `spans`. `band`: 0 plain, 1 the title row, 2 the
/// selected row, 3 a rule (anything else is a plain row).
#[repr(C)]
pub struct OverlayRow {
    pub spans: *const OverlaySpan,
    pub count: usize,
    pub band: u8,
}

fn tone_of(tone: u8) -> Tone {
    match tone {
        0 => Tone::Heading,
        2 => Tone::Dim,
        3 => Tone::Value,
        4 => Tone::Fixed,
        5 => Tone::Now,
        6 => Tone::Later,
        _ => Tone::Text,
    }
}

fn band_of(band: u8) -> Band {
    match band {
        1 => Band::Title,
        2 => Band::Selected,
        3 => Band::Rule,
        _ => Band::Plain,
    }
}

/// `overlay::show`: the panel of `count` rows at `rows`, `columns` wide,
/// shown in the middle from the next present on. The texts are copied.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_overlay_show(columns: u16, rows: *const OverlayRow, count: usize) {
    // SAFETY: the caller gave `count` rows at `rows`, each with its spans
    // and each span with its text, all readable for the call.
    let Some(rows) = (unsafe { crate::ffi_slice(rows, count) }) else {
        overlay::show(Panel { columns, rows: Vec::new() });
        return;
    };
    let rows = rows
        .iter()
        .map(|row| {
            // SAFETY: as above.
            let spans = unsafe { crate::ffi_slice(row.spans, row.count) }.unwrap_or(&[]);
            Row {
                band: band_of(row.band),
                spans: spans
                    .iter()
                    .map(|span| {
                        // SAFETY: as above; malformed lengths become empty text.
                        let text = unsafe { crate::ffi_slice(span.text, span.len) }
                            .map(String::from_utf8_lossy)
                            .map(std::borrow::Cow::into_owned)
                            .unwrap_or_default();
                        Span { column: span.column, text, tone: tone_of(span.tone) }
                    })
                    .collect(),
            }
        })
        .collect();
    overlay::show(Panel { columns, rows });
}

/// `overlay::hide`: no panel in the middle from the next present on.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_overlay_hide() {
    overlay::hide();
}

