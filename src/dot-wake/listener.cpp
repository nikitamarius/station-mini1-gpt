// Fast 2-thread RMS-VAD Russian ASR wake listener for Yandex Station Mini 1.
// Uses greedy_search OnlineRecognizer on the bundled Vosk Zipformer2 model with
// token-based Russian phrase matching (dot/ru_match.h), stale socket recovery,
// bounded logs, datagram truncation checks, and optional offline PCM dry-run.
#include <dot/diag_log.h>
#include <dot/ru_match.h>
#include <dot/wake_mute.h>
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
#include <errno.h>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

static volatile sig_atomic_t running = 1;
static volatile sig_atomic_t bind_permitted = 1;
static void stop_handler(int) { running = 0; }
static void resume_handler(int) { bind_permitted = 1; }

static void diag_log(const char *msg) {
  dotlog::append_bounded("/tmp/dot-wake-diag.log", 131072, msg);
}

// Save the matched wake utterance (16kHz mono s16le PCM, trimmed to speech) in tmpfs
// so alisa-standalone can forward the user's real voice ("Привет чат" / "Привет Дот")
// upstream once WebRTC opens, eliciting a 100% live natural reply.
static void save_wake_utterance(const std::vector<int16_t> &pcm) {
  if (pcm.empty()) return;
  size_t first = 0;
  while (first < pcm.size() && std::abs(int(pcm[first])) < 140) ++first;
  size_t last = pcm.size();
  while (last > first && std::abs(int(pcm[last - 1])) < 140) --last;
  if (last <= first) return;
  size_t lead = (first > 1600) ? (first - 1600) : 0;              // 100ms lead
  size_t tail = std::min(pcm.size(), last + static_cast<size_t>(2000));  // 125ms tail
  size_t count = tail - lead;
  if (count > 38400) {
    lead = tail - 38400;  // cap at 2.4s
    count = 38400;
  }
  const char *tmp = "/tmp/alisa-standalone/wake_utt.pcm.tmp";
  const char *dst = "/tmp/alisa-standalone/wake_utt.pcm";
  FILE *f = std::fopen(tmp, "wb");
  if (!f) return;
  std::fwrite(pcm.data() + lead, sizeof(int16_t), count, f);
  std::fclose(f);
  chmod(tmp, 0600);
  std::rename(tmp, dst);
}

static void save_volume_pct(int pct) {
  if (pct < 0 || pct > 100) return;
  const char *tmp = "/tmp/alisa-standalone/wake_vol.txt.tmp";
  const char *dst = "/tmp/alisa-standalone/wake_vol.txt";
  FILE *f = std::fopen(tmp, "wb");
  if (!f) return;
  std::fprintf(f, "%d\n", pct);
  std::fclose(f);
  chmod(tmp, 0600);
  std::rename(tmp, dst);
}

struct Utterance {
  std::vector<int16_t> pcm;
  int max_rms = 0;
  int max_peak = 0;
  long long start_ms = 0;
  long long end_ms = 0;
};

// Check whether an existing UNIX SOCK_DGRAM socket path is stale (dead owner)
// and unlink it safely. Returns true if safe to bind, false if a live owner exists.
static bool clean_stale_socket(const char *path) {
  struct stat st{};
  if (lstat(path, &st) != 0) {
    return errno == ENOENT;
  }
  if (!S_ISSOCK(st.st_mode)) {
    return false;
  }
  int probe = socket(AF_UNIX, SOCK_DGRAM, 0);
  if (probe < 0) return false;
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (std::strlen(path) >= sizeof(addr.sun_path)) {
    close(probe);
    return false;
  }
  std::strcpy(addr.sun_path, path);
  int rc = connect(probe, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
  int err = errno;
  close(probe);
  if (rc == 0) {
    // Active listener already owns this socket
    return false;
  }
  if (err == ECONNREFUSED || err == ENOENT) {
    if (unlink(path) == 0 || errno == ENOENT) {
      diag_log("stale-socket-unlinked");
      return true;
    }
  }
  return false;
}

int main(int argc, char **argv) {
  // Same CLI signature as upstream: socket, keywords(unused), encoder, decoder, joiner, tokens
  // Optional offline dry-run: DOT_WAKE_PCM_FILE=/path/to/16khz.pcm (raw s16le mono)
  if (argc < 7 || (argc - 2) % 5) return 2;

  const char *pcm_file_env = std::getenv("DOT_WAKE_PCM_FILE");
  bool dry_run_file = (pcm_file_env && pcm_file_env[0] != '\0');

  const char *rms_env = std::getenv("DOT_WAKE_RMS");
  float min_rms_gate = rms_env ? std::strtof(rms_env, nullptr) : 60.0f;
  if (min_rms_gate < 5.0f) min_rms_gate = 60.0f;

  const char *threads_env = std::getenv("DOT_WAKE_THREADS");
  int num_threads = threads_env ? std::atoi(threads_env) : 2;
  if (num_threads < 1 || num_threads > 4) num_threads = 2;

  const char *prewarm = std::getenv("DOT_WAKE_PREWARM");
  if (!dry_run_file && prewarm && !std::strcmp(prewarm, "1")) bind_permitted = 0;

  std::signal(SIGTERM, stop_handler);
  std::signal(SIGINT, stop_handler);
  std::signal(SIGUSR1, resume_handler);

  WakeMuteHandle mute_handle = wake_mute_open_handle();

  std::vector<const SherpaOnnxOnlineRecognizer *> recognizers;
  for (int i = 2; i < argc; i += 5) {
    SherpaOnnxOnlineRecognizerConfig c{};
    c.feat_config.sample_rate = 16000;
    c.feat_config.feature_dim = 80;
    c.model_config.transducer.encoder = argv[i + 1];
    c.model_config.transducer.decoder = argv[i + 2];
    c.model_config.transducer.joiner = argv[i + 3];
    c.model_config.tokens = argv[i + 4];
    c.model_config.num_threads = num_threads;
    c.model_config.provider = "cpu";
    c.model_config.model_type = "zipformer2";
    c.decoding_method = "greedy_search";
    c.max_active_paths = 1;
    c.enable_endpoint = 0;
    const auto *rec = SherpaOnnxCreateOnlineRecognizer(&c);
    if (!rec) {
      for (auto *r : recognizers) SherpaOnnxDestroyOnlineRecognizer(r);
      wake_mute_close(mute_handle);
      return 3;
    }
    recognizers.push_back(rec);
  }

  int fd = -1;
  struct stat owner{}, current{};
  FILE *dry_fp = nullptr;

  if (dry_run_file) {
    dry_fp = std::fopen(pcm_file_env, "rb");
    if (!dry_fp) {
      for (auto *r : recognizers) SherpaOnnxDestroyOnlineRecognizer(r);
      wake_mute_close(mute_handle);
      return 2;
    }
  } else {
    if (!bind_permitted) {
      std::puts("WARM");
      std::fflush(stdout);
      while (running && !bind_permitted) usleep(50000);
    }
    if (!running) {
      for (auto *r : recognizers) SherpaOnnxDestroyOnlineRecognizer(r);
      wake_mute_close(mute_handle);
      return 1;
    }

    if (!clean_stale_socket(argv[1])) {
      for (auto *r : recognizers) SherpaOnnxDestroyOnlineRecognizer(r);
      wake_mute_close(mute_handle);
      return 4;
    }

    fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (fd < 0 || std::strlen(argv[1]) >= sizeof(address.sun_path)) {
      if (fd >= 0) close(fd);
      for (auto *r : recognizers) SherpaOnnxDestroyOnlineRecognizer(r);
      wake_mute_close(mute_handle);
      return 4;
    }
    std::strcpy(address.sun_path, argv[1]);
    if (bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address))) {
      close(fd);
      for (auto *r : recognizers) SherpaOnnxDestroyOnlineRecognizer(r);
      wake_mute_close(mute_handle);
      return 4;
    }
    if (lstat(argv[1], &owner)) {
      close(fd);
      unlink(argv[1]);
      for (auto *r : recognizers) SherpaOnnxDestroyOnlineRecognizer(r);
      wake_mute_close(mute_handle);
      return 4;
    }
    std::puts("READY");
    std::fflush(stdout);
  }

  std::mutex q_mtx;
  std::condition_variable q_cv;
  std::deque<Utterance> queue;
  bool done = false;
  std::atomic<bool> matched{false};
  std::atomic<long long> dropped_utts{0};
  std::atomic<long long> trunc_dgrams{0};
  std::string matched_key;

  std::thread decoder_thread([&]() {
    std::vector<float> samples;
    samples.reserve(56000);
    std::string pending_pfx;
    std::vector<int16_t> pending_pfx_pcm;
    long long pending_pfx_end_ms = -100000;
    while (true) {
      Utterance utt;
      {
        std::unique_lock<std::mutex> lk(q_mtx);
        q_cv.wait(lk, [&]() { return !queue.empty() || done || matched.load(); });
        if (matched.load() || (done && queue.empty())) break;
        utt = std::move(queue.front());
        queue.pop_front();
      }
      if (utt.pcm.size() < 4800) continue;  // < 300ms short click/noise

      auto t0 = std::chrono::steady_clock::now();
      samples.clear();
      samples.reserve(utt.pcm.size() + 6400);
      for (int16_t s : utt.pcm) samples.push_back(s / 32768.0f);
      samples.resize(samples.size() + 6400, 0.0f);

      std::string key;
      std::string last_norm;
      int vol_pct = -1;
      bool bridged_match = false;
      int text_len = 0;
      for (auto *rec : recognizers) {
        const auto *stream = SherpaOnnxCreateOnlineStream(rec);
        if (!stream) continue;
        SherpaOnnxOnlineStreamAcceptWaveform(stream, 16000, samples.data(),
                                             static_cast<int32_t>(samples.size()));
        SherpaOnnxOnlineStreamInputFinished(stream);
        while (SherpaOnnxIsOnlineStreamReady(rec, stream)) {
          SherpaOnnxDecodeOnlineStream(rec, stream);
        }
        const auto *result = SherpaOnnxGetOnlineStreamResult(rec, stream);
        if (result && result->text) {
          std::string norm = dotmatch::normalize_ru(result->text);
          text_len = static_cast<int>(norm.size());
          last_norm = norm;
          key = dotmatch::match_wake_phrase(norm, &vol_pct);
          // Bridge brief comma pauses ("Привет" ... 0.3-1.8s ... "Дот" / "Чат")
          if (key.empty() && !norm.empty() && !pending_pfx.empty() &&
              utt.start_ms >= pending_pfx_end_ms - 500 &&
              (utt.start_ms - pending_pfx_end_ms) <= 1800) {
            key = dotmatch::match_wake_phrase(pending_pfx + " " + norm, &vol_pct);
            if (!key.empty()) bridged_match = true;
          }
        }
        if (result) SherpaOnnxDestroyOnlineRecognizerResult(result);
        SherpaOnnxDestroyOnlineStream(stream);
        if (!key.empty()) break;
      }
      if (key.empty()) {
        if (dotmatch::is_wake_prefix_only(last_norm)) {
          pending_pfx = last_norm;
          pending_pfx_pcm = utt.pcm;
          pending_pfx_end_ms = utt.end_ms;
        } else if (!last_norm.empty()) {
          pending_pfx.clear();
          pending_pfx_pcm.clear();
        }
      } else {
        if (!dry_run_file && key == "K18" && vol_pct >= 0) {
          save_volume_pct(vol_pct);
        }
        if (!dry_run_file && (key == "K0" || key == "K2")) {
          if (bridged_match && !pending_pfx_pcm.empty()) {
            std::vector<int16_t> combined;
            combined.reserve(pending_pfx_pcm.size() + 2400 + utt.pcm.size());
            combined.insert(combined.end(), pending_pfx_pcm.begin(), pending_pfx_pcm.end());
            combined.resize(combined.size() + 2400, 0);  // 150ms natural pause
            combined.insert(combined.end(), utt.pcm.begin(), utt.pcm.end());
            save_wake_utterance(combined);
          } else {
            save_wake_utterance(utt.pcm);
          }
        }
        pending_pfx.clear();
        pending_pfx_pcm.clear();
      }

      auto dec_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
      int audio_ms = static_cast<int>(utt.pcm.size() / 16);
      if (!key.empty()) {
        if (dry_run_file) {
          std::printf("DRY MATCH %s audio=%dms dec=%lldms rms=%d peak=%d\n",
                      key.c_str(), audio_ms, static_cast<long long>(dec_ms),
                      utt.max_rms, utt.max_peak);
          std::fflush(stdout);
        } else {
          {
            std::lock_guard<std::mutex> lk(q_mtx);
            matched_key = key;
            matched.store(true);
          }
          q_cv.notify_all();
          char buf[160];
          std::snprintf(buf, sizeof(buf), "MATCH %s audio=%dms dec=%lldms rms=%d peak=%d drops=%lld",
                        key.c_str(), audio_ms, static_cast<long long>(dec_ms),
                        utt.max_rms, utt.max_peak, static_cast<long long>(dropped_utts.load()));
          diag_log(buf);
          break;
        }
      } else if (!dry_run_file) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "utt audio=%dms dec=%lldms chars=%d rms=%d peak=%d drops=%lld trunc=%lld",
                      audio_ms, static_cast<long long>(dec_ms), text_len,
                      utt.max_rms, utt.max_peak,
                      static_cast<long long>(dropped_utts.load()),
                      static_cast<long long>(trunc_dgrams.load()));
        diag_log(buf);
      }
    }
  });

  // Non-blocking RMS-VAD reader loop (50ms frames = 800 samples)
  std::deque<int16_t> preroll;
  std::vector<int16_t> voice;
  voice.reserve(44000);
  int16_t block[800];
  int16_t packet[2048];  // 4096 bytes (128ms @ 16kHz) prevents datagram truncation
  size_t filled = 0;

  bool in_speech = false;
  int silence_blocks = 0;
  int utt_max_rms = 0;
  int utt_max_peak = 0;
  long long total_samples = 0;
  long long utt_start_ms = 0;
  float noise_rms = 25.0f;
  int diag_blocks = 0;
  int diag_peak = 0;
  bool diag_logged = false;

  auto process_samples = [&](const int16_t *src, size_t nsamples) {
    for (size_t j = 0; j < nsamples && !matched.load(); ++j) {
      block[filled++] = src[j];
      ++total_samples;
      if (filled < 800) continue;
      filled = 0;

      double sum_sq = 0.0;
      int peak = 0;
      for (int16_t s : block) {
        int a = std::abs(int(s));
        if (a > peak) peak = a;
        sum_sq += static_cast<double>(a) * static_cast<double>(a);
      }
      float rms = static_cast<float>(std::sqrt(sum_sq / 800.0));

      if (!diag_logged && !dry_run_file) {
        if (peak > diag_peak) diag_peak = peak;
        if (++diag_blocks >= 40) {  // 2s
          char buf[160];
          std::snprintf(buf, sizeof(buf), "asr-ready peak2s=%d noise_rms=%.1f gate=%.1f thrds=%d mute_hw=%s",
                        diag_peak, noise_rms, std::max(min_rms_gate, noise_rms * 2.3f), num_threads,
                        mute_handle.has_hw_switch ? "yes" : "none");
          diag_log(buf);
          diag_logged = true;
        }
      }

      float start_gate = std::max(min_rms_gate, noise_rms * 2.3f);
      if (start_gate > 420.0f) start_gate = 420.0f;
      float stop_gate = std::max(min_rms_gate * 0.70f, noise_rms * 1.6f);
      if (stop_gate > 300.0f) stop_gate = 300.0f;

      if (!in_speech) {
        if (rms < start_gate) {
          noise_rms = noise_rms * 0.94f + rms * 0.06f;
          if (noise_rms < 5.0f) noise_rms = 5.0f;
        }
        for (int16_t s : block) preroll.push_back(s);
        while (preroll.size() > 6400) preroll.pop_front();
        if (rms >= start_gate) {
          in_speech = true;
          silence_blocks = 0;
          utt_max_rms = static_cast<int>(rms);
          utt_max_peak = peak;
          utt_start_ms = total_samples / 16;
          voice.assign(preroll.begin(), preroll.end());
          preroll.clear();
        }
        continue;
      }

      voice.insert(voice.end(), block, block + 800);
      if (static_cast<int>(rms) > utt_max_rms) utt_max_rms = static_cast<int>(rms);
      if (peak > utt_max_peak) utt_max_peak = peak;

      if (rms >= stop_gate) {
        silence_blocks = 0;
      } else {
        ++silence_blocks;
        noise_rms = noise_rms * 0.98f + rms * 0.02f;
      }

      bool pause_end = (silence_blocks >= 7);
      bool max_len = (voice.size() >= 40000);
      if (pause_end || max_len) {
        Utterance utt;
        utt.max_rms = utt_max_rms;
        utt.max_peak = utt_max_peak;
        utt.start_ms = utt_start_ms;
        utt.end_ms = total_samples / 16;
        if (max_len && !pause_end) {
          utt.pcm = voice;
          std::vector<int16_t> overlap(voice.end() - 14400, voice.end());
          voice.swap(overlap);
          utt_max_rms = static_cast<int>(rms);
          utt_max_peak = peak;
          utt_start_ms = (total_samples > 14400) ? ((total_samples - 14400) / 16) : 0;
        } else {
          utt.pcm.swap(voice);
          in_speech = false;
          silence_blocks = 0;
        }
        {
          std::lock_guard<std::mutex> lk(q_mtx);
          if (!dry_run_file) {
            while (queue.size() >= 2) {
              queue.pop_front();
              dropped_utts.fetch_add(1);
            }
          }
          queue.push_back(std::move(utt));
        }
        q_cv.notify_one();
      }
    }
  };

  if (dry_run_file) {
    size_t n = 0;
    while ((n = std::fread(packet, sizeof(int16_t), 800, dry_fp)) > 0) {
      process_samples(packet, n);
    }
    // Pad any trailing partial 50ms block so tail audio is never dropped at EOF (P2-04)
    if (filled > 0) {
      size_t pad = 800 - filled;
      std::vector<int16_t> zeros(pad, 0);
      process_samples(zeros.data(), zeros.size());
    }
    if (in_speech && voice.size() >= 4800) {
      Utterance utt;
      utt.max_rms = utt_max_rms;
      utt.max_peak = utt_max_peak;
      utt.start_ms = utt_start_ms;
      utt.end_ms = total_samples / 16;
      utt.pcm.swap(voice);
      {
        std::lock_guard<std::mutex> lk(q_mtx);
        queue.push_back(std::move(utt));
      }
      q_cv.notify_one();
    }
    std::fclose(dry_fp);
  } else {
    while (running && !matched.load()) {
      pollfd input{fd, POLLIN, 0};
      int ready = poll(&input, 1, 200);
      if (lstat(argv[1], &current) || current.st_ino != owner.st_ino || current.st_dev != owner.st_dev) break;
      if (ready <= 0) continue;
      ssize_t n = recv(fd, packet, sizeof(packet), MSG_TRUNC);
      if (n <= 0) break;
      if (static_cast<size_t>(n) > sizeof(packet)) {
        trunc_dgrams.fetch_add(1);
        n = static_cast<ssize_t>(sizeof(packet));
      }
      if (n % static_cast<ssize_t>(sizeof(int16_t))) continue;
      if (!wake_unmuted(mute_handle)) {
        preroll.clear();
        voice.clear();
        filled = 0;
        in_speech = false;
        silence_blocks = 0;
        continue;
      }
      process_samples(packet, static_cast<size_t>(n) / sizeof(int16_t));
    }
  }

  {
    std::lock_guard<std::mutex> lk(q_mtx);
    done = true;
  }
  q_cv.notify_all();
  if (decoder_thread.joinable()) decoder_thread.join();

  bool owns_socket = false;
  if (!dry_run_file) {
    close(fd);
    owns_socket = !lstat(argv[1], &current) && current.st_ino == owner.st_ino && current.st_dev == owner.st_dev;
    if (owns_socket) unlink(argv[1]);
  }
  for (auto *rec : recognizers) SherpaOnnxDestroyOnlineRecognizer(rec);
  bool unmuted = wake_unmuted(mute_handle);
  wake_mute_close(mute_handle);

  if (dry_run_file) return 0;
  if (matched.load() && running && owns_socket && unmuted) {
    std::printf("MATCH %s\n", matched_key.c_str());
    return 0;
  }
  return 1;
}
