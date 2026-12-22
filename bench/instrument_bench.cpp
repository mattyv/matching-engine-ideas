// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// instrument_bench -- what run-time timestamps and off-thread logging add to the
// matching loop.
//
//   build/instrument_bench PREFIX [only=a,b,c | order=a,b,c | order=shuffle]
//       [from=HH:MM:SS] [to=HH:MM:SS] [limit=N] [block=32] [pass=N] [seed=N]
//       [core=4] [ccore=8] [csv=FILE] [dir=/dev/shm] [show=1] [keep=1]
//       [snapshot_ms=100] [hdr_sig=3] [hdr_high=1073741824] [timers=0|1|only]
//   build/instrument_bench list=1          the variant names
//   build/instrument_bench timers=only     only the standalone timer costs
//
// The question. rt16 spends about 20 ns on an ES message. Each variant below feeds
// the same real ES requests flat out through rt_engine (the engine of replay_bench)
// with process() in blocks of block= and adds one kind of instrumentation on the
// matching thread. The answer is the difference between a variant and `none`, in
// ns per message over the run, and at the tail of the per-block times.
//
// Variants (names for only= and order=):
//   none, none_again      Nothing added. The same code instantiated twice, as two
//                         separate functions (-fno-ipa-icf keeps the compiler from
//                         merging them). The gap between the two is the noise floor:
//                         code placement alone has moved results by up to 20%.
//   ts_KIND_RATE          A pair of timestamps around each measured interval, the
//                         interval stored in a plain preallocated array. KIND is
//                         rdtsc, rdtscp or fenced (lfence+rdtsc at the start,
//                         rdtscp+lfence at the end). RATE is msg (every message),
//                         n64 (one message in 64) or blk (once per block, around
//                         the whole process() call). This is the timer's cost alone.
//   hdr_record_RATE       rdtsc pair, interval into HdrHistogram_c hdr_record_value.
//   hdr_interval_RATE     the same into hdr_interval_recorder, with another thread
//                         taking a snapshot every snapshot_ms (100) ms. RATE: msg, blk.
//   quill_RATE, xtr_RATE  One log record of four integers (the order handle u64, price
//                         u32, qty u32, ticks u64), at RATE msg, n64 or blk, handed to
//                         Quill (bounded dropping queue, its rdtsc timestamp) or XTR
//                         (non-blocking XTR_TRY_LOG_TSC, a TSC timestamp) and written
//                         to a file under dir= by the library's own thread, pinned to
//                         ccore. A full queue drops the record; drops are counted and
//                         printed, because a variant that drops does less work.
//
// What is measured, the same way for every variant, `none` included. The loop reads
// one plain rdtsc at the start of every block and keeps it in a preallocated array;
// the per-block time is the difference of two neighbouring reads, so it contains
// everything the iteration did, instrumentation included. That read costs the same in
// every variant, so it moves every number equally and does not change a difference.
// ns per message is the whole timed loop divided by the messages. The last block is
// left out of the percentiles when it is short.
//
// Correctness. A checksum of every result (the resting handle word of each request, in
// order) and every fill (owner, quantity, in order) is built in the same two callbacks
// in every variant. It must equal the checksum of the untimed reference pass, else the
// variant prints MISMATCH and the exit code is 1. The checksum work is the same in
// every variant, so it is part of the base cost, not of a difference.
//
// Threads. The matching thread runs on core=, the consumer (library thread, snapshot
// thread) on ccore=, both pinned inside the program. A library is started only around
// its own variant (prepare() ... finish()), so no consumer sits polling during another
// variant's run. Consumers spin when idle (Quill sleep_duration 0, XTR's pump_io in a
// loop), so a record is picked up as soon as it is there.
//
// The ring is INSTRUMENT_RING_BYTES (262144, the same for both libraries; compile-time
// in both). Quill rounds to a power of two and keeps a header per record; XTR keeps a
// function pointer plus the captured arguments. The byte size is equal, the number of
// records that fit is not.
//
// Output: one line per variant, and with csv=FILE one row per variant appended (the
// header is written if the file is empty; pass= and seed= are labels for interleaved
// passes; position is the place in that pass's order). Order of variants: only= picks
// the set; order= gives the sequence, or `shuffle` (seeded by pass=); otherwise the
// table order rotated by pass=, so successive passes start at different variants.
//
// The window is replay_bench's (from=, to=, files from scripts/es_to_requests.py);
// limit=N caps the timed messages (0 = all). Everything is loaded and the reference
// pass is run before any timing. Before the first run mlockall(MCL_FUTURE) is called
// and its result printed, so what the runs allocate is locked.
//
// Needs the same CPU features as the engines. Third-party code (Quill, XTR, fmt,
// HdrHistogram_c) is fetched by make into build/ and compiled by the same compiler.

#define REPLAY_NO_MAIN
// replay_bench.cpp and lob_bench.cpp define helpers this program does not use.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#include "replay_bench.cpp"
#pragma GCC diagnostic pop

#include <sched.h>
#include <sys/resource.h>
#include <sys/statvfs.h>

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <random>
#include <thread>

#ifndef INSTRUMENT_RING_BYTES
#define INSTRUMENT_RING_BYTES 262144
#endif
#define INSTRUMENT_UNSIGNED_LONG_(number) number##UL
#define INSTRUMENT_UNSIGNED_LONG(number) INSTRUMENT_UNSIGNED_LONG_(number)
#define XTR_SINK_CAPACITY INSTRUMENT_UNSIGNED_LONG(INSTRUMENT_RING_BYTES)
#define QUILL_DISABLE_NON_PREFIXED_MACROS

#include <hdr/hdr_histogram.h>
#include <hdr/hdr_interval_recorder.h>
#include <quill/Backend.h>
#include <quill/Frontend.h>
#include <quill/LogMacros.h>
#include <quill/Logger.h>
#include <quill/sinks/FileSink.h>
#include <xtr/logger.hpp>

namespace {

constexpr size_t ring_bytes = INSTRUMENT_RING_BYTES;
constexpr size_t warm_up_records = 2000;

// ------------------------------------------------------------------ small helpers

void pin_this_thread(int cpu) {
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  if (sched_setaffinity(0, sizeof set, &set) != 0) {
    perror("sched_setaffinity");
    exit(1);
  }
}

u64 checksum_of(u64 results_hash, u64 fill_hash, u64 fill_count) {
  return mix(results_hash) ^ mix(fill_hash + 0x1234) ^ mix(fill_count + 77);
}
constexpr u64 results_multiplier = 0x9E3779B97F4A7C15ULL;

// ------------------------------------------------------------------ timestamp kinds
//
// start() is read where an interval begins, end() where it ends; the interval is
// end - start. Example: FencedPair brackets the work with lfence so earlier
// instructions have finished before the first read and the second read has finished
// before later ones begin, which is the textbook way to time a short region. A plain
// rdtsc may be reordered around the work, which is cheaper and blurrier.

struct PlainRdtsc {
  static u64 start() { return __rdtsc(); }
  static u64 end() { return __rdtsc(); }
};
struct Rdtscp {
  static u64 start() {
    unsigned int aux;
    return __rdtscp(&aux);
  }
  static u64 end() { return start(); }
};
struct FencedPair {
  static u64 start() {
    _mm_lfence();
    return __rdtsc();
  }
  static u64 end() {
    unsigned int aux;
    const u64 stamp = __rdtscp(&aux);
    _mm_lfence();
    return stamp;
  }
};

// ------------------------------------------------------------------ instrument plumbing

struct InstrumentContext {
  std::string variant;
  size_t messages = 0;
  size_t blocks = 0;
  size_t block = 0;
  int ccore = 8;
  std::string directory = "/dev/shm";
  bool show = false;
  bool keep = false;
  unsigned snapshot_ms = 100;
  int hdr_sig = 3;
  int64_t hdr_high = int64_t{1} << 30;
};

struct InstrumentReport {
  bool logging = false;
  u64 recorded = 0;  // intervals stored (timestamp and histogram variants)
  u64 failed = 0;    // intervals the histogram could not take (above hdr_high)
  u64 snapshots = 0;
  u64 hdr_p50_ticks = 0, hdr_p99_ticks = 0, hdr_max_ticks = 0;
  u64 log_calls = 0;     // counted in the loop
  u64 dropped = 0;       // the library's own report
  u64 file_records = 0;  // records found in the file, warm-up excluded
  u64 warm_records = 0;
  u64 file_bytes = 0;
  std::vector<std::string> sample_lines;
  std::string library_note;
  bool lines_ok = true;
};

// Instrumentation is a template parameter of the run, never virtual. Every
// instrument has the same hooks, and the ones it does not need are empty and vanish:
//   prepare()                      cold: threads, files, warm-up of queues
//   arm()                          right before the timed loop
//   block_begin(first, count, tick)  before process() of a block; tick is the loop's own read
//   message(index, request, word)  inside the done callback of every message
//   block_end(first, count, last_word, last_request)  after process()
//   finish(report)                 cold: stop threads, flush, read counters
template <int Copy>
class NoInstrument {
 public:
  explicit NoInstrument(const InstrumentContext&) {}
  void prepare() {}
  void arm() {}
  void block_begin(size_t, size_t, u64) {}
  void message(size_t, const lob::request&, u64) {}
  void block_end(size_t, size_t, u64, const lob::request&) {}
  void finish(InstrumentReport&) {}
};

// ----- sinks for intervals

class ArraySink {
 public:
  ArraySink(const InstrumentContext&, size_t slots)
      : values_(slots, 1, &lob::huge_page_resource()), data_(values_.data()) {}
  void prepare() {}
  void put(size_t slot, u64 interval) { data_[slot] = interval; }
  void finish(InstrumentReport& report) {
    u64 total = 0;
    for (const u64 value : values_) total += value;
    keep(total);
    report.recorded = values_.size();
  }

 private:
  std::pmr::vector<u64> values_;
  u64* data_;
};

class HdrPlainSink {
 public:
  HdrPlainSink(const InstrumentContext& context, size_t) {
    if (hdr_init(1, context.hdr_high, context.hdr_sig, &histogram_) != 0) {
      fprintf(stderr, "hdr_init failed\n");
      exit(1);
    }
  }
  ~HdrPlainSink() { hdr_close(histogram_); }
  void prepare() { hdr_reset(histogram_); }  // touches the counts array
  void put(size_t, u64 interval) { failed_ += !hdr_record_value(histogram_, (int64_t)interval); }
  void finish(InstrumentReport& report) {
    report.recorded = (u64)hdr_total_count(histogram_);
    report.failed = failed_;
    report.hdr_p50_ticks = (u64)hdr_value_at_percentile(histogram_, 50.0);
    report.hdr_p99_ticks = (u64)hdr_value_at_percentile(histogram_, 99.0);
    report.hdr_max_ticks = (u64)hdr_max(histogram_);
  }

 private:
  hdr_histogram* histogram_ = nullptr;
  u64 failed_ = 0;
};

// The matcher records into the recorder's active histogram. A thread of ours, on
// ccore, swaps in a fresh one every snapshot_ms, adds the old one to a total, and
// recycles it for the next swap. Example: at 100 ms and a 3 s window, about 30 swaps.
class HdrIntervalSink {
 public:
  HdrIntervalSink(const InstrumentContext& context, size_t) : context_(context) {
    if (hdr_interval_recorder_init_all(&recorder_, 1, context.hdr_high, context.hdr_sig) != 0 ||
        hdr_init(1, context.hdr_high, context.hdr_sig, &total_) != 0) {
      fprintf(stderr, "hdr interval recorder init failed\n");
      exit(1);
    }
  }
  ~HdrIntervalSink() {
    hdr_interval_recorder_destroy(&recorder_);
    hdr_close(total_);
    if (recycled_) hdr_close(recycled_);
  }
  void prepare() {
    hdr_reset(recorder_.active);
    stop_ = false;
    thread_ = std::thread([this] {
      pin_this_thread(context_.ccore);
      std::unique_lock lock(mutex_);
      while (!stop_) {
        wake_.wait_for(lock, std::chrono::milliseconds(context_.snapshot_ms), [this] { return stop_; });
        if (!stop_) take_snapshot();
      }
    });
  }
  void put(size_t, u64 interval) {
    failed_ += hdr_interval_recorder_record_value(&recorder_, (int64_t)interval) == 0;
  }
  void finish(InstrumentReport& report) {
    {
      std::lock_guard lock(mutex_);
      stop_ = true;
    }
    wake_.notify_all();
    thread_.join();
    take_snapshot();  // what was recorded since the last swap
    report.recorded = (u64)hdr_total_count(total_);
    report.failed = failed_;
    report.snapshots = snapshots_;
    report.hdr_p50_ticks = (u64)hdr_value_at_percentile(total_, 50.0);
    report.hdr_p99_ticks = (u64)hdr_value_at_percentile(total_, 99.0);
    report.hdr_max_ticks = (u64)hdr_max(total_);
  }

 private:
  void take_snapshot() {
    hdr_histogram* old_active = hdr_interval_recorder_sample_and_recycle(&recorder_, recycled_);
    hdr_add(total_, old_active);
    recycled_ = old_active;
    ++snapshots_;
  }
  const InstrumentContext& context_;
  hdr_interval_recorder recorder_{};
  hdr_histogram* total_ = nullptr;
  hdr_histogram* recycled_ = nullptr;
  std::thread thread_;
  std::mutex mutex_;
  std::condition_variable wake_;
  bool stop_ = false;
  u64 snapshots_ = 0;
  u64 failed_ = 0;
};

// ----- interval instruments
//
// Every == 1: an interval per message. Every == 64: one message in 64. Every == 0:
// one per block, around the whole process() call. The start of a message's interval is
// read at the end of the previous message's done callback, so the interval holds the
// engine's work on that message. Example (Every 64): the start is read after message 63,
// the end after message 64, and message 64's interval is stored; two reads per 64
// messages.
template <class Kind, size_t Every, class Sink>
class IntervalInstrument {
  static_assert(Every == 0 || (Every & (Every - 1)) == 0, "Every is 0 or a power of two");

 public:
  explicit IntervalInstrument(const InstrumentContext& context)
      : sink_(context, Every == 0 ? context.blocks : (context.messages + Every - 1) / Every),
        block_(context.block) {}
  void prepare() { sink_.prepare(); }
  void arm() {
    if constexpr (Every != 0) start_ = Kind::start();
  }
  void block_begin(size_t, size_t, u64) {
    if constexpr (Every == 0) start_ = Kind::start();
  }
  void message(size_t index, const lob::request&, u64) {
    if constexpr (Every == 1) {
      const u64 end = Kind::end();
      sink_.put(index, end - start_);
      start_ = Kind::start();
    } else if constexpr (Every != 0) {
      constexpr size_t mask = Every - 1;
      if ((index & mask) == 0) sink_.put(index / Every, Kind::end() - start_);
      if ((index & mask) == mask) start_ = Kind::start();
    }
  }
  void block_end(size_t first, size_t, u64, const lob::request&) {
    if constexpr (Every == 0) sink_.put(first / block_, Kind::end() - start_);
  }
  void finish(InstrumentReport& report) { sink_.finish(report); }

 private:
  Sink sink_;
  size_t block_;
  u64 start_ = 0;
};

// ----- logging

struct LogFileScan {
  u64 records = 0;
  u64 dropped_by_warning = 0;
  u64 bytes = 0;
  std::vector<std::string> sample;
};

// Counts the lines of the record format, adds up XTR's "N messages dropped" warnings,
// and keeps the first two record lines after the first skip_in_sample (the warm-up
// records) and the last record line for show=1.
LogFileScan scan_log_file(const std::string& path, u64 skip_in_sample) {
  LogFileScan scan;
  FILE* file = fopen(path.c_str(), "r");
  if (!file) {
    perror(path.c_str());
    return scan;
  }
  char* line = nullptr;
  size_t capacity = 0;
  std::string last;
  ssize_t length;
  while ((length = getline(&line, &capacity, file)) > 0) {
    scan.bytes += (u64)length;
    if (strstr(line, "handle=")) {
      ++scan.records;
      if (scan.records > skip_in_sample && scan.sample.size() < 2) scan.sample.push_back(line);
      last = line;
    } else if (const char* warning = strstr(line, " messages dropped")) {
      const char* digits = warning;
      while (digits > line && digits[-1] >= '0' && digits[-1] <= '9') --digits;
      scan.dropped_by_warning += strtoull(digits, nullptr, 10);
    }
  }
  free(line);
  fclose(file);
  if (scan.records > skip_in_sample + 2) scan.sample.push_back(last);
  return scan;
}

std::string log_path_for(const InstrumentContext& context) {
  return context.directory + "/instrument_bench_" + std::to_string(getpid()) + "_" + context.variant + ".log";
}

// Quill. The queue is bounded and drops when full. FrontendOptions are compile-time
// traits, so the ring size is the macro. log_statement() is what Quill's LOG_INFO
// macro calls after building the constant metadata; calling it through this wrapper
// is the same code and also gives the result (false = dropped).
struct QuillOptions : quill::FrontendOptions {
  static constexpr quill::QueueType queue_type = quill::QueueType::BoundedDropping;
  static constexpr size_t initial_queue_capacity = ring_bytes;
};
using QuillFrontend = quill::FrontendImpl<QuillOptions>;
using QuillLogger = quill::LoggerImpl<QuillOptions>;

class QuillLibrary {
 public:
  explicit QuillLibrary(const InstrumentContext& context) : context_(context) {}

  void prepare() {
    path_ = log_path_for(context_);
    unlink(path_.c_str());
    quill::BackendOptions backend_options;
    backend_options.cpu_affinity = {static_cast<uint16_t>(context_.ccore)};
    backend_options.sleep_duration = std::chrono::nanoseconds{0};
    backend_options.thread_name = "instr_quill";
    backend_options.error_notifier = [this](std::string const& message) {
      const size_t at = message.find("Dropped ");
      if (at != std::string::npos && message.find(" events from thread", at) != std::string::npos)
        dropped_.fetch_add(strtoull(message.c_str() + at + 8, nullptr, 10), std::memory_order_relaxed);
    };
    quill::Backend::start(backend_options);
    quill::FileSinkConfig config;
    config.set_open_mode('w');
    auto sink = QuillFrontend::create_or_get_sink<quill::FileSink>(path_, config, quill::FileEventNotifier{});
    logger_ = QuillFrontend::create_or_get_logger("instrument_" + context_.variant, std::move(sink));
    // Warm-up: the first call on a thread builds the thread's queue; the loop touches
    // every page of it. Flushed every 16 records so a tiny ring does not drop here.
    for (size_t record = 0; record < warm_up_records; ++record) {
      if (log_checked(record, 1, 1, record))
        ++warm_logged_;
      else
        ++warm_dropped_;
      if ((record & 15) == 15) logger_->flush_log();
    }
    logger_->flush_log();
  }

  void log(u64 handle, u32 price, u32 qty, u64 ticks) { (void)log_checked(handle, price, qty, ticks); }

  void finish(InstrumentReport& report) {
    logger_->flush_log();
    QuillFrontend::remove_logger_blocking(logger_);
    quill::Backend::stop();
    const LogFileScan scan = scan_log_file(path_, warm_logged_);
    report.dropped = dropped_.load() - warm_dropped_;
    report.file_records = scan.records - warm_logged_;
    report.warm_records = warm_logged_;
    report.file_bytes = scan.bytes;
    report.sample_lines = scan.sample;
    report.library_note = "Quill v14.1.0 BoundedDropping, rdtsc clock, FileSink, backend spins on ccore";
    if (!context_.keep) unlink(path_.c_str());
  }

 private:
  bool log_checked(u64 handle, u32 price, u32 qty, u64 ticks) {
    QUILL_DEFINE_MACRO_METADATA(QUILL_FUNCTION_NAME, "handle={} price={} qty={} ticks={}", nullptr,
                                quill::LogLevel::Info);
    return logger_->log_statement(&quill_macro_metadata_, handle, price, qty, ticks);
  }
  const InstrumentContext& context_;
  std::string path_;
  QuillLogger* logger_ = nullptr;
  std::atomic<u64> dropped_{0};
  u64 warm_logged_ = 0, warm_dropped_ = 0;
};

// XTR. The consumer is not XTR's own thread (disable_worker_thread): a thread of ours,
// pinned to ccore, calls pump_io() in a loop. XTR_TRY_LOG_TSC is the non-blocking
// macro (a full ring drops the record) with a timestamp read by rdtsc at the call.
class XtrLibrary {
 public:
  explicit XtrLibrary(const InstrumentContext& context) : context_(context) {}

  void prepare() {
    path_ = log_path_for(context_);
    unlink(path_.c_str());
    logger_ = std::make_unique<xtr::logger>(path_.c_str(), std::chrono::system_clock{}, xtr::null_command_path,
                                           xtr::default_log_level_style, xtr::option_flags_t::disable_worker_thread);
    xtr::logger* logger = logger_.get();
    pump_ = std::thread([logger, this] {
      pin_this_thread(context_.ccore);
      while (logger->pump_io()) {
      }
    });
    sink_ = std::make_unique<xtr::sink>();
    logger_->register_sink(*sink_, "records");
    // Warm-up with the blocking macro: nothing is dropped, every page of the ring is touched.
    for (size_t record = 0; record < warm_up_records; ++record) {
      XTR_LOG_TSC(*sink_, "handle={} price={} qty={} ticks={}", (u64)record, (u32)1, (u32)1, (u64)record);
    }
    sink_->sync();
  }

  void log(u64 handle, u32 price, u32 qty, u64 ticks) {
    XTR_TRY_LOG_TSC(*sink_, "handle={} price={} qty={} ticks={}", handle, price, qty, ticks);
  }

  void finish(InstrumentReport& report) {
    // Twice: the warning about dropped messages is written after the pass that drained the ring.
    sink_->sync();
    sink_->sync();
    report.library_note = "XTR 3.1.0 XTR_TRY_LOG_TSC, posix file storage, our pump_io thread on ccore, sink capacity " +
                          std::to_string(sink_->capacity());
    sink_.reset();
    logger_.reset();
    pump_.join();
    const LogFileScan scan = scan_log_file(path_, warm_up_records);
    report.dropped = scan.dropped_by_warning;
    report.file_records = scan.records - warm_up_records;
    report.warm_records = warm_up_records;
    report.file_bytes = scan.bytes;
    report.sample_lines = scan.sample;
    if (!context_.keep) unlink(path_.c_str());
  }

 private:
  const InstrumentContext& context_;
  std::string path_;
  std::unique_ptr<xtr::logger> logger_;
  std::unique_ptr<xtr::sink> sink_;
  std::thread pump_;
};

// One record at Every == 1 (each message), 64 (one in 64) or 0 (one per block, from the
// block's last result). The record's ticks field is the loop's own block timestamp,
// already read, so the cost shown is the library's call and its own timestamp read.
template <class Library, size_t Every>
class LogInstrument {
  static_assert(Every == 0 || (Every & (Every - 1)) == 0, "Every is 0 or a power of two");

 public:
  explicit LogInstrument(const InstrumentContext& context) : library_(context) {}
  static size_t expected_calls(const InstrumentContext& context) {
    return Every == 0 ? context.blocks : (context.messages + Every - 1) / Every;
  }
  void prepare() { library_.prepare(); }
  void arm() {}
  void block_begin(size_t, size_t, u64 tick) { block_tick_ = tick; }
  void message(size_t index, const lob::request& request, u64 word) {
    if constexpr (Every == 1) {
      emit(word, request);
    } else if constexpr (Every != 0) {
      if ((index & (Every - 1)) == 0) emit(word, request);
    }
  }
  void block_end(size_t, size_t, u64 last_word, const lob::request& last_request) {
    if constexpr (Every == 0) emit(last_word, last_request);
  }
  void finish(InstrumentReport& report) {
    library_.finish(report);
    report.logging = true;
    report.log_calls = calls_;
    report.lines_ok = report.file_records + report.dropped == calls_;
  }

 private:
  void emit(u64 word, const lob::request& request) {
    ++calls_;
    library_.log(word, request.price, request.qty, block_tick_);
  }
  Library library_;
  u64 calls_ = 0;
  u64 block_tick_ = 0;
};

// ------------------------------------------------------------------ the run

struct Shared {
  const replay_input* input = nullptr;
  const pass_result* pass = nullptr;
  // the timed window, handles patched in. Each run copies it onto huge pages
  // after building its engine.
  std::vector<lob::request> requests;
  u64 expected_checksum = 0;
  double ns_per_tick = 0;
};

struct RunResult {
  bool skipped = false;
  std::string skip_reason;
  bool ok = false;
  u64 checksum = 0;
  double ns_per_message = 0;
  double loop_seconds = 0;
  PctFull block_ns;
  size_t blocks = 0;
  InstrumentReport report;
};

using Engine = lob::rt_engine<rt16_replay_policy>;
static_assert(lob::staggered_levels(Engine::levels_per_book) == Engine::levels_per_book);

template <class Instrument>
RunResult run_instrumented(Shared& shared, const InstrumentContext& context) {
  RunResult result;
  if constexpr (requires { Instrument::expected_calls(context); }) {
    struct statvfs space;
    if (statvfs(context.directory.c_str(), &space) == 0) {
      const double free_bytes = (double)space.f_bavail * (double)space.f_frsize;
      const double needed = (double)Instrument::expected_calls(context) * 140.0;
      if (needed > 0.6 * free_bytes) {
        result.skipped = true;
        result.skip_reason = "needs up to " + std::to_string((u64)(needed / 1e6)) + " MB under " +
                             context.directory + ", free " + std::to_string((u64)(free_bytes / 1e6)) +
                             " MB; use limit= or another dir=";
        return result;
      }
    }
  }

  const replay_input& input = *shared.input;
  // The engine is built before the timed arrays, so that they cannot take the
  // reserved pool from under it.
  const huge_page_reading before_engine = read_huge_pages();
  Engine engine(1);
  const huge_page_reading with_engine = read_huge_pages();
  print_huge_pages(context.variant.c_str(), "with the engine built", with_engine);
  warn_unless_on_huge_pages(context.variant.c_str(), before_engine, with_engine, engine.table_bytes());
  const std::pmr::vector<lob::request> timed_requests(shared.requests.begin(), shared.requests.end(),
                                                      &lob::huge_page_resource());
  {
    // Untimed: apply everything before the window to build the book (as replay_bench).
    std::vector<lob::request> block;
    block.reserve(context.block);
    const auto ignore_fill = [](u32, u32, u32, u32, u32) {};
    const auto ignore_done = [](size_t, const lob::result&) {};
    for (size_t position = 0; position < input.window_begin;) {
      block.clear();
      while (block.size() < context.block && position < input.window_begin)
        block.push_back(patched_request(input.records[position++], shared.pass->handle_of));
      engine.process(std::span<const lob::request>(block), ignore_fill, ignore_done);
    }
  }

  const lob::request* requests = timed_requests.data();
  const size_t message_count = timed_requests.size();
  const size_t block_size = context.block;
  std::pmr::vector<u64> block_stamps(context.blocks + 1, 1, &lob::huge_page_resource());
  u64* const stamps = block_stamps.data();
  u64 results_hash = 0, fill_hash = 0, fill_count = 0, last_word = 0;
  const auto fill = [&](u32, u32 owner, u32 quantity, u32, u32) {
    hash_fill(fill_hash, owner, quantity);
    ++fill_count;
  };

  Instrument instrument(context);
  instrument.prepare();
  print_huge_pages(context.variant.c_str(), "with the engine and the timed arrays built",
                   read_huge_pages());
  warn_unless_array_on_huge_pages(context.variant.c_str(), "timed_requests", timed_requests.data(),
                                  timed_requests.size() * sizeof(lob::request));
  warn_unless_array_on_huge_pages(context.variant.c_str(), "block_stamps", block_stamps.data(),
                                  block_stamps.size() * sizeof(block_stamps[0]));
  std::this_thread::sleep_for(std::chrono::milliseconds(20));  // let the consumer settle

  _mm_lfence();
  instrument.arm();
  const u64 start_tick = __rdtsc();
  size_t block_index = 0;
  for (size_t first = 0; first < message_count; first += block_size) {
    const size_t count = std::min(block_size, message_count - first);
    const u64 tick = __rdtsc();
    stamps[block_index++] = tick;
    instrument.block_begin(first, count, tick);
    engine.process(std::span<const lob::request>(requests + first, count), fill,
                   [&](size_t offset, const lob::result& done_result) {
                     const size_t index = first + offset;
                     const u64 word = done_result.resting.value() |
                                      ((done_result.stale || done_result.rejected) ? flagged_result_bit : 0);
                     results_hash = (results_hash ^ word) * results_multiplier;
                     last_word = word;
                     instrument.message(index, requests[index], word);
                   });
    instrument.block_end(first, count, last_word, requests[first + count - 1]);
  }
  const u64 end_tick = __rdtsc();
  stamps[block_index] = end_tick;

  instrument.finish(result.report);

  result.checksum = checksum_of(results_hash, fill_hash, fill_count);
  result.ok = result.checksum == shared.expected_checksum && result.report.lines_ok;
  result.loop_seconds = (double)(end_tick - start_tick) * shared.ns_per_tick / 1e9;
  result.ns_per_message = (double)(end_tick - start_tick) * shared.ns_per_tick / (double)message_count;
  result.blocks = block_index;
  size_t full_blocks = message_count / block_size;
  if (full_blocks == 0) full_blocks = block_index;
  std::vector<u64> deltas(full_blocks);
  for (size_t index = 0; index < full_blocks; ++index) deltas[index] = stamps[index + 1] - stamps[index];
  result.block_ns = pct_full(deltas, shared.ns_per_tick);
  return result;
}

// ------------------------------------------------------------------ the variants

struct InstrumentVariant {
  const char* name;
  RunResult (*run)(Shared&, const InstrumentContext&);
};

template <class Instrument>
constexpr InstrumentVariant variant(const char* name) {
  return {name, &run_instrumented<Instrument>};
}

template <class Kind, size_t Every>
using TimestampInstrument = IntervalInstrument<Kind, Every, ArraySink>;

const std::vector<InstrumentVariant>& all_variants() {
  static const std::vector<InstrumentVariant> table = {
      variant<NoInstrument<0>>("none"),
      variant<NoInstrument<1>>("none_again"),
      variant<TimestampInstrument<PlainRdtsc, 1>>("ts_rdtsc_msg"),
      variant<TimestampInstrument<PlainRdtsc, 64>>("ts_rdtsc_n64"),
      variant<TimestampInstrument<PlainRdtsc, 0>>("ts_rdtsc_blk"),
      variant<TimestampInstrument<Rdtscp, 1>>("ts_rdtscp_msg"),
      variant<TimestampInstrument<Rdtscp, 64>>("ts_rdtscp_n64"),
      variant<TimestampInstrument<Rdtscp, 0>>("ts_rdtscp_blk"),
      variant<TimestampInstrument<FencedPair, 1>>("ts_fenced_msg"),
      variant<TimestampInstrument<FencedPair, 64>>("ts_fenced_n64"),
      variant<TimestampInstrument<FencedPair, 0>>("ts_fenced_blk"),
      variant<IntervalInstrument<PlainRdtsc, 1, HdrPlainSink>>("hdr_record_msg"),
      variant<IntervalInstrument<PlainRdtsc, 0, HdrPlainSink>>("hdr_record_blk"),
      variant<IntervalInstrument<PlainRdtsc, 1, HdrIntervalSink>>("hdr_interval_msg"),
      variant<IntervalInstrument<PlainRdtsc, 0, HdrIntervalSink>>("hdr_interval_blk"),
      variant<LogInstrument<QuillLibrary, 1>>("quill_msg"),
      variant<LogInstrument<QuillLibrary, 64>>("quill_n64"),
      variant<LogInstrument<QuillLibrary, 0>>("quill_blk"),
      variant<LogInstrument<XtrLibrary, 1>>("xtr_msg"),
      variant<LogInstrument<XtrLibrary, 64>>("xtr_n64"),
      variant<LogInstrument<XtrLibrary, 0>>("xtr_blk"),
  };
  return table;
}

// ------------------------------------------------------------------ the standalone timer costs

// Each kind back to back in a loop, the result added into a sum so the read stays.
// Example output line: "rdtsc  6.9 ns  27.7 ticks": 27.7 ticks of the TSC (which ticks
// at its own fixed rate, not the core clock) per iteration.
template <class Body>
void time_timer(const char* label, double ns_per_tick, FILE* csv, Body body) {
  constexpr size_t iterations = 20'000'000;
  constexpr int repeats = 5;
  std::vector<double> ticks_per_call;
  for (int repeat = 0; repeat < repeats; ++repeat) {
    u64 sum = 0;
    const u64 begin = __rdtsc();
    for (size_t iteration = 0; iteration < iterations; ++iteration) sum += body();
    const u64 end = __rdtsc();
    keep(sum);
    ticks_per_call.push_back((double)(end - begin) / (double)iterations);
  }
  std::sort(ticks_per_call.begin(), ticks_per_call.end());
  const double best = ticks_per_call.front();
  const double median = ticks_per_call[repeats / 2];
  printf("  %-28s min %6.2f ns %7.2f ticks | median %6.2f ns %7.2f ticks\n", label, best * ns_per_tick, best,
         median * ns_per_tick, median);
  if (csv) fprintf(csv, "%s,%.3f,%.3f,%.3f,%.3f\n", label, best * ns_per_tick, best, median * ns_per_tick, median);
}

void run_timer_costs(double ns_per_tick, const std::string& csv_name) {
  FILE* csv = nullptr;
  if (!csv_name.empty()) {
    csv = fopen((csv_name + ".timers.csv").c_str(), "a");
    if (csv && ftell(csv) == 0) fprintf(csv, "timer,min_ns,min_ticks,median_ns,median_ticks\n");
  }
  printf("timer cost, back to back, 5 x 20M calls (a tick is one TSC tick):\n");
  time_timer("empty loop", ns_per_tick, csv, [] { return u64{1}; });
  time_timer("rdtsc", ns_per_tick, csv, [] { return PlainRdtsc::start(); });
  time_timer("rdtscp", ns_per_tick, csv, [] { return Rdtscp::start(); });
  time_timer("lfence+rdtsc (start)", ns_per_tick, csv, [] { return FencedPair::start(); });
  time_timer("rdtscp+lfence (end)", ns_per_tick, csv, [] { return FencedPair::end(); });
  time_timer("fenced pair (start+end)", ns_per_tick, csv, [] { return FencedPair::end() - FencedPair::start(); });
  if (csv) fclose(csv);
}

// ------------------------------------------------------------------ options

struct Options {
  std::string prefix;
  std::string from_text = "00:00:00", to_text = "24:00:00";
  std::string csv_name, order_text, only_text;
  std::string directory = "/dev/shm";
  std::string timers = "1";
  size_t block = 32;
  size_t limit = 0;
  long pass = 0;
  long seed = 0;
  int core = 4;
  int ccore = 8;
  unsigned snapshot_ms = 100;
  int hdr_sig = 3;
  int64_t hdr_high = int64_t{1} << 30;
  bool show = false;
  bool keep = false;
  bool list = false;
};

std::vector<std::string> split_commas(const std::string& text) {
  std::vector<std::string> parts;
  for (size_t start = 0; start <= text.size();) {
    size_t comma = text.find(',', start);
    if (comma == std::string::npos) comma = text.size();
    if (comma > start) parts.push_back(text.substr(start, comma - start));
    start = comma + 1;
  }
  return parts;
}

}  // namespace

int main(int argc, char** argv) {
  Options options;
  for (int index = 1; index < argc; ++index) {
    const std::string argument = argv[index];
    const auto value_of = [&](const char* key) -> std::optional<std::string> {
      const std::string head = std::string(key) + "=";
      if (argument.rfind(head, 0) == 0) return argument.substr(head.size());
      return std::nullopt;
    };
    if (auto value = value_of("from")) options.from_text = *value;
    else if (auto value = value_of("to")) options.to_text = *value;
    else if (auto value = value_of("only")) options.only_text = *value;
    else if (auto value = value_of("order")) options.order_text = *value;
    else if (auto value = value_of("csv")) options.csv_name = *value;
    else if (auto value = value_of("dir")) options.directory = *value;
    else if (auto value = value_of("timers")) options.timers = *value;
    else if (auto value = value_of("block")) options.block = (size_t)atoll(value->c_str());
    else if (auto value = value_of("limit")) options.limit = (size_t)atoll(value->c_str());
    else if (auto value = value_of("pass")) options.pass = atol(value->c_str());
    else if (auto value = value_of("seed")) options.seed = atol(value->c_str());
    else if (auto value = value_of("core")) options.core = atoi(value->c_str());
    else if (auto value = value_of("ccore")) options.ccore = atoi(value->c_str());
    else if (auto value = value_of("snapshot_ms")) options.snapshot_ms = (unsigned)atoi(value->c_str());
    else if (auto value = value_of("hdr_sig")) options.hdr_sig = atoi(value->c_str());
    else if (auto value = value_of("hdr_high")) options.hdr_high = atoll(value->c_str());
    else if (auto value = value_of("show")) options.show = atoi(value->c_str()) != 0;
    else if (auto value = value_of("keep")) options.keep = atoi(value->c_str()) != 0;
    else if (auto value = value_of("list")) options.list = atoi(value->c_str()) != 0;
    else if (argument.find('=') == std::string::npos && options.prefix.empty()) options.prefix = argument;
    else {
      fprintf(stderr, "unknown argument '%s'\n", argument.c_str());
      return 2;
    }
  }
  const std::vector<InstrumentVariant>& table = all_variants();
  if (options.list) {
    for (const InstrumentVariant& entry : table) printf("%s\n", entry.name);
    return 0;
  }
  if (options.block == 0 || options.core == options.ccore) {
    fprintf(stderr, "block must be at least 1 and core and ccore must differ\n");
    return 2;
  }
  if (options.prefix.empty() && options.timers != "only") {
    fprintf(stderr,
            "usage: instrument_bench PREFIX [only=..|order=..] [from=HH:MM:SS] [to=HH:MM:SS] [limit=N] "
            "[block=32] [pass=N] [seed=N] [core=4] [ccore=8] [csv=FILE] [dir=/dev/shm] [show=1] [keep=1]\n"
            "       instrument_bench list=1 | timers=only\n");
    return 2;
  }
  pin_this_thread(options.core);

  // Calibrate the TSC as replay_bench does.
  const u64 tsc_start = __rdtsc();
  const double calibration_start = now_ns();
  while (now_ns() - calibration_start < 2e8) {
  }
  const double ns_per_tick = (now_ns() - calibration_start) / (double)(__rdtsc() - tsc_start);
  printf("instrument_bench: matcher core %d, consumer core %d, block %zu, ring %zu bytes, tsc %.3f GHz\n",
         options.core, options.ccore, options.block, ring_bytes, 1.0 / ns_per_tick);
  if (options.timers != "0") run_timer_costs(ns_per_tick, options.csv_name);
  if (options.timers == "only") return 0;
  fflush(stdout);

  // ---- load the window (replay_bench's loaders; the window search is the same as there)
  const meta_file meta = read_meta(options.prefix + ".meta.json");
  const mapped_file request_file = map_file(options.prefix + ".req");
  const mapped_file fills_file = map_file(options.prefix + ".fills");
  if (request_file.size < 32 || memcmp(request_file.bytes, "ESREQ001", 8) != 0 || fills_file.size < 16 ||
      memcmp(fills_file.bytes, "ESFIL001", 8) != 0) {
    fprintf(stderr, "%s.req or .fills is not an ES file\n", options.prefix.c_str());
    return 1;
  }
  replay_input input;
  input.count = *(const u64*)(request_file.bytes + 8);
  input.records = (const replay_record*)(request_file.bytes + 32);
  input.meta = &meta;
  const u64 aggressor_total = *(const u64*)(fills_file.bytes + 8);
  input.fills = (const u32*)(fills_file.bytes + 16);
  if (input.count != meta.requests || !fits_the_ladder(input, meta)) {
    fprintf(stderr, "meta does not match the request file (or it needs more than %u levels)\n",
            file_levels);
    return 1;
  }
  input.aggressor_at.assign(input.count, no_aggressor);
  {
    size_t word = 0;
    for (u64 entry = 0; entry < aggressor_total; ++entry) {
      input.aggressor_at[input.fills[word]] = (u32)word;
      word += 3 + 2 * (size_t)input.fills[word + 1];
    }
  }
  const u64 from_ns = meta.midnight_ns + parse_clock_seconds(options.from_text) * 1'000'000'000ull;
  const u64 to_ns = meta.midnight_ns + parse_clock_seconds(options.to_text) * 1'000'000'000ull;
  input.window_begin = input.window_end = input.count;
  {
    u64 running = 0;
    bool begun = false;
    for (size_t position = meta.first_non_snapshot; position < input.count; ++position) {
      running = std::max(running, input.records[position].ts_event);
      if (!begun && running >= from_ns) {
        input.window_begin = position;
        begun = true;
      }
      if (begun && running >= to_ns) {
        input.window_end = position;
        break;
      }
      input.window_end = position + 1;
    }
  }
  if (input.window_begin >= input.window_end) {
    fprintf(stderr, "the window %s..%s holds no requests\n", options.from_text.c_str(), options.to_text.c_str());
    return 1;
  }
  if (options.limit != 0 && input.window_end - input.window_begin > options.limit)
    input.window_end = input.window_begin + options.limit;
  const size_t message_count = input.window_end - input.window_begin;

  // ---- the reference pass: handles, and what every variant's checksum must equal
  const size_t day_count = input.count;
  input.count = input.window_end;  // nothing after the window is needed
  printf("reference pass over %zu requests (%zu warm-up, %zu timed) ...\n", input.count, input.window_begin,
         message_count);
  fflush(stdout);
  pass_result pass = untimed_pass<Engine>(input);
  input.count = day_count;
  if (pass.rejected != 0) printf("warning: the reference pass rejected %llu requests\n", (unsigned long long)pass.rejected);

  // ---- lock what the runs allocate
  const int lock_result = mlockall(MCL_FUTURE);
  const int lock_errno = errno;
  rlimit memlock{};
  getrlimit(RLIMIT_MEMLOCK, &memlock);
  printf("mlockall(MCL_FUTURE): %s (RLIMIT_MEMLOCK soft %s)\n",
         lock_result == 0 ? "ok" : (std::string("FAILED: ") + strerror(lock_errno)).c_str(),
         memlock.rlim_cur == RLIM_INFINITY ? "unlimited" : std::to_string(memlock.rlim_cur).c_str());

  Shared shared;
  shared.input = &input;
  shared.pass = &pass;
  shared.ns_per_tick = ns_per_tick;
  shared.requests.resize(message_count);
  u64 expected_results_hash = 0;
  for (size_t offset = 0; offset < message_count; ++offset) {
    shared.requests[offset] = patched_request(input.records[input.window_begin + offset], pass.handle_of);
    expected_results_hash = (expected_results_hash ^ pass.result_word[input.window_begin + offset]) * results_multiplier;
  }
  shared.expected_checksum =
      checksum_of(expected_results_hash, pass.window_fill_hash, pass.window_fill_count);
  printf("window %s..%s UTC: %zu timed messages, %llu fills, expected checksum %016llx\n", options.from_text.c_str(),
         options.to_text.c_str(), message_count, (unsigned long long)pass.window_fill_count,
         (unsigned long long)shared.expected_checksum);

  // ---- which variants, in which order
  std::vector<const InstrumentVariant*> sequence;
  const auto find_variant = [&](const std::string& name) -> const InstrumentVariant* {
    for (const InstrumentVariant& entry : table)
      if (name == entry.name) return &entry;
    fprintf(stderr, "unknown variant '%s' (instrument_bench list=1 shows them)\n", name.c_str());
    exit(2);
  };
  if (!options.order_text.empty() && options.order_text != "shuffle") {
    for (const std::string& name : split_commas(options.order_text)) sequence.push_back(find_variant(name));
  } else {
    if (!options.only_text.empty()) {
      for (const std::string& name : split_commas(options.only_text)) sequence.push_back(find_variant(name));
    } else {
      for (const InstrumentVariant& entry : table) sequence.push_back(&entry);
    }
    if (options.order_text == "shuffle") {
      std::mt19937_64 generator((u64)options.pass * 7919 + 1);
      std::shuffle(sequence.begin(), sequence.end(), generator);
    } else if (!sequence.empty()) {
      std::rotate(sequence.begin(), sequence.begin() + (size_t)options.pass % sequence.size(), sequence.end());
    }
  }

  FILE* csv = nullptr;
  if (!options.csv_name.empty()) {
    csv = fopen(options.csv_name.c_str(), "a");
    if (!csv) {
      perror("csv");
      return 1;
    }
    if (ftell(csv) == 0)
      fprintf(csv,
              "pass,seed,position,variant,block,messages,blocks,window,ns_per_msg,loop_s,blk_mean_ns,blk_p50_ns,"
              "blk_p99_ns,blk_p999_ns,blk_max_ns,log_calls,logged,dropped,file_records,recorded,hdr_failed,"
              "snapshots,checksum,ok,mlockall,ring_bytes\n");
  }

  InstrumentContext context;
  context.messages = message_count;
  context.block = options.block;
  context.blocks = (message_count + options.block - 1) / options.block;
  context.ccore = options.ccore;
  context.directory = options.directory;
  context.show = options.show;
  context.keep = options.keep;
  context.snapshot_ms = options.snapshot_ms;
  context.hdr_sig = options.hdr_sig;
  context.hdr_high = options.hdr_high;

  bool everything_ok = true;
  size_t position = 0;
  for (const InstrumentVariant* entry : sequence) {
    context.variant = entry->name;
    ++position;
    RunResult result = entry->run(shared, context);
    if (result.skipped) {
      printf("%-17s SKIPPED: %s\n", entry->name, result.skip_reason.c_str());
      continue;
    }
    const InstrumentReport& report = result.report;
    printf("%-17s %7.2f ns/msg | block ns: p50 %8.1f p99 %8.1f p99.9 %9.1f max %10.1f | ", entry->name,
           result.ns_per_message, result.block_ns.p50, result.block_ns.p99, result.block_ns.p999, result.block_ns.max);
    if (report.logging)
      printf("calls %llu logged %llu DROPPED %llu | file records %llu%s | ", (unsigned long long)report.log_calls,
             (unsigned long long)(report.log_calls - report.dropped), (unsigned long long)report.dropped,
             (unsigned long long)report.file_records, report.lines_ok ? "" : " LINES-MISMATCH");
    else if (report.recorded)
      printf("recorded %llu%s | ", (unsigned long long)report.recorded,
             report.failed ? (" (histogram could not take " + std::to_string(report.failed) + ")").c_str() : "");
    printf("checksum %016llx %s\n", (unsigned long long)result.checksum, result.ok ? "OK" : "MISMATCH");
    if (report.snapshots)
      printf("    hdr snapshots %llu, recorded intervals p50 %llu p99 %llu max %llu ticks\n",
             (unsigned long long)report.snapshots, (unsigned long long)report.hdr_p50_ticks,
             (unsigned long long)report.hdr_p99_ticks, (unsigned long long)report.hdr_max_ticks);
    if (report.logging) {
      printf("    %s; file %llu bytes (%llu warm-up records)\n", report.library_note.c_str(),
             (unsigned long long)report.file_bytes, (unsigned long long)report.warm_records);
      if (options.show)
        for (const std::string& line : report.sample_lines) printf("    | %s", line.c_str());
    }
    if (!result.ok) everything_ok = false;
    if (csv) {
      fprintf(csv, "%ld,%ld,%zu,%s,%zu,%zu,%zu,%s-%s,%.3f,%.4f,%.2f,%.2f,%.2f,%.2f,%.2f,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%016llx,%d,%d,%zu\n",
              options.pass, options.seed, position, entry->name, options.block, message_count, result.blocks,
              options.from_text.c_str(), options.to_text.c_str(), result.ns_per_message, result.loop_seconds,
              result.block_ns.mean, result.block_ns.p50, result.block_ns.p99, result.block_ns.p999, result.block_ns.max,
              (unsigned long long)report.log_calls, (unsigned long long)(report.log_calls - report.dropped),
              (unsigned long long)report.dropped, (unsigned long long)report.file_records,
              (unsigned long long)report.recorded, (unsigned long long)report.failed,
              (unsigned long long)report.snapshots, (unsigned long long)result.checksum, (int)result.ok,
              lock_result == 0, ring_bytes);
      fflush(csv);
    }
    fflush(stdout);
  }
  if (csv) fclose(csv);
  printf("%s\n", everything_ok ? "ALL OK" : "MISMATCH");
  return everything_ok ? 0 : 1;
}
