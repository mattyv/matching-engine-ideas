/* The clock of latency mode (lat=1), shared by the C++ twin and the Rattle replay so that both read time with the same
 * instructions: lfence, then rdtsc, in a function that is called out of line (never inlined, even by link-time
 * optimisation; Rattle calls it as a foreign function, which cannot be inlined either).
 *
 * rdtsc counts at a fixed rate whatever the core clock does. lfence first makes the read wait until every earlier
 * instruction has finished, so a read after a request is not taken before the request is done; and it keeps the read from
 * moving ahead of the instructions before it. The reading before a request is taken the same way. Each reading costs
 * the time of lfence + rdtsc (tens of cycles); the empty-pair figure of latency mode measures it.
 *
 * lfence does not wait for stores to leave the store buffer, so what a request is charged for a store depends on whether a
 * later load has to wait for it, which depends on how the compiler laid the code out. clock_ticks_mfence (clock=mfence)
 * puts mfence before the lfence: every engine is then charged until its stores have committed. The caller picks one of
 * the two functions; neither has a branch.
 */
#include <stdint.h>
#include <x86intrin.h>

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((noinline, noipa))
#else
__attribute__((noinline))
#endif
uint64_t clock_ticks(void) {
  _mm_lfence();
  return __rdtsc();
}

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((noinline, noipa))
#else
__attribute__((noinline))
#endif
uint64_t clock_ticks_mfence(void) {
  _mm_mfence();
  _mm_lfence();
  return __rdtsc();
}

/* Memory locking and page-fault counts, in this one C object so both languages do them the same way. */
#include <errno.h>
#include <sys/mman.h>
#include <sys/resource.h>

/* mlockall(MCL_CURRENT | MCL_FUTURE) as bench/aeron_e2e.cpp does: every page the program uses is backed by RAM and none can
 * be swapped out. Returns 0, or errno if it failed (the memory limit, `ulimit -l`, is too low). */
int lock_memory(void) {
  if (mlockall(MCL_CURRENT | MCL_FUTURE) == 0) return 0;
  return errno;
}

/* Page faults taken by this process so far: minor (no disk read) and major (a disk read). Read before and after the timed
 * window, outside it, and subtracted. */
uint64_t page_faults_minor(void) {
  struct rusage usage;
  getrusage(RUSAGE_SELF, &usage);
  return (uint64_t)usage.ru_minflt;
}
uint64_t page_faults_major(void) {
  struct rusage usage;
  getrusage(RUSAGE_SELF, &usage);
  return (uint64_t)usage.ru_majflt;
}
