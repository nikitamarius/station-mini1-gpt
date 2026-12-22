package main

import (
	"bytes"
	"context"
	_ "embed"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math"
	"net"
	"net/http"
	"os"
	"os/exec"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

//go:embed index.html
var indexHTML []byte

const (
	dispatchBin = "/data/opt/alisa-standalone/call-dispatch.sh"
	dotBin      = "/data/opt/alisa-standalone/bin/alisa-standalone"
	dotState    = "/data/opt/alisa-standalone/state"
	dotRun      = "/data/opt/alisa-standalone/run.sh"
	dotEnv      = "/data/opt/alisa-standalone/runtime.env"
	activeModeF = "/tmp/alisa-standalone/active_mode"
	incallState = "/tmp/alisa-standalone/incall.state"
	micSockF    = "/tmp/alisa-standalone/microphone.sock"
	sherpaRtSo  = "/tmp/sherpa-rt/libonnxruntime.so"
	ttsLeaseF   = "/tmp/alisa-standalone/tts.lease"
	micInjectF  = "/tmp/alisa-standalone/mic.inject"
	callGenF    = "/tmp/alisa-standalone/call.gen"
	muteAliceF  = "/data/opt/station-panel/mute-alice"
	soundsF     = "/data/opt/station-panel/sounds-enabled"
	greetingsF  = "/data/opt/station-panel/greetings-enabled"
	lockSSIDF   = "/data/opt/station-panel/lock-ssid"
	wakeSvc     = "/data/opt/dot-wake/service.sh"
	stopDir     = "/data/opt/dot-connect-stop"
)

var allowedVoices = map[string]bool{
	"breeze": true, "cove": true, "ember": true, "fathom": true,
	"glimmer": true, "juniper": true, "maple": true, "orbit": true, "vale": true,
}

var (
	muteAlice   atomic.Bool
	lastLeaseMS atomic.Uint64
	muteMu      sync.Mutex
	cfgMu       sync.Mutex
	callMu      sync.Mutex
	volMu       sync.Mutex
	ledMu       sync.Mutex
)

// limitedBuffer caps captured process output to protect 236 MiB RAM (P1-07).
type limitedBuffer struct {
	buf bytes.Buffer
	max int
}

func (l *limitedBuffer) Write(p []byte) (int, error) {
	rem := l.max - l.buf.Len()
	if rem > 0 {
		if len(p) > rem {
			l.buf.Write(p[:rem])
		} else {
			l.buf.Write(p)
		}
	}
	return len(p), nil
}

func writeLeaseLocked() {
	_ = os.MkdirAll("/tmp/alisa-standalone", 0700)
	now := monotonicMS()
	msg := fmt.Sprintf("TTS1 %d\n", now)
	if err := os.WriteFile(ttsLeaseF+".panel", []byte(msg), 0600); err == nil {
		if err := os.Rename(ttsLeaseF+".panel", ttsLeaseF); err == nil {
			lastLeaseMS.Store(now)
		}
	}
}

func startAliceMuteLoop() {
	// Default: mute stock Alice unless explicitly disabled ("0")
	muteMu.Lock()
	if b, err := os.ReadFile(muteAliceF); err == nil && strings.TrimSpace(string(b)) == "0" {
		muteAlice.Store(false)
	} else {
		muteAlice.Store(true)
		writeLeaseLocked()
	}
	muteMu.Unlock()

	go func() {
		ticker := time.NewTicker(1200 * time.Millisecond)
		defer ticker.Stop()
		for range ticker.C {
			muteMu.Lock()
			if muteAlice.Load() {
				writeLeaseLocked()
			}
			muteMu.Unlock()
		}
	}()
}

// runCmd executes a subprocess in its own process group with a strict timeout,
// WaitDelay, and bounded output capture (fixes P1-07 race & leaked grandchildren).
func runCmd(ctx context.Context, timeout time.Duration, name string, args ...string) (string, error) {
	cctx, cancel := context.WithTimeout(ctx, timeout)
	defer cancel()

	cmd := exec.CommandContext(cctx, name, args...)
	cmd.SysProcAttr = &syscall.SysProcAttr{Setpgid: true}
	cmd.Cancel = func() error {
		if cmd.Process != nil {
			_ = syscall.Kill(-cmd.Process.Pid, syscall.SIGTERM)
			time.AfterFunc(300*time.Millisecond, func() {
				_ = syscall.Kill(-cmd.Process.Pid, syscall.SIGKILL)
			})
		}
		return nil
	}
	cmd.WaitDelay = 1 * time.Second

	out := &limitedBuffer{max: 65536}
	cmd.Stdout = out
	cmd.Stderr = out

	err := cmd.Run()
	if errors.Is(cctx.Err(), context.DeadlineExceeded) {
		return out.buf.String(), fmt.Errorf("command timed out")
	}
	return out.buf.String(), err
}

func writeJSON(w http.ResponseWriter, code int, v any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.Header().Set("Cache-Control", "no-store")
	w.WriteHeader(code)
	_ = json.NewEncoder(w).Encode(v)
}

// decodeStrictJSON enforces size limit, disallows unknown fields, and requires single JSON value (P1-08).
func decodeStrictJSON(w http.ResponseWriter, r *http.Request, dst any) error {
	r.Body = http.MaxBytesReader(w, r.Body, 4096)
	dec := json.NewDecoder(r.Body)
	dec.DisallowUnknownFields()
	if err := dec.Decode(dst); err != nil {
		return err
	}
	var extra any
	if err := dec.Decode(&extra); err != io.EOF {
		return fmt.Errorf("trailing data")
	}
	return nil
}

func readMemInfo() (totalMB, availMB int) {
	b, err := os.ReadFile("/proc/meminfo")
	if err != nil {
		return 0, 0
	}
	for _, line := range strings.Split(string(b), "\n") {
		f := strings.Fields(line)
		if len(f) < 2 {
			continue
		}
		kb, _ := strconv.Atoi(f[1])
		switch f[0] {
		case "MemTotal:":
			totalMB = kb / 1024
		case "MemAvailable:":
			availMB = kb / 1024
		}
	}
	return totalMB, availMB
}

func readUptime() string {
	b, err := os.ReadFile("/proc/uptime")
	if err != nil {
		return "—"
	}
	parts := strings.Fields(string(b))
	if len(parts) == 0 {
		return "—"
	}
	secF, err := strconv.ParseFloat(parts[0], 64)
	if err != nil {
		return "—"
	}
	sec := int(secF)
	d := sec / 86400
	h := (sec % 86400) / 3600
	m := (sec % 3600) / 60
	if d > 0 {
		return fmt.Sprintf("%dд %dч", d, h)
	}
	if h > 0 {
		return fmt.Sprintf("%dч %dм", h, m)
	}
	return fmt.Sprintf("%d мин", m)
}

func readDisk(ctx context.Context) (avail, pct string) {
	out, err := runCmd(ctx, 3*time.Second, "df", "-h", "/bkupgrade")
	if err != nil {
		return "—", "—"
	}
	lines := strings.Split(strings.TrimSpace(out), "\n")
	if len(lines) < 2 {
		return "—", "—"
	}
	f := strings.Fields(lines[len(lines)-1])
	if len(f) >= 5 {
		return f[3], f[4]
	}
	return "—", "—"
}

func readIP(ctx context.Context) string {
	out, err := runCmd(ctx, 3*time.Second, "ip", "-4", "addr", "show", "wlan0")
	if err != nil {
		return ""
	}
	for _, line := range strings.Split(out, "\n") {
		line = strings.TrimSpace(line)
		if strings.HasPrefix(line, "inet ") {
			f := strings.Fields(line)
			if len(f) >= 2 {
				return strings.Split(f[1], "/")[0]
			}
		}
	}
	return ""
}

func applyVolume(ctx context.Context, level int) error {
	volMu.Lock()
	defer volMu.Unlock()

	if level < 0 {
		level = 0
	}
	if level > 100 {
		level = 100
	}
	master := 0
	if level > 0 {
		master = 25 + (level*75)/100
	}
	vendor := level * level
	if out, err := runCmd(ctx, 5*time.Second, "/system/vendor/quasar/set_volume.sh", strconv.Itoa(master)); err != nil {
		return fmt.Errorf("alsa mixer failed: %s (%w)", strings.TrimSpace(out), err)
	}
	tmp := "/data/quasar/last_vendor_volume.go.tmp"
	if err := os.WriteFile(tmp, []byte(fmt.Sprintf("%d\n", vendor)), 0644); err != nil {
		return err
	}
	if err := os.Rename(tmp, "/data/quasar/last_vendor_volume"); err != nil {
		return err
	}
	return nil
}

func readVolume() int {
	b, err := os.ReadFile("/data/quasar/last_vendor_volume")
	if err == nil {
		if v, err := strconv.Atoi(strings.TrimSpace(string(b))); err == nil {
			if v < 0 {
				v = 0
			}
			if v > 10000 {
				v = 10000
			}
			pct := int(math.Round(math.Sqrt(float64(v))))
			if pct >= 0 && pct <= 100 {
				return pct
			}
		}
	}
	return 35
}

func fileExists(p string) bool {
	_, err := os.Stat(p)
	return err == nil
}

func handleStatus(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodGet && r.Method != http.MethodHead {
		writeJSON(w, 405, map[string]string{"error": "method not allowed"})
		return
	}
	ctx := r.Context()
	hostname, _ := os.Hostname()
	totalMB, availMB := readMemInfo()
	diskAvail, diskPct := readDisk(ctx)

	agentConn := false
	phase := "stopped"
	voice := "cove"
	lastErr := ""
	if out, err := runCmd(ctx, 3*time.Second, dotBin, "status", dotState); err == nil {
		var ds map[string]any
		if json.Unmarshal([]byte(out), &ds) == nil {
			if v, ok := ds["agent_connected"].(bool); ok {
				agentConn = v
			}
			if v, ok := ds["phase"].(string); ok {
				phase = v
			}
			if v, ok := ds["error"].(string); ok && v != "" {
				lastErr = v
			}
			if lastErr == "" {
				if lc, ok := ds["last_call"].(map[string]any); ok {
					if v, ok := lc["error"].(string); ok && v != "" {
						lastErr = v
					}
				}
			}
			if st, ok := ds["settings"].(map[string]any); ok {
				if vv, ok := st["voice"].(string); ok && vv != "" {
					voice = vv
				}
			}
		}
	}

	activeMode := "chat"
	if b, err := os.ReadFile(activeModeF); err == nil {
		m := strings.TrimSpace(string(b))
		if m == "chat" || m == "dot" {
			activeMode = m
		}
	}

	wakeRunning := false
	if out, err := runCmd(ctx, 2*time.Second, wakeSvc, "status"); err == nil && strings.Contains(out, "running") {
		wakeRunning = true
	}

	stopEnabled := false
	if b, err := os.ReadFile(dotEnv); err == nil && strings.Contains(string(b), "ALISA_STOP_DIR=") {
		stopEnabled = true
	}

	leaseAge := int64(-1)
	if last := lastLeaseMS.Load(); last > 0 && fileExists(ttsLeaseF) {
		now := monotonicMS()
		if now >= last {
			leaseAge = int64(now - last)
		}
	}

	incallSt := "idle"
	if phase == "active" || phase == "connecting" {
		if b, err := os.ReadFile(incallState); err == nil {
			fields := strings.Fields(string(b))
			if len(fields) >= 2 {
				st, pidStr := fields[0], fields[1]
				if cmd, err := os.ReadFile("/proc/" + pidStr + "/cmdline"); err == nil &&
					strings.Contains(string(cmd), "dot-stop-detector") {
					incallSt = st
				} else {
					_ = os.Remove(incallState)
				}
			} else {
				_ = os.Remove(incallState)
			}
		}
	} else if fileExists(incallState) {
		// Clean up stale incall.state left after an abrupt signal termination (P2-05)
		_ = os.Remove(incallState)
	}

	writeJSON(w, 200, map[string]any{
		"hostname":          hostname,
		"ip":                readIP(ctx),
		"ram_total_mb":      totalMB,
		"ram_avail_mb":      availMB,
		"disk_avail":        diskAvail,
		"disk_pct":          diskPct,
		"uptime":            readUptime(),
		"volume":            readVolume(),
		"agent_connected":   agentConn,
		"phase":             phase,
		"active_mode":       activeMode,
		"last_error":        lastErr,
		"voice":             voice,
		"wake_running":      wakeRunning,
		"wake_socket_ready": wakeRunning && phase == "idle" && fileExists(micSockF),
		"sherpa_rt_ready":   fileExists(sherpaRtSo),
		"stop_enabled":      stopEnabled,
		"incall_state":      incallSt,
		"mute_alice":        muteAlice.Load(),
		"sounds_enabled":    readBoolFlag(soundsF, true),
		"greetings_enabled": readBoolFlag(greetingsF, true),
		"tts_lease_age_ms":  leaseAge,
		"vpn":               readVPNStatus(),
	})
}

func readBoolFlag(path string, def bool) bool {
	b, err := os.ReadFile(path)
	if err != nil {
		return def
	}
	s := strings.TrimSpace(string(b))
	if s == "0" {
		return false
	}
	if s == "1" {
		return true
	}
	return def
}

func writeBoolFlag(path string, on bool) error {
	val := "0\n"
	if on {
		val = "1\n"
	}
	tmp := path + ".tmp"
	if err := os.WriteFile(tmp, []byte(val), 0644); err != nil {
		return err
	}
	return os.Rename(tmp, path)
}

func handleSounds(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		writeJSON(w, 405, map[string]string{"error": "method not allowed"})
		return
	}
	var req struct {
		Sounds    *bool `json:"sounds"`
		Greetings *bool `json:"greetings"`
	}
	if err := decodeStrictJSON(w, r, &req); err != nil || (req.Sounds == nil && req.Greetings == nil) {
		writeJSON(w, 400, map[string]string{"error": "missing sounds or greetings field"})
		return
	}
	cfgMu.Lock()
	defer cfgMu.Unlock()
	if req.Sounds != nil {
		if err := writeBoolFlag(soundsF, *req.Sounds); err != nil {
			writeJSON(w, 500, map[string]string{"error": err.Error()})
			return
		}
	}
	if req.Greetings != nil {
		if err := writeBoolFlag(greetingsF, *req.Greetings); err != nil {
			writeJSON(w, 500, map[string]string{"error": err.Error()})
			return
		}
		if !*req.Greetings {
			_ = os.Remove("/tmp/alisa-standalone/dot_connected.pcm")
		}
	}
	writeJSON(w, 200, map[string]any{
		"ok":                true,
		"sounds_enabled":    readBoolFlag(soundsF, true),
		"greetings_enabled": readBoolFlag(greetingsF, true),
	})
}

// wavToDotPCM converts a 16-bit mono/stereo 24kHz or 48kHz WAV into raw 48kHz stereo s16le PCM
// (the exact format required by alisa-standalone's DOT_SOUND_CONNECTED), with 40ms lead silence.
func wavToDotPCM(inPath, outPath string) error {
	data, err := os.ReadFile(inPath)
	if err != nil {
		return err
	}
	if len(data) < 44 || string(data[0:4]) != "RIFF" || string(data[8:12]) != "WAVE" {
		return errors.New("invalid wav header")
	}
	var channels, sampleRate, bitsPerSample uint32
	var pcm []byte
	pos := 12
	for pos+8 <= len(data) {
		id := string(data[pos : pos+4])
		sz := int(binary.LittleEndian.Uint32(data[pos+4 : pos+8]))
		pos += 8
		if sz < 0 || pos+sz > len(data) {
			break
		}
		if id == "fmt " && sz >= 16 {
			channels = uint32(binary.LittleEndian.Uint16(data[pos+2 : pos+4]))
			sampleRate = binary.LittleEndian.Uint32(data[pos+4 : pos+8])
			bitsPerSample = uint32(binary.LittleEndian.Uint16(data[pos+14 : pos+16]))
		} else if id == "data" {
			pcm = data[pos : pos+sz]
			break
		}
		pos += sz
		if sz%2 == 1 {
			pos++
		}
	}
	if len(pcm) == 0 || bitsPerSample != 16 || (channels != 1 && channels != 2) || sampleRate == 0 {
		return errors.New("unsupported wav format")
	}
	frameBytes := int(channels) * 2
	inFrames := len(pcm) / frameBytes
	if inFrames == 0 {
		return errors.New("empty wav")
	}
	// Linear resample to 48000 Hz stereo s16le with 40ms leading silence (1920 frames)
	const leadFrames = 1920
	outFrames := int(math.Round(float64(inFrames) * 48000.0 / float64(sampleRate)))
	out := make([]byte, (leadFrames+outFrames)*4)
	readSample := func(frame, ch int) int16 {
		if frame >= inFrames {
			frame = inFrames - 1
		}
		if ch >= int(channels) {
			ch = 0
		}
		off := frame*frameBytes + ch*2
		return int16(binary.LittleEndian.Uint16(pcm[off : off+2]))
	}
	ratio := float64(sampleRate) / 48000.0
	for i := 0; i < outFrames; i++ {
		srcPos := float64(i) * ratio
		idx := int(srcPos)
		frac := srcPos - float64(idx)
		for ch := 0; ch < 2; ch++ {
			s0 := float64(readSample(idx, ch))
			s1 := float64(readSample(idx+1, ch))
			v := int(math.Round(s0*(1.0-frac) + s1*frac))
			if v > 32767 {
				v = 32767
			} else if v < -32768 {
				v = -32768
			}
			off := (leadFrames+i)*4 + ch*2
			binary.LittleEndian.PutUint16(out[off:off+2], uint16(int16(v)))
		}
	}
	tmp := outPath + ".tmp"
	if err := os.WriteFile(tmp, out, 0600); err != nil {
		return err
	}
	return os.Rename(tmp, outPath)
}

// injectMicPCM streams a 16kHz mono s16le PCM utterance directly into alisa-standalone's
// microphone.sock at real-time pace (160 samples = 320 bytes per 10ms) while temporarily
// holding off vqe_tap.so via a short-TTL /tmp/alisa-standalone/mic.inject lease.
func injectMicPCM(pcmPath, expectedGen string) error {
	raw, err := os.ReadFile(pcmPath)
	if err != nil {
		return err
	}
	// Never keep recorded user wake audio on tmpfs longer than needed
	if strings.HasPrefix(pcmPath, "/tmp/alisa-standalone/wake_utt") {
		_ = os.Remove(pcmPath)
	}
	if len(raw) < 320 {
		return errors.New("pcm too short")
	}
	// Cap to 2.5s (80000 bytes) + 350ms trailing silence (11200 bytes) so OpenAI server VAD triggers crisply
	if len(raw) > 80000 {
		raw = raw[len(raw)-80000:]
	}
	if len(raw)%2 == 1 {
		raw = raw[:len(raw)-1]
	}
	buf := make([]byte, len(raw)+11200)
	copy(buf, raw)

	genStillValid := func() bool {
		if expectedGen == "" {
			return true
		}
		b, err := os.ReadFile(callGenF)
		if err != nil {
			return false
		}
		return strings.TrimSpace(string(b)) == expectedGen
	}
	if !genStillValid() {
		return nil
	}

	writeInjectLease := func() {
		msg := fmt.Sprintf("INJ %d\n", monotonicMS())
		tmp := micInjectF + ".tmp"
		if os.WriteFile(tmp, []byte(msg), 0600) == nil {
			_ = os.Rename(tmp, micInjectF)
		}
	}

	writeInjectLease()
	defer os.Remove(micInjectF)
	// Allow vqe_tap.so's 20ms cached check to observe the lease before first datagram
	time.Sleep(25 * time.Millisecond)

	conn, err := net.Dial("unixgram", micSockF)
	if err != nil {
		return err
	}
	defer conn.Close()

	ticker := time.NewTicker(10 * time.Millisecond)
	defer ticker.Stop()
	const chunkBytes = 320 // 160 samples @ 16kHz = 10ms
	frame := 0
	for off := 0; off+chunkBytes <= len(buf); off += chunkBytes {
		if frame%10 == 0 {
			if !genStillValid() {
				return nil
			}
			writeInjectLease()
		}
		_, _ = conn.Write(buf[off : off+chunkBytes])
		frame++
		<-ticker.C
	}
	return nil
}

func handleCall(action string) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			writeJSON(w, 405, map[string]string{"error": "method not allowed"})
			return
		}
		callMu.Lock()
		defer callMu.Unlock()

		out, err := runCmd(r.Context(), 15*time.Second, dispatchBin, action, dotState)
		if err != nil {
			msg := strings.TrimSpace(out)
			if msg == "" {
				msg = err.Error()
			}
			writeJSON(w, 500, map[string]string{"error": msg})
			return
		}
		writeJSON(w, 200, map[string]any{"ok": true})
	}
}

func handleVoice(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		writeJSON(w, 405, map[string]string{"error": "method not allowed"})
		return
	}
	var req struct {
		Voice *string `json:"voice"`
	}
	if err := decodeStrictJSON(w, r, &req); err != nil || req.Voice == nil || !allowedVoices[*req.Voice] {
		writeJSON(w, 400, map[string]string{"error": "invalid voice"})
		return
	}
	out, err := runCmd(r.Context(), 8*time.Second, dotBin, "voice", dotState, *req.Voice)
	if err != nil {
		writeJSON(w, 500, map[string]string{"error": strings.TrimSpace(out)})
		return
	}
	writeJSON(w, 200, map[string]any{"ok": true, "voice": *req.Voice})
}

func handleMuteAlice(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		writeJSON(w, 405, map[string]string{"error": "method not allowed"})
		return
	}
	var req struct {
		Enabled *bool `json:"enabled"`
	}
	if err := decodeStrictJSON(w, r, &req); err != nil || req.Enabled == nil {
		writeJSON(w, 400, map[string]string{"error": "missing or invalid enabled field"})
		return
	}

	muteMu.Lock()
	defer muteMu.Unlock()

	val := "0\n"
	if *req.Enabled {
		val = "1\n"
	}
	if err := os.WriteFile(muteAliceF+".tmp", []byte(val), 0600); err != nil {
		writeJSON(w, 500, map[string]string{"error": err.Error()})
		return
	}
	if err := os.Rename(muteAliceF+".tmp", muteAliceF); err != nil {
		writeJSON(w, 500, map[string]string{"error": err.Error()})
		return
	}

	muteAlice.Store(*req.Enabled)
	if *req.Enabled {
		writeLeaseLocked()
	} else {
		_ = os.Remove(ttsLeaseF)
		lastLeaseMS.Store(0)
	}
	writeJSON(w, 200, map[string]any{"ok": true, "enabled": *req.Enabled})
}

func handleWake(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		writeJSON(w, 405, map[string]string{"error": "method not allowed"})
		return
	}
	var req struct {
		Enabled *bool `json:"enabled"`
	}
	if err := decodeStrictJSON(w, r, &req); err != nil || req.Enabled == nil {
		writeJSON(w, 400, map[string]string{"error": "missing or invalid enabled field"})
		return
	}
	cfgMu.Lock()
	defer cfgMu.Unlock()

	action := "stop"
	if *req.Enabled {
		action = "start"
	}
	out, err := runCmd(r.Context(), 12*time.Second, wakeSvc, action)
	if err != nil {
		writeJSON(w, 500, map[string]string{"error": strings.TrimSpace(out) + " " + err.Error()})
		return
	}
	writeJSON(w, 200, map[string]any{"ok": true, "enabled": *req.Enabled})
}

func handleStopDetector(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		writeJSON(w, 405, map[string]string{"error": "method not allowed"})
		return
	}
	var req struct {
		Enabled *bool `json:"enabled"`
	}
	if err := decodeStrictJSON(w, r, &req); err != nil || req.Enabled == nil {
		writeJSON(w, 400, map[string]string{"error": "missing or invalid enabled field"})
		return
	}
	cfgMu.Lock()
	defer cfgMu.Unlock()

	ctx := r.Context()
	origBytes, err := os.ReadFile(dotEnv)
	if err != nil {
		writeJSON(w, 500, map[string]string{"error": "cannot read runtime.env"})
		return
	}

	// Preserve previous wake state so disabling wake stays respected (P1-08)
	wasWakeRunning := false
	if out, err := runCmd(ctx, 2*time.Second, wakeSvc, "status"); err == nil && strings.Contains(out, "running") {
		wasWakeRunning = true
	}

	var kept []string
	for _, line := range strings.Split(string(origBytes), "\n") {
		if strings.TrimSpace(line) == "" || strings.Contains(line, "ALISA_STOP_DIR=") {
			continue
		}
		kept = append(kept, line)
	}
	if *req.Enabled {
		kept = append(kept, "export ALISA_STOP_DIR="+stopDir)
	}
	data := strings.Join(kept, "\n") + "\n"
	tmpEnv := dotEnv + ".tmp"
	if err := os.WriteFile(tmpEnv, []byte(data), 0600); err != nil {
		writeJSON(w, 500, map[string]string{"error": err.Error()})
		return
	}
	if err := os.Rename(tmpEnv, dotEnv); err != nil {
		_ = os.Remove(tmpEnv)
		writeJSON(w, 500, map[string]string{"error": err.Error()})
		return
	}

	rollbackEnv := func() string {
		if e1 := os.WriteFile(tmpEnv, origBytes, 0600); e1 != nil {
			return " (rollback write failed: " + e1.Error() + ")"
		}
		if e2 := os.Rename(tmpEnv, dotEnv); e2 != nil {
			_ = os.Remove(tmpEnv)
			return " (rollback rename failed: " + e2.Error() + ")"
		}
		return ""
	}

	if wasWakeRunning {
		if out, err := runCmd(ctx, 12*time.Second, wakeSvc, "stop"); err != nil {
			rb := rollbackEnv()
			writeJSON(w, 500, map[string]string{"error": "wake stop failed: " + strings.TrimSpace(out) + rb})
			return
		}
	}

	if out, err := runCmd(ctx, 25*time.Second, dotRun, "stop"); err != nil {
		rb := rollbackEnv()
		if wasWakeRunning {
			_, _ = runCmd(context.Background(), 10*time.Second, wakeSvc, "start")
		}
		writeJSON(w, 500, map[string]string{"error": "runtime stop failed: " + strings.TrimSpace(out) + rb})
		return
	}

	if out, err := runCmd(ctx, 45*time.Second, dotRun, "start"); err != nil {
		rb := rollbackEnv()
		_, _ = runCmd(context.Background(), 40*time.Second, dotRun, "start")
		if wasWakeRunning {
			_, _ = runCmd(context.Background(), 10*time.Second, wakeSvc, "start")
		}
		writeJSON(w, 500, map[string]string{"error": "runtime start failed: " + strings.TrimSpace(out) + rb})
		return
	}

	if wasWakeRunning {
		if out, err := runCmd(ctx, 12*time.Second, wakeSvc, "start"); err != nil {
			rb := rollbackEnv()
			_, _ = runCmd(context.Background(), 25*time.Second, dotRun, "stop")
			_, _ = runCmd(context.Background(), 40*time.Second, dotRun, "start")
			_, _ = runCmd(context.Background(), 10*time.Second, wakeSvc, "start")
			writeJSON(w, 500, map[string]string{"error": "wake restart failed: " + strings.TrimSpace(out) + rb})
			return
		}
	}
	writeJSON(w, 200, map[string]any{"ok": true, "enabled": *req.Enabled})
}

func handleVolume(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		writeJSON(w, 405, map[string]string{"error": "method not allowed"})
		return
	}
	var req struct {
		Level *int `json:"level"`
	}
	if err := decodeStrictJSON(w, r, &req); err != nil || req.Level == nil || *req.Level < 0 || *req.Level > 100 {
		writeJSON(w, 400, map[string]string{"error": "invalid volume"})
		return
	}
	if err := applyVolume(r.Context(), *req.Level); err != nil {
		writeJSON(w, 500, map[string]string{"error": err.Error()})
		return
	}
	writeJSON(w, 200, map[string]any{"ok": true, "level": *req.Level})
}

func handleLedTest(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		writeJSON(w, 405, map[string]string{"error": "method not allowed"})
		return
	}
	// Do not fight indicator.sh during an active or connecting call (P1-06)
	if out, err := runCmd(r.Context(), 2*time.Second, dotBin, "status", dotState); err == nil {
		if strings.Contains(out, `"phase": "active"`) || strings.Contains(out, `"phase": "connecting"`) {
			writeJSON(w, 409, map[string]string{"error": "LED busy during active call"})
			return
		}
	}
	if !ledMu.TryLock() {
		writeJSON(w, 200, map[string]any{"ok": true, "busy": true})
		return
	}
	go func() {
		defer ledMu.Unlock()
		ctx, cancel := context.WithTimeout(context.Background(), 3500*time.Millisecond)
		defer cancel()
		cmd := exec.CommandContext(ctx, "/system/vendor/quasar/led_util", "/system/vendor/quasar/ledpatterns/alice_pro_speaking.led")
		cmd.Env = append(os.Environ(), "LD_LIBRARY_PATH=/system/vendor/quasar/libs")
		if err := cmd.Start(); err == nil {
			time.Sleep(2200 * time.Millisecond)
			_ = cmd.Process.Signal(syscall.SIGTERM)
			done := make(chan error, 1)
			go func() { done <- cmd.Wait() }()
			select {
			case <-done:
			case <-time.After(800 * time.Millisecond):
				_ = cmd.Process.Kill()
				<-done
			}
		}
		// Flush 1 all-black frame so hardware I2C LEDs turn completely off
		clearCtx, clearCancel := context.WithTimeout(context.Background(), 500*time.Millisecond)
		defer clearCancel()
		clr := exec.CommandContext(clearCtx, "/system/vendor/quasar/led_util", "/system/vendor/quasar/ledpatterns/unmute.led")
		clr.Env = append(os.Environ(), "LD_LIBRARY_PATH=/system/vendor/quasar/libs")
		if err := clr.Start(); err == nil {
			time.Sleep(85 * time.Millisecond)
			_ = clr.Process.Signal(syscall.SIGTERM)
			_ = clr.Wait()
		}
	}()
	writeJSON(w, 200, map[string]any{"ok": true})
}

func handleReboot(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		writeJSON(w, 405, map[string]string{"error": "method not allowed"})
		return
	}
	writeJSON(w, 200, map[string]any{"ok": true})
	go func() {
		time.Sleep(500 * time.Millisecond)
		_, _ = runCmd(context.Background(), 10*time.Second, "sh", "-c", "sync && reboot")
	}()
}

// startAutoHangupLoop closes forgotten active calls after 90s of observed audio inactivity (P1-11).
// Tracks session identity (pid + calls), accumulates silent duration ONLY across successful polls,
// and monitors audible_blocks + microphone_nonzero (excluding WebRTC comfort-noise RTP sent/recv).
func startAutoHangupLoop() {
	go func() {
		var sessionKey string
		var lastSig string
		var lastGoodPoll time.Time
		var silentDur time.Duration
		ticker := time.NewTicker(5 * time.Second)
		defer ticker.Stop()

		for range ticker.C {
			out, err := runCmd(context.Background(), 3*time.Second, dotBin, "status", dotState)
			if err != nil {
				// Status read failed: pause silence timer instead of charging wall time
				lastGoodPoll = time.Time{}
				continue
			}
			var ds map[string]any
			if json.Unmarshal([]byte(out), &ds) != nil {
				lastGoodPoll = time.Time{}
				continue
			}
			now := time.Now()
			phase, _ := ds["phase"].(string)
			if phase != "active" {
				sessionKey = ""
				lastSig = ""
				lastGoodPoll = time.Time{}
				silentDur = 0
				continue
			}
			pidVal, _ := ds["pid"].(float64)
			callsVal, _ := ds["calls"].(float64)
			curKey := fmt.Sprintf("%.0f:%.0f", pidVal, callsVal)

			var audible float64
			hasCounters := false
			if audio, ok := ds["audio"].(map[string]any); ok {
				if v, ok := audio["audible_blocks"].(float64); ok {
					audible = v
					hasCounters = true
				}
			}
			if !hasCounters {
				lastGoodPoll = now
				silentDur = 0
				continue
			}

			sig := fmt.Sprintf("%.0f", audible)
			if curKey != sessionKey || sig != lastSig {
				sessionKey = curKey
				lastSig = sig
				lastGoodPoll = now
				silentDur = 0
				continue
			}
			if !lastGoodPoll.IsZero() {
				delta := now.Sub(lastGoodPoll)
				if delta > 0 && delta <= 15*time.Second {
					silentDur += delta
				}
			}
			lastGoodPoll = now
			if silentDur >= 90*time.Second {
				fmt.Println("auto-hangup: 90s inactivity reached; closing call")
				if _, err := runCmd(context.Background(), 8*time.Second, dispatchBin, "close", dotState); err == nil {
					sessionKey = ""
					lastSig = ""
					lastGoodPoll = time.Time{}
					silentDur = 0
				}
			}
		}
	}()
}

// startWifiGuard keeps the speaker on the locked SSID without hammering flash or
// interrupting active WPA association handshakes (P1-10).
func startWifiGuard() {
	go func() {
		ticker := time.NewTicker(10 * time.Second)
		defer ticker.Stop()
		failStreak := 0
		skipTicks := 0

		for range ticker.C {
			if skipTicks > 0 {
				skipTicks--
				continue
			}
			b, err := os.ReadFile(lockSSIDF)
			if err != nil {
				continue
			}
			want := strings.TrimSpace(string(b))
			if want == "" {
				continue
			}
			ctx := context.Background()
			st, err := runCmd(ctx, 3*time.Second, "wpa_cli", "-i", "wlan0", "status")
			if err != nil {
				continue
			}
			curSSID := ""
			wpaState := ""
			curID := ""
			for _, line := range strings.Split(st, "\n") {
				if strings.HasPrefix(line, "ssid=") {
					curSSID = strings.TrimSpace(strings.TrimPrefix(line, "ssid="))
				} else if strings.HasPrefix(line, "wpa_state=") {
					wpaState = strings.TrimSpace(strings.TrimPrefix(line, "wpa_state="))
				} else if strings.HasPrefix(line, "id=") {
					curID = strings.TrimSpace(strings.TrimPrefix(line, "id="))
				}
			}

			// Never interrupt an ongoing handshake / association
			switch wpaState {
			case "AUTHENTICATING", "ASSOCIATING", "ASSOCIATED", "4WAY_HANDSHAKE", "GROUP_HANDSHAKE":
				continue
			}

			listOut, err := runCmd(ctx, 3*time.Second, "wpa_cli", "-i", "wlan0", "list_networks")
			if err != nil {
				continue
			}
			wantID := ""
			var foreignIDs []string
			for idx, line := range strings.Split(listOut, "\n") {
				if idx == 0 {
					continue
				}
				cols := strings.Split(line, "\t")
				if len(cols) < 2 {
					continue
				}
				id := strings.TrimSpace(cols[0])
				ssid := strings.TrimSpace(cols[1])
				if id == "" {
					continue
				}
				if ssid == want {
					if wantID == "" || id == curID {
						wantID = id
					}
				} else {
					foreignIDs = append(foreignIDs, id)
				}
			}
			if wantID == "" {
				continue
			}

			removedForeign := false
			hadError := false
			for _, fid := range foreignIDs {
				out, err := runCmd(ctx, 3*time.Second, "wpa_cli", "-i", "wlan0", "remove_network", fid)
				if err == nil && strings.Contains(out, "OK") {
					removedForeign = true
				} else {
					hadError = true
				}
			}

			if curSSID != want || wpaState != "COMPLETED" {
				o1, e1 := runCmd(ctx, 3*time.Second, "wpa_cli", "-i", "wlan0", "set_network", wantID, "priority", "9999")
				o2, e2 := runCmd(ctx, 3*time.Second, "wpa_cli", "-i", "wlan0", "enable_network", wantID)
				o3, e3 := runCmd(ctx, 3*time.Second, "wpa_cli", "-i", "wlan0", "select_network", wantID)
				if !(e1 == nil && e2 == nil && e3 == nil &&
					strings.Contains(o1, "OK") && strings.Contains(o2, "OK") && strings.Contains(o3, "OK")) {
					hadError = true
				} else {
					// Still not COMPLETED yet: back off rather than hammering select/save every tick (P1-10)
					failStreak++
					skipTicks = failStreak
					if skipTicks > 6 {
						skipTicks = 6
					}
				}
			} else {
				failStreak = 0
			}

			// Only write flash config when a foreign network was actually removed (P1-10)
			if removedForeign {
				_, _ = runCmd(ctx, 3*time.Second, "wpa_cli", "-i", "wlan0", "save_config")
			}
			if hadError {
				failStreak++
				skipTicks = failStreak
				if skipTicks > 6 {
					skipTicks = 6
				}
			}
		}
	}()
}

func main() {
	if len(os.Args) == 4 && os.Args[1] == "--wav2pcm" {
		if err := wavToDotPCM(os.Args[2], os.Args[3]); err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(1)
		}
		return
	}
	if (len(os.Args) == 3 || len(os.Args) == 4) && os.Args[1] == "--inject-mic" {
		gen := ""
		if len(os.Args) == 4 {
			gen = os.Args[3]
		}
		if err := injectMicPCM(os.Args[2], gen); err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(1)
		}
		return
	}
	startAliceMuteLoop()
	startAutoHangupLoop()
	startWifiGuard()
	mux := http.NewServeMux()
	mux.HandleFunc("/", func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path != "/" {
			http.NotFound(w, r)
			return
		}
		if r.Method != http.MethodGet && r.Method != http.MethodHead {
			writeJSON(w, 405, map[string]string{"error": "method not allowed"})
			return
		}
		w.Header().Set("Content-Type", "text/html; charset=utf-8")
		w.Header().Set("Cache-Control", "no-store")
		_, _ = w.Write(indexHTML)
	})
	mux.HandleFunc("/api/status", handleStatus)
	mux.HandleFunc("/api/call/chat", handleCall("open-chat"))
	mux.HandleFunc("/api/call/dot", handleCall("open-dot"))
	mux.HandleFunc("/api/call/new-chat", handleCall("new-chat"))
	mux.HandleFunc("/api/call/close", handleCall("close"))
	mux.HandleFunc("/api/voice", handleVoice)
	mux.HandleFunc("/api/mute-alice", handleMuteAlice)
	mux.HandleFunc("/api/sounds", handleSounds)
	mux.HandleFunc("/api/wake", handleWake)
	mux.HandleFunc("/api/stop-detector", handleStopDetector)
	mux.HandleFunc("/api/volume", handleVolume)
	mux.HandleFunc("/api/vpn/save", handleVPNSave)
	mux.HandleFunc("/api/vpn/disable", handleVPNDisable)
	mux.HandleFunc("/api/vpn/test", handleVPNTest)
	mux.HandleFunc("/api/led-test", handleLedTest)
	mux.HandleFunc("/api/reboot", handleReboot)

	addr := os.Getenv("PANEL_LISTEN")
	if addr == "" {
		addr = "0.0.0.0:8080"
	}
	srv := &http.Server{
		Addr:              addr,
		Handler:           mux,
		ReadHeaderTimeout: 5 * time.Second,
		ReadTimeout:       10 * time.Second,
		WriteTimeout:      105 * time.Second,
		IdleTimeout:       60 * time.Second,
	}
	fmt.Println("station-panel listening on", addr)
	if err := srv.ListenAndServe(); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
