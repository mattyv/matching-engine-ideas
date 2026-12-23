//! engine_check: random request streams through the Rattle engine, against a plain list model of an order book.
//!
//! The model keeps every resting order in one list in arrival order, trades by scanning it (best price, then
//! earliest), and has its own ticket table (LIFO free list, generations, retirement). Each request is applied to
//! both. They must agree on the result (resting handle, filled, remaining, rejected, stale) and on every fill
//! (ticket, owner, lots, price, leaves) in order. The engine's own structure is walked by `verify()` and its level
//! totals compared with the model's.
//!
//! The request mix covers every kind: adds (resting and immediate-or-cancel, crossing and not, price outside the
//! book), cancels (live, stale, forged), amends (stale, price outside the book, unchanged, shrunk in place,
//! re-added at a new price or a bigger size). Each configuration runs twice: one call at a time, and in blocks
//! through `process()` (with look-ahead). A configuration with few nodes cannot be predicted by the model, which
//! has no nodes: a refusal for want of a node is accepted only if the engine has no free node, nothing traded,
//! and then the model rolls back to the request's start (an amended order that lost its place is gone).
//!
//! What depends on the width of the engine's running totals is in width.rs: this folder's for the rt16 engine, and
//! rt32/engine_check/src/width.rs for the rt32 one, which is checked by a copy of this file beside it.
//!
//! Usage: engine_check [requests=N per configuration and mode] [seed=S] [only=NAME] [overflow=1] [size_factor=N]
//! size_factor multiplies every drawn size (not the sweeps): with 70000, as gen_books size_factor=70000, no order is
//! below 65,536 lots unless trading or an amend has cut it down. rt32 only.
//! Exit status 0 and "ALL OK" if nothing differed.

use engine::engine::{Engine, EngineResult, FillSink, Request, Sink};
use std::process::exit;

mod width;

const REST: u32 = 0;
const IOC: u32 = 1;

// ------------------------------------------------------------------------------------------------ random

struct Rng {
    state: u64,
}

impl Rng {
    fn new(seed: u64) -> Rng {
        Rng { state: seed.wrapping_mul(0x9E3779B97F4A7C15) | 1 }
    }
    fn next(&mut self) -> u64 {
        let mut x = self.state;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        self.state = x;
        x.wrapping_mul(0x2545F4914F6CDD1D)
    }
    /// A number in 0..limit.
    fn below(&mut self, limit: u32) -> u32 {
        (((self.next() >> 32) * (limit as u64)) >> 32) as u32
    }
    fn chance(&mut self, percent: u32) -> bool {
        self.below(100) < percent
    }
}

// ------------------------------------------------------------------------------------------------ the model

#[derive(Clone, Copy, PartialEq, Debug)]
struct Fill {
    ticket: u32,
    owner: u32,
    qty: u32,
    price: u32,
    leaves: u32,
}

#[derive(Clone, Copy, PartialEq, Debug)]
struct Outcome {
    resting: u64,
    filled: u32,
    remaining: u32,
    rejected: bool,
    stale: bool,
}

fn idle(resting: u64, remaining: u32, rejected: bool, stale: bool) -> Outcome {
    Outcome { resting, filled: 0, remaining, rejected, stale }
}

#[derive(Clone, Copy)]
struct ModelOrder {
    handle: u64,
    owner: u32,
    instrument: u32,
    side: u32,
    price: u32,
    qty: u32,
}

/// What the model expects of one request.
#[derive(Clone)]
struct Expected {
    outcome: Outcome,
    fills: Vec<Fill>,
    /// A cancel's answer (true if it removed an order).
    cancelled: bool,
}

#[derive(Clone)]
struct Model {
    levels: u32,
    max_live: u32,
    generation_max: u32,
    /// Resting orders, oldest first.
    orders: Vec<ModelOrder>,
    /// The latest generation of each ticket ever issued.
    generations: Vec<u32>,
    /// Free tickets, the most recently freed last.
    free: Vec<u32>,
    /// The model saw an add that traded and then found no ticket: the engine promises that never happens.
    ticket_after_trade_failed: bool,
}

fn ticket_of(handle: u64) -> u32 {
    (handle & 0xFFFF_FFFF) as u32
}

impl Model {
    fn new(levels: u32, max_live: u32, generation_bits: u32) -> Model {
        let generation_max = if generation_bits >= 32 { u32::MAX } else { (1u32 << generation_bits) - 1 };
        Model { levels, max_live, generation_max, orders: Vec::new(), generations: Vec::new(), free: Vec::new(), ticket_after_trade_failed: false }
    }

    fn has_fresh(&self) -> bool {
        (self.generations.len() as u32) < self.max_live
    }

    /// A ticket as a handle, or 0: the most recently freed one that has a generation left, else a fresh one.
    fn alloc(&mut self) -> u64 {
        while let Some(ticket) = self.free.pop() {
            if self.generations[ticket as usize] < self.generation_max {
                self.generations[ticket as usize] += 1;
                return ((self.generations[ticket as usize] as u64) << 32) | ticket as u64;
            }
        }
        if self.has_fresh() {
            let ticket = self.generations.len() as u32;
            self.generations.push(1);
            return (1u64 << 32) | ticket as u64;
        }
        0
    }

    fn can_alloc(&self) -> bool {
        self.has_fresh() || self.free.iter().any(|&ticket| self.generations[ticket as usize] < self.generation_max)
    }

    fn release(&mut self, ticket: u32) {
        self.free.push(ticket);
    }

    fn find(&self, handle: u64) -> Option<usize> {
        self.orders.iter().position(|order| order.handle == handle)
    }

    /// The order an aggressor would hit first: the best price that crosses its limit, the oldest there.
    fn best_opposing(&self, instrument: u32, side: u32, price: u32) -> Option<usize> {
        let mut best: Option<usize> = None;
        for (index, order) in self.orders.iter().enumerate() {
            if order.instrument != instrument || order.side == side {
                continue;
            }
            // a buyer hits sells at or below its price, a seller hits buys at or above it
            let crosses = if side == 0 { order.price <= price } else { order.price >= price };
            if !crosses {
                continue;
            }
            let better = match best {
                None => true,
                Some(held) => {
                    if side == 0 {
                        order.price < self.orders[held].price
                    } else {
                        order.price > self.orders[held].price
                    }
                }
            };
            if better {
                best = Some(index);
            }
        }
        best
    }

    /// Trades, then rests the remainder of a resting order (under `reuse` if it is not 0, else a new ticket).
    fn place(&mut self, instrument: u32, side: u32, price: u32, qty: u32, owner: u32, tif: u32, reuse: u64, fills: &mut Vec<Fill>) -> Outcome {
        if tif == REST && reuse == 0 && !self.has_fresh() {
            if let Some(first) = self.best_opposing(instrument, side, price) {
                let first_order = self.orders[first];
                let first_ticket = ticket_of(first_order.handle);
                let reusable = self.generations[first_ticket as usize] < self.generation_max;
                if !self.can_alloc() && qty > first_order.qty && !reusable {
                    return idle(0, qty, true, false);
                }
            }
        }
        let mut remaining = qty;
        while remaining != 0 {
            let hit = match self.best_opposing(instrument, side, price) {
                Some(index) => index,
                None => break,
            };
            let order = self.orders[hit];
            let taken = remaining.min(order.qty);
            fills.push(Fill { ticket: ticket_of(order.handle), owner: order.owner, qty: taken, price: order.price, leaves: order.qty - taken });
            remaining -= taken;
            if taken == order.qty {
                self.orders.remove(hit);
                self.release(ticket_of(order.handle));
            } else {
                self.orders[hit].qty -= taken;
            }
        }
        let filled = qty - remaining;
        if remaining != 0 && tif == REST {
            let handle = if reuse != 0 { reuse } else { self.alloc() };
            if handle == 0 {
                if filled != 0 {
                    self.ticket_after_trade_failed = true;
                }
                return Outcome { resting: 0, filled, remaining, rejected: true, stale: false };
            }
            self.orders.push(ModelOrder { handle, owner, instrument, side, price, qty: remaining });
            return Outcome { resting: handle, filled, remaining, rejected: false, stale: false };
        }
        if reuse != 0 {
            self.release(ticket_of(reuse));
        }
        Outcome { resting: 0, filled, remaining, rejected: false, stale: false }
    }

    fn add(&mut self, instrument: u32, side: u32, price: u32, qty: u32, owner: u32, tif: u32) -> Expected {
        let mut fills = Vec::new();
        let outcome = if price >= self.levels {
            idle(0, qty, true, false)
        } else {
            self.place(instrument, side, price, qty, owner, tif, 0, &mut fills)
        };
        Expected { outcome, fills, cancelled: false }
    }

    fn cancel(&mut self, handle: u64) -> Expected {
        let cancelled = match self.find(handle) {
            Some(index) => {
                self.orders.remove(index);
                self.release(ticket_of(handle));
                true
            }
            None => false,
        };
        Expected { outcome: idle(0, 0, false, !cancelled), fills: Vec::new(), cancelled }
    }

    fn amend(&mut self, handle: u64, new_price: u32, new_qty: u32) -> Expected {
        let mut fills = Vec::new();
        let index = match self.find(handle) {
            Some(index) => index,
            None => return Expected { outcome: idle(0, 0, false, true), fills, cancelled: false },
        };
        let order = self.orders[index];
        if new_price >= self.levels {
            return Expected { outcome: idle(handle, new_qty, true, false), fills, cancelled: false };
        }
        if new_price == order.price && new_qty == order.qty {
            return Expected { outcome: idle(handle, new_qty, false, false), fills, cancelled: false };
        }
        if new_price == order.price && new_qty < order.qty {
            self.orders[index].qty = new_qty;
            return Expected { outcome: idle(handle, new_qty, false, false), fills, cancelled: false };
        }
        self.orders.remove(index);
        let outcome = self.place(order.instrument, order.side, new_price, new_qty, order.owner, REST, handle, &mut fills);
        Expected { outcome, fills, cancelled: false }
    }

    /// An amended order that the engine could not re-add for want of a node has left the book, its ticket free.
    fn drop_for_lack_of_node(&mut self, handle: u64) {
        if let Some(index) = self.find(handle) {
            self.orders.remove(index);
            self.release(ticket_of(handle));
        }
    }

    /// Applies a request to the model, as the engine would if it had room, and returns what is expected.
    fn apply(&mut self, request: &Request) -> Expected {
        match request.kind {
            0 => self.add(request.instrument, request.side as u32, request.price, request.qty, request.owner, request.tif as u32),
            1 => self.cancel(request.handle),
            _ => self.amend(request.handle, request.price, request.qty),
        }
    }

    fn level_total(&self, instrument: u32, side: u32, price: u32) -> u64 {
        self.orders.iter().filter(|order| order.instrument == instrument && order.side == side && order.price == price).map(|order| order.qty as u64).sum()
    }

    fn lots(&self) -> u64 {
        self.orders.iter().map(|order| order.qty as u64).sum()
    }
}

// ------------------------------------------------------------------------------------------------ the engine's sink

struct Recorder {
    fills: Vec<Fill>,
    /// Per request of a block: how many fills were recorded when it finished, and its result.
    ends: Vec<usize>,
    results: Vec<EngineResult>,
}

impl FillSink for Recorder {
    fn fill(&mut self, ticket: u32, owner: u32, qty: u32, price: u32, leaves: u32) {
        self.fills.push(Fill { ticket, owner, qty, price, leaves });
    }
}

impl Sink for Recorder {
    fn done(&mut self, index: usize, result: &EngineResult) {
        if index != self.results.len() {
            eprintln!("done called with index {index}, expected {}", self.results.len());
            exit(1);
        }
        self.ends.push(self.fills.len());
        self.results.push(*result);
    }
}

fn outcome_of(result: &EngineResult) -> Outcome {
    Outcome { resting: result.resting, filled: result.filled, remaining: result.remaining, rejected: result.rejected, stale: result.stale }
}

// ------------------------------------------------------------------------------------------------ the generator

struct Shape {
    name: &'static str,
    instruments: u32,
    /// Prices are drawn around `mid` within `band`.
    mid: u32,
    band: u32,
    /// The largest resting size drawn now and then, and the largest immediate-or-cancel size.
    big_rest_qty: u32,
    big_ioc_qty: u32,
    /// Percent of adds that are immediate-or-cancel.
    ioc_percent: u32,
    /// Walk the whole engine and compare every level, every so many requests.
    verify_every: u32,
    /// The engine has few nodes, so a refusal for want of a node is possible.
    node_limited: bool,
    /// Percent of cancels and amends that name a live order (the rest are stale or forged).
    live_percent: u32,
    /// Multiplies every drawn size.
    size_factor: u32,
}

#[derive(Clone, Copy)]
struct Tally {
    requests: u64,
    adds: u64,
    iocs: u64,
    cancels: u64,
    cancels_stale: u64,
    amends: u64,
    amends_stale: u64,
    amends_refused_price: u64,
    amends_unchanged: u64,
    amends_shrunk: u64,
    amends_readded: u64,
    fills: u64,
    traded_requests: u64,
    rejected_price: u64,
    rejected_ticket: u64,
    rejected_node: u64,
    merged_before: u32,
    merged_after: u32,
    nodes_used: u32,
    tickets_used: u32,
    /// Fresh engines started because every ticket had been retired.
    restarts: u32,
}

impl Tally {
    fn new() -> Tally {
        Tally {
            requests: 0, adds: 0, iocs: 0, cancels: 0, cancels_stale: 0, amends: 0, amends_stale: 0, amends_refused_price: 0,
            amends_unchanged: 0, amends_shrunk: 0, amends_readded: 0, fills: 0, traded_requests: 0, rejected_price: 0,
            rejected_ticket: 0, rejected_node: 0, merged_before: 0, merged_after: 0, nodes_used: 0, tickets_used: 0, restarts: 0,
        }
    }
}

fn new_request(kind: u8) -> Request {
    Request { handle: 0, owner: 0, reserved: 0, instrument: 0, price: 0, qty: 0, kind, side: 0, tif: 0, flags: 0 }
}

fn draw_qty(rng: &mut Rng, shape: &Shape, resting: bool) -> u32 {
    if !resting && rng.below(1000) == 0 {
        // sweeps whatever is there
        return width::SWEEP_QTY;
    }
    // Not where the pool runs out: the requests after a refusal in a block were planned with the refused order in the
    // book, so their sizes can then take a level past a u32, which is the caller's precondition.
    let factor = if shape.node_limited { 1 } else { shape.size_factor };
    (drawn_size(rng, shape, resting) as u64 * factor as u64).min(u32::MAX as u64) as u32
}

fn drawn_size(rng: &mut Rng, shape: &Shape, resting: bool) -> u32 {
    let roll = rng.below(100);
    let big = if resting { shape.big_rest_qty } else { shape.big_ioc_qty };
    if roll < 60 {
        1 + rng.below(3)
    } else if roll < 85 {
        1 + rng.below(20)
    } else if roll < 97 {
        1 + rng.below(200)
    } else {
        1 + rng.below(big)
    }
}

/// A price near the middle of the book; buys lean below it and sells above, so books fill and sometimes cross.
fn draw_price(rng: &mut Rng, shape: &Shape, levels: u32, side: u32) -> u32 {
    if rng.chance(2) {
        // outside the book
        return levels + rng.below(3) * 1000 + if rng.chance(20) { u32::MAX - levels - 3000 } else { 0 };
    }
    // a wide book is mostly a tight cluster with now and then an order far away
    let band = if shape.band > 100 && rng.chance(90) { 8 } else { shape.band };
    let spread_draw = rng.below(band);
    let crossing = rng.chance(8);
    let price = if side == 0 {
        // buy: below mid, or sometimes up through it
        if crossing { shape.mid + spread_draw / 2 } else { shape.mid - 1 - spread_draw }
    } else if crossing {
        shape.mid - spread_draw / 2
    } else {
        shape.mid + spread_draw
    };
    price.min(levels - 1)
}

/// A handle for a cancel or amend: a live order's, or a dead or invented one.
fn draw_handle(rng: &mut Rng, model: &Model, shape: &Shape, graveyard: &Vec<u64>) -> u64 {
    if !model.orders.is_empty() && rng.chance(shape.live_percent) {
        return model.orders[rng.below(model.orders.len() as u32) as usize].handle;
    }
    let roll = rng.below(100);
    if roll < 50 && !graveyard.is_empty() {
        graveyard[rng.below(graveyard.len() as u32) as usize]
    } else if roll < 70 && !model.orders.is_empty() {
        // the right ticket with the wrong generation
        let live = model.orders[rng.below(model.orders.len() as u32) as usize].handle;
        live ^ (1u64 << (32 + rng.below(3)))
    } else if roll < 80 {
        0
    } else {
        rng.next()
    }
}

/// Makes one request, applies it to the model, and returns both with what the model expects.
fn plan(rng: &mut Rng, model: &mut Model, shape: &Shape, graveyard: &mut Vec<u64>, tally: &mut Tally, add_percent: u32) -> (Request, Expected, Model) {
    let before = if shape.node_limited { model.clone() } else { Model::new(model.levels, 1, 1) };
    let roll = rng.below(100);
    let levels = model.levels;
    let cancel_cut = add_percent + (100 - add_percent) * 6 / 10;
    if roll < add_percent || (model.orders.is_empty() && roll < 90) {
        let mut request = new_request(0);
        request.instrument = rng.below(shape.instruments);
        request.side = rng.below(2) as u8;
        request.price = draw_price(rng, shape, levels, request.side as u32);
        request.tif = if rng.chance(shape.ioc_percent) { IOC as u8 } else { REST as u8 };
        request.qty = draw_qty(rng, shape, request.tif == 0);
        request.owner = rng.next() as u32;
        // the caller keeps a level's lots within a u32: an order with no room left there is immediate-or-cancel instead
        if request.tif as u32 == REST && request.price < levels {
            let room = width::room_at_level(model.level_total(request.instrument, request.side as u32, request.price));
            if room == 0 {
                request.tif = IOC as u8;
            } else {
                request.qty = request.qty.min(room);
            }
        }
        let expected = model.add(request.instrument, request.side as u32, request.price, request.qty, request.owner, request.tif as u32);
        tally.adds += 1;
        tally.iocs += (request.tif == 1) as u64;
        return (request, expected, before);
    }
    if roll < cancel_cut {
        let mut request = new_request(1);
        request.handle = draw_handle(rng, model, shape, graveyard);
        request.side = rng.below(2) as u8;
        request.instrument = rng.below(shape.instruments);
        request.price = rng.below(levels);
        let live = model.find(request.handle).is_some();
        let expected = model.cancel(request.handle);
        if live {
            graveyard.push(request.handle);
        }
        tally.cancels += 1;
        tally.cancels_stale += (!expected.cancelled) as u64;
        return (request, expected, before);
    }
    let mut request = new_request(2);
    request.handle = draw_handle(rng, model, shape, graveyard);
    let current = model.find(request.handle).map(|index| model.orders[index]);
    let (current_price, current_qty) = match current {
        Some(order) => (order.price, order.qty),
        None => (shape.mid, 5),
    };
    // a price: unchanged, near, or outside the book; a size: unchanged, smaller, bigger
    let price_roll = rng.below(100);
    request.price = if price_roll < 35 {
        current_price
    } else if price_roll < 40 {
        levels + rng.below(5)
    } else {
        let amended_side = rng.below(2);
        draw_price(rng, shape, levels, amended_side)
    };
    let qty_roll = rng.below(100);
    request.qty = if qty_roll < 10 {
        current_qty
    } else if qty_roll < 40 && current_qty > 1 {
        1 + rng.below(current_qty - 1)
    } else {
        draw_qty(rng, shape, true)
    };
    request.qty = request.qty.min(width::LARGEST_AMEND).max(1);
    if let Some(order) = current {
        // an amend that adds the order again must fit its destination level
        if request.price < levels && (request.price != order.price || request.qty > order.qty) {
            let others = model.level_total(order.instrument, order.side, request.price) - if request.price == order.price { order.qty as u64 } else { 0 };
            let room = width::room_at_level(others);
            if room == 0 {
                request.price = order.price;
                request.qty = order.qty;
            } else {
                request.qty = request.qty.min(room);
            }
        }
    }
    request.side = rng.below(2) as u8;
    request.instrument = rng.below(shape.instruments);
    let was_live = current.is_some();
    let expected = model.amend(request.handle, request.price, request.qty);
    if was_live && expected.outcome.resting != request.handle {
        graveyard.push(request.handle);
    }
    tally.amends += 1;
    if expected.outcome.stale {
        tally.amends_stale += 1;
    } else if request.price >= levels {
        tally.amends_refused_price += 1;
    } else if current_price == request.price && current_qty == request.qty {
        tally.amends_unchanged += 1;
    } else if current_price == request.price && request.qty < current_qty {
        tally.amends_shrunk += 1;
    } else {
        tally.amends_readded += 1;
    }
    (request, expected, before)
}

// ------------------------------------------------------------------------------------------------ the run

fn describe(request: &Request) -> String {
    format!(
        "kind {} handle {:#x} owner {} instrument {} side {} price {} qty {} tif {}",
        request.kind, request.handle, request.owner, request.instrument, request.side, request.price, request.qty, request.tif
    )
}

fn failure(name: &str, mode: &str, number: u64, request: &Request, why: &str) -> ! {
    eprintln!("FAIL {name} ({mode}) at request {number}: {why}\n  request: {}", describe(request));
    exit(1);
}

/// One request through the engine's single-call functions: what the engine answered and the fills it reported.
fn apply_single<const LEVELS: u32, const MERGE_DELAY: u32, const LT: u32, const LN: u32, const NODES: u32, const LIVE: u32, const GEN: u32>(
    engine: &mut Engine<LEVELS, MERGE_DELAY, LT, LN, NODES, LIVE, GEN>,
    request: &Request,
) -> (Outcome, Vec<Fill>) {
    let mut recorder = Recorder { fills: Vec::new(), ends: Vec::new(), results: Vec::new() };
    let outcome = match request.kind {
        0 => outcome_of(&engine.add(request.instrument, request.side as u32, request.price, request.qty, request.owner, request.tif as u32, &mut recorder)),
        1 => {
            let cancelled = engine.cancel(request.handle);
            idle(0, 0, false, !cancelled)
        }
        _ => outcome_of(&engine.amend(request.handle, request.price, request.qty, &mut recorder)),
    };
    (outcome, recorder.fills)
}

/// Whether the order the request tried to rest would have fitted in its level's tail node. An amend names its
/// instrument and side only through the order it amends, so those come from the model as it was before the request.
fn tail_has_room_for<const LEVELS: u32, const MERGE_DELAY: u32, const LT: u32, const LN: u32, const NODES: u32, const LIVE: u32, const GEN: u32>(
    engine: &Engine<LEVELS, MERGE_DELAY, LT, LN, NODES, LIVE, GEN>,
    before: &Model,
    request: &Request,
) -> bool {
    let (instrument, side) = if request.kind == 2 {
        match before.find(request.handle) {
            Some(index) => (before.orders[index].instrument, before.orders[index].side),
            None => return false,
        }
    } else {
        (request.instrument, request.side as u32)
    };
    engine.tail_has_room(instrument, side, request.price, request.qty)
}

/// Compares what the engine answered with what the model expected. A refusal for want of a node, in a node-limited
/// configuration, is accepted and rolled back (returns true then).
fn reconcile<const LEVELS: u32, const MERGE_DELAY: u32, const LT: u32, const LN: u32, const NODES: u32, const LIVE: u32, const GEN: u32>(
    shape: &Shape,
    engine: &Engine<LEVELS, MERGE_DELAY, LT, LN, NODES, LIVE, GEN>,
    model: &mut Model,
    before: &Model,
    request: &Request,
    expected: &Expected,
    got: &Outcome,
    got_fills: &[Fill],
    mode: &str,
    number: u64,
    tally: &mut Tally,
) -> bool {
    if expected.outcome == *got && expected.fills.as_slice() == got_fills {
        if got.rejected && request.price < LEVELS {
            tally.rejected_ticket += 1;
        } else if got.rejected {
            tally.rejected_price += 1;
        }
        tally.fills += got_fills.len() as u64;
        tally.traded_requests += (got.filled != 0) as u64;
        return false;
    }
    // A node-limited engine may refuse an order that had to rest, when it has no node and traded nothing.
    let node_refusal = shape.node_limited
        && got.rejected
        && !expected.outcome.rejected
        && got.resting == 0
        && got_fills.is_empty()
        && got.filled == 0
        && got.remaining == request.qty
        && engine.free_nodes() == 0
        && !tail_has_room_for(engine, before, request)
        && expected.fills.is_empty()
        && request.price < LEVELS
        && request.kind != 1;
    if !node_refusal {
        failure(
            shape.name,
            mode,
            number,
            request,
            &format!("model expected {:?} with {} fills {:?}, engine gave {:?} with {} fills {:?}", expected.outcome, expected.fills.len(), expected.fills, got, got_fills.len(), got_fills),
        );
    }
    *model = before.clone();
    if request.kind == 2 {
        model.drop_for_lack_of_node(request.handle);
    }
    tally.rejected_node += 1;
    true
}

fn check_totals<const LEVELS: u32, const MERGE_DELAY: u32, const LT: u32, const LN: u32, const NODES: u32, const LIVE: u32, const GEN: u32>(
    shape: &Shape,
    engine: &Engine<LEVELS, MERGE_DELAY, LT, LN, NODES, LIVE, GEN>,
    model: &Model,
    request: &Request,
    mode: &str,
    number: u64,
    whole: bool,
) {
    let problem = engine.verify();
    if problem != 0 {
        failure(shape.name, mode, number, request, &format!("engine structure check failed: rule {problem}"));
    }
    if engine.resting_lots() != model.lots() {
        failure(shape.name, mode, number, request, &format!("resting lots: engine {} model {}", engine.resting_lots(), model.lots()));
    }
    if whole {
        // the model's totals per level in one pass over its orders, then every level of the engine against them
        let mut model_totals = vec![0u64; (shape.instruments * 2 * LEVELS) as usize];
        for order in model.orders.iter() {
            model_totals[((order.instrument * 2 + order.side) * LEVELS + order.price) as usize] += order.qty as u64;
        }
        for instrument in 0..shape.instruments {
            for side in 0..2u32 {
                for price in 0..LEVELS {
                    let engine_total = engine.level_total(instrument, side, price) as u64;
                    let model_total = model_totals[((instrument * 2 + side) * LEVELS + price) as usize];
                    if engine_total != model_total {
                        failure(shape.name, mode, number, request, &format!("level instrument {instrument} side {side} price {price}: engine {engine_total} model {model_total}"));
                    }
                }
            }
        }
    }
}

fn run<const LEVELS: u32, const MERGE_DELAY: u32, const LT: u32, const LN: u32, const NODES: u32, const LIVE: u32, const GEN: u32>(
    shape: &Shape,
    request_count: u64,
    seed: u64,
    blocks: bool,
) -> Tally {
    let mode = if blocks { "blocks" } else { "single" };
    let mut engine: Engine<LEVELS, MERGE_DELAY, LT, LN, NODES, LIVE, GEN> = Engine::new(shape.instruments);
    let mut model = Model::new(LEVELS, LIVE, GEN);
    let mut rng = Rng::new(seed);
    let mut graveyard: Vec<u64> = Vec::new();
    let mut tally = Tally::new();
    let mut recorder = Recorder { fills: Vec::new(), ends: Vec::new(), results: Vec::new() };
    // A node-limited configuration run in blocks keeps a second engine fed the same requests one call at a time. After
    // a block, the first engine's free nodes and tail rooms are those of the block's end, not of the moment a request
    // was refused; the second's are right after each request. It also proves process() equals the single calls.
    let mut shadow: Option<Engine<LEVELS, MERGE_DELAY, LT, LN, NODES, LIVE, GEN>> =
        if blocks && shape.node_limited { Some(Engine::new(shape.instruments)) } else { None };
    let mut number = 0u64;
    while number < request_count {
        // Every ticket retired and no order resting: nothing can ever be placed again. Start over with a fresh engine
        // (keeping what the old one counted) so the rest of the requests still test something.
        if model.orders.is_empty() && !model.can_alloc() {
            let (merged_before, merged_after) = engine.merge_counts();
            tally.merged_before += merged_before;
            tally.merged_after += merged_after;
            tally.nodes_used += engine.node_high_water();
            tally.tickets_used += engine.tickets_issued();
            tally.restarts += 1;
            engine = Engine::new(shape.instruments);
            if shadow.is_some() {
                shadow = Some(Engine::new(shape.instruments));
            }
            model = Model::new(LEVELS, LIVE, GEN);
            graveyard.clear();
        }
        if graveyard.len() > 200 {
            graveyard.drain(0..100);
        }
        let in_block = if blocks { 1 + rng.below(40) } else { 1 };
        let mut planned: Vec<(Request, Expected, Model)> = Vec::new();
        for _ in 0..in_block {
            // alternate long stretches of mostly adds (books grow deep, nodes fill and split) with mostly cancels
            // (nodes empty, merge, and levels vanish)
            let growing = (number / 2500) % 2 == 0;
            planned.push(plan(&mut rng, &mut model, shape, &mut graveyard, &mut tally, if growing { 78 } else { 18 }));
        }
        let first_number = number;
        if blocks {
            let block: Vec<Request> = planned.iter().map(|entry| entry.0).collect();
            recorder.fills.clear();
            recorder.ends.clear();
            recorder.results.clear();
            engine.process(&block, &mut recorder);
            if recorder.results.len() != block.len() {
                failure(shape.name, mode, number, &block[0], &format!("process gave {} results for {} requests", recorder.results.len(), block.len()));
            }
            // After a refusal for want of a node the model has been rolled back to just before the refused request,
            // but the requests after it in the block were planned against the model without the refusal. The engine
            // applied them anyway, so from there each is run through the model again, in order.
            let mut diverged = false;
            for (position, entry) in planned.iter().enumerate() {
                let start = if position == 0 { 0 } else { recorder.ends[position - 1] };
                let got_fills: Vec<Fill> = recorder.fills[start..recorder.ends[position]].to_vec();
                let mut got = outcome_of(&recorder.results[position]);
                if entry.0.kind == 1 {
                    // a cancel's answer is only its `stale` flag
                    got = idle(0, 0, false, got.stale);
                }
                let judge = match shadow.as_mut() {
                    Some(second) => {
                        let (second_got, second_fills) = apply_single(second, &entry.0);
                        if second_got != got || second_fills != got_fills {
                            failure(shape.name, mode, number, &entry.0, &format!("process gave {:?} with fills {:?}, single calls gave {:?} with fills {:?}", got, got_fills, second_got, second_fills));
                        }
                        &*second
                    }
                    None => &engine,
                };
                let refused = if diverged {
                    let before = model.clone();
                    let expected = model.apply(&entry.0);
                    reconcile(shape, judge, &mut model, &before, &entry.0, &expected, &got, &got_fills, mode, number, &mut tally)
                } else {
                    reconcile(shape, judge, &mut model, &entry.2, &entry.0, &entry.1, &got, &got_fills, mode, number, &mut tally)
                };
                diverged = diverged || refused;
                number += 1;
            }
        } else {
            let entry = &planned[0];
            recorder.fills.clear();
            let got = match entry.0.kind {
                0 => outcome_of(&engine.add(entry.0.instrument, entry.0.side as u32, entry.0.price, entry.0.qty, entry.0.owner, entry.0.tif as u32, &mut recorder)),
                1 => {
                    let cancelled = engine.cancel(entry.0.handle);
                    idle(0, 0, false, !cancelled)
                }
                _ => outcome_of(&engine.amend(entry.0.handle, entry.0.price, entry.0.qty, &mut recorder)),
            };
            let got_fills = recorder.fills.clone();
            let _ = reconcile(shape, &engine, &mut model, &entry.2, &entry.0, &entry.1, &got, &got_fills, mode, number, &mut tally);
            number += 1;
        }
        if model.ticket_after_trade_failed {
            failure(shape.name, mode, number, &planned[0].0, "the model found no ticket after trading, which the engine never does");
        }
        let last = &planned[planned.len() - 1].0;
        let whole = (number / shape.verify_every as u64) != (first_number / shape.verify_every as u64);
        if whole || !blocks && shape.verify_every <= 64 {
            check_totals(shape, &engine, &model, last, mode, number, whole);
        }
    }
    check_totals(shape, &engine, &model, &new_request(0), mode, number, true);
    tally.requests = request_count;
    let (before, after) = engine.merge_counts();
    tally.merged_before += before;
    tally.merged_after += after;
    tally.nodes_used += engine.node_high_water();
    tally.tickets_used += engine.tickets_issued();
    tally
}

fn report(name: &str, mode: &str, tally: &Tally) {
    println!(
        "{:<12} {:<6} {:>9} requests: adds {} (ioc {}), cancels {} (stale {}), amends {} (stale {}, price {}, same {}, shrunk {}, readded {}), traded {} requests in {} fills, refused: price {} ticket {} node {}, merges {}+{}, nodes {}, tickets {}, restarts {}",
        name, mode, tally.requests, tally.adds, tally.iocs, tally.cancels, tally.cancels_stale, tally.amends, tally.amends_stale,
        tally.amends_refused_price, tally.amends_unchanged, tally.amends_shrunk, tally.amends_readded, tally.traded_requests, tally.fills,
        tally.rejected_price, tally.rejected_ticket, tally.rejected_node, tally.merged_before, tally.merged_after, tally.nodes_used, tally.tickets_used, tally.restarts
    );
}

fn make_shape(name: &'static str, instruments: u32, mid: u32, band: u32) -> Shape {
    Shape { name, instruments, mid, band, big_rest_qty: width::BIG_REST, big_ioc_qty: width::BIG_IOC, ioc_percent: 20, verify_every: 50, node_limited: false, live_percent: 85, size_factor: 1 }
}

fn main() {
    let mut per_config = 300_000u64;
    let mut seed = 1u64;
    let mut only = String::new();
    let mut overflow = false;
    let mut size_factor = 1u32;
    for argument in std::env::args().skip(1) {
        if let Some(value) = argument.strip_prefix("requests=") {
            per_config = value.parse().unwrap_or(per_config);
        } else if let Some(value) = argument.strip_prefix("seed=") {
            seed = value.parse().unwrap_or(seed);
        } else if let Some(value) = argument.strip_prefix("only=") {
            only = value.to_string();
        } else if let Some(value) = argument.strip_prefix("size_factor=").filter(|_| width::LARGEST_AMEND > 65535) {
            size_factor = value.parse().unwrap_or(size_factor);
        } else if argument == "overflow=1" {
            // only for a build with no overflow checks: these scenarios overfill a level on purpose
            overflow = true;
        } else {
            eprintln!("usage: engine_check [requests=N] [seed=S] [only=NAME] [overflow=1] [size_factor=N]");
            exit(2);
        }
    }
    if only.is_empty() || only == "directed" {
        width::directed(overflow);
    }
    let mut total = 0u64;
    let mut index = 0u64;
    for blocks in [false, true] {
        let mode = if blocks { "blocks" } else { "single" };
        let mut run_one = |name: &str, tally: Tally| {
            report(name, mode, &tally);
            total += tally.requests;
        };
        let wanted = |name: &str| only.is_empty() || only == name;
        index += 1;
        let seed = seed.wrapping_mul(1000003).wrapping_add(index);
        let make_shape = |name, instruments, mid, band| {
            let mut s = make_shape(name, instruments, mid, band);
            s.size_factor = size_factor;
            s
        };
        // levels, merge delay, look-ahead table and node, nodes, tickets, generation bits
        if wanted("small") {
            let s = make_shape("small", 2, 8, 6);
            run_one("small", run::<16, 4, 8, 4, 4096, 4096, 32>(&s, per_config, seed + 1, blocks));
        }
        if wanted("delay1") {
            let mut s = make_shape("delay1", 1, 16, 10);
            s.verify_every = 20;
            run_one("delay1", run::<32, 1, 2, 1, 4096, 4096, 32>(&s, per_config, seed + 2, blocks));
        }
        if wanted("delay64") {
            let s = make_shape("delay64", 1, 100, 6);
            run_one("delay64", run::<200, 64, 16, 8, 4096, 4096, 32>(&s, per_config, seed + 3, blocks));
        }
        if wanted("deep") {
            // few price levels, many orders at each, so nodes fill, split, and merge a lot
            let mut s = make_shape("deep", 1, 3, 2);
            s.live_percent = 92;
            run_one("deep", run::<8, 2, 4, 2, 4096, 4096, 32>(&s, per_config, seed + 4, blocks));
        }
        if wanted("wide-book") {
            // 5,000 levels: a bitmap with three layers; prices spread out so levels empty and fill far apart
            let mut s = make_shape("wide-book", 1, 2500, 2400);
            s.verify_every = 400;
            run_one("wide-book", run::<5000, 8, 8, 4, 4096, 4096, 32>(&s, per_config, seed + 5, blocks));
        }
        if wanted("production") {
            // the replay's shape: its level count, delay 8, look-ahead 8 and 4, one instrument
            let mut s = make_shape("production", 1, 2048, 30);
            s.verify_every = 200;
            run_one("production", run::<{ width::REPLAY_LEVELS }, 8, 8, 4, 65536, 65536, 32>(&s, per_config, seed + 6, blocks));
        }
        if wanted("big-sizes") {
            let mut s = make_shape("big-sizes", 1, 6, 4);
            s.big_rest_qty = width::LARGEST_BIG_REST;
            run_one("big-sizes", run::<16, 4, 8, 4, 4096, 4096, 32>(&s, per_config, seed + 7, blocks));
        }
        if wanted("few-tickets") {
            let mut s = make_shape("few-tickets", 1, 8, 6);
            s.live_percent = 70;
            run_one("few-tickets", run::<16, 4, 8, 4, 4096, 12, 32>(&s, per_config, seed + 8, blocks));
        }
        if wanted("retire") {
            // generations run out: a ticket is used three times and retired
            let mut s = make_shape("retire", 1, 8, 6);
            s.live_percent = 70;
            run_one("retire", run::<16, 4, 8, 4, 4096, 6, 2>(&s, per_config, seed + 9, blocks));
        }
        if wanted("retire-fast") {
            // one generation: every ticket is used once, so tickets run out for good after the first few orders
            let mut s = make_shape("retire-fast", 1, 8, 6);
            s.live_percent = 70;
            run_one("retire-fast", run::<16, 4, 8, 4, 4096, 40, 1>(&s, per_config / 100 + 100, seed + 10, blocks));
        }
        if wanted("few-nodes") {
            let mut s = make_shape("few-nodes", 2, 8, 6);
            s.node_limited = true;
            s.verify_every = 10;
            run_one("few-nodes", run::<16, 2, 4, 2, 12, 4096, 32>(&s, per_config, seed + 11, blocks));
        }
        if wanted("few-nodes2") {
            let mut s = make_shape("few-nodes2", 1, 10, 8);
            s.node_limited = true;
            s.verify_every = 10;
            run_one("few-nodes2", run::<32, 1, 2, 1, 24, 4096, 32>(&s, per_config, seed + 12, blocks));
        }
    }
    println!("engine_check: {total} requests, ALL OK");
}
