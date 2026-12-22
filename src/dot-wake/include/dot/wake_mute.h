#pragma once
#include <fcntl.h>
#include <linux/input.h>
#include <cstdio>
#include <cstring>
#include <sys/ioctl.h>
#include <unistd.h>

enum WakeMuteState {
  WAKE_MUTE_UNMUTED = 0,
  WAKE_MUTE_MUTED = 1,
  WAKE_MUTE_UNKNOWN = 2,
};

struct WakeMuteHandle {
  int fd = -1;
  bool has_hw_switch = false;
};

inline WakeMuteHandle wake_mute_open_handle() {
  WakeMuteHandle h;
  for (int i = 0; i < 32; ++i) {
    char path[32];
    std::snprintf(path, sizeof(path), "/dev/input/event%d", i);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) continue;
    char name[80] = {};
    unsigned long bits[(KEY_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {};
    if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) >= 0 && !std::strcmp(name, "gpio-keys-filter") &&
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(bits)), bits) >= 0 &&
        (bits[KEY_MUTE / (8 * sizeof(long))] & (1UL << (KEY_MUTE % (8 * sizeof(long)))))) {
      h.fd = fd;
      h.has_hw_switch = true;
      return h;
    }
    close(fd);
  }
  /* Yandex Station Mini 1 (YNDX-0004) has no physical gpio-keys-filter switch;
   * report has_hw_switch=false instead of masking errors via /dev/null. */
  return h;
}

inline WakeMuteState wake_mute_query(const WakeMuteHandle &h) {
  if (!h.has_hw_switch || h.fd < 0) return WAKE_MUTE_UNKNOWN;
  unsigned long bits[(KEY_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {};
  if (ioctl(h.fd, EVIOCGKEY(sizeof(bits)), bits) < 0) return WAKE_MUTE_UNKNOWN;
  bool muted = (bits[KEY_MUTE / (8 * sizeof(long))] & (1UL << (KEY_MUTE % (8 * sizeof(long))))) != 0;
  return muted ? WAKE_MUTE_MUTED : WAKE_MUTE_UNMUTED;
}

inline bool wake_unmuted(const WakeMuteHandle &h) {
  return wake_mute_query(h) != WAKE_MUTE_MUTED;
}

inline void wake_mute_close(WakeMuteHandle &h) {
  if (h.fd >= 0) {
    close(h.fd);
    h.fd = -1;
  }
  h.has_hw_switch = false;
}
