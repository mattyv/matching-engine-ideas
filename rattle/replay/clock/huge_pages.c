/* Reserved huge pages for both replay programs (huge_pages.h; test: huge_pages_test.c).
 *
 * move_to_huge_pages() moves the process's writable private memory (unnamed mappings, .bss among them, and [heap]) onto
 * reserved 2 MiB pages in place: the same addresses, the same contents. For each 2 MiB block it copies the block into a
 * new MAP_HUGETLB block and mremaps that over the original (hugetlb mremap needs Linux 5.16).
 *
 * A block is moved if it holds such memory that has been touched and nothing else is mapped in it. The unmapped parts of
 * a block become mapped too, so that the ends of a range (small tables among them) are not left behind. A block shared
 * with anything else (a file, the stack, a guard page) stays on small pages; a block never touched (most of the Rattle
 * runtime's 256 MiB of static tables) is left alone, or it would use up the pool.
 *
 * Afterwards, giving back a part of a huge page (munmap, madvise, brk) fails with EINVAL, or for brk not at all: the memory
 * stays mapped. Rattle's heap and glibc both carry on. The process must have one thread.
 *
 * Blocks are moved in runs of at most 32 MiB, lowest address first, those of the caller's least wanted array (the
 * requests) after all others. The first run that fails ends the move: later, shorter runs are deliberately not tried, so
 * that a short pool always costs the end of the order, the least wanted array, and not something picked by its size.
 *
 * keep_file_blocks_clear() keeps later allocations out of blocks that a loaded file is in (Linux places new mappings right
 * below the libraries: the 500-instrument bitmap landed there, and could not be moved).
 *
 * No malloc and no stdio, so that the map does not change while it is walked, and all working memory is on the stack,
 * which is never moved: a write to a block between its copy and its replacement would be lost.
 */
#define _GNU_SOURCE /* mremap */
#include "huge_pages.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* The test puts a failing mremap here to reach the recovery from it. */
#ifndef HUGE_PAGES_MREMAP
#define HUGE_PAGES_MREMAP mremap
#endif

#ifndef MAP_HUGE_2MB
#define MAP_HUGE_2MB (21 << 26) /* log2 of the page size, from bit 26 */
#endif

#define HUGE_PAGE ((uintptr_t)2 << 20)
#define SMALL_PAGE ((uintptr_t)4096)
#define LONGEST_SPAN (16 * HUGE_PAGE)
enum { map_text_limit = 1 << 17, mapping_limit = 1024, span_limit = 1024 };

/* One line of /proc/self/maps. */
struct mapping {
  uintptr_t start, end;
  int movable; /* private, read-write, no file, unnamed or the heap */
  int file;    /* mapped from a file */
};
struct mappings {
  struct mapping entry[mapping_limit];
  int count;
};
/* Whole huge pages [start, end). */
struct span {
  uintptr_t start, end;
};
struct spans {
  struct span entry[span_limit];
  int count;
};

static uint64_t moved_bytes, small_bytes; /* of the last move_to_huge_pages() */

/* ---- reading /proc ---- */

/* The whole file as a string: 0, or errno (E2BIG if it does not fit). */
static int read_text(const char *path, char *text, size_t size) {
  int file = open(path, O_RDONLY);
  if (file < 0) return errno;
  size_t length = 0;
  ssize_t got = 1;
  while (got > 0 && length < size - 1) {
    got = read(file, text + length, size - 1 - length);
    if (got > 0) length += (size_t)got;
  }
  int status = got < 0 ? errno : length == size - 1 ? E2BIG : 0;
  close(file);
  text[length] = 0;
  return status;
}

/* The number after "name:" in /proc/self/status, or -1. */
static long long status_value(const char *name) {
  char text[8192];
  if (read_text("/proc/self/status", text, sizeof text) != 0) return -1;
  const char *at = strstr(text, name);
  return at ? atoll(at + strlen(name)) : -1;
}

static const char *next_field(const char *at) {
  while (*at && *at != ' ' && *at != '\n') ++at;
  while (*at == ' ') ++at;
  return at;
}

/* "start-end perms offset device inode name" */
static struct mapping parse_mapping(const char *line) {
  struct mapping mapping;
  char *after;
  mapping.start = strtoull(line, &after, 16);
  mapping.end = strtoull(after + 1, &after, 16);
  const char *perms = next_field(after);
  const char *inode = next_field(next_field(next_field(perms)));
  const char *name = next_field(inode);
  const int unnamed = *name == '\n' || *name == 0 || strncmp(name, "[heap]", 6) == 0;
  mapping.file = strtoull(inode, 0, 10) != 0;
  mapping.movable = strncmp(perms, "rw-p", 4) == 0 && !mapping.file && unnamed;
  return mapping;
}

static int read_mappings(struct mappings *mappings) {
  char text[map_text_limit];
  const int status = read_text("/proc/self/maps", text, sizeof text);
  if (status != 0) return status;
  mappings->count = 0;
  for (const char *line = text; *line;) {
    if (mappings->count == mapping_limit) return E2BIG;
    mappings->entry[mappings->count++] = parse_mapping(line);
    const char *newline = strchr(line, '\n');
    if (!newline) break;
    line = newline + 1;
  }
  return 0;
}

/* ---- what is in a block ---- */

static uintptr_t block_start(uintptr_t address) { return address & ~(HUGE_PAGE - 1); }

/* The part of a mapping inside [start, end); empty if its end is not above its start. */
static struct span part_within(const struct mapping *mapping, uintptr_t start, uintptr_t end) {
  struct span part = {mapping->start > start ? mapping->start : start, mapping->end < end ? mapping->end : end};
  return part;
}

static int holds_other_memory(const struct mappings *mappings, uintptr_t block) {
  for (int index = 0; index < mappings->count; ++index) {
    const struct span part = part_within(&mappings->entry[index], block, block + HUGE_PAGE);
    if (part.start < part.end && !mappings->entry[index].movable) return 1;
  }
  return 0;
}

/* Bytes of movable memory in the block that have a page behind them. */
static uint64_t touched_bytes(const struct mappings *mappings, uintptr_t block) {
  uint64_t bytes = 0;
  for (int index = 0; index < mappings->count; ++index) {
    const struct span part = part_within(&mappings->entry[index], block, block + HUGE_PAGE);
    if (part.start >= part.end || !mappings->entry[index].movable) continue;
    unsigned char resident[HUGE_PAGE / SMALL_PAGE];
    if (mincore((void *)part.start, part.end - part.start, resident) != 0) {
      bytes += part.end - part.start; /* cannot tell: count it as used */
      continue;
    }
    for (uintptr_t page = 0; page < (part.end - part.start) / SMALL_PAGE; ++page) bytes += (resident[page] & 1) * SMALL_PAGE;
  }
  return bytes;
}

static uint64_t touched_bytes_of_span(const struct mappings *mappings, struct span span) {
  uint64_t bytes = 0;
  for (uintptr_t block = span.start; block < span.end; block += HUGE_PAGE) bytes += touched_bytes(mappings, block);
  return bytes;
}

/* ---- planning ---- */

static int append_block(struct spans *spans, uintptr_t block) {
  if (spans->count > 0) {
    struct span *const last = &spans->entry[spans->count - 1];
    if (last->end == block && last->end - last->start < LONGEST_SPAN) {
      last->end += HUGE_PAGE;
      return 0;
    }
  }
  if (spans->count == span_limit) return E2BIG;
  const struct span span = {block, block + HUGE_PAGE};
  spans->entry[spans->count++] = span;
  return 0;
}

static int lies_within(uintptr_t block, struct span range) { return block >= range.start && block + HUGE_PAGE <= range.end; }

/* Which blocks a planning pass takes: the blocks wholly inside the least wanted array are planned after all the others. */
enum blocks_wanted { the_other_blocks = 0, the_least_wanted_blocks = 1 };

/* Adds the runs of blocks to move, of one kind. Counts into small_bytes the used memory whose block is shared. */
static int plan_spans(const struct mappings *mappings, struct span least_wanted, enum blocks_wanted wanted, struct spans *spans) {
  uintptr_t next_block = 0;
  for (int index = 0; index < mappings->count; ++index) {
    const struct mapping *mapping = &mappings->entry[index];
    if (!mapping->movable) continue;
    uintptr_t block = block_start(mapping->start);
    if (block < next_block) block = next_block;
    for (; block < mapping->end; block += HUGE_PAGE) {
      next_block = block + HUGE_PAGE;
      if (lies_within(block, least_wanted) != (wanted == the_least_wanted_blocks)) continue;
      const uint64_t touched = touched_bytes(mappings, block);
      if (touched == 0) continue;
      if (holds_other_memory(mappings, block)) {
        small_bytes += touched;
        continue;
      }
      const int status = append_block(spans, block);
      if (status != 0) return status;
    }
  }
  return 0;
}

/* ---- moving ---- */

/* The part of one mapping's movable memory that is in the span; empty if none. */
static struct span movable_part(const struct mappings *mappings, int index, struct span span) {
  const struct span none = {0, 0};
  return mappings->entry[index].movable ? part_within(&mappings->entry[index], span.start, span.end) : none;
}

/* Copies the span's mapped memory out to a buffer of its size, or back from it; what is unmapped is left alone. */
static void copy_out_of_span(const struct mappings *mappings, struct span span, char *buffer) {
  for (int index = 0; index < mappings->count; ++index) {
    const struct span part = movable_part(mappings, index, span);
    if (part.start < part.end) memcpy(buffer + (part.start - span.start), (const void *)part.start, part.end - part.start);
  }
}

static void copy_back_into_span(const struct mappings *mappings, struct span span, const char *buffer) {
  for (int index = 0; index < mappings->count; ++index) {
    const struct span part = movable_part(mappings, index, span);
    if (part.start < part.end) memcpy((void *)part.start, buffer + (part.start - span.start), part.end - part.start);
  }
}

/* 0, or errno with the span as it was (ENOMEM: the pool has too few free pages). */
static int move_span(const struct mappings *mappings, struct span span) {
  const size_t size = span.end - span.start;
  char *const huge =
      (char *)mmap(0, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | MAP_HUGE_2MB, -1, 0);
  if (huge == MAP_FAILED) return errno;
  copy_out_of_span(mappings, span, huge);
  if (HUGE_PAGES_MREMAP(huge, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, (void *)span.start) != MAP_FAILED) return 0;
  const int status = errno;
  /* A failed mremap may already have unmapped its target: put small pages and the contents back. */
  if (mmap((void *)span.start, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
    abort();
  copy_back_into_span(mappings, span, huge);
  munmap(huge, size);
  return status;
}

int move_to_huge_pages(const void *least_wanted, uint64_t least_wanted_bytes) {
  moved_bytes = 0;
  small_bytes = HUGE_PAGES_UNKNOWN;
  if (status_value("\nThreads:") != 1) return EBUSY;
  struct mappings mappings;
  struct spans spans;
  spans.count = 0;
  const struct span last = {(uintptr_t)least_wanted, (uintptr_t)least_wanted + least_wanted_bytes};
  int status = read_mappings(&mappings);
  if (status != 0) return status;
  small_bytes = 0;
  status = plan_spans(&mappings, last, the_other_blocks, &spans);
  if (status == 0) status = plan_spans(&mappings, last, the_least_wanted_blocks, &spans);
  if (status != 0) {
    small_bytes = HUGE_PAGES_UNKNOWN;
    return status;
  }
  for (int index = 0; index < spans.count; ++index) {
    const struct span span = spans.entry[index];
    if (status == 0) status = move_span(&mappings, span);
    if (status == 0)
      moved_bytes += span.end - span.start;
    else
      small_bytes += touched_bytes_of_span(&mappings, span);
  }
  return status;
}

static int holds_a_file(const struct mappings *mappings, uintptr_t block) {
  for (int index = 0; index < mappings->count; ++index) {
    const struct span part = part_within(&mappings->entry[index], block, block + HUGE_PAGE);
    if (part.start < part.end && mappings->entry[index].file) return 1;
  }
  return 0;
}

static int is_empty(struct span span) { return span.start >= span.end; }

/* The unmapped space before the mapping at `index`, from the heap break up: mmap places nothing below the break. */
static struct span hole_before(const struct mappings *mappings, int index, uintptr_t heap_end) {
  struct span hole = {mappings->entry[index - 1].end, mappings->entry[index].start};
  if (hole.start < heap_end) hole.start = heap_end;
  return hole;
}

/* The part of a hole in the block where it starts, if the hole starts part of the way into one. */
static struct span part_in_first_block(struct span hole) {
  const uintptr_t block = block_start(hole.start);
  const struct span part = {hole.start, block == hole.start ? hole.start : block + HUGE_PAGE < hole.end ? block + HUGE_PAGE : hole.end};
  return part;
}

/* The part of a hole in the block where it ends, if the hole ends part of the way into one. */
static struct span part_in_last_block(struct span hole) {
  const uintptr_t block = block_start(hole.end);
  const struct span part = {block == hole.end ? hole.end : block > hole.start ? block : hole.start, hole.end};
  return part;
}

/* Makes the part inaccessible if a file is in its block. Never what starts at the heap break: that is where the heap grows. */
static void keep_clear(const struct mappings *mappings, struct span part, uintptr_t heap_end) {
  if (is_empty(part) || part.start == heap_end || !holds_a_file(mappings, block_start(part.start))) return;
  (void)mmap((void *)part.start, part.end - part.start, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
}

/* Costs address space only; a failure leaves that block as it was. The heap can always grow: nothing is filled right at
 * its break, even where the randomised start of the break is in the same block as the executable. */
void keep_file_blocks_clear(void) {
  struct mappings mappings;
  if (read_mappings(&mappings) != 0) return;
  const uintptr_t heap_end = ((uintptr_t)sbrk(0) + SMALL_PAGE - 1) & ~(SMALL_PAGE - 1);
  for (int index = 1; index < mappings.count; ++index) {
    const struct span hole = hole_before(&mappings, index, heap_end);
    if (is_empty(hole)) continue;
    keep_clear(&mappings, part_in_first_block(hole), heap_end);
    keep_clear(&mappings, part_in_last_block(hole), heap_end);
  }
}

uint64_t huge_pages_moved_kb(void) { return moved_bytes / 1024; }
uint64_t huge_pages_small_kb(void) { return small_bytes == HUGE_PAGES_UNKNOWN ? HUGE_PAGES_UNKNOWN : small_bytes / 1024; }
uint64_t huge_pages_total_kb(void) {
  const long long value = status_value("HugetlbPages:");
  return value < 0 ? 0 : (uint64_t)value;
}
