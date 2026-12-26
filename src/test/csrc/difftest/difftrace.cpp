#include "difftrace.h"
#ifdef CONFIG_IOTRACE_ZSTD
#include "compress.h"
#endif
#include "reftrace/refdrive_trace.h"
#include <limits.h>
#include <stdexcept>
#include <sys/stat.h>
#include <sys/types.h>

template <typename T>
DiffTrace<T>::DiffTrace(const char *_trace_name, bool is_read, uint64_t _buffer_size, uint64_t first_file)
    : is_read(is_read), buffer_size(_buffer_size), file_index(first_file) {
  if (!is_read) {
    buffer = (T *)calloc(buffer_size, sizeof(T));
  }
  if (strlen(_trace_name) >= sizeof(trace_name)) {
    printf("Length of trace_name %s exceeds the path limit.\n", _trace_name);
    printf("Please use a shorter name.\n");
    exit(0);
  }
  strcpy(trace_name, _trace_name);
#ifdef CONFIG_IOTRACE_ZSTD
  trace_zstd = new DiffTraceZstd();
  // Decode whole records in batches close to the zstd output block size.
  if (is_read)
    buffer_size = (ZSTD_DStreamOutSize() + sizeof(T) - 1) / sizeof(T);
#endif
}

template <typename T> bool DiffTrace<T>::append(const T *trace) {
  memcpy(buffer + buffer_count, trace, sizeof(T));
  buffer_count++;
  if (buffer_count == buffer_size) {
    return trace_file_next();
  }
  return 0;
}

template <typename T> bool DiffTrace<T>::try_read_next(T *trace) {
#ifndef CONFIG_IOTRACE_ZSTD
  if (!buffer || buffer_count == buffer_size) {
#else
  while (!buffer || trace_zstd->trace_load_len == buffer_count) {
#endif // CONFIG_IOTRACE_ZSTD
    if (trace_file_next())
      return false;
  }
  memcpy(trace, buffer + buffer_count, sizeof(T));
  buffer_count++;
  return true;
}

template <typename T> void DiffTrace<T>::next_file_name(char *file_name) {
  // Multi-core EMU interleaves the per-core traces in a single directory.
  static uint64_t shared_index = 0;
  auto &trace_index = NUM_CORES > 1 ? shared_index : file_index;
  memset(file_name, 0, PATH_MAX);
  char dirname[PATH_MAX];
  int ret = 0;
  if (strchr(trace_name, '/')) {
    ret = snprintf(dirname, sizeof(dirname), "%s", trace_name);
  } else {
    char *noop_home = getenv("NOOP_HOME");
    ret = snprintf(dirname, sizeof(dirname), "%s/%s", noop_home, trace_name);
  }
  if (ret < 0 || ret >= (int)sizeof(dirname)) {
    printf("Directory name is too long: %s\n", trace_name);
    exit(0);
  }
  mkdir(dirname, 0755);
  ret = snprintf(file_name, PATH_MAX, "%s/%lu%s", dirname, trace_index, suffix);
  if (ret < 0 || ret >= PATH_MAX) {
    printf("File name is too long: %s/%lu%s\n", dirname, trace_index, suffix);
    exit(0);
  }
  trace_index++;
}

template <typename T> bool DiffTrace<T>::trace_file_next() {
  if (!is_read && !buffer_count)
    return false;
  static char *filename = (char *)malloc(PATH_MAX);
#ifdef CONFIG_IOTRACE_ZSTD
  if (trace_zstd->need_load_new_file == true && is_read) {
    next_file_name(filename);
    if (!trace_zstd->diff_zstd_next(filename, is_read))
      return true;
    trace_zstd->need_load_new_file = false;
    Info("Loading traces from %s ...\n", filename);
  } else if (!is_read) {
    next_file_name(filename);
    if (!trace_zstd->diff_zstd_next(filename, is_read)) {
      buffer_count = 0;
      return true;
    }
  }
#else
  next_file_name(filename);
  static FILE *file = nullptr;
  if (file) {
    fclose(file);
  }
#endif

  if (is_read) {
#ifndef CONFIG_IOTRACE_ZSTD
    FILE *file = fopen(filename, "rb");
    if (!file) {
      printf("File %s not found.\n", filename);
      return true;
    }
    // check the number of traces
    fseek(file, 0, SEEK_END);
    const long file_size = ftell(file);
    if (file_size <= 0 || file_size % static_cast<long>(sizeof(T)) != 0) {
      fclose(file);
      throw std::runtime_error("Incomplete raw trace read");
    }
    free(buffer);
    buffer_size = file_size / sizeof(T);
    buffer = (T *)calloc(buffer_size, sizeof(T));
    // read the binary file
    fseek(file, 0, SEEK_SET);
    uint64_t read_bytes = fread(buffer, sizeof(T), buffer_size, file);
    fclose(file);
    if (read_bytes != buffer_size)
      throw std::runtime_error("Incomplete raw trace read");
    Info("Loading %lu traces from %s ...\n", buffer_size, filename);
#else
    if (!buffer) {
      buffer = (T *)calloc(buffer_size, sizeof(T));
    }
    trace_zstd->diff_IOtrace_load(buffer, buffer_size, sizeof(T));
#endif // CONFIG_IOTRACE_ZSTD
  } else if (buffer_count > 0) {
    Info("Writing %lu traces to %s ...\n", buffer_count, filename);
#ifndef CONFIG_IOTRACE_ZSTD
    FILE *file = fopen(filename, "wb");
    bool err = !file || fwrite(buffer, sizeof(T), buffer_count, file) != buffer_count;
    if (file && fclose(file) != 0)
      err = true;
#else
    bool err = trace_zstd->diff_IOtrace_dump((char *)buffer, sizeof(T) * buffer_count);
#endif
    buffer_count = 0;
    return err;
  }
  buffer_count = 0;
  return false;
}

template class DiffTrace<DiffTestState>;
template class DiffTrace<RefDriveTraceEntry>;

#ifdef CONFIG_IOTRACE_ZSTD
bool DiffTraceZstd::diff_zstd_next(const char *file_name, bool is_read) {
  if (io_trace_file.is_open()) {
    io_trace_file.close();
  }
  if (is_read) {
    try {
      reader = open_input(file_name);
    } catch (const std::runtime_error &) {
      printf("Run %s not find,No more trace files.End simulation\n", file_name);
      return false;
    }
    reader = wrap_decompressor(std::move(reader), CompressionKind::Zstd);
  } else {
    io_trace_file.clear();
    io_trace_file.open(file_name, std::ios::binary | std::ios::out | std::ios::trunc);
    return io_trace_file.is_open();
  }
  return true;
}

bool DiffTraceZstd::diff_IOtrace_dump(const char *str, uint64_t len) {
  static const size_t cLevel = 1; // compression level

  std::vector<char> outputBuffer(ZSTD_compressBound(len));
  trace_cctx = ZSTD_createCCtx();
  if (!trace_cctx) {
    io_trace_file.close();
    return true;
  }

  size_t compressedSize = ZSTD_compressCCtx(trace_cctx, outputBuffer.data(), outputBuffer.size(), str, len, cLevel);
  ZSTD_freeCCtx(trace_cctx);
  trace_cctx = NULL;
  if (ZSTD_isError(compressedSize)) {
    std::cerr << "Zstd Compress error: " << ZSTD_getErrorName(compressedSize) << std::endl;
    io_trace_file.close();
    return true;
  }

  io_trace_file.write(outputBuffer.data(), compressedSize);
  bool err = !io_trace_file.good();
  io_trace_file.close();
  if (io_trace_file.fail())
    err = true;
  return err;
}

void DiffTraceZstd::diff_IOtrace_load(void *buffer, size_t entries, size_t entry_size) {
  // read_all joins short reads and drains consecutive frames into this batch.
  const auto bytes = reader->read_all(buffer, entries * entry_size);
  if (bytes % entry_size)
    throw std::runtime_error("Incomplete zstd trace record");
  trace_load_len = bytes / entry_size;
  need_load_new_file = trace_load_len < entries;
}
#endif // CONFIG_IOTRACE_ZSTD

#ifdef CONFIG_DIFFTEST_IOTRACE
template class DiffTrace<DiffTestIOTrace>;
#endif // CONFIG_DIFFTEST_IOTRACE
