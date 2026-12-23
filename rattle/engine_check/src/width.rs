//! What main.rs needs to know about the rt16 engine (16-bit running totals). rt32's is rt32/engine_check/src/width.rs.

/// The largest resting size drawn now and then, the same in the shape that draws the largest sizes the engine takes,
/// the largest amended size, the largest immediate-or-cancel size, and the size that sweeps whatever is there (far
/// above a node's 65,535-lot limit).
pub const BIG_REST: u32 = 40000;
pub const LARGEST_BIG_REST: u32 = 65535;
pub const LARGEST_AMEND: u32 = 65535;
pub const BIG_IOC: u32 = 2500;
pub const SWEEP_QTY: u32 = 3_000_000;

/// The level count of the shape like the replay's (kept at the ladder's own 4,096 here).
pub const REPLAY_LEVELS: u32 = 4096;

/// The most lots an order may add to a level that holds `held`. With orders of at most 65,535 lots and few of them
/// resting, a level's u32 total cannot run out.
pub fn room_at_level(_held: u64) -> u32 {
    u32::MAX
}

/// Scenarios built by hand for this width. rt16 has none here.
pub fn directed(_overflow: bool) {}
