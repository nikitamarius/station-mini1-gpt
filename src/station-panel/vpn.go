package main

import (
	"context"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"
)

const (
	vpnDir        = "/data/opt/station-vpn"
	vpnConfigPath = "/data/opt/station-vpn/config.json"
	vpnMetaPath   = "/data/opt/station-vpn/meta.json"
	vpnEnabledF   = "/data/opt/station-vpn/enabled"
	vpnScript     = "/data/opt/station-vpn/vpn.sh"
	vpnPidFile    = "/tmp/station-vpn.pid"
	vpnSocksAddr  = "127.0.0.1:18081"
)

var vpnMu sync.Mutex

type vpnMeta struct {
	Protocol string `json:"protocol"`
	Host     string `json:"host"`
	Label    string `json:"label"`
}

type vpnStatus struct {
	Installed bool   `json:"installed"`
	Enabled   bool   `json:"enabled"`
	Running   bool   `json:"running"`
	Protocol  string `json:"protocol"`
	Host      string `json:"host"`
	Label     string `json:"label"`
}

func readVPNMeta() vpnMeta {
	var m vpnMeta
	if b, err := os.ReadFile(vpnMetaPath); err == nil {
		_ = json.Unmarshal(b, &m)
	}
	return m
}

func vpnProcessRunning() bool {
	b, err := os.ReadFile(vpnPidFile)
	if err != nil {
		return false
	}
	pid := strings.TrimSpace(string(b))
	if pid == "" {
		return false
	}
	cmd, err := os.ReadFile("/proc/" + pid + "/cmdline")
	return err == nil && strings.Contains(string(cmd), "sing-box")
}

func readVPNStatus() vpnStatus {
	meta := readVPNMeta()
	_, err := os.Stat(vpnScript)
	installed := err == nil
	enabled := false
	if b, err := os.ReadFile(vpnEnabledF); err == nil && strings.TrimSpace(string(b)) == "1" {
		enabled = true
	}
	return vpnStatus{
		Installed: installed,
		Enabled:   enabled,
		Running:   vpnProcessRunning(),
		Protocol:  meta.Protocol,
		Host:      meta.Host,
		Label:     meta.Label,
	}
}

func decodeBase64Flexible(s string) (string, error) {
	s = strings.TrimSpace(s)
	s = strings.ReplaceAll(s, "-", "+")
	s = strings.ReplaceAll(s, "_", "/")
	if m := len(s) % 4; m != 0 {
		s += strings.Repeat("=", 4-m)
	}
	b, err := base64.StdEncoding.DecodeString(s)
	if err != nil {
		return "", err
	}
	return string(b), nil
}

func parsePort(p string, def int) (int, error) {
	if p == "" {
		return def, nil
	}
	n, err := strconv.Atoi(p)
	if err != nil || n < 1 || n > 65535 {
		return 0, fmt.Errorf("некорректный порт: %s", p)
	}
	return n, nil
}

func isSupportedVPNScheme(line string) bool {
	low := strings.ToLower(strings.TrimSpace(line))
	for _, pfx := range []string{"vless://", "hysteria2://", "hy2://", "trojan://", "ss://", "socks5://", "socks://", "http://"} {
		if strings.HasPrefix(low, pfx) {
			return true
		}
	}
	return false
}

func resolveSubscription(ctx context.Context, subURL string) (string, error) {
	cctx, cancel := context.WithTimeout(ctx, 12*time.Second)
	defer cancel()
	req, err := http.NewRequestWithContext(cctx, http.MethodGet, subURL, nil)
	if err != nil {
		return "", err
	}
	req.Header.Set("User-Agent", "sing-box/1.11")
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		return "", fmt.Errorf("не удалось загрузить подписку: %w", err)
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return "", fmt.Errorf("подписка вернула HTTP %d", resp.StatusCode)
	}
	raw, err := io.ReadAll(io.LimitReader(resp.Body, 512*1024))
	if err != nil {
		return "", err
	}
	text := strings.TrimSpace(string(raw))
	if !strings.Contains(text, "://") {
		if dec, err := decodeBase64Flexible(text); err == nil {
			text = dec
		}
	}
	for _, line := range strings.Split(text, "\n") {
		line = strings.TrimSpace(line)
		if isSupportedVPNScheme(line) {
			return line, nil
		}
	}
	return "", errors.New("в подписке не найдено поддерживаемых ключей (vless / hy2 / trojan / ss)")
}

func buildTransport(q url.Values, server string) map[string]any {
	netType := strings.ToLower(q.Get("type"))
	switch netType {
	case "ws":
		tr := map[string]any{"type": "ws"}
		if p := q.Get("path"); p != "" {
			tr["path"] = p
		}
		if h := q.Get("host"); h != "" {
			tr["headers"] = map[string]string{"Host": h}
		}
		return tr
	case "grpc":
		tr := map[string]any{"type": "grpc"}
		if sn := q.Get("serviceName"); sn != "" {
			tr["service_name"] = sn
		}
		return tr
	case "httpupgrade":
		tr := map[string]any{"type": "httpupgrade"}
		if p := q.Get("path"); p != "" {
			tr["path"] = p
		}
		if h := q.Get("host"); h != "" {
			tr["host"] = h
		} else {
			tr["host"] = server
		}
		return tr
	}
	return nil
}

func parseVPNLinkToOutbound(raw string) (map[string]any, vpnMeta, error) {
	link := strings.TrimSpace(raw)
	if link == "" {
		return nil, vpnMeta{}, errors.New("вставьте VPN-ссылку (vless://, hy2://, trojan://, ss:// или подписку https://)")
	}
	u, err := url.Parse(link)
	if err != nil {
		return nil, vpnMeta{}, fmt.Errorf("некорректная ссылка: %w", err)
	}
	scheme := strings.ToLower(u.Scheme)
	label, _ := url.QueryUnescape(strings.TrimSpace(u.Fragment))
	q := u.Query()

	switch scheme {
	case "vless":
		uuid := u.User.Username()
		host := u.Hostname()
		port, err := parsePort(u.Port(), 443)
		if err != nil || uuid == "" || host == "" {
			return nil, vpnMeta{}, errors.New("некорректная ссылка vless://")
		}
		out := map[string]any{
			"type":        "vless",
			"tag":         "proxy",
			"server":      host,
			"server_port": port,
			"uuid":        uuid,
		}
		if flow := q.Get("flow"); flow != "" {
			out["flow"] = flow
		}
		sec := strings.ToLower(q.Get("security"))
		if sec == "reality" || sec == "tls" {
			sni := q.Get("sni")
			if sni == "" {
				sni = q.Get("host")
			}
			if sni == "" {
				sni = host
			}
			tlsCfg := map[string]any{
				"enabled":     true,
				"server_name": sni,
			}
			fp := q.Get("fp")
			if fp == "" {
				fp = "chrome"
			}
			tlsCfg["utls"] = map[string]any{"enabled": true, "fingerprint": fp}
			if sec == "reality" {
				pbk := q.Get("pbk")
				if pbk == "" {
					return nil, vpnMeta{}, errors.New("в ссылке vless reality отсутствует параметр pbk")
				}
				tlsCfg["reality"] = map[string]any{
					"enabled":    true,
					"public_key": pbk,
					"short_id":   q.Get("sid"),
				}
			} else if q.Get("allowInsecure") == "1" || q.Get("insecure") == "1" {
				tlsCfg["insecure"] = true
			}
			out["tls"] = tlsCfg
		}
		if tr := buildTransport(q, host); tr != nil {
			out["transport"] = tr
		}
		return out, vpnMeta{Protocol: "VLESS", Host: fmt.Sprintf("%s:%d", host, port), Label: label}, nil

	case "hysteria2", "hy2":
		pass := u.User.Username()
		if p2, ok := u.User.Password(); ok && p2 != "" {
			pass = pass + ":" + p2
		}
		host := u.Hostname()
		port, err := parsePort(u.Port(), 443)
		if err != nil || pass == "" || host == "" {
			return nil, vpnMeta{}, errors.New("некорректная ссылка hysteria2://")
		}
		sni := q.Get("sni")
		if sni == "" {
			sni = host
		}
		tlsCfg := map[string]any{
			"enabled":     true,
			"server_name": sni,
		}
		if q.Get("insecure") == "1" || q.Get("allowInsecure") == "1" {
			tlsCfg["insecure"] = true
		}
		out := map[string]any{
			"type":        "hysteria2",
			"tag":         "proxy",
			"server":      host,
			"server_port": port,
			"password":    pass,
			"tls":         tlsCfg,
		}
		if obfs := q.Get("obfs"); obfs != "" && obfs != "none" {
			out["obfs"] = map[string]any{
				"type":     obfs,
				"password": q.Get("obfs-password"),
			}
		}
		return out, vpnMeta{Protocol: "Hysteria2", Host: fmt.Sprintf("%s:%d", host, port), Label: label}, nil

	case "trojan":
		pass := u.User.Username()
		host := u.Hostname()
		port, err := parsePort(u.Port(), 443)
		if err != nil || pass == "" || host == "" {
			return nil, vpnMeta{}, errors.New("некорректная ссылка trojan://")
		}
		sni := q.Get("sni")
		if sni == "" {
			sni = host
		}
		tlsCfg := map[string]any{
			"enabled":     true,
			"server_name": sni,
		}
		if q.Get("allowInsecure") == "1" || q.Get("insecure") == "1" {
			tlsCfg["insecure"] = true
		}
		out := map[string]any{
			"type":        "trojan",
			"tag":         "proxy",
			"server":      host,
			"server_port": port,
			"password":    pass,
			"tls":         tlsCfg,
		}
		if tr := buildTransport(q, host); tr != nil {
			out["transport"] = tr
		}
		return out, vpnMeta{Protocol: "Trojan", Host: fmt.Sprintf("%s:%d", host, port), Label: label}, nil

	case "ss":
		// Support both SIP002 ss://base64(method:pass)@host:port and legacy ss://base64(method:pass@host:port)
		var method, pass, host string
		var port int
		if u.Host != "" && u.User != nil && u.User.Username() != "" {
			host = u.Hostname()
			port, err = parsePort(u.Port(), 8388)
			if err != nil {
				return nil, vpnMeta{}, err
			}
			if p2, hasPass := u.User.Password(); hasPass {
				method, pass = u.User.Username(), p2
			} else {
				dec, err := decodeBase64Flexible(u.User.Username())
				if err != nil {
					return nil, vpnMeta{}, errors.New("некорректная ссылка ss://")
				}
				var ok bool
				method, pass, ok = strings.Cut(dec, ":")
				if !ok {
					return nil, vpnMeta{}, errors.New("некорректная ссылка ss://")
				}
			}
		} else {
			body := strings.TrimPrefix(link, "ss://")
			if i := strings.IndexByte(body, '#'); i >= 0 {
				body = body[:i]
			}
			dec, err := decodeBase64Flexible(body)
			if err != nil {
				return nil, vpnMeta{}, errors.New("некорректная ссылка ss://")
			}
			creds, addr, ok := strings.Cut(dec, "@")
			if !ok {
				return nil, vpnMeta{}, errors.New("некорректная ссылка ss://")
			}
			method, pass, ok = strings.Cut(creds, ":")
			if !ok {
				return nil, vpnMeta{}, errors.New("некорректная ссылка ss://")
			}
			h, pStr, err := net.SplitHostPort(addr)
			if err != nil {
				return nil, vpnMeta{}, errors.New("некорректный адрес в ss://")
			}
			host = h
			port, err = parsePort(pStr, 8388)
			if err != nil {
				return nil, vpnMeta{}, err
			}
		}
		out := map[string]any{
			"type":        "shadowsocks",
			"tag":         "proxy",
			"server":      host,
			"server_port": port,
			"method":      method,
			"password":    pass,
		}
		return out, vpnMeta{Protocol: "Shadowsocks", Host: fmt.Sprintf("%s:%d", host, port), Label: label}, nil

	case "socks5", "socks":
		host := u.Hostname()
		port, err := parsePort(u.Port(), 1080)
		if err != nil || host == "" {
			return nil, vpnMeta{}, errors.New("некорректная ссылка socks5://")
		}
		out := map[string]any{
			"type":        "socks",
			"tag":         "proxy",
			"server":      host,
			"server_port": port,
			"version":     "5",
		}
		if u.User != nil && u.User.Username() != "" {
			out["username"] = u.User.Username()
			if p, ok := u.User.Password(); ok {
				out["password"] = p
			}
		}
		return out, vpnMeta{Protocol: "SOCKS5", Host: fmt.Sprintf("%s:%d", host, port), Label: label}, nil

	case "http":
		host := u.Hostname()
		port, err := parsePort(u.Port(), 8080)
		if err != nil || host == "" {
			return nil, vpnMeta{}, errors.New("некорректная ссылка http://")
		}
		out := map[string]any{
			"type":        "http",
			"tag":         "proxy",
			"server":      host,
			"server_port": port,
		}
		if u.User != nil && u.User.Username() != "" {
			out["username"] = u.User.Username()
			if p, ok := u.User.Password(); ok {
				out["password"] = p
			}
		}
		return out, vpnMeta{Protocol: "HTTP Proxy", Host: fmt.Sprintf("%s:%d", host, port), Label: label}, nil

	default:
		return nil, vpnMeta{}, fmt.Errorf("неподдерживаемый протокол: %s (нужен vless, hy2, trojan, ss, socks5 или подписка https)", scheme)
	}
}

func buildSingBoxConfig(outbound map[string]any) ([]byte, error) {
	cfg := map[string]any{
		"log": map[string]any{
			"level":     "warn",
			"timestamp": true,
		},
		"dns": map[string]any{
			"servers": []map[string]any{
				{"tag": "remote", "address": "https://1.1.1.1/dns-query", "detour": "proxy"},
				{"tag": "local", "address": "1.1.1.1", "detour": "direct"},
			},
			"final": "remote",
		},
		"inbounds": []map[string]any{
			{
				"type":           "tun",
				"tag":            "tun-in",
				"interface_name": "alisa-gpt",
				"address":        []string{"172.19.0.1/30"},
				"mtu":            1280,
				"auto_route":     false,
				"stack":          "system",
				"sniff":          true,
			},
			{
				"type":        "socks",
				"tag":         "socks-in",
				"listen":      "127.0.0.1",
				"listen_port": 18081,
			},
		},
		"outbounds": []map[string]any{
			outbound,
			{"type": "direct", "tag": "direct"},
		},
		"route": map[string]any{
			"auto_detect_interface": true,
			"final":                 "proxy",
			"rules": []map[string]any{
				{"protocol": "dns", "action": "hijack-dns"},
				{"ip_is_private": true, "outbound": "direct"},
			},
		},
	}
	return json.MarshalIndent(cfg, "", "  ")
}

func testChatGPTReachability(ctx context.Context, useSocks bool) (bool, int64, string) {
	t0 := time.Now()
	cctx, cancel := context.WithTimeout(ctx, 8*time.Second)
	defer cancel()

	// Use alisa-standalone vpn-health or lightweight HTTPS probe via curl/wget/Go http
	var client *http.Client
	if useSocks {
		client = &http.Client{
			Timeout: 8 * time.Second,
			Transport: &http.Transport{
				DialContext: func(dctx context.Context, network, addr string) (net.Conn, error) {
					return dialSOCKS5(dctx, vpnSocksAddr, addr)
				},
			},
		}
	} else {
		client = &http.Client{Timeout: 8 * time.Second}
	}
	req, err := http.NewRequestWithContext(cctx, http.MethodGet, "https://chatgpt.com/cdn-cgi/trace", nil)
	if err != nil {
		return false, 0, err.Error()
	}
	resp, err := client.Do(req)
	if err != nil {
		return false, time.Since(t0).Milliseconds(), err.Error()
	}
	defer resp.Body.Close()
	body, _ := io.ReadAll(io.LimitReader(resp.Body, 4096))
	ms := time.Since(t0).Milliseconds()
	loc := ""
	for _, line := range strings.Split(string(body), "\n") {
		if strings.HasPrefix(line, "loc=") {
			loc = strings.TrimSpace(strings.TrimPrefix(line, "loc="))
			break
		}
	}
	if resp.StatusCode >= 200 && resp.StatusCode < 400 {
		if loc == "RU" {
			return false, ms, "соединение идёт с российского IP (loc=RU) — нужен VPN"
		}
		return true, ms, loc
	}
	return false, ms, fmt.Sprintf("HTTP %d", resp.StatusCode)
}

// Minimal pure-stdlib SOCKS5 CONNECT client (domain name ATYP=0x03) for local 127.0.0.1:18081 probe.
func dialSOCKS5(ctx context.Context, proxyAddr, targetAddr string) (net.Conn, error) {
	host, portStr, err := net.SplitHostPort(targetAddr)
	if err != nil {
		return nil, err
	}
	port, err := strconv.Atoi(portStr)
	if err != nil {
		return nil, err
	}
	var d net.Dialer
	conn, err := d.DialContext(ctx, "tcp", proxyAddr)
	if err != nil {
		return nil, err
	}
	if dl, ok := ctx.Deadline(); ok {
		_ = conn.SetDeadline(dl)
	}
	if _, err := conn.Write([]byte{0x05, 0x01, 0x00}); err != nil {
		_ = conn.Close()
		return nil, err
	}
	var greeting [2]byte
	if _, err := io.ReadFull(conn, greeting[:]); err != nil || greeting[0] != 0x05 || greeting[1] != 0x00 {
		_ = conn.Close()
		return nil, errors.New("socks5 handshake failed")
	}
	if len(host) > 255 {
		_ = conn.Close()
		return nil, errors.New("host too long")
	}
	req := make([]byte, 0, 7+len(host))
	req = append(req, 0x05, 0x01, 0x00, 0x03, byte(len(host)))
	req = append(req, host...)
	req = append(req, byte(port>>8), byte(port))
	if _, err := conn.Write(req); err != nil {
		_ = conn.Close()
		return nil, err
	}
	var hdr [4]byte
	if _, err := io.ReadFull(conn, hdr[:]); err != nil {
		_ = conn.Close()
		return nil, err
	}
	if hdr[1] != 0x00 {
		_ = conn.Close()
		return nil, fmt.Errorf("socks5 connect failed (code %d)", hdr[1])
	}
	var skip int
	switch hdr[3] {
	case 0x01:
		skip = 4 + 2
	case 0x04:
		skip = 16 + 2
	case 0x03:
		var l [1]byte
		if _, err := io.ReadFull(conn, l[:]); err != nil {
			_ = conn.Close()
			return nil, err
		}
		skip = int(l[0]) + 2
	default:
		_ = conn.Close()
		return nil, errors.New("socks5 bad atyp")
	}
	if _, err := io.CopyN(io.Discard, conn, int64(skip)); err != nil {
		_ = conn.Close()
		return nil, err
	}
	_ = conn.SetDeadline(time.Time{})
	return conn, nil
}

func handleVPNSave(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		writeJSON(w, 405, map[string]string{"error": "method not allowed"})
		return
	}
	var req struct {
		Link *string `json:"link"`
	}
	if err := decodeStrictJSON(w, r, &req); err != nil || req.Link == nil || strings.TrimSpace(*req.Link) == "" {
		writeJSON(w, 400, map[string]string{"error": "вставьте VPN-ссылку (vless://, hy2://, trojan://, ss:// или подписку https://)"})
		return
	}
	rawLink := strings.TrimSpace(*req.Link)

	vpnMu.Lock()
	defer vpnMu.Unlock()

	if strings.HasPrefix(strings.ToLower(rawLink), "https://") {
		resolved, err := resolveSubscription(r.Context(), rawLink)
		if err != nil {
			writeJSON(w, 400, map[string]string{"error": err.Error()})
			return
		}
		rawLink = resolved
	}

	outbound, meta, err := parseVPNLinkToOutbound(rawLink)
	if err != nil {
		writeJSON(w, 400, map[string]string{"error": err.Error()})
		return
	}
	cfgBytes, err := buildSingBoxConfig(outbound)
	if err != nil {
		writeJSON(w, 500, map[string]string{"error": err.Error()})
		return
	}
	if err := os.MkdirAll(vpnDir, 0700); err != nil {
		writeJSON(w, 500, map[string]string{"error": err.Error()})
		return
	}
	if err := os.WriteFile(vpnConfigPath+".tmp", cfgBytes, 0600); err != nil {
		writeJSON(w, 500, map[string]string{"error": err.Error()})
		return
	}
	if err := os.Rename(vpnConfigPath+".tmp", vpnConfigPath); err != nil {
		writeJSON(w, 500, map[string]string{"error": err.Error()})
		return
	}
	metaBytes, _ := json.Marshal(meta)
	_ = os.WriteFile(vpnMetaPath+".tmp", metaBytes, 0600)
	_ = os.Rename(vpnMetaPath+".tmp", vpnMetaPath)
	_ = os.WriteFile(vpnEnabledF, []byte("1\n"), 0600)

	if out, err := runCmd(r.Context(), 25*time.Second, vpnScript, "restart"); err != nil {
		writeJSON(w, 500, map[string]string{"error": "не удалось запустить VPN: " + strings.TrimSpace(out)})
		return
	}
	// Restart alisa-standalone so it picks up mark.so + local VPN proxy
	_, _ = runCmd(r.Context(), 30*time.Second, dotRun, "stop")
	_, _ = runCmd(r.Context(), 45*time.Second, dotRun, "start")

	ok, ms, locOrErr := testChatGPTReachability(r.Context(), true)
	writeJSON(w, 200, map[string]any{
		"ok":         true,
		"reachable":  ok,
		"latency_ms": ms,
		"loc":        locOrErr,
		"vpn":        readVPNStatus(),
	})
}

func handleVPNDisable(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		writeJSON(w, 405, map[string]string{"error": "method not allowed"})
		return
	}
	vpnMu.Lock()
	defer vpnMu.Unlock()

	_ = os.WriteFile(vpnEnabledF, []byte("0\n"), 0600)
	_, _ = runCmd(r.Context(), 15*time.Second, vpnScript, "stop")
	_, _ = runCmd(r.Context(), 30*time.Second, dotRun, "stop")
	_, _ = runCmd(r.Context(), 45*time.Second, dotRun, "start")
	writeJSON(w, 200, map[string]any{"ok": true, "vpn": readVPNStatus()})
}

func handleVPNTest(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		writeJSON(w, 405, map[string]string{"error": "method not allowed"})
		return
	}
	st := readVPNStatus()
	ok, ms, locOrErr := testChatGPTReachability(r.Context(), st.Enabled && st.Running)
	writeJSON(w, 200, map[string]any{
		"ok":         ok,
		"latency_ms": ms,
		"loc":        locOrErr,
		"via_vpn":    st.Enabled && st.Running,
		"vpn":        st,
	})
}

// Keep filepath imported for future path helpers
var _ = filepath.Base
