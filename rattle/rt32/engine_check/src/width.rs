//! What engine_check's main.rs needs to know about the rt32 engine (32-bit running totals), and the scenarios built by
//! hand for what differs at 32 bits. rt16's is engine_check/src/width.rs.

use engine::engine::{Engine, EngineResult, FillSink, Sink};
use std::process::exit;

/// Resting sizes well above 65,535 lots. The shape that draws the largest sizes goes up to 2^31, so that levels, and
/// with them node totals, reach u32::MAX.
pub const BIG_REST: u32 = 1_000_000;
pub const LARGEST_BIG_REST: u32 = 1 << 31;
pub const LARGEST_AMEND: u32 = u32::MAX;
pub const BIG_IOC: u32 = 5_000_000;
pub const SWEEP_QTY: u32 = 4_000_000_000;

/// The level count of the shape like the replay's: //replay:replay32's 4,100, as rt16's replay, and not
/// staggered_levels(4096, 32) = 4,098, which with 500 instruments' buy and sell tables running in opposite directions
/// packs the busy lines into half of the L2 sets.
pub const REPLAY_LEVELS: u32 = 4100;

/// The most lots an order may add to a level that holds `held`: the caller keeps a level's total within a u32.
pub fn room_at_level(held: u64) -> u32 {
    (u32::MAX as u64 - held) as u32
}

const REST: u32 = 0;
const IOC: u32 = 1;
const BUY: u32 = 0;
const SELL: u32 = 1;

type Small = Engine<16, 8, 8, 4, 64, 64, 32>;

/// Every fill, in order: (owner, lots, leaves).
struct Log {
    fills: Vec<(u32, u32, u32)>,
}

impl FillSink for Log {
    fn fill(&mut self, _ticket: u32, owner: u32, qty: u32, _price: u32, leaves: u32) {
        self.fills.push((owner, qty, leaves));
    }
}

impl Sink for Log {
    fn done(&mut self, _index: usize, _result: &EngineResult) {}
}

fn expect(holds: bool, what: &str) {
    if !holds {
        eprintln!("FAIL directed: {what}");
        exit(1);
    }
}

fn sound(engine: &Small, what: &str) {
    let problem = engine.verify();
    if problem != 0 {
        eprintln!("FAIL directed: {what}: engine structure check failed: rule {problem}");
        exit(1);
    }
}

/// Adds a resting sell at price 5 and returns its handle.
fn rest(engine: &mut Small, log: &mut Log, qty: u32, owner: u32) -> u64 {
    let result = engine.add(0, SELL, 5, qty, owner, REST, log);
    expect(!result.rejected && result.resting != 0, "a resting order was not placed");
    result.resting
}

/// A buy of `qty` that takes what it can at price 5 and drops the rest.
fn take(engine: &mut Small, log: &mut Log, qty: u32) -> u32 {
    log.fills.clear();
    engine.add(0, BUY, 5, qty, 999, IOC, log).filled
}

/// A node takes 8 orders; the 9th opens a second.
fn fills_at_eight() {
    let mut engine: Small = Engine::new(1);
    let mut log = Log { fills: Vec::new() };
    for owner in 0..8 {
        rest(&mut engine, &mut log, 10, owner);
    }
    expect(engine.node_high_water() == 1, "8 orders must share one node");
    expect(!engine.tail_has_room(0, SELL, 5, 1), "a node of 8 orders has no room");
    rest(&mut engine, &mut log, 10, 8);
    expect(engine.node_high_water() == 2, "the 9th order must open a second node");
    sound(&engine, "nodes of 8");
    expect(take(&mut engine, &mut log, 85) == 85, "a sweep over both nodes must fill 85");
    expect(log.fills.len() == 9 && log.fills[8] == (8, 5, 5), "the sweep's last fill must be 5 of the 9th order, 5 left");
    sound(&engine, "after the sweep");
}

/// Sizes above 65,535 lots share a node, and totals up to u32::MAX (above 2^31, where a signed compare would go wrong).
fn large_totals() {
    let mut engine: Small = Engine::new(1);
    let mut log = Log { fills: Vec::new() };
    rest(&mut engine, &mut log, 70_000, 1);
    rest(&mut engine, &mut log, 0x8000_0000, 2);
    let third = rest(&mut engine, &mut log, 3, 3);
    let used = 70_000u32 + 0x8000_0000 + 3;
    expect(engine.tail_has_room(0, SELL, 5, u32::MAX - used), "a total of exactly u32::MAX fits");
    expect(!engine.tail_has_room(0, SELL, 5, u32::MAX - used + 1), "one lot more does not");
    rest(&mut engine, &mut log, u32::MAX - used, 4);
    expect(engine.node_high_water() == 1, "all four share one node");
    expect(engine.level_total(0, SELL, 5) == u32::MAX, "the level holds u32::MAX lots");
    sound(&engine, "a node total of u32::MAX");
    expect(take(&mut engine, &mut log, 69_999) == 69_999, "a part fill of the first");
    expect(log.fills.len() == 1 && log.fills[0] == (1, 69_999, 1), "69,999 of 70,000");
    expect(take(&mut engine, &mut log, 0x8000_0002) == 0x8000_0002, "a sweep past 2^31");
    expect(log.fills.len() == 3 && log.fills[0] == (1, 1, 0) && log.fills[1] == (2, 0x8000_0000, 0) && log.fills[2] == (3, 1, 2), "fills past 2^31");
    sound(&engine, "after sweeping past 2^31");
    expect(engine.cancel(third), "cancel of the part-filled order");
    sound(&engine, "after the cancel");
    let left = engine.level_total(0, SELL, 5);
    expect(take(&mut engine, &mut log, u32::MAX) == left, "the rest of the level");
    expect(engine.resting_lots() == 0, "nothing left");
    sound(&engine, "empty");
}

/// The node total check, which a caller that keeps levels within a u32 never reaches: an order that would take the
/// tail node's total past u32::MAX opens a new node. As C++ rt32_overflow_checks, the level total wraps.
fn node_total_does_not_wrap() {
    let mut engine: Small = Engine::new(1);
    let mut log = Log { fills: Vec::new() };
    let first = rest(&mut engine, &mut log, 3_000_000_000, 1);
    expect(!engine.tail_has_room(0, SELL, 5, 3_000_000_000), "no room for a second 3e9");
    let second = rest(&mut engine, &mut log, 3_000_000_000, 2);
    expect(engine.node_high_water() == 2, "the second 3e9 must have its own node");
    expect(engine.cancel(second), "cancel the second");
    expect(engine.level_total(0, SELL, 5) == 3_000_000_000, "the level total comes back");
    sound(&engine, "after cancelling the overflow");
    expect(engine.cancel(first), "cancel the first");
    sound(&engine, "empty again");
}

/// Two nodes too full together for one total must not merge (the same precondition broken).
fn merge_total_does_not_wrap() {
    let mut engine: Small = Engine::new(1);
    let mut log = Log { fills: Vec::new() };
    // two nodes of 8: the first totals 4 * 500e6 + 4 = 2e9 + 4, the second 4 * 600e6 + 4 = 2.4e9 + 4
    let mut handles = Vec::new();
    for owner in 0..16 {
        let big = if owner < 8 { 500_000_000 } else { 600_000_000 };
        handles.push(rest(&mut engine, &mut log, if owner % 2 == 0 { big } else { 1 }, owner));
    }
    // cancel the small orders: each node is left with four large ones. Eight slots would hold both, but 2e9 + 2.4e9
    // lots is past u32::MAX.
    for &at in &[1usize, 3, 5, 7] {
        expect(engine.cancel(handles[at]), "cancel a small order of the first node");
    }
    for &at in &[9usize, 11, 13, 15] {
        expect(engine.cancel(handles[at]), "cancel a small order of the second node");
    }
    // the merge delay is 8 cancels; these name orders elsewhere
    for owner in 0..24 {
        let other = engine.add(0, SELL, 9, 1, owner, REST, &mut log).resting;
        expect(engine.cancel(other), "cancel at another level");
    }
    expect(engine.merge_counts() == (0, 0), "two nodes whose totals do not fit one u32 must not merge");
    for &at in &[0usize, 2, 4, 6, 8, 10, 12, 14] {
        expect(engine.cancel(handles[at]), "cancel the large ones");
    }
    sound(&engine, "empty after the merge test");
}

pub fn directed(overflow: bool) {
    fills_at_eight();
    large_totals();
    if overflow {
        node_total_does_not_wrap();
        merge_total_does_not_wrap();
    }
    println!("directed: rt32 scenarios OK{}", if overflow { " (with the node-total overflow ones)" } else { "" });
}
