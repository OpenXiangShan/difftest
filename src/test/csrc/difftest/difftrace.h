#ifndef __DIFFTRACE_H__
#define __DIFFTRACE_H__

#include "common.h"
#include <limits.h>
#ifdef CONFIG_DIFFTEST_IOTRACE
#include "difftest-iotrace.h"
#endif // CONFIG_DIFFTEST_IOTRACE
#ifdef CONFIG_IOTRACE_ZSTD
#include "input.h"
#include <fstream>
#include <iostream>
#include <vector>
#include <zstd.h>
#endif // CONFIG_IOTRACE_ZSTD

#ifdef CONFIG_IOTRACE_ZSTD
class DiffTraceZstd {
public:
  size_t trace_load_len = 0;
  bool need_load_new_file = true;

  ~DiffTraceZstd() {
    ZSTD_freeCCtx(trace_cctx);
  }

  bool diff_zstd_next(const char *file_name, bool is_read);

  bool diff_IOtrace_dump(const char *str, uint64_t len);

  void diff_IOtrace_load(void *buffer, size_t entries, size_t entry_size);

private:
  std::unique_ptr<InputReader> reader;
  ZSTD_CCtx *trace_cctx = NULL;
  std::fstream io_trace_file;
};
#endif // CONFIG_IOTRACE_ZSTD

template <typename T> class DiffTrace {
public:
  char trace_name[PATH_MAX];
  bool is_read;
#ifdef CONFIG_IOTRACE_ZSTD
  DiffTraceZstd *trace_zstd = NULL;
  static constexpr const char *suffix = ".zstd";
#else
  static constexpr const char *suffix = ".bin";
#endif // CONFIG_IOTRACE_ZSTD

  DiffTrace(const char *trace_name, bool is_read, uint64_t buffer_size = 1024 * 1024, uint64_t first_file = 0);
  ~DiffTrace() {
    if (!is_read) {
      trace_file_next();
    }
    if (buffer) {
      free(buffer);
    }
#ifdef CONFIG_IOTRACE_ZSTD
    delete trace_zstd;
#endif // CONFIG_IOTRACE_ZSTD
  }
  bool append(const T *trace);
  bool flush() {
    return is_read ? false : trace_file_next();
  }
  // A bounded replay needs to handle missing input before it exits.
  bool try_read_next(T *trace);
  bool read_next(T *trace) {
    if (!try_read_next(trace))
      exit(0);
    return false;
  }
  void next_file_name(char *file_name);

private:
  uint64_t buffer_size;
  uint64_t buffer_count = 0;
  uint64_t file_index;
  T *buffer = nullptr;

  bool trace_file_next();
};

#endif
