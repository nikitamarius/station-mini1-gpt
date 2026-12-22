// Hybrid In-call local voice command controller for Yandex Station Mini 1.
// Runs in place of dot-stop-detector (receives 16kHz s16le PCM on stdin from
// alisa-standalone during BOTH ChatGPT Voice and OpenAI Dot calls).
//
// Two parallel engines:
//   1. Fast-path TFLite KWS (stop.tflite via dot-stop-detector.tflite-only):
//      loads in ~90ms, streams every 10ms frame continuously, catches Russian
//      "стоп" and English "stop" in ~200ms from the very first second of a call
//      (even during the ~11s Sherpa init or while Sherpa is busy decoding!).
//   2. Full Russian Sherpa-ONNX ASR (vosk-small-ru):
//      loads asynchronously in background, handles exact & relative volume,
//      handoff ("позови клавдия" / "переключи на чат"), and Russian stop
//      synonyms ("хватит", "отбой", "выключись", "закончи разговор", "стоп").
//
// In live stdin mode, exits immediately (_exit(0)) on stop/EOF/SIGTERM so
// alisa-standalone never blocks on Sherpa teardown and turns off the LED ring instantly.
#include <dot/diag_log.h>
#include <dot/ru_match.h>
#include <sherpa-onnx/c-api/c-api.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

static void diag_log(const char *msg) {
  dotlog::append_bounded("/tmp/incall-cmd.log", 65536, msg);
}

static void spawn_detached(const std::string &cmd) {
  pid_t p = fork();
  if (p == 0) {
    setsid();
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      dup2(devnull, 0);
      dup2(devnull, 1);
      dup2(devnull, 2);
      if (devnull > 2) close(devnull);
    }
    execl("/bin/sh", "sh", "-c", cmd.c_str(), static_cast<char *>(nullptr));
    _exit(127);
  }
}

// Instantly extinguish the top LED ring (<100ms) and suppress trailing 125ms heartbeat
// frames from indicator.sh while WebRTC / Dot closes. Note: Mini 1 led_util does NOT
// clear /dev/i2c-0 LED registers on SIGTERM, so we must flush 1 black frame (unmute.led).
static void silence_led_immediately() {
  int fd = open("/tmp/alisa-standalone/led.muted", O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd >= 0) close(fd);
  DIR *dir = opendir("/proc");
  if (dir) {
    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
      if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
      char path[64];
      std::snprintf(path, sizeof(path), "/proc/%.16s/comm", ent->d_name);
      FILE *f = std::fopen(path, "r");
      if (!f) continue;
      char comm[32] = {};
      bool match = (std::fgets(comm, sizeof(comm), f) != nullptr) &&
                   (std::strncmp(comm, "led_util", 8) == 0) &&
                   (comm[8] == '\n' || comm[8] == '\0');
      std::fclose(f);
      if (match) {
        pid_t p = static_cast<pid_t>(std::atoi(ent->d_name));
        if (p > 1) kill(p, SIGTERM);
      }
    }
    closedir(dir);
  }
  // Flush 1 all-black frame (000000 x6) to Mini 1 I2C LED controller via stock unmute.led
  spawn_detached(
      "sleep 0.03; "
      "LD_LIBRARY_PATH=/system/vendor/quasar/libs /system/vendor/quasar/led_util "
      "/system/vendor/quasar/ledpatterns/unmute.led >/dev/null 2>&1 & p=$!; "
      "sleep 0.09; kill -TERM \"$p\" 2>/dev/null || true; "
      "sleep 0.04; kill -KILL \"$p\" 2>/dev/null || true");
}

struct SherpaAPI {
  const SherpaOnnxOnlineRecognizer *(*create_rec)(const SherpaOnnxOnlineRecognizerConfig *) = nullptr;
  void (*destroy_rec)(const SherpaOnnxOnlineRecognizer *) = nullptr;
  const SherpaOnnxOnlineStream *(*create_stream)(const SherpaOnnxOnlineRecognizer *) = nullptr;
  void (*destroy_stream)(const SherpaOnnxOnlineStream *) = nullptr;
  void (*accept_wave)(const SherpaOnnxOnlineStream *, int32_t, const float *, int32_t) = nullptr;
  void (*input_finished)(const SherpaOnnxOnlineStream *) = nullptr;
  int32_t (*is_ready)(const SherpaOnnxOnlineRecognizer *, const SherpaOnnxOnlineStream *) = nullptr;
  void (*decode)(const SherpaOnnxOnlineRecognizer *, const SherpaOnnxOnlineStream *) = nullptr;
  const SherpaOnnxOnlineRecognizerResult *(*get_result)(const SherpaOnnxOnlineRecognizer *, const SherpaOnnxOnlineStream *) = nullptr;
  void (*destroy_result)(const SherpaOnnxOnlineRecognizerResult *) = nullptr;

  bool load(const std::string &rt_dir) {
    std::string ort = rt_dir + "/libonnxruntime.so";
    std::string capi = rt_dir + "/libsherpa-onnx-c-api.so";
    if (!dlopen(ort.c_str(), RTLD_NOW | RTLD_GLOBAL)) return false;
    void *lib = dlopen(capi.c_str(), RTLD_NOW | RTLD_GLOBAL);
    if (!lib) return false;
    create_rec = reinterpret_cast<decltype(create_rec)>(dlsym(lib, "SherpaOnnxCreateOnlineRecognizer"));
    destroy_rec = reinterpret_cast<decltype(destroy_rec)>(dlsym(lib, "SherpaOnnxDestroyOnlineRecognizer"));
    create_stream = reinterpret_cast<decltype(create_stream)>(dlsym(lib, "SherpaOnnxCreateOnlineStream"));
    destroy_stream = reinterpret_cast<decltype(destroy_stream)>(dlsym(lib, "SherpaOnnxDestroyOnlineStream"));
    accept_wave = reinterpret_cast<decltype(accept_wave)>(dlsym(lib, "SherpaOnnxOnlineStreamAcceptWaveform"));
    input_finished = reinterpret_cast<decltype(input_finished)>(dlsym(lib, "SherpaOnnxOnlineStreamInputFinished"));
    is_ready = reinterpret_cast<decltype(is_ready)>(dlsym(lib, "SherpaOnnxIsOnlineStreamReady"));
    decode = reinterpret_cast<decltype(decode)>(dlsym(lib, "SherpaOnnxDecodeOnlineStream"));
    get_result = reinterpret_cast<decltype(get_result)>(dlsym(lib, "SherpaOnnxGetOnlineStreamResult"));
    destroy_result = reinterpret_cast<decltype(destroy_result)>(dlsym(lib, "SherpaOnnxDestroyOnlineRecognizerResult"));
    return create_rec && destroy_rec && create_stream && destroy_stream &&
           accept_wave && input_finished && is_ready && decode && get_result && destroy_result;
  }
};

struct Utterance {
  std::vector<int16_t> pcm;
  int max_rms = 0;
  int elapsed_ms = 0;
};

static const SherpaOnnxOnlineRecognizer *load_sherpa_recognizer(SherpaAPI &api, std::string &used_rt) {
  const char *env_rt = std::getenv("DOT_SHERPA_RUNTIME");
  std::vector<std::string> candidates;
  if (env_rt && env_rt[0]) candidates.emplace_back(env_rt);
  candidates.emplace_back("/tmp/sherpa-rt");
  candidates.emplace_back("/tmp/dot-wake-rt");

  bool loaded = false;
  for (const auto &dir : candidates) {
    if (api.load(dir)) {
      used_rt = dir;
      loaded = true;
      break;
    }
  }
  if (!loaded) return nullptr;

  SherpaOnnxOnlineRecognizerConfig c{};
  c.feat_config.sample_rate = 16000;
  c.feat_config.feature_dim = 80;
  c.model_config.transducer.encoder = "/data/opt/dot-wake/ru/encoder.int4.onnx";
  c.model_config.transducer.decoder = "/data/opt/dot-wake/ru/decoder.onnx";
  c.model_config.transducer.joiner = "/data/opt/dot-wake/ru/joiner.int8.onnx";
  c.model_config.tokens = "/data/opt/dot-wake/ru/tokens.txt";
  c.model_config.num_threads = 2;
  c.model_config.provider = "cpu";
  c.model_config.model_type = "zipformer2";
  c.decoding_method = "greedy_search";
  c.max_active_paths = 1;
  c.enable_endpoint = 0;
  return api.create_rec(&c);
}

static volatile sig_atomic_t g_term_requested = 0;
static void term_handler(int) { g_term_requested = 1; }

// Read exactly `count` int16_t samples from fd using poll() so interactive mode
// wakes up within <=100ms when stop_emitted or SIGTERM fires (never hangs in fread).
static bool read_pcm_interactive(int fd, int16_t *dst, size_t count, const std::atomic<bool> &stop_flag) {
  size_t need = count * sizeof(int16_t);
  size_t got = 0;
  unsigned char *buf = reinterpret_cast<unsigned char *>(dst);
  while (got < need) {
    if (stop_flag.load() || g_term_requested) return false;
    pollfd pfd{fd, POLLIN, 0};
    int r = poll(&pfd, 1, 100);
    if (r < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (r == 0) continue;
    if (pfd.revents & (POLLERR | POLLNVAL)) return false;
    ssize_t n = read(fd, buf + got, need - got);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      return false;
    }
    got += static_cast<size_t>(n);
  }
  return true;
}

static void set_incall_state(const char *state) {
  FILE *f = std::fopen("/tmp/alisa-standalone/incall.state.tmp", "w");
  if (!f) return;
  std::fprintf(f, "%s %d\n", state, static_cast<int>(getpid()));
  std::fclose(f);
  std::rename("/tmp/alisa-standalone/incall.state.tmp", "/tmp/alisa-standalone/incall.state");
}

// Fast-path TFLite streaming "stop"/"стоп" co-process (~90ms load, ~2MB RAM, <2% CPU).
struct TfliteStopHelper {
  pid_t pid = -1;
  int write_fd = -1;
  int read_fd = -1;
  std::thread watcher;
  std::atomic<long long> feed_ok{0};
  std::atomic<long long> feed_err{0};

  bool start(const char *model_path, bool is_stdin, bool dry_run,
             std::atomic<long long> &samples_read,
             std::atomic<bool> &stop_claimed,
             std::atomic<bool> &stop_emitted,
             std::mutex &q_mtx,
             std::condition_variable &q_cv) {
    const char *bin = "/data/opt/dot-connect-stop/dot-stop-detector.tflite-only";
    const char *loader = "/data/opt/dot-connect-stop/runtime/ld-linux-armhf.so.3";
    if (access(bin, X_OK) != 0 || access(loader, X_OK) != 0 || access(model_path, R_OK) != 0) {
      return false;
    }
    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    if (pipe(in_pipe) != 0) return false;
    if (pipe(out_pipe) != 0) {
      close(in_pipe[0]);
      close(in_pipe[1]);
      return false;
    }
    pid_t p = fork();
    if (p < 0) {
      close(in_pipe[0]); close(in_pipe[1]);
      close(out_pipe[0]); close(out_pipe[1]);
      return false;
    }
    if (p == 0) {
      dup2(in_pipe[0], 0);
      dup2(out_pipe[1], 1);
      int devnull = open("/dev/null", O_WRONLY);
      if (devnull >= 0) {
        dup2(devnull, 2);
        if (devnull > 2) close(devnull);
      }
      close(in_pipe[0]); close(in_pipe[1]);
      close(out_pipe[0]); close(out_pipe[1]);
      setenv("ALISA_STOP_DIR", "/data/opt/dot-connect-stop", 1);
      execl(loader, "ld-linux-armhf.so.3",
            "--library-path", "/data/opt/dot-connect-stop/runtime",
            bin, model_path, "-", static_cast<char *>(nullptr));
      _exit(127);
    }
    close(in_pipe[0]);
    close(out_pipe[1]);
    pid = p;
    write_fd = in_pipe[1];
    read_fd = out_pipe[0];

    if (is_stdin) {
      int fl = fcntl(write_fd, F_GETFL, 0);
      if (fl >= 0) fcntl(write_fd, F_SETFL, fl | O_NONBLOCK);
    }

    watcher = std::thread([this, is_stdin, dry_run, &samples_read, &stop_claimed, &stop_emitted, &q_mtx, &q_cv]() {
      std::string line;
      char c = 0;
      bool saw_ready = false;
      while (read(read_fd, &c, 1) == 1) {
        if (c == '\r') continue;
        if (c != '\n') {
          if (line.size() < 64) line.push_back(c);
          continue;
        }
        if (line == "ready") {
          saw_ready = true;
          if (!dry_run) diag_log("tflite-ready");
        } else if (line == "stop") {
          long long ms = samples_read.load() / 16;
          if (!is_stdin || ms >= 700) {
            if (dry_run) {
              std::printf("DRY CMD stop (tflite fast-path elapsed=%lldms)\n", ms);
              std::fflush(stdout);
            } else if (!stop_claimed.exchange(true)) {
              // Silence LED ring & emit "stop\n" via unbuffered write(1) BEFORE signaling main() to _exit(0)!
              silence_led_immediately();
              ssize_t wr = write(1, "stop\n", 5);
              (void)wr;
              char logbuf[96];
              std::snprintf(logbuf, sizeof(logbuf), "CMD stop (tflite fast-path elapsed=%lldms)", ms);
              diag_log(logbuf);
              {
                std::lock_guard<std::mutex> lk(q_mtx);
                stop_emitted.store(true);
              }
              q_cv.notify_all();
            }
          }
        }
        line.clear();
      }
      if (!dry_run && !stop_emitted.load()) {
        char ebuf[128];
        std::snprintf(ebuf, sizeof(ebuf), "tflite-eof ready=%d ok=%lld err=%lld",
                      saw_ready ? 1 : 0,
                      static_cast<long long>(feed_ok.load()),
                      static_cast<long long>(feed_err.load()));
        diag_log(ebuf);
      }
    });
    return true;
  }

  void feed(const int16_t *pcm, size_t count) {
    if (write_fd < 0 || count == 0) return;
    const unsigned char *buf = reinterpret_cast<const unsigned char *>(pcm);
    size_t bytes = count * sizeof(int16_t);
    ssize_t n = write(write_fd, buf, bytes);
    if (n == static_cast<ssize_t>(bytes)) {
      feed_ok.fetch_add(1);
    } else {
      feed_err.fetch_add(1);
      if (n < 0 && errno == EPIPE) {
        close(write_fd);
        write_fd = -1;
      }
    }
  }

  void finish_and_join() {
    if (write_fd >= 0) {
      close(write_fd);
      write_fd = -1;
    }
    if (watcher.joinable()) watcher.join();
    if (read_fd >= 0) {
      close(read_fd);
      read_fd = -1;
    }
    pid = -1;
  }

  void kill_now() {
    if (pid > 0) {
      kill(pid, SIGKILL);
      pid = -1;
    }
  }
};

int main(int argc, char **argv) {
  std::signal(SIGCHLD, SIG_IGN);
  std::signal(SIGPIPE, SIG_IGN);
  std::signal(SIGTERM, term_handler);
  std::signal(SIGINT, term_handler);

  bool dry_run = false;
  const char *dry_env = std::getenv("DOT_INCALL_DRY_RUN");
  if (dry_env && std::strcmp(dry_env, "1") == 0) dry_run = true;

  std::vector<const char *> pos_args;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--dry-run") == 0) {
      dry_run = true;
    } else {
      pos_args.push_back(argv[i]);
    }
  }

  const char *model_path = (pos_args.size() >= 1) ? pos_args[0] : "/data/opt/dot-connect-stop/stop.tflite";
  const char *input_path = (pos_args.size() >= 2) ? pos_args[1] : "-";
  bool is_stdin = (std::strcmp(input_path, "-") == 0);
  FILE *file = is_stdin ? stdin : std::fopen(input_path, "rb");
  if (!file) return 2;

  // Announce process readiness to alisa-standalone immediately so call setup never stalls
  if (is_stdin && !dry_run) {
    std::puts("ready");
    std::fflush(stdout);
  }

  std::mutex q_mtx;
  std::condition_variable q_cv;
  std::deque<Utterance> queue;
  std::atomic<bool> done{false};
  std::atomic<bool> stop_claimed{false};
  std::atomic<bool> stop_emitted{false};
  std::atomic<bool> rec_ready{false};
  std::atomic<bool> rec_failed{false};
  std::atomic<long long> dropped_utts{0};
  std::atomic<long long> samples_read{0};

  // Start instant TFLite "stop"/"стоп" fast-path (~10ms load, active from t=0!)
  TfliteStopHelper tflite;
  bool tflite_ok = false;
  if (is_stdin) {
    tflite_ok = tflite.start(model_path, is_stdin, dry_run, samples_read, stop_claimed, stop_emitted, q_mtx, q_cv);
  }

  if (!dry_run) {
    diag_log(tflite_ok ? "incall-started (tflite+sherpa hybrid)" : "incall-started (sherpa only)");
    set_incall_state(tflite_ok ? "stop-ready" : "loading");
  }

  // In file/dry-run mode, load recognizer synchronously before reading PCM so
  // deterministic file tests never miss the beginning of the recording.
  SherpaAPI api;
  const SherpaOnnxOnlineRecognizer *sync_rec = nullptr;
  if (!is_stdin) {
    auto lt0 = std::chrono::steady_clock::now();
    std::string used_rt;
    sync_rec = load_sherpa_recognizer(api, used_rt);
    auto lms = std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - lt0)
                   .count();
    if (!sync_rec) {
      if (!dry_run) diag_log("incall-error sherpa runtime unavailable");
      std::fprintf(stderr, "incall-error: sherpa runtime unavailable\n");
      std::fclose(file);
      return 3;
    }
    rec_ready.store(true);
    if (dry_run) {
      std::printf("READY dry-run load=%lldms rt=%s\n", static_cast<long long>(lms), used_rt.c_str());
      std::fflush(stdout);
    }
  }

  std::thread worker([&]() {
    const SherpaOnnxOnlineRecognizer *rec = sync_rec;
    if (!rec) {
      std::string used_rt;
      long long lms = 0;
      for (int attempt = 1; attempt <= 3 && !rec && !done.load() && !stop_emitted.load() && !g_term_requested; ++attempt) {
        auto lt0 = std::chrono::steady_clock::now();
        rec = load_sherpa_recognizer(api, used_rt);
        lms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - lt0)
                  .count();
        if (!rec && attempt < 3) {
          if (!dry_run) diag_log("incall-warn sherpa load failed, retrying in 2s");
          for (int s = 0; s < 20 && !done.load() && !stop_emitted.load() && !g_term_requested; ++s) usleep(100000);
        }
      }
      if (!rec) {
        rec_failed.store(true);
        if (!dry_run) {
          diag_log("incall-error sherpa runtime unavailable after retries");
          set_incall_state(tflite_ok ? "stop-only" : "error");
        }
        return;
      }
      rec_ready.store(true);
      char lbuf[128];
      std::snprintf(lbuf, sizeof(lbuf), "incall-ready load=%lldms rt=%s",
                    lms, used_rt.c_str());
      if (!dry_run) {
        diag_log(lbuf);
        set_incall_state("ready");
      }
    }

    std::vector<float> samples;
    samples.reserve(48000);
    auto last_vol_ts = std::chrono::steady_clock::now() - std::chrono::seconds(10);

    while (true) {
      Utterance utt;
      {
        std::unique_lock<std::mutex> lk(q_mtx);
        q_cv.wait(lk, [&]() { return !queue.empty() || done.load() || stop_emitted.load(); });
        if (stop_emitted.load() || (done.load() && queue.empty())) break;
        utt = std::move(queue.front());
        queue.pop_front();
      }
      if (utt.pcm.size() < 2400) continue;

      auto t0 = std::chrono::steady_clock::now();
      samples.clear();
      samples.reserve(utt.pcm.size() + 8000);
      for (int16_t s : utt.pcm) samples.push_back(s / 32768.0f);
      // 0.5s trailing silence ensures Zipformer2 flushes final word cleanly
      samples.resize(samples.size() + 8000, 0.0f);

      const auto *stream = api.create_stream(rec);
      if (!stream) continue;
      api.accept_wave(stream, 16000, samples.data(), static_cast<int32_t>(samples.size()));
      api.input_finished(stream);
      while (api.is_ready(rec, stream)) api.decode(rec, stream);
      const auto *res = api.get_result(rec, stream);
      std::string norm = (res && res->text) ? dotmatch::normalize_ru(res->text) : std::string();
      if (res) api.destroy_result(res);
      api.destroy_stream(stream);

      auto dec_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
      int audio_ms = static_cast<int>(utt.pcm.size() / 16);
      if (norm.empty()) {
        if (!dry_run && is_stdin) {
          char ubuf[128];
          std::snprintf(ubuf, sizeof(ubuf), "utt audio=%dms dec=%lldms chars=0 rms=%d drops=%lld",
                        audio_ms, static_cast<long long>(dec_ms), utt.max_rms,
                        static_cast<long long>(dropped_utts.load()));
          diag_log(ubuf);
        }
        continue;
      }

      auto now = std::chrono::steady_clock::now();
      bool vol_ready = dry_run || ((now - last_vol_ts) >= std::chrono::milliseconds(1200));
      dotmatch::InCallMatch m = dotmatch::match_incall_command(norm, utt.elapsed_ms, vol_ready);
      if (m.action == dotmatch::INCALL_NONE) {
        if (!dry_run && is_stdin) {
          char ubuf[128];
          std::snprintf(ubuf, sizeof(ubuf), "utt audio=%dms dec=%lldms chars=%zu rms=%d drops=%lld",
                        audio_ms, static_cast<long long>(dec_ms), norm.size(), utt.max_rms,
                        static_cast<long long>(dropped_utts.load()));
          diag_log(ubuf);
        }
        continue;
      }

      switch (m.action) {
        case dotmatch::INCALL_VOL_SET: {
          last_vol_ts = now;
          char logbuf[128];
          std::snprintf(logbuf, sizeof(logbuf), "CMD vol-set %d dec=%lldms rms=%d drops=%lld",
                        m.value, static_cast<long long>(dec_ms), utt.max_rms,
                        static_cast<long long>(dropped_utts.load()));
          if (dry_run) {
            std::printf("DRY %s\n", logbuf);
            std::fflush(stdout);
          } else {
            diag_log(logbuf);
            char cmd[160];
            std::snprintf(cmd, sizeof(cmd), "/data/opt/alisa-standalone/call-dispatch.sh vol-set %d --incall", m.value);
            spawn_detached(cmd);
          }
          break;
        }
        case dotmatch::INCALL_VOL_DOWN: {
          last_vol_ts = now;
          char logbuf[128];
          std::snprintf(logbuf, sizeof(logbuf), "CMD vol-down dec=%lldms rms=%d drops=%lld",
                        static_cast<long long>(dec_ms), utt.max_rms,
                        static_cast<long long>(dropped_utts.load()));
          if (dry_run) {
            std::printf("DRY %s\n", logbuf);
            std::fflush(stdout);
          } else {
            diag_log(logbuf);
            spawn_detached("/data/opt/alisa-standalone/call-dispatch.sh vol-down --incall");
          }
          break;
        }
        case dotmatch::INCALL_VOL_UP: {
          last_vol_ts = now;
          char logbuf[128];
          std::snprintf(logbuf, sizeof(logbuf), "CMD vol-up dec=%lldms rms=%d drops=%lld",
                        static_cast<long long>(dec_ms), utt.max_rms,
                        static_cast<long long>(dropped_utts.load()));
          if (dry_run) {
            std::printf("DRY %s\n", logbuf);
            std::fflush(stdout);
          } else {
            diag_log(logbuf);
            spawn_detached("/data/opt/alisa-standalone/call-dispatch.sh vol-up --incall");
          }
          break;
        }
        case dotmatch::INCALL_SWITCH_DOT: {
          if (dry_run) {
            std::printf("DRY CMD switch-to-dot dec=%lldms\n", static_cast<long long>(dec_ms));
            std::fflush(stdout);
          } else if (!stop_claimed.exchange(true)) {
            silence_led_immediately();
            if (is_stdin) { ssize_t wr = write(1, "stop\n", 5); (void)wr; }
            diag_log("CMD switch-to-dot");
            spawn_detached("/data/opt/alisa-standalone/call-dispatch.sh handoff-dot");
            {
              std::lock_guard<std::mutex> lk(q_mtx);
              stop_emitted.store(true);
            }
            q_cv.notify_all();
            api.destroy_rec(rec);
            return;
          }
          break;
        }
        case dotmatch::INCALL_SWITCH_CHAT: {
          if (dry_run) {
            std::printf("DRY CMD switch-to-chat dec=%lldms\n", static_cast<long long>(dec_ms));
            std::fflush(stdout);
          } else if (!stop_claimed.exchange(true)) {
            silence_led_immediately();
            if (is_stdin) { ssize_t wr = write(1, "stop\n", 5); (void)wr; }
            diag_log("CMD switch-to-chat");
            spawn_detached("/data/opt/alisa-standalone/call-dispatch.sh handoff-chat");
            {
              std::lock_guard<std::mutex> lk(q_mtx);
              stop_emitted.store(true);
            }
            q_cv.notify_all();
            api.destroy_rec(rec);
            return;
          }
          break;
        }
        case dotmatch::INCALL_STOP: {
          char logbuf[128];
          std::snprintf(logbuf, sizeof(logbuf), "CMD stop (sherpa) dec=%lldms rms=%d drops=%lld",
                        static_cast<long long>(dec_ms), utt.max_rms,
                        static_cast<long long>(dropped_utts.load()));
          if (dry_run) {
            std::printf("DRY %s\n", logbuf);
            std::fflush(stdout);
          } else if (!stop_claimed.exchange(true)) {
            silence_led_immediately();
            if (is_stdin) { ssize_t wr = write(1, "stop\n", 5); (void)wr; }
            diag_log(logbuf);
            {
              std::lock_guard<std::mutex> lk(q_mtx);
              stop_emitted.store(true);
            }
            q_cv.notify_all();
            api.destroy_rec(rec);
            return;
          }
          break;
        }
        case dotmatch::INCALL_NONE:
          break;
      }
    }

    api.destroy_rec(rec);
  });

  // Read 10ms frames (160 samples): forward immediately to TFLite fast-path AND
  // group into 50ms RMS-VAD blocks (800 samples) for Sherpa Russian ASR.
  std::deque<int16_t> preroll;
  std::vector<int16_t> voice;
  voice.reserve(40000);
  int16_t pcm10[160];
  int16_t block[800];
  size_t filled = 0;
  bool in_speech = false;
  int silence_blocks = 0;
  int utt_max_rms = 0;
  float noise_rms = 20.0f;

  auto enqueue_utt = [&](Utterance &&utt) {
    if (rec_failed.load()) return;
    {
      std::lock_guard<std::mutex> lk(q_mtx);
      if (is_stdin) {
        while (queue.size() >= 2) {
          queue.pop_front();
          dropped_utts.fetch_add(1);
        }
      }
      queue.push_back(std::move(utt));
    }
    q_cv.notify_one();
  };

  int in_fd = fileno(file);
  while (!stop_emitted.load() && !g_term_requested) {
    size_t nread = 0;
    if (is_stdin) {
      if (!read_pcm_interactive(in_fd, pcm10, 160, stop_emitted)) break;
      nread = 160;
    } else {
      nread = std::fread(pcm10, sizeof(int16_t), 160, file);
      if (nread == 0) break;
    }
    long long cur_samples = samples_read.fetch_add(static_cast<long long>(nread)) + static_cast<long long>(nread);

    // Feed instant TFLite fast-path on every 10ms frame after skipping first 400ms
    // (avoids opening chime false-triggering single-shot stop.tflite and killing it early).
    if (tflite_ok && (!is_stdin || cur_samples > 6400)) tflite.feed(pcm10, nread);

    if (rec_failed.load()) continue;

    for (size_t i = 0; i < nread; ++i) {
      block[filled++] = pcm10[i];
      if (filled < 800) continue;
      filled = 0;

      double sum_sq = 0.0;
      for (int16_t s : block) {
        double a = static_cast<double>(s);
        sum_sq += a * a;
      }
      float rms = static_cast<float>(std::sqrt(sum_sq / 800.0));
      float start_gate = std::max(55.0f, noise_rms * 2.2f);
      if (start_gate > 450.0f) start_gate = 450.0f;
      float stop_gate = std::max(40.0f, noise_rms * 1.5f);
      if (stop_gate > 300.0f) stop_gate = 300.0f;

      if (!in_speech) {
        if (rms < start_gate) {
          noise_rms = noise_rms * 0.94f + rms * 0.06f;
          if (noise_rms < 5.0f) noise_rms = 5.0f;
        }
        for (int16_t s : block) preroll.push_back(s);
        while (preroll.size() > 6400) preroll.pop_front();
        if (rms >= start_gate && !rec_failed.load()) {
          in_speech = true;
          silence_blocks = 0;
          utt_max_rms = static_cast<int>(rms);
          voice.assign(preroll.begin(), preroll.end());
          preroll.clear();
        }
        continue;
      }

      voice.insert(voice.end(), block, block + 800);
      if (static_cast<int>(rms) > utt_max_rms) utt_max_rms = static_cast<int>(rms);
      if (rms >= stop_gate) {
        silence_blocks = 0;
      } else {
        ++silence_blocks;
        noise_rms = noise_rms * 0.98f + rms * 0.02f;
      }

      // 300ms pause (6 blocks) avoids splitting multi-word commands like "переключи на чат";
      // 2.0s max chunk keeps Sherpa decode latency fast (~1.3s) during continuous speech.
      bool pause_end = (silence_blocks >= 6);
      bool max_len = (voice.size() >= 32000);
      if (pause_end || max_len) {
        Utterance utt;
        utt.max_rms = utt_max_rms;
        utt.elapsed_ms = static_cast<int>(cur_samples / 16);
        if (max_len && !pause_end) {
          utt.pcm = voice;
          std::vector<int16_t> overlap(voice.end() - 11200, voice.end());
          voice.swap(overlap);
          utt_max_rms = static_cast<int>(rms);
        } else {
          utt.pcm.swap(voice);
          in_speech = false;
          silence_blocks = 0;
        }
        enqueue_utt(std::move(utt));
      }
    }
  }

  // In live stdin mode, exit immediately without blocking ~LocalStopDetector() for
  // 4-11s inside Sherpa decode/load, so alisa-standalone turns off the LED ring instantly!
  if (is_stdin) {
    tflite.kill_now();
    if (!dry_run) std::remove("/tmp/alisa-standalone/incall.state");
    std::fflush(stdout);
    _exit(0);
  }

  // File/dry-run mode: flush tail cleanly and wait for worker to finish all utterances
  if (!stop_emitted.load()) {
    if (filled > 0) {
      for (size_t k = filled; k < 800; ++k) block[k] = 0;
      if (in_speech) {
        voice.insert(voice.end(), block, block + 800);
      } else {
        double sum_sq = 0.0;
        for (size_t k = 0; k < filled; ++k) {
          double a = static_cast<double>(block[k]);
          sum_sq += a * a;
        }
        float rms = static_cast<float>(std::sqrt(sum_sq / static_cast<double>(filled)));
        if (rms >= 55.0f) {
          in_speech = true;
          utt_max_rms = static_cast<int>(rms);
          voice.assign(preroll.begin(), preroll.end());
          voice.insert(voice.end(), block, block + 800);
        }
      }
    }
    if (in_speech && voice.size() >= 2400) {
      Utterance utt;
      utt.max_rms = utt_max_rms;
      utt.elapsed_ms = static_cast<int>(samples_read.load() / 16);
      utt.pcm.swap(voice);
      enqueue_utt(std::move(utt));
    }
  }

  {
    std::lock_guard<std::mutex> lk(q_mtx);
    done.store(true);
  }
  q_cv.notify_all();
  if (worker.joinable()) worker.join();
  if (tflite_ok) tflite.finish_and_join();
  if (!dry_run) std::remove("/tmp/alisa-standalone/incall.state");
  std::fclose(file);
  return 0;
}
