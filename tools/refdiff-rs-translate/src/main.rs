//! refdiff-rs-translate: the Rust half of Neo's `refdiff translate`
//! (tools/refdiff_lower.cpp, `translate_run`), line for line, over the released
//! Rust translator `larp_shader::emit`.
//!
//! `refdiff-rs-translate <cases> [n] [full]`
//!
//! `n` (at most this many cases) and the wave column are plain unsigned decimals in
//! range, as the case files have them; other spellings are not read as the C++ reads them.
//!
//! Each case line: the host's widest wave, a space, a console shader container
//! as hex. Printed per case: `<c> <translate>` and, every fourth case,
//! ` | qm <translate_quad_masked>`; each is `ok <host shader>`, `err <message>`
//! or `panic`. Each translation runs on a thread of its own (64 MiB stack), as
//! the C++ side's `apart` does.
//!
//! Host settings, read once at the start:
//! - `LARP_REFDIFF_HOST_NVIDIA=1`: `set_host_nvidia(true)`, as the C++ side reads it
//!   (feature `nvidia`: a source with Neo's patch upstream/0105).
//! - `LARP_REFDIFF_HOST_AMD=1`: `set_host_amd(true)` (feature `amd`: the released AMD
//!   source). Only this side reads it: the C++ `refdiff translate` has an AMD host only
//!   where it sets one itself.
//!
//! The translator's own `LARP_*` switches are read by the translator from the
//! environment, as in the C++.
use std::io::Write;

use larp_shader::emit::{self, HostShader};
use larp_shader::{HwStage, RootType};

/// FNV-1a over the DXIL, as the C++ side prints it.
fn fnv(b: &[u8]) -> u64 {
    let mut h: u64 = 0xcbf2_9ce4_8422_2325;
    for &x in b {
        h = (h ^ u64::from(x)).wrapping_mul(0x100_0000_01b3);
    }
    h
}

fn hex(b: &[u8]) -> String {
    const D: &[u8; 16] = b"0123456789abcdef";
    let mut s = String::with_capacity(b.len() * 2);
    for &x in b {
        s.push(D[(x >> 4) as usize] as char);
        s.push(D[(x & 15) as usize] as char);
    }
    s
}

/// As the C++ `unhex`: a digit that is none makes the byte 0; an odd last digit is dropped.
fn unhex(s: &[u8]) -> Vec<u8> {
    fn digit(c: u8) -> i32 {
        match c {
            b'0'..=b'9' => (c - b'0') as i32,
            b'a'..=b'f' => (c - b'a' + 10) as i32,
            b'A'..=b'F' => (c - b'A' + 10) as i32,
            _ => -1,
        }
    }
    (0..s.len() / 2)
        .map(|i| {
            let (a, b) = (digit(s[2 * i]), digit(s[2 * i + 1]));
            if a < 0 || b < 0 { 0 } else { (a << 4 | b) as u8 }
        })
        .collect()
}

fn list<T>(items: &[T], f: impl Fn(&T) -> String) -> String {
    let mut out = String::from("[");
    for (i, x) in items.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        out += &f(x);
    }
    out.push(']');
    out
}

/// The C++ `root_code`: the Rust enum's order, `Other(n)` as 6 + n.
fn root_code(r: RootType) -> u64 {
    match r {
        RootType::Constants => 0,
        RootType::Descriptor => 1,
        RootType::Table => 2,
        RootType::ImmediateSampler => 3,
        RootType::ResourceHeap => 4,
        RootType::SamplerHeap => 5,
        RootType::Other(n) => 6 + u64::from(n),
    }
}

fn stage_text(s: HwStage) -> &'static str {
    match s {
        HwStage::Ls => "Ls",
        HwStage::Hs => "Hs",
        HwStage::Es => "Es",
        HwStage::Gs => "Gs",
        HwStage::Vs => "Vs",
        HwStage::Ps => "Ps",
        HwStage::Ms => "Ms",
        HwStage::Cs => "Cs",
    }
}

fn dxil(d: &[u8], full: bool) -> String {
    let mut s = format!("dxil {} {:016x}", d.len(), fnv(d));
    if full {
        s.push(' ');
        s += &hex(d);
    }
    s
}

fn pairs(v: &[(u8, u32)]) -> String {
    list(v, |x| format!("{}.{}", x.0, x.1))
}

/// The C++ side's `host_shader` text, field for field.
fn host_shader(s: &HostShader, full: bool) -> String {
    let mut out = format!("{} {}", stage_text(s.stage), dxil(&s.dxil, full));
    out += " ud ";
    out += &list(&s.user_data, |x| {
        format!("{}.{}.{}.{}", x.index, x.slot, root_code(x.root), x.dword)
    });
    out += " smp ";
    out += &list(&s.samplers, |w| format!("{:x}.{:x}.{:x}.{:x}", w[0], w[1], w[2], w[3]));
    out += " ss ";
    out += &list(&s.static_samplers, |t| {
        [
            t.filter,
            t.address[0],
            t.address[1],
            t.address[2],
            t.mip_lod_bias.to_bits(),
            t.max_anisotropy,
            t.comparison,
            t.border,
            t.min_lod.to_bits(),
            t.max_lod.to_bits(),
        ]
        .iter()
        .map(|v| format!("{v:x}"))
        .collect::<Vec<_>>()
        .join(".")
    });
    let bytes = |v: &[u8]| list(v, |b| b.to_string());
    out += &format!(
        " cbv {} srv {} uav {}",
        bytes(&s.root_cbvs),
        bytes(&s.root_srvs),
        bytes(&s.root_uavs)
    );
    out += " riv ";
    out += &list(&s.root_indexed_views, |v| {
        format!(
            "{}.{}.{}.{}.{}",
            v.table_slot, v.constant_slot, v.constant_dword, v.byte_offset, v.shift
        )
    });
    out += &format!(" hv {} ha {}", pairs(&s.half_views), s.half_accesses);
    out += &format!(" lds {}.{}", s.lds_meetings[0], s.lds_meetings[1]);
    out += " cr ";
    out += &list(&s.constant_reads, |x| format!("{}.{}.{}.{}", x.0, x.1, x.2, x.3));
    out += " sv ";
    out += &pairs(&s.slot_views);
    out
}

/// One translation on a thread of its own, as text; `panic` where it panics, or where the thread cannot be
/// started (as the C++ side's `apart`).
fn translated(data: &[u8], quad_masked: bool, full: bool) -> String {
    std::thread::scope(|scope| {
        let spawned = std::thread::Builder::new()
            .stack_size(64 << 20)
            .spawn_scoped(scope, || {
                let r = if quad_masked {
                    emit::translate_quad_masked(data)
                } else {
                    emit::translate(data)
                };
                match r {
                    Ok(s) => format!("ok {}", host_shader(&s, full)),
                    Err(e) => format!("err {e}"),
                }
            });
        match spawned {
            Ok(h) => h.join().unwrap_or_else(|_| "panic".to_owned()),
            Err(_) => "panic".to_owned(),
        }
    })
}

/// The case limit as the C++ side reads it (`strtoull`): the leading decimal digits, 0 where there are none.
fn leading_number(s: &str) -> u64 {
    s.trim_start()
        .bytes()
        .take_while(u8::is_ascii_digit)
        .fold(0u64, |n, d| n.wrapping_mul(10).wrapping_add(u64::from(d - b'0')))
}

/// A case line: the host's widest wave (0 where it is no number) and the container.
fn a_case(line: &[u8]) -> (u32, Vec<u8>) {
    match line.iter().position(|&b| b == b' ') {
        None => (0, unhex(line)),
        Some(sp) => {
            let wave = std::str::from_utf8(&line[..sp])
                .ok()
                .and_then(|w| w.parse::<u32>().ok())
                .unwrap_or(0);
            (wave, unhex(&line[sp + 1..]))
        }
    }
}

fn env_is(name: &str, value: &str) -> bool {
    std::env::var(name).is_ok_and(|v| v == value)
}

/// A host setting the source this was built against cannot make: stop rather than print a release
/// translation under that setting's name.
#[allow(dead_code)]
fn refuse(var: &str, feature: &str) -> ! {
    eprintln!("{var}=1, but this build has no `{feature}` feature (its source has no such host setter)");
    std::process::exit(3);
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 2 {
        eprintln!("usage: refdiff-rs-translate <cases> [n] [full]");
        std::process::exit(2);
    }
    // Panics are printed as `panic`; their messages go to stderr, one line each.
    std::panic::set_hook(Box::new(|info| {
        eprintln!("panic: {info}");
    }));
    #[cfg(feature = "nvidia")]
    if env_is("LARP_REFDIFF_HOST_NVIDIA", "1") {
        emit::set_host_nvidia(true);
    }
    #[cfg(not(feature = "nvidia"))]
    if env_is("LARP_REFDIFF_HOST_NVIDIA", "1") {
        refuse("LARP_REFDIFF_HOST_NVIDIA", "nvidia");
    }
    #[cfg(feature = "amd")]
    if env_is("LARP_REFDIFF_HOST_AMD", "1") {
        emit::set_host_amd(true);
    }
    #[cfg(not(feature = "amd"))]
    if env_is("LARP_REFDIFF_HOST_AMD", "1") {
        refuse("LARP_REFDIFF_HOST_AMD", "amd");
    }
    let path = &args[1];
    let limit: u64 = args.get(2).map_or(u64::MAX, |s| leading_number(s));
    let full = args.len() > 3;
    let text = match std::fs::read(path) {
        Ok(t) => t,
        Err(e) => {
            eprintln!("{path}: {e}");
            std::process::exit(2);
        }
    };
    let stdout = std::io::stdout();
    let mut out = stdout.lock();
    let mut at = 0usize;
    let mut c: u64 = 0;
    while c < limit && at < text.len() {
        let end = text[at..]
            .iter()
            .position(|&b| b == b'\n')
            .map_or(text.len(), |p| at + p);
        let mut line = &text[at..end];
        at = end + 1;
        if line.last() == Some(&b'\r') {
            line = &line[..line.len() - 1];
        }
        let (wave, data) = a_case(line);
        emit::set_host_max_wave(wave);
        let mut s = format!("{c} {}", translated(&data, false, full));
        if c.is_multiple_of(4) {
            s += " | qm ";
            s += &translated(&data, true, full);
        }
        writeln!(out, "{s}").expect("stdout");
        c += 1;
    }
}
