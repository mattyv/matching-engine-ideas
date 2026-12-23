//! replay: the ES day replayed through the Rattle engine, the twin of replay/cpp/replay_twin.cpp (keep them in step).
//!
//!   replay PREFIX [from=HH:MM:SS] [to=HH:MM:SS] [blk=64] [repeat=1] [lookahead=1] [instruments=1] [lat=0|1] [mlock=0|1|2] [hugepages=0|1|2]
//!   (lat=1 times each request alone; mlock=1, the default, locks memory once the first timed pass's engine is built, 2 before
//!   the file is loaded, 0 not at all; repeat above 1 needs mlock=0 or 2)
//!   (hugepages=1, the default: after each timed pass's engine is built, before the lock and the warm-up, the process's memory
//!   is moved onto reserved 2 MiB pages (clock/huge_pages.c), carrying on with a note if that fails (the pool runs out);
//!   2: stop then; 0: do not move. repeat above 1 needs hugepages=0: huge pages a pass gives back partly stay mapped, so a
//!   later pass would run short. With mlock=2 the lock has already populated the runtime's 256 MiB of static tables, which
//!   then take 128 pages too.)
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
//! The engine has the caps of the C++ twin: 4,100 levels (see `LEVELS`), 2^20 nodes, 2^20 tickets, merge delay 8, look-ahead 8 and 4,
//! 32 generation bits, no wide nodes. Only the processing loop is timed; hashing is a few multiplies per fill and
//! per result, added into a running sum.
//!
//! `lookahead=0` builds the engine with look-ahead distances of 1000 and 500 (no block of at most 500 requests is long
//! enough to use them), the twin's `rt16_blocks_nolook`: the same blocks, no look-ahead. (It no longer means blocks of one.)

use engine::engine::{Engine, EngineResult, FillSink, Request, Sink};
use std::io::Read;
use std::process::exit;
use std::time::Instant;

mod clock;

/// Levels per book. The files use a ladder of 4,096; the 4 spare levels stagger the books' level tables. At exactly
/// 4,096 levels of 16 bytes a table is 64 KiB, so the same price in every book falls in the same cache sets; at 4,100 it
/// is an odd number of cache lines and each book starts one set further on (lob::staggered_levels in the C++).
const LEVELS: u32 = 4100;
const LAT_BINS: usize = 65536;
const SWEEP_CLASSES: usize = 8;
const REQUEST_TYPES: usize = 3;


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

impl FillSink for UntimedSink {
    fn fill(&mut self, ticket: u32, owner: u32, qty: u32, price: u32, leaves: u32) {
        self.day.add_fill(ticket, owner, qty, price, leaves);
        if self.in_window {
            self.window.add_fill(ticket, owner, qty, price, leaves);
        }
    }
}

impl Sink for UntimedSink {
    fn done(&mut self, _index: usize, _result: &EngineResult) {}
}

/// The timed pass's sink.
struct TimedSink {
    hashes: Hashes,
    position_base: u64,
}

impl FillSink for TimedSink {
    #[inline(always)]
    fn fill(&mut self, ticket: u32, owner: u32, qty: u32, price: u32, leaves: u32) {
        self.hashes.add_fill(ticket, owner, qty, price, leaves);
    }
}

impl Sink for TimedSink {
    #[inline(always)]
    fn done(&mut self, index: usize, result: &EngineResult) {
        self.hashes.add_result(self.position_base + index as u64, result);
    }
}

/// Which of the eight classes (0, 1, 2-3, 4-7, 8-15, 16-31, 32-63, 64+) a number of swept orders falls in.
fn sweep_class_of(orders_swept: u32) -> usize {
    let mut class_index = 0usize;
    let mut limit = 1u32;
    while orders_swept >= limit && class_index < SWEEP_CLASSES - 1 {
        class_index += 1;
        limit *= 2;
    }
    class_index
}

/// Times in whole nanoseconds, binned per (request type, orders swept); 65,535 and above share the last bin and the
/// exact maximum is kept. The same as the C++ twin's `latency_table`.
struct LatencyTable {
    bins: Vec<u32>,
    maxima: Vec<u64>,
}

impl LatencyTable {
    fn new() -> LatencyTable {
        LatencyTable { bins: vec![0u32; REQUEST_TYPES * SWEEP_CLASSES * LAT_BINS], maxima: vec![0u64; REQUEST_TYPES * SWEEP_CLASSES] }
    }

    /// Writes every bin, so that the table's pages exist before memory is moved to huge pages (only used memory is moved).
    fn touch(&mut self) {
        for bin in self.bins.iter_mut() {
            *bin = 0;
        }
    }

    fn add(&mut self, request_type: usize, sweep_class: usize, ticks: u64, ns_multiplier: u64) {
        let nanoseconds = ticks_to_ns(ticks, ns_multiplier);
        let cell = request_type * SWEEP_CLASSES + sweep_class;
        let bin = if nanoseconds < (LAT_BINS as u64 - 1) { nanoseconds as usize } else { LAT_BINS - 1 };
        self.bins[cell * LAT_BINS + bin] += 1;
        if nanoseconds > self.maxima[cell] {
            self.maxima[cell] = nanoseconds;
        }
    }

    /// One row over the cells where `want_type` is -1 or the type, and `want_sweep` is -1 or the class.
    fn print_row(&self, label: &str, want_type: i32, want_sweep: i32) {
        let mut merged = vec![0u64; LAT_BINS];
        let mut count = 0u64;
        let mut total = 0u64;
        let mut maximum = 0u64;
        for request_type in 0..REQUEST_TYPES {
            for sweep_class in 0..SWEEP_CLASSES {
                if (want_type >= 0 && want_type as usize != request_type) || (want_sweep >= 0 && want_sweep as usize != sweep_class) {
                    continue;
                }
                let cell = request_type * SWEEP_CLASSES + sweep_class;
                for bin in 0..LAT_BINS {
                    let here = self.bins[cell * LAT_BINS + bin] as u64;
                    merged[bin] += here;
                    count += here;
                    total += here * bin as u64;
                }
                if self.maxima[cell] > maximum {
                    maximum = self.maxima[cell];
                }
            }
        }
        if count == 0 {
            return;
        }
        let p50 = percentile(&merged, count, maximum, 0.5);
        let p99 = percentile(&merged, count, maximum, 0.99);
        let p999 = percentile(&merged, count, maximum, 0.999);
        println!("LAT {label:<22} count={count} mean={:.1} p50={p50} p99={p99} p99.9={p999} max={maximum}", total as f64 / count as f64);
    }

    fn print_all(&self) {
        let type_names = ["add", "cancel", "amend"];
        let sweep_names = ["0", "1", "2-3", "4-7", "8-15", "16-31", "32-63", "64+"];
        for request_type in 0..REQUEST_TYPES {
            self.print_row(&format!("type={}", type_names[request_type]), request_type as i32, -1);
        }
        for sweep_class in 0..SWEEP_CLASSES {
            self.print_row(&format!("swept={}", sweep_names[sweep_class]), -1, sweep_class as i32);
        }
        for request_type in 0..REQUEST_TYPES {
            for sweep_class in 0..SWEEP_CLASSES {
                self.print_row(&format!("type={} swept={}", type_names[request_type], sweep_names[sweep_class]), request_type as i32, sweep_class as i32);
            }
        }
    }
}

/// The smallest time (ns) at or below which `fraction` of the samples fall; the exact maximum if that is the last bin.
fn percentile(merged: &Vec<u64>, count: u64, maximum: u64, fraction: f64) -> u64 {
    let wanted = (count as f64 * fraction + 0.999999) as u64;
    let mut seen = 0u64;
    for bin in 0..LAT_BINS {
        seen += merged[bin];
        if seen >= wanted {
            return if bin == LAT_BINS - 1 { maximum } else { bin as u64 };
        }
    }
    maximum
}

/// Ticks to whole nanoseconds with a multiplier of nanoseconds per tick times 2^24 (one multiply and a shift, as in the C++
/// twin; exact for a reading under 2^39 ticks, about 3 minutes). The factor is measured against Instant at the start of latency mode (after a request, so
/// outside the timed region, as in the C++ twin).
fn ticks_to_ns(ticks: u64, ns_multiplier: u64) -> u64 {
    ticks.wrapping_mul(ns_multiplier) >> 24
}

const HUGE_PAGES_OFF: u32 = 0;
const HUGE_PAGES_IF_POSSIBLE: u32 = 1;
const HUGE_PAGES_REQUIRED: u32 = 2;
const POOL_RAN_OUT: i32 = 12; // ENOMEM

/// Moves the memory built so far (the engine and the requests among it) onto reserved huge pages, as `hugepages=` asks.
/// If the pool is short the requests are what stays on small pages, so the engine is on huge ones.
fn move_to_huge_pages(requests: &[Request], huge_mode: u32) {
    if huge_mode == HUGE_PAGES_OFF {
        return;
    }
    let status = clock::move_to_huge_pages_now(requests.as_ptr() as *const u8, (requests.len() * size_of::<Request>()) as u64);
    if status == 0 {
        return;
    }
    let cause = if status == POOL_RAN_OUT { "the huge page pool ran out".to_string() } else { format!("errno {status}") };
    let left = format!("cannot move all memory to huge pages ({cause}): small_kb={}", clock::small_page_kb());
    if huge_mode == HUGE_PAGES_REQUIRED {
        fatal(&format!("{left}; give hugepages=1 to run with that on small pages, or 0 not to move (run.sh: HUGE=1 or 0)"));
    }
    eprintln!("replay: note: {left}");
}

/// The memory part of a RESULT line: how mlockall ended (ok, or off with mlock=0), the page
/// faults the timed window took, the process's memory on reserved huge pages, and the used memory the move left on small ones.
fn memory_report(lock_status: i32, faults_minor: u64, faults_major: u64, huge_mode: u32) -> String {
    let lock_text = if lock_status == 0 {
        "ok".to_string()
    } else if lock_status < 0 {
        "off".to_string()
    } else {
        format!("errno={lock_status}")
    };
    let small_text = if huge_mode == HUGE_PAGES_OFF { "off".to_string() } else { clock::small_page_kb() };
    format!("mlockall={lock_text} minflt={faults_minor} majflt={faults_major} hugetlb_kb={} small_kb={small_text}", clock::huge_page_kb())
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
    let mut instruments = 1u32;
    let mut lat = 0u32;
    let mut mfence = false;
    let mut lock_mode = 1u32;
    let mut huge_mode = HUGE_PAGES_IF_POSSIBLE;
    for argument in std::env::args().skip(1) {
        if let Some(value) = argument.strip_prefix("from=") {
            from_text = value.to_string();
        } else if let Some(value) = argument.strip_prefix("to=") {
            to_text = value.to_string();
        } else if let Some(value) = argument.strip_prefix("blk=") {
            block_size = value.parse().unwrap_or_else(|_| fatal("bad blk"));
        } else if let Some(value) = argument.strip_prefix("repeat=") {
            repeat = value.parse().unwrap_or_else(|_| fatal("bad repeat"));
        } else if let Some(value) = argument.strip_prefix("instruments=") {
            instruments = value.parse().unwrap_or_else(|_| fatal("bad instruments"));
        } else if let Some(value) = argument.strip_prefix("lat=") {
            lat = value.parse().unwrap_or_else(|_| fatal("bad lat"));
        } else if let Some(value) = argument.strip_prefix("clock=") {
            mfence = match value {
                "lfence" => false,
                "mfence" => true,
                _ => fatal("bad clock (lfence or mfence)"),
            };
        } else if let Some(value) = argument.strip_prefix("mlock=") {
            lock_mode = value.parse().unwrap_or_else(|_| fatal("bad mlock"));
        } else if let Some(value) = argument.strip_prefix("hugepages=") {
            huge_mode = match value {
                "0" => HUGE_PAGES_OFF,
                "1" => HUGE_PAGES_IF_POSSIBLE,
                "2" => HUGE_PAGES_REQUIRED,
                _ => fatal("bad hugepages (0, 1 or 2)"),
            };
        } else if let Some(value) = argument.strip_prefix("lookahead=") {
            lookahead = value != "0";
        } else if !argument.contains('=') && prefix.is_empty() {
            prefix = argument;
        } else {
            fatal(&format!("unknown argument '{argument}'"));
        }
    }
    if prefix.is_empty() {
        fatal("usage: replay PREFIX [from=HH:MM:SS] [to=HH:MM:SS] [blk=64] [repeat=1] [lookahead=1] [instruments=1] [lat=0|1] [clock=lfence|mfence] [mlock=0|1|2] [hugepages=0|1|2]");
    }
    // mlock=2 locks memory now, before the file is loaded and any engine is made. The default, mlock=1, locks once the first
    // timed pass's engine is built (see replay_all): with MCL_FUTURE in force, a new mapping is populated at once, before
    // the pool allocator's madvise for huge pages, so a pool made after the lock gets small pages.
    if lock_mode == 1 && repeat > 1 {
        fatal("repeat above 1 with mlock=1: the engines of later passes are made after the lock and lose their huge pages; use mlock=0 or repeat=1");
    }
    if huge_mode != HUGE_PAGES_OFF && repeat > 1 {
        fatal("repeat above 1 needs hugepages=0: huge pages a pass gives back partly stay mapped, so later passes would be on small pages");
    }
    let mut lock_status = -1;
    if lock_mode == 2 {
        lock_status = clock::lock_memory_now();
        if lock_status > 0 {
            fatal(&format!("mlockall failed (errno {lock_status}); give mlock=0 to run with unlocked memory"));
        }
    }
    if huge_mode != HUGE_PAGES_OFF {
        clock::prepare_for_huge_pages(); // before the requests and the engines are allocated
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

    let mut highest_instrument = 0u32;
    for request in requests.iter() {
        if request.instrument > highest_instrument {
            highest_instrument = request.instrument;
        }
    }
    if highest_instrument + 1 != instruments {
        fatal(&format!("the file uses {} instruments (0..{highest_instrument}) but instruments={instruments}", highest_instrument + 1));
    }

    // The clock is calibrated here, before any engine is made (the C++ twin does the same in main).
    let ns_per_tick = if lat != 0 { clock::calibrate() } else { 0.0 };
    if lookahead {
        replay_all::<8, 4>(requests, window_begin, window_end, replay_indices, instruments, variant, block_size, repeat, lat, mfence, lock_mode, lock_status, huge_mode, ns_per_tick);
    } else {
        if block_size > 500 {
            fatal("lookahead=0 needs blk <= 500 (the look-ahead distances are 1000 and 500, so no block reaches ahead)");
        }
        replay_all::<1000, 500>(requests, window_begin, window_end, replay_indices, instruments, variant, block_size, repeat, lat, mfence, lock_mode, lock_status, huge_mode, ns_per_tick);
    }
}

/// The clock of latency mode: lfence; rdtsc, or with MFENCE mfence before that. Chosen when compiled, so the timed loop
/// holds no test of it.
#[inline(always)]
fn read_clock<const MFENCE: bool>() -> u64 {
    if MFENCE { clock::ticks_after_stores() } else { clock::ticks() }
}

/// Latency mode's timed loop: each request of the window alone, the clock read before and after.
fn time_each_request<const MFENCE: bool, const LOOKAHEAD_TABLE: u32, const LOOKAHEAD_NODE: u32>(
    engine: &mut Engine<LEVELS, 8, LOOKAHEAD_TABLE, LOOKAHEAD_NODE, 1048576, 1048576, 32>,
    requests: &[Request],
    window_begin: usize,
    window_end: usize,
    timed: &mut TimedSink,
    table: &mut LatencyTable,
    ns_multiplier: u64,
) {
    let mut position = window_begin;
    while position < window_end {
        timed.position_base = position as u64;
        let fills_before = timed.hashes.fill_count;
        let before = read_clock::<MFENCE>();
        engine.process(&requests[position..position + 1], timed);
        let after = read_clock::<MFENCE>();
        table.add(requests[position].kind as usize, sweep_class_of((timed.hashes.fill_count - fills_before) as u32), after - before, ns_multiplier);
        position += 1;
    }
}

/// The clock's own cost: two reads back to back, a million times.
fn print_empty_pair<const MFENCE: bool>(ns_per_tick: f64, ns_multiplier: u64) {
    let mut pair_total = 0u64;
    let mut pair_smallest = u64::MAX;
    let mut pair = 0u32;
    while pair < 1000000 {
        let first = read_clock::<MFENCE>();
        let second = read_clock::<MFENCE>();
        pair_total += second - first;
        if second - first < pair_smallest {
            pair_smallest = second - first;
        }
        pair += 1;
    }
    let name = if MFENCE { "mfence;lfence;rdtsc" } else { "lfence;rdtsc" };
    println!(
        "LAT empty_pair clock={name} mean={:.1} min={} ns (mean {:.1} ticks)",
        pair_total as f64 / 1000000.0 * ns_per_tick,
        ticks_to_ns(pair_smallest, ns_multiplier),
        pair_total as f64 / 1000000.0
    );
}

/// The untimed pass and the timed passes, for an engine with the given look-ahead distances (8 and 4 are the C++ defaults;
/// 1000 and 500 are the twin's `rt16_blocks_nolook`, which no block of at most 500 requests is long enough to use).
fn replay_all<const LOOKAHEAD_TABLE: u32, const LOOKAHEAD_NODE: u32>(
    mut requests: Vec<Request>,
    window_begin: usize,
    window_end: usize,
    replay_indices: usize,
    instruments: u32,
    variant: &str,
    block_size: usize,
    repeat: u32,
    lat: u32,
    mfence: bool,
    lock_mode: u32,
    mut lock_status: i32,
    huge_mode: u32,
    ns_per_tick: f64,
) {
    let count = requests.len();
    // The untimed pass, one request at a time.
    let untimed_started = Instant::now();
    let mut handle_of = vec![0u64; replay_indices];
    let mut sink = UntimedSink { day: Hashes::new(), window: Hashes::new(), in_window: false };
    {
        let mut engine = Engine::<LEVELS, 8, LOOKAHEAD_TABLE, LOOKAHEAD_NODE, 1048576, 1048576, 32>::new(instruments);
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

    let step = block_size;
    let mut status = 0;
    for pass in 0..repeat {
        let mut engine = Engine::<LEVELS, 8, LOOKAHEAD_TABLE, LOOKAHEAD_NODE, 1048576, 1048576, 32>::new(instruments);
        // Made before the move so that it goes to huge pages too.
        let mut table = if lat != 0 { Some(LatencyTable::new()) } else { None };
        if let Some(table) = table.as_mut() {
            table.touch();
        }
        move_to_huge_pages(&requests, huge_mode);
        if lock_mode == 1 && pass == 0 {
            lock_status = clock::lock_memory_now();
            if lock_status > 0 {
                fatal(&format!("mlockall failed (errno {lock_status}); give mlock=0 to run with unlocked memory"));
            }
        }
        if let Some(mut table) = table {
            // Every request of the window alone: process() on a block of one, the clock read before and after.
            let mut timed = TimedSink { hashes: Hashes::new(), position_base: 0 };
            let mut position = 0usize;
            while position < window_begin {
                let block = step.min(window_begin - position);
                timed.position_base = position as u64;
                engine.process(&requests[position..position + block], &mut timed);
                position += block;
            }
            timed.hashes = Hashes::new();
            let ns_multiplier = (ns_per_tick * 16777216.0 + 0.5) as u64;
            let faults_minor_before = clock::faults_minor();
            let faults_major_before = clock::faults_major();
            if mfence {
                time_each_request::<true, LOOKAHEAD_TABLE, LOOKAHEAD_NODE>(&mut engine, &requests, window_begin, window_end, &mut timed, &mut table, ns_multiplier);
            } else {
                time_each_request::<false, LOOKAHEAD_TABLE, LOOKAHEAD_NODE>(&mut engine, &requests, window_begin, window_end, &mut timed, &mut table, ns_multiplier);
            }
            let faults_minor = clock::faults_minor() - faults_minor_before;
            let faults_major = clock::faults_major() - faults_major_before;
            let same = timed.hashes.combined() == window_hash && timed.hashes.fill_count == sink.window.fill_count;
            if !same {
                status = 1;
            }
            if mfence {
                print_empty_pair::<true>(ns_per_tick, ns_multiplier);
            } else {
                print_empty_pair::<false>(ns_per_tick, ns_multiplier);
            }
            table.print_all();
            println!(
                "RESULT variant={variant} pass={pass} requests={} lat=1 window_hash={:016x} day_hash={day_hash:016x} {} {}",
                window_end - window_begin,
                timed.hashes.combined(),
                if same { "OK" } else { "MISMATCH" },
                memory_report(lock_status, faults_minor, faults_major, huge_mode)
            );
            continue;
        }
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
        let faults_minor_before = clock::faults_minor();
        let faults_major_before = clock::faults_major();
        let started = Instant::now();
        position = window_begin;
        while position < window_end {
            let block = step.min(window_end - position);
            timed.position_base = position as u64;
            engine.process(&requests[position..position + block], &mut timed);
            position += block;
        }
        let nanoseconds = started.elapsed().as_nanos() as f64;
        let faults_minor = clock::faults_minor() - faults_minor_before;
        let faults_major = clock::faults_major() - faults_major_before;
        let window_size = window_end - window_begin;
        let same = timed.hashes.combined() == window_hash && timed.hashes.fill_count == sink.window.fill_count;
        if !same {
            status = 1;
        }
        println!(
            "RESULT variant={variant} pass={pass} requests={window_size} ns={nanoseconds:.0} ns_per_msg={:.3} fills={} window_hash={:016x} day_hash={day_hash:016x} {} {}",
            nanoseconds / window_size as f64,
            timed.hashes.fill_count,
            timed.hashes.combined(),
            if same { "OK" } else { "MISMATCH" },
            memory_report(lock_status, faults_minor, faults_major, huge_mode)
        );
    }
    exit(status);
}
