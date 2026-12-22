// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// bench/huge_page_report.hpp -- how much of this process is on huge pages, so
// that a harness shows when the reserved pool was not used. Each call reads
// /proc: never call one inside a timed region.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

// The number after `key` on the line of a /proc file that starts with it, or 0.
inline std::uint64_t proc_field(const char* path, std::string_view key) {
  std::ifstream file(path);
  std::string line;
  while (std::getline(file, line))
    if (line.starts_with(key))
      return std::strtoull(line.c_str() + key.size(), nullptr, 10);
  return 0;
}

// Transparent huge pages of this process, in kB.
inline std::uint64_t anon_huge_kb() {
  return proc_field("/proc/self/smaps_rollup", "AnonHugePages:");
}

// Huge pages of this process from the reserved pool, in kB. AnonHugePages does
// not include them.
inline std::uint64_t reserved_huge_kb() {
  return proc_field("/proc/self/status", "HugetlbPages:");
}

// Both kinds of huge page at one moment.
struct huge_page_reading {
  std::uint64_t anon_kb = 0, reserved_kb = 0;
};
inline huge_page_reading read_huge_pages() { return {anon_huge_kb(), reserved_huge_kb()}; }

inline void print_huge_pages(const char* variant, const char* moment, huge_page_reading reading) {
  printf("  %s: huge pages %s: AnonHugePages %llu kB, HugetlbPages %llu kB\n", variant, moment,
         (unsigned long long)reading.anon_kb, (unsigned long long)reading.reserved_kb);
}

// Says loudly when the tables of an engine built between the two readings are
// not on huge pages, so that variants are not compared unawares. The process
// gained at least the tables' size in huge pages if they are; one page of slack
// covers a mapping that does not start on a huge-page boundary.
inline bool warn_unless_on_huge_pages(const char* variant, huge_page_reading before,
                                      huge_page_reading after, std::size_t table_bytes) {
  constexpr std::uint64_t slack_kb = 2048;
  const std::uint64_t had = before.anon_kb + before.reserved_kb;
  const std::uint64_t has = after.anon_kb + after.reserved_kb;
  const std::uint64_t gained = has > had ? has - had : 0;
  const std::uint64_t tables_kb = table_bytes / 1024;
  const bool warn = gained == 0 || gained + slack_kb < tables_kb;
  if (gained == 0)
    printf("  WARNING: %s: the engine's tables (%llu kB) did not get huge pages of either kind\n",
           variant, (unsigned long long)tables_kb);
  else if (gained + slack_kb < tables_kb)
    printf("  WARNING: %s: only %llu of the engine's %llu kB of tables are on huge pages\n", variant,
           (unsigned long long)gained, (unsigned long long)tables_kb);
  return warn;
}

// One mapping of this process, as /proc/self/smaps describes it.
struct smaps_mapping {
  std::uint64_t start = 0, end = 0;
  std::uint64_t page_kb = 0;      // 2048 or more: a mapping from the reserved pool
  std::uint64_t resident_kb = 0;  // Rss, which leaves the reserved pool out
  std::uint64_t huge_kb = 0;      // the part of Rss on transparent huge pages
};

inline std::vector<smaps_mapping> read_smaps() {
  std::ifstream file("/proc/self/smaps");
  std::vector<smaps_mapping> mappings;
  std::string line;
  const auto kb_after = [&](std::string_view key) {
    return std::strtoull(line.c_str() + key.size(), nullptr, 10);
  };
  while (std::getline(file, line)) {
    unsigned long long start = 0, end = 0;
    if (std::sscanf(line.c_str(), "%llx-%llx ", &start, &end) == 2)
      mappings.push_back({.start = start, .end = end});
    else if (mappings.empty())
      continue;
    else if (line.starts_with("KernelPageSize:"))
      mappings.back().page_kb = kb_after("KernelPageSize:");
    else if (line.starts_with("Rss:"))
      mappings.back().resident_kb = kb_after("Rss:");
    else if (line.starts_with("AnonHugePages:"))
      mappings.back().huge_kb += kb_after("AnonHugePages:");
    else if (line.starts_with("ShmemPmdMapped:"))
      mappings.back().huge_kb += kb_after("ShmemPmdMapped:");
  }
  return mappings;
}

// What is known about the pages under [begin, begin + bytes).
struct array_pages {
  std::size_t small_bytes = 0;  // resident on small pages
  bool any_huge = false;        // some mapping under it has a huge page
};

// smaps counts by mapping, not by address: where the array shares a mapping with
// other memory, that mapping's small pages are all taken to be the array's, up
// to the length of the overlap. So small_bytes is never too low. Memory never
// touched has no page of either size and is not counted.
inline array_pages pages_under(const std::vector<smaps_mapping>& mappings, const void* begin,
                               std::size_t bytes) {
  const std::uint64_t first = reinterpret_cast<std::uintptr_t>(begin), last = first + bytes;
  array_pages pages;
  for (const smaps_mapping& mapping : mappings) {
    if (mapping.start >= last || mapping.end <= first) continue;
    if (mapping.page_kb >= 2048) {
      pages.any_huge = true;
      continue;
    }
    const std::uint64_t overlap = std::min(mapping.end, last) - std::max(mapping.start, first);
    const std::uint64_t small_kb =
        mapping.resident_kb - std::min(mapping.huge_kb, mapping.resident_kb);
    pages.small_bytes += std::min<std::uint64_t>(overlap, small_kb * 1024);
    pages.any_huge |= mapping.huge_kb != 0;
  }
  return pages;
}

// Says loudly when an array that a timed loop uses is not on huge pages. Up to
// one huge page's worth of small pages is let pass: the unaligned ends of a
// transparent mapping.
inline bool warn_unless_array_on_huge_pages(const char* variant, const char* array,
                                            const void* begin, std::size_t bytes) {
  constexpr std::size_t slack = std::size_t{2} << 20;
  if (bytes == 0) return false;
  const array_pages pages = pages_under(read_smaps(), begin, bytes);
  if (pages.small_bytes == 0) return false;
  if (!pages.any_huge)
    printf("  WARNING: %s: the timed array %s (%zu kB) did not get huge pages of either kind\n",
           variant, array, bytes / 1024);
  else if (pages.small_bytes > slack)
    printf("  WARNING: %s: %zu of the %zu kB of the timed array %s are on small pages\n", variant,
           pages.small_bytes / 1024, bytes / 1024, array);
  else
    return false;
  return true;
}
