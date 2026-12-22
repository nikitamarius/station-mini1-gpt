#pragma once
// Bounded diagnostic logger with monotonic + wall-clock timestamps (never logs speech text or secrets).
#include <cstdio>
#include <ctime>
#include <sys/stat.h>

namespace dotlog {

inline long long monotonic_ms() {
  struct timespec ts{};
  if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
    return static_cast<long long>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
  }
  return 0;
}

inline void append_bounded(const char *path, size_t max_bytes, const char *msg) {
  struct stat st{};
  if (stat(path, &st) == 0 && static_cast<size_t>(st.st_size) >= max_bytes) {
    char bak[256];
    std::snprintf(bak, sizeof(bak), "%s.1", path);
    std::rename(path, bak);
  }
  FILE *f = std::fopen(path, "a");
  if (!f) return;
  std::time_t now = std::time(nullptr);
  char tbuf[32] = {};
  struct tm tm_buf{};
  localtime_r(&now, &tm_buf);
  std::strftime(tbuf, sizeof(tbuf), "%H:%M:%S", &tm_buf);
  std::fprintf(f, "[%s +%lldms] %s\n", tbuf, monotonic_ms(), msg);
  std::fclose(f);
}

}  // namespace dotlog
