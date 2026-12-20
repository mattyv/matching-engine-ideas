//! replay: the ES day replayed through the Rattle engine, the twin of replay/cpp/replay_twin.cpp (keep them in step).
//!
//!   replay PREFIX [from=HH:MM:SS] [to=HH:MM:SS] [blk=64] [repeat=1] [lookahead=1]
//!
//! What it does:
//!  1. Reads PREFIX.req (the converted ES day, see scripts/es_to_requests.py) and PREFIX.meta.json.
//!  2. Untimed pass: the whole day through a fresh engine, one request at a time, recording each add's handle (the
//!     requests name an order by replay index; the engine's handle is only known now) and hashing every fill and every
//!     result. This gives the day hash and the window hash.
//!  3. The requests are patched with the real handles. A fresh engine takes the day's start untimed in blocks of
//!     `blk`, then the window [begin, end) is run, timed, through process() in blocks of `blk`, hashing the same way.
//!     The timed pass must reproduce the untimed window hash.
//!  4. Prints one RESULT line per repeat: window requests, nanoseconds, ns per message, the hashes, OK or MISMATCH.
//!
//! The engine has the caps of the C++ twin: 4,096 levels, 2^20 nodes, 2^20 tickets, merge delay 8, look-ahead 8 and 4,
//! 32 generation bits, no wide nodes. Only the processing loop is timed; hashing is a few multiplies per fill and
//! per result, added into a running sum.
//!
//! `lookahead=0` runs blocks of one request, which switches the look-ahead off (it reaches ahead inside a block),
//! the twin's `rt16_nolook`.

use engine::engine::{Engine, EngineResult, Request, Sink};
use std::io::Read;
use std::process::exit;
use std::time::Instant;

type Book = Engine<4096, 8, 8, 4, 1048576, 1048576, 32>;

const HASH_K1: u64 = 0x9E3779B97F4A7C15;
const HASH_K2: u64 = 0xBF58476D1CE4E5B9;

fn mix(first: u64, second: u64) -> u64 {
    let product = (second ^ first.wrapping_mul(HASH_K1)).wrapping_mul(HASH_K2);
    product ^ (product >> 32)
}

/// The running hashes of a pass: every fill and every result adds one term.
#[derive(Clone, Copy)]
struct Hashes {
    fills: u64,
    results: u64,
    fill_count: u64,
}

impl Hashes {
    fn new() -> Hashes {
        Hashes { fills: 0, results: 0, fill_count: 0 }
    }

    #[inline(always)]
    fn add_fill(&mut self, ticket: u32, owner: u32, qty: u32, price: u32, leaves: u32) {
        let mut term = mix(self.fill_count, ((ticket as u64) << 32) | owner as u64);
        term = mix(term, ((qty as u64) << 32) | price as u64);
        term = mix(term, leaves as u64);
        self.fills = self.fills.wrapping_add(term);
        self.fill_count += 1;
    }

    #[inline(always)]
    fn add_result(&mut self, position: u64, result: &EngineResult) {
        let flags = (result.rejected as u64) | ((result.stale as u64) << 1);
        let mut term = mix(position | (flags << 40), result.resting);
        term = mix(term, ((result.filled as u64) << 32) | result.remaining as u64);
        self.results = self.results.wrapping_add(term);
    }

    fn combined(&self) -> u64 {
        mix(self.fills, self.results)
    }
}

/// The untimed pass's sink: hashes the day and, inside the window, the window.
struct UntimedSink {
    day: Hashes,
    window: Hashes,
    in_window: bool,
}

impl Sink for UntimedSink {
    fn fill(&mut self, ticket: u32, owner: u32, qty: u32, price: u32, leaves: u32) {
        self.day.add_fill(ticket, owner, qty, price, leaves);
        if self.in_window {
            self.window.add_fill(ticket, owner, qty, price, leaves);
        }
    }
    fn done(&mut self, _index: usize, _result: &EngineResult) {}
}

/// The timed pass's sink.
struct TimedSink {
    hashes: Hashes,
    position_base: u64,
}

impl Sink for TimedSink {
    #[inline(always)]
    fn fill(&mut self, ticket: u32, owner: u32, qty: u32, price: u32, leaves: u32) {
        self.hashes.add_fill(ticket, owner, qty, price, leaves);
    }
    #[inline(always)]
    fn done(&mut self, index: usize, result: &EngineResult) {
        self.hashes.add_result(self.position_base + index as u64, result);
    }
}

fn fatal(message: &str) -> ! {
    eprintln!("replay: {message}");
    exit(1);
}

fn number_after(text: &str, key: &str) -> u64 {
    let needle = format!("\"{key}\":");
    let at = match text.find(&needle) {
        Some(at) => at + needle.len(),
        None => fatal(&format!("meta has no {key}")),
    };
    let digits: String = text[at..].trim_start().chars().take_while(|character| character.is_ascii_digit()).collect();
    digits.parse().unwrap_or_else(|_| fatal(&format!("bad number for {key}")))
}

fn seconds_of(text: &str) -> u64 {
    let parts: Vec<&str> = text.split(':').collect();
    if parts.len() != 3 {
        fatal(&format!("bad time '{text}' (use HH:MM:SS)"));
    }
    let number = |part: &str| -> u64 { part.parse().unwrap_or_else(|_| fatal(&format!("bad time '{text}'"))) };
    number(parts[0]) * 3600 + number(parts[1]) * 60 + number(parts[2])
}

fn u32_at(bytes: &[u8], at: usize) -> u32 {
    u32::from_le_bytes([bytes[at], bytes[at + 1], bytes[at + 2], bytes[at + 3]])
}

fn u64_at(bytes: &[u8], at: usize) -> u64 {
    u64::from_le_bytes([bytes[at], bytes[at + 1], bytes[at + 2], bytes[at + 3], bytes[at + 4], bytes[at + 5], bytes[at + 6], bytes[at + 7]])
}

/// The requests of the file and the window [begin, end): from the first request at or after `from_ns` (running
/// maximum of the venue time, because it is not quite monotonic) to the first at or after `to_ns`.
fn load(prefix: &str, first_non_snapshot: u64, from_ns: u64, to_ns: u64) -> (Vec<Request>, usize, usize) {
    let path = format!("{prefix}.req");
    let mut file = std::fs::File::open(&path).unwrap_or_else(|error| fatal(&format!("cannot open {path}: {error}")));
    let mut header = [0u8; 32];
    file.read_exact(&mut header).unwrap_or_else(|error| fatal(&format!("cannot read {path}: {error}")));
    if &header[0..8] != b"ESREQ001" || u64_at(&header, 16) != 40 {
        fatal(&format!("{path} is not an ESREQ001 file of 40-byte records"));
    }
    let count = u64_at(&header, 8) as usize;
    let mut requests: Vec<Request> = Vec::with_capacity(count);
    let mut window_begin = count;
    let mut window_end = count;
    let mut begun = false;
    let mut finished = false;
    let mut running = 0u64;
    let mut chunk = vec![0u8; 40 * 65536];
    let mut position = 0usize;
    while position < count {
        let records = (count - position).min(65536);
        file.read_exact(&mut chunk[0..records * 40]).unwrap_or_else(|error| fatal(&format!("short read of {path}: {error}")));
        for record in 0..records {
            let at = record * 40;
            requests.push(Request {
                handle: u64_at(&chunk, at),
                owner: u32_at(&chunk, at + 8),
                reserved: u32_at(&chunk, at + 12),
                instrument: u32_at(&chunk, at + 16),
                price: u32_at(&chunk, at + 20),
                qty: u32_at(&chunk, at + 24),
                kind: chunk[at + 28],
                side: chunk[at + 29],
                tif: chunk[at + 30],
                flags: chunk[at + 31],
            });
            if (position + record) as u64 >= first_non_snapshot && !finished {
                running = running.max(u64_at(&chunk, at + 32));
                if !begun && running >= from_ns {
                    window_begin = position + record;
                    begun = true;
                }
                if begun && running >= to_ns {
                    window_end = position + record;
                    finished = true;
                } else if begun {
                    window_end = position + record + 1;
                }
            }
        }
        position += records;
    }
    (requests, window_begin, window_end)
}

fn main() {
    let mut prefix = String::new();
    let mut from_text = "00:00:00".to_string();
    let mut to_text = "24:00:00".to_string();
    let mut block_size = 64usize;
    let mut repeat = 1u32;
    let mut lookahead = true;
    for argument in std::env::args().skip(1) {
        if let Some(value) = argument.strip_prefix("from=") {
            from_text = value.to_string();
        } else if let Some(value) = argument.strip_prefix("to=") {
            to_text = value.to_string();
        } else if let Some(value) = argument.strip_prefix("blk=") {
            block_size = value.parse().unwrap_or_else(|_| fatal("bad blk"));
        } else if let Some(value) = argument.strip_prefix("repeat=") {
            repeat = value.parse().unwrap_or_else(|_| fatal("bad repeat"));
        } else if let Some(value) = argument.strip_prefix("lookahead=") {
            lookahead = value != "0";
        } else if !argument.contains('=') && prefix.is_empty() {
            prefix = argument;
        } else {
            fatal(&format!("unknown argument '{argument}'"));
        }
    }
    if prefix.is_empty() {
        fatal("usage: replay PREFIX [from=HH:MM:SS] [to=HH:MM:SS] [blk=64] [repeat=1] [lookahead=1]");
    }
    let variant = if lookahead { "rattle_rt16" } else { "rattle_rt16_nolook" };
    let meta = std::fs::read_to_string(format!("{prefix}.meta.json")).unwrap_or_else(|error| fatal(&format!("cannot read meta: {error}")));
    let midnight_ns = number_after(&meta, "midnight_utc_ns");
    let first_non_snapshot = number_after(&meta, "first_non_snapshot_request");
    let replay_indices = number_after(&meta, "replay_indices") as usize;
    let from_ns = midnight_ns + seconds_of(&from_text) * 1_000_000_000;
    let to_ns = midnight_ns + seconds_of(&to_text) * 1_000_000_000;

    let (mut requests, window_begin, window_end) = load(&prefix, first_non_snapshot, from_ns, to_ns);
    let count = requests.len();
    if window_begin >= window_end {
        fatal("the window holds no requests");
    }

    // The untimed pass, one request at a time.
    let untimed_started = Instant::now();
    let mut handle_of = vec![0u64; replay_indices];
    let mut sink = UntimedSink { day: Hashes::new(), window: Hashes::new(), in_window: false };
    {
        let mut engine = Book::new(1);
        for position in 0..count {
            let request = requests[position];
            sink.in_window = position >= window_begin && position < window_end;
            if position == window_begin {
                sink.window = Hashes::new();
            }
            let result = match request.kind {
                0 => {
                    let result = engine.add(request.instrument, request.side as u32, request.price, request.qty, request.owner, request.tif as u32, &mut sink);
                    handle_of[request.owner as usize] = result.resting;
                    result
                }
                1 => {
                    let cancelled = engine.cancel(handle_of[request.handle as usize]);
                    EngineResult { resting: 0, filled: 0, remaining: 0, rejected: false, stale: !cancelled }
                }
                _ => engine.amend(handle_of[request.handle as usize], request.price, request.qty, &mut sink),
            };
            sink.day.add_result(position as u64, &result);
            if sink.in_window {
                sink.window.add_result(position as u64, &result);
            }
        }
        let (merged_before, merged_after) = engine.merge_counts();
        println!(
            "COUNTS merged_before={merged_before} merged_after={merged_after} nodes_fresh={} resting_lots={}",
            engine.node_high_water(),
            engine.resting_lots()
        );
    }
    let untimed_seconds = untimed_started.elapsed().as_secs_f64();
    let day_hash = sink.day.combined();
    let window_hash = sink.window.combined();
    println!(
        "{variant}: {count} requests in the day, window [{window_begin}, {window_end}) = {} requests; untimed pass {untimed_seconds:.1} s; day hash {day_hash:016x}, window hash {window_hash:016x}, window fills {}",
        window_end - window_begin,
        sink.window.fill_count
    );

    // Patch the handles: a cancel or amend names its order by replay index until now.
    for request in requests.iter_mut() {
        if request.kind != 0 {
            request.handle = handle_of[request.handle as usize];
        }
    }
    drop(handle_of);

    let step = if lookahead { block_size } else { 1 };
    let mut status = 0;
    for pass in 0..repeat {
        let mut engine = Book::new(1);
        let mut timed = TimedSink { hashes: Hashes::new(), position_base: 0 };
        // the start of the day, untimed
        let mut position = 0usize;
        while position < window_begin {
            let block = step.min(window_begin - position);
            timed.position_base = position as u64;
            engine.process(&requests[position..position + block], &mut timed);
            position += block;
        }
        timed.hashes = Hashes::new();
        let started = Instant::now();
        position = window_begin;
        while position < window_end {
            let block = step.min(window_end - position);
            timed.position_base = position as u64;
            engine.process(&requests[position..position + block], &mut timed);
            position += block;
        }
        let nanoseconds = started.elapsed().as_nanos() as f64;
        let window_size = window_end - window_begin;
        let same = timed.hashes.combined() == window_hash && timed.hashes.fill_count == sink.window.fill_count;
        if !same {
            status = 1;
        }
        println!(
            "RESULT variant={variant} pass={pass} requests={window_size} ns={nanoseconds:.0} ns_per_msg={:.3} fills={} window_hash={:016x} day_hash={day_hash:016x} {}",
            nanoseconds / window_size as f64,
            timed.hashes.fill_count,
            timed.hashes.combined(),
            if same { "OK" } else { "MISMATCH" }
        );
    }
    exit(status);
}
