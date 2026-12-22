#!/bin/sh
# Resilient boot orchestrator for Station GPT & ChatGPT Voice on Mini 1 (P0-02, P2-07, P3-01).
set -eu
LOG=/tmp/station-gpt-boot.log
PIDFILE=/tmp/station-gpt-boot.pid
printf "%s\n" "$$" > "$PIDFILE"
trap 'rm -f "$PIDFILE"' EXIT

# Keep boot log bounded (< 32 KiB)
if [ -f "$LOG" ] && [ "$(wc -c < "$LOG" 2>/dev/null || echo 0)" -gt 32768 ]; then
    mv "$LOG" "$LOG.1" 2>/dev/null || true
fi
exec >> "$LOG" 2>&1

log() {
    up=$(awk '{print $1}' /proc/uptime 2>/dev/null || echo 0)
    echo "[$(date '+%H:%M:%S') up=${up}s] $*"
}

log "=== Station GPT boot start ==="

# 1. Wait for stock Quasar daemons (up to 90s)
quasar_ok=0
i=0
while [ "$i" -lt 90 ]; do
    if pidof quasar_launcher2 >/dev/null 2>&1 && \
       ps | grep -q -- "--platformd" && \
       ps | grep -q -- "--mediad"; then
        quasar_ok=1
        break
    fi
    sleep 1
    i=$((i + 1))
done
log "quasar_ok=$quasar_ok (waited ${i}s)"

# 2. Wait for Wi-Fi IPv4 AND default route (up to 60s)
net_ok=0
i=0
while [ "$i" -lt 60 ]; do
    if ip -4 addr show wlan0 2>/dev/null | grep -q "inet " && \
       ip -4 route show default 2>/dev/null | grep -q "default "; then
        net_ok=1
        break
    fi
    sleep 1
    i=$((i + 1))
done
log "net_ok=$net_ok (waited ${i}s)"

sleep 3

# 3. Unpack shared Sherpa runtime early (works even if wake is later disabled)
if [ -x /data/opt/dot-wake/ensure-runtime.sh ]; then
    /data/opt/dot-wake/ensure-runtime.sh >/dev/null 2>&1 && log "sherpa-rt ready" || log "WARN: sherpa-rt unpack failed"
fi

# 3b. Start built-in VPN if enabled in web panel
if [ "$(cat /data/opt/station-vpn/enabled 2>/dev/null || echo 0)" = "1" ] && [ -x /data/opt/station-vpn/vpn.sh ]; then
    /data/opt/station-vpn/vpn.sh start >/dev/null 2>&1 && log "station-vpn started" || log "WARN: station-vpn start failed"
fi

# 4. Start alisa-standalone with bounded retries (never abort wake on transient failure)
standalone_ok=0
for delay in 0 3 6 10; do
    [ "$delay" -gt 0 ] && sleep "$delay"
    log "Starting alisa-standalone..."
    if /data/opt/alisa-standalone/run.sh start; then
        standalone_ok=1
        break
    fi
    log "WARN: alisa-standalone start attempt failed"
done
log "standalone_ok=$standalone_ok"

# 5. Restore volume using unified nearest-integer sqrt (P2-01)
raw=$(cat /data/quasar/last_vendor_volume 2>/dev/null || echo 1225)
case "$raw" in ""|*[!0-9]*) raw=1225 ;; esac
pct=0
while [ $(( (pct + 1) * (pct + 1) )) -le "$raw" ] && [ "$pct" -lt 100 ]; do
    pct=$((pct + 1))
done
rem=$((raw - pct * pct))
span=$((2 * pct + 1))
if [ $((rem * 2)) -ge "$span" ] && [ "$pct" -lt 100 ]; then
    pct=$((pct + 1))
fi
/data/opt/alisa-standalone/call-dispatch.sh vol-set "$pct" || log "WARN: boot volume restore failed"

# 6. Start wake service regardless of transient errors above
log "Starting dot-wake..."
/data/opt/dot-wake/service.sh start || log "WARN: dot-wake start failed"
log "=== Station GPT boot done ==="
