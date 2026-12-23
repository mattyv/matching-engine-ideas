// scaled_check: shows that a stream written with gen_books size_factor=N is the unscaled stream N times larger, in what
// it asks and in what it does. Runs both files in lockstep through two classic engines and stops at the first difference:
// the requests must be the same but for qty (N times larger; above 65,535 lots wherever FACTOR is), and every result (filled and
// remaining N times larger) and every fill, in order (ticket, owner and price the same; quantity and leaves N times
// larger), must agree.
//
//   scaled_check BASE_PREFIX SCALED_PREFIX FACTOR INSTRUMENTS
//
// Build: g++ -O2 -march=x86-64-v3 -std=c++26 -DNDEBUG -I include rattle/replay/cpp/scaled_check.cpp -o scaled_check
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "lob/classic/engine.hpp"

using u32 = std::uint32_t;
using u64 = std::uint64_t;

namespace {

struct policy : lob::classic_default_policy {
  static constexpr std::uint32_t levels_per_book = 4100;
  static constexpr std::size_t node_capacity = std::size_t{1} << 20;
  static constexpr std::size_t max_live_orders = std::size_t{1} << 20;
};

struct record {
  lob::request request;
  u64 ts_event;
};

struct fill {
  u32 ticket, owner, qty, price, leaves;
};

struct book {
  lob::classic_engine<policy> engine;
  std::vector<u64> handle_of;  // by replay index
  std::vector<fill> fills;     // of the current request
  explicit book(u32 instruments) : engine(instruments) {}

  lob::result apply(const lob::request& request) {
    fills.clear();
    const auto note = [&](u32 ticket, u32 owner, u32 qty, u32 price, u32 leaves) { fills.push_back({ticket, owner, qty, price, leaves}); };
    lob::result result{};
    switch ((lob::request_type)request.type) {
      case lob::request_type::add:
        result = engine.add(request.instrument, (lob::side)request.side, request.price, request.qty, request.owner, note,
                            (lob::time_in_force)request.tif);
        if (handle_of.size() <= request.owner) handle_of.resize((std::size_t)request.owner + 1, 0);
        handle_of[request.owner] = result.resting.value();
        break;
      case lob::request_type::cancel:
        result.stale = !engine.cancel(lob::handle{handle_of[request.handle]});
        break;
      case lob::request_type::amend:
        result = engine.amend(lob::handle{handle_of[request.handle]}, request.price, request.qty, note);
        break;
    }
    return result;
  }
};

std::ifstream open_requests(const std::string& prefix, u64& count) {
  std::ifstream stream(prefix + ".req", std::ios::binary);
  char header[32];
  if (!stream.read(header, 32) || std::memcmp(header, "ESREQ001", 8) != 0) {
    std::fprintf(stderr, "cannot read %s.req\n", prefix.c_str());
    std::exit(1);
  }
  std::memcpy(&count, header + 8, 8);
  return stream;
}

[[noreturn]] void differ(u64 position, const char* what) {
  std::fprintf(stderr, "scaled_check: DIFFERS at request %llu: %s\n", (unsigned long long)position, what);
  std::exit(1);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 5) {
    std::fprintf(stderr, "usage: scaled_check BASE_PREFIX SCALED_PREFIX FACTOR INSTRUMENTS\n");
    return 2;
  }
  const u64 factor = std::strtoull(argv[3], nullptr, 10);
  const u32 instruments = (u32)std::strtoul(argv[4], nullptr, 10);
  u64 count = 0, scaled_count = 0;
  std::ifstream base_stream = open_requests(argv[1], count);
  std::ifstream scaled_stream = open_requests(argv[2], scaled_count);
  if (count != scaled_count) differ(0, "request counts");
  book base(instruments), scaled(instruments);
  u64 fill_count = 0, smallest_qty = ~0ull, largest_qty = 0;
  const auto times = [&](u32 unscaled, u32 value) { return (u64)unscaled * factor == value; };
  for (u64 position = 0; position < count; ++position) {
    record first{}, second{};
    if (!base_stream.read(reinterpret_cast<char*>(&first), sizeof first) ||
        !scaled_stream.read(reinterpret_cast<char*>(&second), sizeof second))
      differ(position, "short file");
    const lob::request& a = first.request;
    const lob::request& b = second.request;
    if (a.type != b.type || a.handle != b.handle || a.owner != b.owner || a.instrument != b.instrument || a.price != b.price ||
        a.side != b.side || a.tif != b.tif || first.ts_event != second.ts_event || !times(a.qty, b.qty))
      differ(position, "the request");
    if ((lob::request_type)b.type != lob::request_type::cancel) {
      smallest_qty = std::min<u64>(smallest_qty, b.qty);
      largest_qty = std::max<u64>(largest_qty, b.qty);
    }
    const lob::result x = base.apply(a);
    const lob::result y = scaled.apply(b);
    if (x.resting.value() != y.resting.value() || x.rejected != y.rejected || x.stale != y.stale || !times(x.filled, y.filled) ||
        !times(x.remaining, y.remaining))
      differ(position, "the result");
    if (base.fills.size() != scaled.fills.size()) differ(position, "the number of fills");
    for (std::size_t at = 0; at < base.fills.size(); ++at) {
      const fill& p = base.fills[at];
      const fill& q = scaled.fills[at];
      if (p.ticket != q.ticket || p.owner != q.owner || p.price != q.price || !times(p.qty, q.qty) || !times(p.leaves, q.leaves))
        differ(position, "a fill");
    }
    fill_count += base.fills.size();
  }
  std::printf("scaled_check: OK; %llu requests, %llu fills, results and fills equal apart from the factor %llu; scaled add and amend quantities %llu to %llu\n",
              (unsigned long long)count, (unsigned long long)fill_count, (unsigned long long)factor,
              (unsigned long long)smallest_qty, (unsigned long long)largest_qty);
  return 0;
}
