/* Copy processed vqe_0 output to our microphone socket, and when the local
 * Alice-mute lease (/tmp/alisa-standalone/tts.lease) is active, hand silent
 * float32 frames to stock platformd so the "Алиса" spotter, purple ring, and
 * activation chime stay completely silent without affecting our own capture.
 *
 * Uses only raw GLIBC_2.4 / syscall-compatible symbols for Mini 1 glibc 2.23.
 */
typedef __SIZE_TYPE__ size_t;
typedef unsigned long long u64;
extern void *dlsym(void *, const char *);
extern char *getenv(const char *);
extern int socket(int, int, int);
extern long sendto(int, const void *, size_t, int, const void *, unsigned int);
extern int open(const char *, int, ...);
extern long read(int, void *, size_t);
extern long write(int, const void *, size_t);
extern int close(int);
extern int *__errno_location(void);
extern void _exit(int);
extern double strtod(const char *, char **);
extern long syscall(long, ...);

/* Linux armhf __NR_clock_gettime = 263, CLOCK_MONOTONIC = 1 (32-bit timespec ABI) */
struct raw_timespec32 { long sec; long nsec; };

static u64 mono_ms(void) {
    struct raw_timespec32 ts;
    ts.sec = 0;
    ts.nsec = 0;
    if (syscall(263, 1, &ts) < 0) return 0;
    return (u64)(unsigned long)ts.sec * 1000ULL + (u64)(unsigned long)ts.nsec / 1000000ULL;
}

static int alice_muted_cached(void) {
    static u64 last_check_ms = 0;
    static int cached = 0;
    static int last_logged = -1;

    u64 now = mono_ms();
    if (now == 0) return 0;
    if (last_check_ms != 0 && now >= last_check_ms && (now - last_check_ms) < 250ULL) {
        return cached;
    }
    last_check_ms = now;

    const char *path = getenv("ALICE_TTS_GATE_FILE");
    if (!path || !path[0]) path = "/tmp/alisa-standalone/tts.lease";

    int is_muted = 0;
    int fd = open(path, 04000 | 0400000 | 02000000); /* O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC */
    if (fd >= 0) {
        char value[48];
        long n = read(fd, value, sizeof(value));
        close(fd);
        if (n >= 7 && n < (long)sizeof(value) &&
            value[0] == 'T' && value[1] == 'T' && value[2] == 'S' &&
            value[3] == '1' && value[4] == ' ' && value[n - 1] == '\n') {
            u64 stamp = 0;
            int valid = 1;
            for (long i = 5; i < n - 1; ++i) {
                if (value[i] < '0' || value[i] > '9' || stamp > 1000000000000ULL) {
                    valid = 0;
                    break;
                }
                stamp = stamp * 10ULL + (u64)(value[i] - '0');
            }
            if (valid && now >= stamp && (now - stamp) < 3500ULL) {
                is_muted = 1;
            }
        }
    }

    cached = is_muted;
    if (last_logged != is_muted) {
        last_logged = is_muted;
        const char *msg = is_muted ? "ALICE_VQE_MUTE muted=1\n" : "ALICE_VQE_MUTE muted=0\n";
        int sfd = open("/tmp/alisa-standalone/vqe-mute.status", 1 | 64 | 512 | 0400000 | 02000000, 0600);
        if (sfd >= 0) {
            (void)write(sfd, msg, 23);
            close(sfd);
        }
    }
    return cached;
}

/* Hold off live mic sendto() for <= 3.5s while wake utterance is injected upstream
 * into /tmp/alisa-standalone/microphone.sock so OpenAI hears the user's opening phrase. */
static int mic_inject_active(void) {
    static u64 last_check = 0;
    static int cached = 0;
    u64 now = mono_ms();
    if (now == 0) return 0;
    if (last_check != 0 && now >= last_check && (now - last_check) < 20ULL) {
        return cached;
    }
    last_check = now;
    int active = 0;
    int fd = open("/tmp/alisa-standalone/mic.inject", 04000 | 0400000 | 02000000);
    if (fd >= 0) {
        char buf[32];
        long n = read(fd, buf, sizeof(buf));
        close(fd);
        if (n >= 5 && n < (long)sizeof(buf) &&
            buf[0] == 'I' && buf[1] == 'N' && buf[2] == 'J' && buf[3] == ' ' &&
            buf[n - 1] == '\n') {
            u64 stamp = 0;
            int valid = 1;
            for (long i = 4; i < n - 1; ++i) {
                if (buf[i] < '0' || buf[i] > '9' || stamp > 1000000000000ULL) {
                    valid = 0;
                    break;
                }
                stamp = stamp * 10ULL + (u64)(buf[i] - '0');
            }
            if (valid && now >= stamp && (now - stamp) < 3500ULL) {
                active = 1;
            }
        }
    }
    cached = active;
    return cached;
}

struct unix_address { unsigned short family; char path[108]; };
static void *(*next_output)(void *, unsigned int, unsigned int, const float **, size_t *);
static struct unix_address address;
static unsigned int address_length;
static int tap_socket = -1, initialized;
static const float silence_buf[4096];

static void initialize(void) {
    initialized = 1;
    const char *path = getenv("ALICE_CAPTURE_SOCKET");
    if (!path || !path[0]) return;
    unsigned int n = 0;
    while (path[n] && n < sizeof(address.path) - 1) {
        address.path[n] = path[n];
        ++n;
    }
    if (path[n]) return;
    address.path[n] = 0;
    address.family = 1;
    address_length = (unsigned int)sizeof(address.family) + n + 1;
    tap_socket = socket(1, 2 | 04000 | 02000000, 0);
    if (tap_socket >= 0) {
        const char text[] = "ALICE_VQE_TAP channel=vqe_0 type=6 index=0 rate=16000 format=s16le mute_gate=1\n";
        (void)write(2, text, sizeof(text) - 1);
    }
}

static float capture_gain(void) {
    static float gain;
    if (gain == 0.0f) {
        const char *text = getenv("ALICE_CAPTURE_GAIN");
        char *end = 0;
        double value = text && *text ? strtod(text, &end) : 0.0;
        gain = end && end != text && !*end && value >= 0.015625 && value <= 64.0 ?
               (float)value : 1.0f;
    }
    return gain;
}

void *YandexVqeC_GetOutputChannelData(void *engine, unsigned int kind,
                                      unsigned int index, const float **data,
                                      size_t *frames) {
    int entered_errno = *__errno_location();
    if (!next_output) next_output = dlsym((void *)(long)-1, "YandexVqeC_GetOutputChannelData");
    *__errno_location() = entered_errno;
    if (!next_output) _exit(2);
    void *error = next_output(engine, kind, index, data, frames);
    int original_errno = *__errno_location();
    if (!error && kind == 6 && index == 0 && data && frames && *data &&
        *frames > 0 && *frames <= 4096) {
        if (!initialized) initialize();
        if (tap_socket >= 0 && !mic_inject_active()) {
            const float scale = 32768.0f * capture_gain();
            short packet[160];
            for (size_t offset = 0; offset < *frames;) {
                size_t count = *frames - offset;
                if (count > 160) count = 160;
                for (size_t i = 0; i < count; ++i) {
                    float value = (*data)[offset + i];
                    float scaled = value * scale;
                    packet[i] = scaled != scaled ? 0 : scaled >= 32767.0f ? 32767 :
                                scaled <= -32768.0f ? -32768 : (short)scaled;
                }
                (void)sendto(tap_socket, packet, count * sizeof(short), 0x40 | 0x4000,
                             &address, address_length);
                offset += count;
            }
        }
        /* Mute stock Alice spotter & cloud ASR when Alice-mute lease is active */
        if (alice_muted_cached()) {
            *data = silence_buf;
        }
    }
    *__errno_location() = original_errno;
    return error;
}
