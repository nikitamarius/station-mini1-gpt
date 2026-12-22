package main

import (
	"encoding/json"
	"testing"
)

func TestParseVPNLinks(t *testing.T) {
	cases := []struct {
		name     string
		link     string
		wantType string
		wantHost string
	}{
		{
			name:     "vless reality",
			link:     "vless://11111111-2222-3333-4444-555555555555@1.2.3.4:443?encryption=none&flow=xtls-rprx-vision&security=reality&sni=www.google.com&fp=chrome&pbk=AbCdEf123456&sid=01ab&type=tcp#Germany",
			wantType: "vless",
			wantHost: "1.2.3.4:443",
		},
		{
			name:     "hysteria2",
			link:     "hy2://secretpass@5.6.7.8:8443?sni=example.com&insecure=1#NL",
			wantType: "hysteria2",
			wantHost: "5.6.7.8:8443",
		},
		{
			name:     "trojan",
			link:     "trojan://mypass@9.10.11.12:443?sni=cdn.example.com&type=ws&path=%2Fws#FI",
			wantType: "trojan",
			wantHost: "9.10.11.12:443",
		},
		{
			name:     "shadowsocks sip002",
			link:     "ss://YWVzLTI1Ni1nY206cGFzc3dvcmQ=@13.14.15.16:8388#SS",
			wantType: "shadowsocks",
			wantHost: "13.14.15.16:8388",
		},
		{
			name:     "socks5",
			link:     "socks5://user:pass@17.18.19.20:1080#Proxy",
			wantType: "socks",
			wantHost: "17.18.19.20:1080",
		},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			out, meta, err := parseVPNLinkToOutbound(tc.link)
			if err != nil {
				t.Fatalf("unexpected error: %v", err)
			}
			if out["type"] != tc.wantType {
				t.Fatalf("got type=%v want %s", out["type"], tc.wantType)
			}
			if meta.Host != tc.wantHost {
				t.Fatalf("got host=%s want %s", meta.Host, tc.wantHost)
			}
			cfg, err := buildSingBoxConfig(out)
			if err != nil {
				t.Fatalf("buildSingBoxConfig failed: %v", err)
			}
			var parsed map[string]any
			if err := json.Unmarshal(cfg, &parsed); err != nil {
				t.Fatalf("invalid json: %v", err)
			}
		})
	}
}
