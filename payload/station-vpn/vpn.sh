#!/bin/sh
# Scoped proxy tunnel runner (sing-box + fwmark 0xa150) for Station Mini 1.
# Routes ONLY alisa-standalone traffic through VPN; never touches LAN or stock services.
set -eu
BASE=/data/opt/station-vpn
BIN=/tmp/sing-box
BIN_GZ="$BASE/sing-box.gz"
CFG="$BASE/config.json"
PID=/tmp/station-vpn.pid
LOG=/tmp/station-vpn.log
MARK=0xa150
TABLE=150

owned() {
    [ -r "$PID" ] || return 1
    p=$(cat "$PID" 2>/dev/null || true)
    case "$p" in ''|*[!0-9]*) return 1 ;; esac
    [ -r "/proc/$p/cmdline" ] || return 1
    tr '\000' ' ' < "/proc/$p/cmdline" 2>/dev/null | grep -Fq "sing-box run -c $CFG"
}

ensure_bin() {
    if [ -x "$BIN" ]; then return 0; fi
    [ -r "$BIN_GZ" ] || { echo "sing-box.gz missing" >&2; return 1; }
    gzip -dc "$BIN_GZ" > "$BIN.tmp"
    chmod 755 "$BIN.tmp"
    mv -f "$BIN.tmp" "$BIN"
}

apply_rules() {
    for fam in -4 -6; do
        ip "$fam" route replace unreachable default table "$TABLE" metric 42760 2>/dev/null || true
        ip "$fam" rule del priority 15150 fwmark "$MARK" lookup "$TABLE" 2>/dev/null || true
        ip "$fam" rule add priority 15150 fwmark "$MARK" lookup "$TABLE" 2>/dev/null || true
    done
    prio=15100
    for net in 127.0.0.0/8 10.0.0.0/8 172.16.0.0/12 192.168.0.0/16 169.254.0.0/16; do
        ip rule del priority "$prio" fwmark "$MARK" to "$net" lookup main 2>/dev/null || true
        ip rule add priority "$prio" fwmark "$MARK" to "$net" lookup main 2>/dev/null || true
        prio=$((prio + 1))
    done
}

clear_rules() {
    for fam in -4 -6; do
        ip "$fam" route del default dev alisa-gpt table "$TABLE" metric 10 2>/dev/null || true
        ip "$fam" route del unreachable default table "$TABLE" metric 42760 2>/dev/null || true
        ip "$fam" rule del priority 15150 fwmark "$MARK" lookup "$TABLE" 2>/dev/null || true
    done
    prio=15100
    for net in 127.0.0.0/8 10.0.0.0/8 172.16.0.0/12 192.168.0.0/16 169.254.0.0/16; do
        ip rule del priority "$prio" fwmark "$MARK" to "$net" lookup main 2>/dev/null || true
        prio=$((prio + 1))
    done
}

case "${1:-status}" in
    start)
        owned && exit 0
        [ -s "$CFG" ] || { echo "VPN config missing" >&2; exit 1; }
        [ -c /dev/net/tun ] || { echo "/dev/net/tun unavailable" >&2; exit 1; }
        ensure_bin
        "$BIN" check -c "$CFG" >/dev/null
        apply_rules
        umask 077
        GOGC=50 GOMEMLIMIT=20MiB nohup "$BIN" run -c "$CFG" > "$LOG" 2>&1 </dev/null &
        echo "$!" > "$PID"
        i=0
        while [ "$i" -lt 40 ]; do
            if ! owned; then
                tail -n 5 "$LOG" >&2 2>/dev/null || true
                exit 1
            fi
            if ip link show alisa-gpt >/dev/null 2>&1; then
                ip route replace default dev alisa-gpt table "$TABLE" metric 10 2>/dev/null || true
                ip -6 route replace default dev alisa-gpt table "$TABLE" metric 10 2>/dev/null || true
                exit 0
            fi
            sleep 0.2
            i=$((i + 1))
        done
        echo "VPN interface alisa-gpt did not come up" >&2
        exit 1
        ;;
    stop)
        if owned; then
            kill -TERM "$(cat "$PID")" 2>/dev/null || true
            i=0
            while owned && [ "$i" -lt 25 ]; do
                sleep 0.1
                i=$((i + 1))
            done
            owned && kill -KILL "$(cat "$PID")" 2>/dev/null || true
        fi
        rm -f "$PID"
        clear_rules
        ;;
    restart)
        "$0" stop
        sleep 0.3
        "$0" start
        ;;
    status)
        if owned; then echo running; else echo stopped; exit 1; fi
        ;;
    *)
        echo "Usage: vpn.sh start|stop|restart|status" >&2
        exit 2
        ;;
esac
