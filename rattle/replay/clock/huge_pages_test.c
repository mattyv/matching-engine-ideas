/* Test of huge_pages.c. Needs free reserved 2 MiB pages: without them it checks that nothing is
 * changed, says the move was NOT exercised and exits 77. From rattle/replay:
 *
 *   gcc -O2 -march=x86-64-v3 -Wall -Wextra -pthread clock/huge_pages_test.c -o /tmp/huge_pages_test && /tmp/huge_pages_test
 */
#define _GNU_SOURCE
#include <stddef.h>

/* The mover's mremap goes through here, so that the test can make it fail. */
static void *mremap_for_test(void *old, size_t old_size, size_t new_size, int flags, void *target);
#define HUGE_PAGES_MREMAP mremap_for_test
#include "huge_pages.c"

#include <pthread.h>
#include <stdio.h>

#define MiB ((uintptr_t)1 << 20)

static int failures;
#define CHECK(condition) \
  do { \
    if (!(condition)) { \
      printf("FAILED line %d: %s\n", __LINE__, #condition); \
      ++failures; \
    } \
  } while (0)

/* A range with nothing around it: inaccessible, so that the test chooses what shares each block. */
static char *arena;
static const size_t arena_size = 512 * MiB;

static void make_arena(void) {
  char *raw = mmap(0, arena_size + HUGE_PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  CHECK(raw != MAP_FAILED);
  arena = (char *)block_start((uintptr_t)raw + HUGE_PAGE - 1);
}

/* When set, a move into the arena fails as Linux can: the target already unmapped. */
static int mremap_fails;

static void *mremap_for_test(void *old, size_t old_size, size_t new_size, int flags, void *target) {
  if (mremap_fails && (char *)target >= arena && (char *)target < arena + arena_size) {
    munmap(target, new_size);
    errno = EINVAL;
    return MAP_FAILED;
  }
  return mremap(old, old_size, new_size, flags, target);
}

struct region {
  const char *what;
  size_t offset, length; /* in the arena */
  int expect_huge;
};

static void open_hole(size_t offset, size_t length) { CHECK(munmap(arena + offset, length) == 0); }

static void map_region(size_t offset, size_t length) {
  CHECK(mmap(arena + offset, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != MAP_FAILED);
}

static uint8_t pattern(size_t position) { return (uint8_t)(position * 131 + (position >> 12) * 7 + 1); }

static void fill_region(const struct region *region) {
  for (size_t at = 0; at < region->length; ++at) arena[region->offset + at] = (char)pattern(region->offset + at);
}

static int region_intact(const struct region *region) {
  for (size_t at = 0; at < region->length; ++at)
    if ((uint8_t)arena[region->offset + at] != pattern(region->offset + at)) return 0;
  return 1;
}

/* How many of the 4 KiB pages of [start, end) are on hugetlb mappings. */
static size_t huge_pages_in(uintptr_t start, uintptr_t end) {
  static char text[1 << 17];
  CHECK(read_text("/proc/self/maps", text, sizeof text) == 0);
  size_t huge = 0;
  for (const char *line = text; *line; line = strchr(line, '\n') + 1) {
    const struct mapping mapping = parse_mapping(line);
    const struct span part = part_within(&mapping, start, end);
    const char *name = strstr(line, "anon_hugepage");
    if (part.start < part.end && name && name < strchr(line, '\n')) huge += (part.end - part.start) / SMALL_PAGE;
  }
  return huge;
}

static void count_pages(const struct region *region, size_t *huge, size_t *all) {
  const uintptr_t start = (uintptr_t)arena + region->offset;
  *huge = huge_pages_in(start, start + region->length);
  *all = region->length / SMALL_PAGE;
}

static int free_huge_pages(void) {
  char text[8192];
  if (read_text("/proc/meminfo", text, sizeof text) != 0) return 0;
  const char *free_at = strstr(text, "HugePages_Free:"), *reserved_at = strstr(text, "HugePages_Rsvd:");
  if (!free_at || !reserved_at) return 0;
  return atoi(free_at + 15) - atoi(reserved_at + 15);
}

/* The layout: one block or more for each case, with an inaccessible block between cases. */
static struct region regions[] = {
    {"aligned, 4 blocks", 4 * MiB, 8 * MiB, 1},
    {"unaligned ends, nothing around them", 16 * MiB + 12 * 1024, 5 * MiB, 1},
    {"small, alone in its block", 28 * MiB + 40 * 1024, 64 * 1024, 1},
    {"two adjacent mappings, first", 34 * MiB + 1 * MiB, 1 * MiB + 8192, 1},
    {"two adjacent mappings, second", 36 * MiB + 8192, 1 * MiB, 1},
    {"two in one block, a gap between, low", 42 * MiB, 128 * 1024, 1},
    {"two in one block, a gap between, high", 43 * MiB, 128 * 1024, 1},
    {"sharing a block with a guard", 48 * MiB, 1 * MiB, 0},
    {"longer than one span", 64 * MiB, 72 * MiB, 1},
    {"never touched", 54 * MiB, 4 * MiB, 0},
};
enum { region_count = sizeof regions / sizeof regions[0], long_region = region_count - 2, untouched_region = region_count - 1 };

static void build_layout(void) {
  make_arena();
  open_hole(4 * MiB, 8 * MiB);
  open_hole(16 * MiB, 6 * MiB);
  open_hole(28 * MiB, 2 * MiB);
  open_hole(34 * MiB, 4 * MiB);
  open_hole(42 * MiB, 2 * MiB);
  open_hole(54 * MiB, 4 * MiB);
  open_hole(64 * MiB, 72 * MiB);
  for (int index = 0; index < region_count; ++index) map_region(regions[index].offset, regions[index].length);
  /* keeps the two adjacent mappings from being one VMA */
  CHECK(madvise(arena + regions[3].offset, regions[3].length, MADV_NOHUGEPAGE) == 0);
  for (int index = 0; index < region_count; ++index)
    if (index != untouched_region) fill_region(&regions[index]);
}

static void test_moves(void) {
  build_layout();
  const uint64_t total_before = huge_pages_total_kb();
  CHECK(move_to_huge_pages(0, 0) == 0);
  CHECK(huge_pages_total_kb() - total_before == huge_pages_moved_kb());
  CHECK(huge_pages_moved_kb() >= (8 + 6 + 2 + 4 + 2 + 72) * 1024);
  CHECK(huge_pages_small_kb() >= 1024); /* at least the region beside the guard */
  for (int index = 0; index < region_count; ++index) {
    size_t huge, all;
    count_pages(&regions[index], &huge, &all);
    if (huge != (regions[index].expect_huge ? all : 0)) {
      printf("FAILED: %s: %zu of %zu pages huge\n", regions[index].what, huge, all);
      ++failures;
    }
    if (index != untouched_region) CHECK(region_intact(&regions[index]));
  }
  /* writable afterwards */
  for (int index = 0; index < region_count; ++index) {
    fill_region(&regions[index]);
    CHECK(region_intact(&regions[index]));
  }
  printf("moved %llu kB, left %llu kB used memory on small pages\n", (unsigned long long)huge_pages_moved_kb(),
         (unsigned long long)huge_pages_small_kb());
  /* a second call finds nothing new in the arena and changes no contents */
  CHECK(move_to_huge_pages(0, 0) == 0);
  for (int index = 0; index < region_count; ++index) CHECK(region_intact(&regions[index]));
  /* give back as Rattle's heap does: unaligned ranges may be refused, and must do no harm */
  int refused = 0;
  for (int index = 0; index < region_count; ++index) {
    char *const start = arena + regions[index].offset;
    madvise(start, regions[index].length, MADV_DONTNEED);
    if (munmap(start, regions[index].length) != 0) {
      CHECK(errno == EINVAL);
      ++refused;
    }
  }
  CHECK(munmap(arena, arena_size) == 0);
  printf("unmapping: %d of %d unaligned regions refused (stay mapped); the whole arena unmapped\n", refused, region_count);
}

/* Holds all but `leave` free pages, so that a move runs out part of the way. */
static void test_exhaustion(int leave) {
  build_layout();
  const int available = free_huge_pages();
  if (available <= leave) {
    printf("exhaustion NOT exercised: only %d free pages\n", available);
    return;
  }
  const size_t held_size = (size_t)(available - leave) * HUGE_PAGE;
  char *held = mmap(0, held_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | MAP_HUGE_2MB, -1, 0);
  CHECK(held != MAP_FAILED);
  CHECK(move_to_huge_pages(0, 0) == ENOMEM);
  CHECK(huge_pages_small_kb() > 0);
  int moved = 0, untouched = 0;
  for (int index = 0; index < region_count; ++index) {
    size_t huge, all;
    count_pages(&regions[index], &huge, &all);
    if (index == long_region)
      CHECK(huge % (LONGEST_SPAN / SMALL_PAGE) == 0 || huge == all % (LONGEST_SPAN / SMALL_PAGE)); /* whole spans */
    else
      CHECK(huge == 0 || huge == all); /* nothing half moved */
    if (index != untouched_region) CHECK(region_intact(&regions[index]));
    if (huge)
      ++moved;
    else
      ++untouched;
  }
  printf("pool of %d pages: ENOMEM, %llu kB moved, %d regions moved, %d untouched\n", leave,
         (unsigned long long)huge_pages_moved_kb(), moved, untouched);
  if (held != MAP_FAILED) CHECK(munmap(held, held_size) == 0);
  for (int index = 0; index < region_count; ++index) munmap(arena + regions[index].offset, regions[index].length);
  munmap(arena, arena_size);
}

/* The array named as least wanted is what a short pool leaves behind, wherever it lies. */
static void test_least_wanted_goes_last(void) {
  build_layout();
  const int available = free_huge_pages(), leave = 30;
  if (available <= leave) return;
  const size_t held_size = (size_t)(available - leave) * HUGE_PAGE;
  char *held = mmap(0, held_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | MAP_HUGE_2MB, -1, 0);
  CHECK(held != MAP_FAILED);
  const struct region *wanted_last = &regions[0]; /* the lowest address of the arena, so first otherwise */
  CHECK(move_to_huge_pages(arena + wanted_last->offset, wanted_last->length) == ENOMEM);
  size_t huge, all;
  count_pages(wanted_last, &huge, &all);
  CHECK(huge == 0);
  count_pages(&regions[1], &huge, &all);
  CHECK(huge == all);
  for (int index = 0; index < untouched_region; ++index) CHECK(region_intact(&regions[index]));
  if (held != MAP_FAILED) CHECK(munmap(held, held_size) == 0);
  for (int index = 0; index < region_count; ++index) munmap(arena + regions[index].offset, regions[index].length);
  munmap(arena, arena_size);
}

/* After keep_file_blocks_clear(), a new mapping never shares a block with a loaded file. */
static void test_keeps_file_blocks_clear(void) {
  keep_file_blocks_clear();
  keep_file_blocks_clear(); /* again: nothing left to fill */
  static struct mappings mappings;
  for (int attempt = 0; attempt < 8; ++attempt) {
    char *added = mmap(0, 64 * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(added != MAP_FAILED);
    CHECK(read_mappings(&mappings) == 0);
    const uintptr_t block = block_start((uintptr_t)added);
    for (int index = 0; index < mappings.count; ++index) {
      const struct span part = part_within(&mappings.entry[index], block, block + HUGE_PAGE);
      CHECK(part.start >= part.end || !mappings.entry[index].file);
    }
  }
}

/* Holds all but `leave` of the free pages; returns what to unmap, or null if there are too few. */
static char *hold_all_but(int leave, size_t *held_size) {
  const int available = free_huge_pages();
  if (available <= leave) return 0;
  *held_size = (size_t)(available - leave) * HUGE_PAGE;
  char *held = mmap(0, *held_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | MAP_HUGE_2MB, -1, 0);
  CHECK(held != MAP_FAILED);
  return held == MAP_FAILED ? 0 : held;
}

static char zeroed_at_load[8 * MiB]; /* .bss */

/* The blocks wholly inside [start, end) are on huge pages, and there is at least one. */
static void check_inner_blocks_moved(const char *what, const char *start, size_t length) {
  const uintptr_t first = block_start((uintptr_t)start + HUGE_PAGE - 1), end = block_start((uintptr_t)start + length);
  const size_t huge = huge_pages_in(first, end), all = (end - first) / SMALL_PAGE;
  if (all == 0 || huge != all) {
    printf("FAILED: %s: %zu of %zu pages huge\n", what, huge, all);
    ++failures;
  }
}

static void test_moves_bss_and_heap(void) {
  const size_t length = 8 * MiB;
  char *heap = sbrk(length);
  CHECK(heap != (void *)-1);
  memset(heap, 3, length);
  memset(zeroed_at_load, 5, sizeof zeroed_at_load);
  CHECK(move_to_huge_pages(0, 0) == 0);
  check_inner_blocks_moved("heap", heap, length);
  check_inner_blocks_moved(".bss", zeroed_at_load, sizeof zeroed_at_load);
  CHECK(heap[0] == 3 && heap[length - 1] == 3 && zeroed_at_load[0] == 5 && zeroed_at_load[sizeof zeroed_at_load - 1] == 5);
  CHECK(sbrk(4096) != (void *)-1 || errno == ENOMEM); /* the heap either grows or says so */
}

/* A region longer than a run, and a pool that covers one run of it: that run moves, the rest is counted as left. */
static void test_short_pool_takes_the_first_runs(void) {
  CHECK(move_to_huge_pages(0, 0) == 0); /* so that only the arena is left to move */
  make_arena();
  const size_t offset = 64 * MiB, length = 72 * MiB;
  open_hole(offset, length);
  map_region(offset, length);
  memset(arena + offset, 1, length);
  size_t held_size;
  char *held = hold_all_but((int)(LONGEST_SPAN / HUGE_PAGE) + 8, &held_size);
  if (!held) return;
  CHECK(move_to_huge_pages(0, 0) == ENOMEM);
  const uintptr_t start = (uintptr_t)arena + offset, run_end = start + LONGEST_SPAN;
  CHECK(huge_pages_in(start, run_end) == LONGEST_SPAN / SMALL_PAGE);
  CHECK(huge_pages_in(run_end, start + length) == 0);
  CHECK(huge_pages_small_kb() >= (length - LONGEST_SPAN) / 1024);
  CHECK(munmap(held, held_size) == 0);
  munmap(arena, arena_size);
}

static void test_recovers_from_a_failed_mremap(void) {
  build_layout();
  const int free_before = free_huge_pages();
  mremap_fails = 1;
  CHECK(move_to_huge_pages(0, 0) == EINVAL);
  mremap_fails = 0;
  for (int index = 0; index < untouched_region; ++index) {
    size_t huge, all;
    count_pages(&regions[index], &huge, &all);
    CHECK(huge == 0);
    CHECK(region_intact(&regions[index]));
  }
  CHECK(free_before - free_huge_pages() == (int)(huge_pages_moved_kb() / 2048)); /* the spare pages went back */
  CHECK(huge_pages_small_kb() >= 72 * 1024);
  munmap(arena, arena_size);
}

/* The hole under the heap is not mmap's to fill, and nothing is put right at the break. */
static void test_leaves_the_heap_its_room(void) {
  static struct mappings mappings;
  make_arena();
  open_hole(0, 4 * MiB);
  const uintptr_t heap_end = (uintptr_t)arena + SMALL_PAGE;
  mappings.count = 2;
  mappings.entry[0] = (struct mapping){.start = (uintptr_t)arena - HUGE_PAGE, .end = (uintptr_t)arena - SMALL_PAGE};
  mappings.entry[1] = (struct mapping){.start = (uintptr_t)arena + 4 * MiB, .end = (uintptr_t)arena + 6 * MiB};
  CHECK(hole_before(&mappings, 1, heap_end).start == heap_end);
  mappings.entry[0] = (struct mapping){.start = (uintptr_t)arena, .end = heap_end, .file = 1}; /* a file in the break's block */
  keep_clear(&mappings, part_in_first_block(hole_before(&mappings, 1, heap_end)), heap_end);
  char *const above_break = mmap((void *)heap_end, SMALL_PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  CHECK(above_break == (char *)heap_end);
  munmap(arena, arena_size);
}

static void *wait_for_byte(void *end) {
  char byte;
  if (read(*(int *)end, &byte, 1) != 1) ++failures;
  return 0;
}

static void test_refuses_threads(void) {
  int ends[2];
  CHECK(pipe(ends) == 0);
  pthread_t thread;
  CHECK(pthread_create(&thread, 0, wait_for_byte, &ends[0]) == 0);
  CHECK(move_to_huge_pages(0, 0) == EBUSY);
  CHECK(huge_pages_small_kb() == HUGE_PAGES_UNKNOWN);
  CHECK(write(ends[1], "x", 1) == 1);
  pthread_join(thread, 0);
}

static void test_without_pool(void) {
  build_layout();
  CHECK(move_to_huge_pages(0, 0) == ENOMEM);
  CHECK(huge_pages_moved_kb() == 0);
  CHECK(huge_pages_small_kb() > 0);
  for (int index = 0; index < untouched_region; ++index) CHECK(region_intact(&regions[index]));
}

int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0);
  test_leaves_the_heap_its_room();
  test_keeps_file_blocks_clear();
  if (free_huge_pages() == 0) {
    test_without_pool();
    printf("%s; moving NOT exercised: no free reserved huge pages\n", failures ? "FAILED" : "no-pool checks OK");
    return failures ? 1 : 77;
  }
  test_moves_bss_and_heap();
  test_short_pool_takes_the_first_runs();
  test_recovers_from_a_failed_mremap();
  test_moves();
  test_exhaustion(30);
  test_exhaustion(6);
  test_exhaustion(1);
  test_least_wanted_goes_last();
  test_refuses_threads();
  printf("%s\n", failures ? "FAILED" : "ALL OK");
  return failures != 0;
}
