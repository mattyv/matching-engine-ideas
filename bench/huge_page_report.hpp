// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// bench/huge_page_report.hpp -- how much of this process is on huge pages, so
// that a harness shows when the reserved pool was not used. Each call reads
// /proc: never call one inside a timed region.
#pragma once

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <string>
#include <string_view>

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
