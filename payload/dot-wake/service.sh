#!/bin/sh
# Wake service manager with memory guard, bounded stop, and automatic crash backoff.
set -eu
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
pidfile=${DOT_WAKE_PIDFILE:-/tmp/dot-wake-service.pid}
meminfo=${DOT_WAKE_MEMINFO:-/proc/meminfo}

owned() {
  [ -r "$pidfile" ] || return 1
  pid=$(cat "$pidfile" 2>/dev/null || true)
  case "$pid" in ''|*[!0-9]*) return 1 ;; esac
  [ -r "/proc/$pid/cmdline" ] || return 1
  tr '\000' ' ' < "/proc/$pid/cmdline" | grep -Fq "$base/service.sh"
}

available() {
  [ -r "$meminfo" ] || { echo 0; return; }
  awk '/^MemAvailable:/ {print $2; found=1} END {if (!found) print 0}' "$meminfo"
}

case "${1:-}" in
  start)
    if owned; then exit 0; fi
    umask 077
    nohup setsid sh "$base/service.sh" watch > "${pidfile%.pid}.log" 2>&1 </dev/null &
    printf '%s\n' "$!" > "$pidfile"
    sleep 0.2
    ;;
  stop)
    if owned; then
      kill -TERM "$pid" 2>/dev/null || true
      i=0
      while owned && kill -0 "$pid" 2>/dev/null && [ "$i" -lt 80 ]; do
        sleep 0.1
        i=$((i + 1))
      done
      if owned && kill -0 "$pid" 2>/dev/null; then
        kill -KILL "$pid" 2>/dev/null || true
        sleep 0.2
      fi
      if kill -0 "$pid" 2>/dev/null; then
        echo "Failed to stop dot-wake service (pid=$pid)" >&2
        exit 1
      fi
    fi
    rm -f "$pidfile"
    ;;
  status)
    if owned && kill -0 "$pid" 2>/dev/null; then echo running; else echo stopped; exit 1; fi
    ;;
  watch)
    DOT_WAKE_CLIENT=${DOT_WAKE_CLIENT:-/data/opt/alisa-standalone/call-dispatch.sh}
    DOT_WAKE_STATE=${DOT_WAKE_STATE:-/data/opt/alisa-standalone/state}
    DOT_WAKE_SOCKET=${DOT_WAKE_SOCKET:-/tmp/alisa-standalone/microphone.sock}
    export DOT_WAKE_CLIENT DOT_WAKE_STATE DOT_WAKE_SOCKET
    child=
    stopping=0
    cleanup() {
      stopping=1
      if [ -n "$child" ]; then
        kill -TERM "$child" 2>/dev/null || true
        w=0
        while kill -0 "$child" 2>/dev/null && [ "$w" -lt 30 ]; do
          sleep 0.1
          w=$((w + 1))
        done
        kill -KILL "$child" 2>/dev/null || true
        wait "$child" 2>/dev/null || true
      fi
    }
    trap cleanup EXIT
    trap 'stopping=1; exit 0' HUP INT TERM

    backoff=2
    while [ "$stopping" -eq 0 ]; do
      while [ "$(available)" -lt 35000 ]; do
        [ "$stopping" -eq 0 ] || exit 0
        sleep 1
      done
      t0=$(awk '{printf "%d", $1}' /proc/uptime 2>/dev/null || echo 0)
      "$base/run.sh" &
      child=$!
      low=0
      while kill -0 "$child" 2>/dev/null; do
        if [ "$(available)" -lt 20000 ]; then
          low=1
          kill -TERM "$child" 2>/dev/null || true
          break
        fi
        sleep 1
      done
      if wait "$child"; then code=0; else code=$?; fi
      child=
      [ "$stopping" -eq 0 ] || exit 0
      t1=$(awk '{printf "%d", $1}' /proc/uptime 2>/dev/null || echo 0)
      if [ "$low" -eq 1 ]; then
        backoff=2
        sleep 2
        continue
      fi
      if [ $((t1 - t0)) -ge 60 ]; then
        backoff=2
      fi
      echo "dot-wake run.sh exited with code $code; restarting in ${backoff}s" >&2
      sleep "$backoff"
      backoff=$((backoff * 2))
      [ "$backoff" -gt 30 ] && backoff=30
    done
    ;;
  *) exit 2 ;;
esac
