/* Moving the process's memory onto reserved 2 MiB pages (huge_pages.c), for both replay programs. */
#ifndef REPLAY_HUGE_PAGES_H
#define REPLAY_HUGE_PAGES_H
#include <stdint.h>

/* huge_pages_small_kb() after a move that failed before it could count. */
#define HUGE_PAGES_UNKNOWN UINT64_MAX

#ifdef __cplusplus
extern "C" {
#endif

/* Call as the program starts if memory will be moved: later allocations then keep out of blocks that a file is in. */
void keep_file_blocks_clear(void);
/* 0, or errno. After any return, each run of blocks is either moved or untouched. The array of least_wanted_bytes at
 * least_wanted goes last (0, 0 for none). */
int move_to_huge_pages(const void *least_wanted, uint64_t least_wanted_bytes);
/* The memory the last move put on huge pages, unmapped parts of its blocks included. */
uint64_t huge_pages_moved_kb(void);
/* The used memory the last move looked at and left on small pages: that in blocks shared with something else, and that in
 * runs it did not move. It does not count what the move never looks at (the stack, .data, a library's data; thread-local
 * storage where that shares a block with them) or memory untouched at the time of the move. */
uint64_t huge_pages_small_kb(void);
/* All of the process's memory on reserved huge pages now (HugetlbPages of /proc/self/status). */
uint64_t huge_pages_total_kb(void);

#ifdef __cplusplus
}
#endif
#endif
