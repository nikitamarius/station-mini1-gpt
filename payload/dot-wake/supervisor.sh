#!/bin/sh
# Wake listener supervisor with RAM/incall-detector handoff guard and bounded crash recovery.
set -eu
: "${DOT_WAKE_CLIENT:?Set the client executable}"
: "${DOT_WAKE_STATE:?Set the client state directory}"
: "${DOT_WAKE_LISTENER:?Set the listener executable}"
: "${DOT_WAKE_SOCKET:?Set the microphone socket path}"
[ "$#" -gt 0 ] || { echo 'Provide at least one model group' >&2; exit 1; }
event=$(mktemp "${TMPDIR:-/tmp}/dot-wake-event.XXXXXX")
child=
stop() {
  if [ -n "$child" ]; then
    kill -TERM "$child" 2>/dev/null || true
    w=0
    while kill -0 "$child" 2>/dev/null && [ "$w" -lt 25 ]; do
      sleep 0.1
      w=$((w + 1))
    done
    kill -KILL "$child" 2>/dev/null || true
    wait "$child" 2>/dev/null || true
  fi
  rm -f "$event"
  exit 0
}
trap stop INT TERM
trap 'rm -f "$event"' EXIT

idle() {
  status=$("$DOT_WAKE_CLIENT" status "$DOT_WAKE_STATE" 2>/dev/null) || return 1
  printf '%s\n' "$status" | grep -Eq '"phase"[[:space:]]*:[[:space:]]*"idle"' &&
    printf '%s\n' "$status" | grep -Eq '"agent_connected"[[:space:]]*:[[:space:]]*true'
}

incall_detector_alive() {
  for p in /proc/[0-9]*/cmdline; do
    [ -r "$p" ] || continue
    if tr '\000' ' ' < "$p" 2>/dev/null | grep -Fq 'dot-stop-detector'; then
      return 0
    fi
  done
  return 1
}

memory_ok() {
  meminfo=${DOT_WAKE_MEMINFO:-/proc/meminfo}
  if [ ! -r "$meminfo" ]; then
    [ "$meminfo" = /proc/meminfo ] && [ "$(uname -s)" != Linux ] && return 0
    return 1
  fi
  available=$(awk '/^MemAvailable:/ {print $2}' "$meminfo")
  # Require >= 45 MiB (46080 KiB) free before cold-starting 60 MiB Sherpa listener (P1-04)
  [ -n "$available" ] && [ "$available" -ge 46080 ]
}

fail_count=0
fail_backoff=2
while :; do
  if idle && ! incall_detector_alive && memory_ok; then
    : > "$event"
    "$DOT_WAKE_LISTENER" "$DOT_WAKE_SOCKET" "$@" > "$event" &
    child=$!
  else
    sleep 1
    continue
  fi

  t0=$(awk '{printf "%d", $1}' /proc/uptime 2>/dev/null || echo 0)
  if wait "$child"; then code=0; else code=$?; fi
  child=
  t1=$(awk '{printf "%d", $1}' /proc/uptime 2>/dev/null || echo 0)

  if [ "$code" -eq 0 ]; then
    fail_count=0
    fail_backoff=2
    key=$(sed -n 's/^MATCH \(K[0-9][0-9]*\)$/\1/p' "$event")
    if [ -z "$key" ]; then
      sleep 1
      continue
    fi
    target=default
    if [ -n "${DOT_WAKE_ACTIONS:-}" ]; then
      if [ ! -r "$DOT_WAKE_ACTIONS" ]; then
        echo "wake-actions unreadable: $DOT_WAKE_ACTIONS" >&2
        sleep 5
        continue
      fi
      target=$(awk -v key="$key" '$1 == key && NF == 2 { n++; value=$2 } END { if (n == 1) print value }' "$DOT_WAKE_ACTIONS")
    fi
    case "$target" in
      default) action=open ;;
      dot) action=open-dot ;;
      chat) action=open-chat ;;
      vol-down) action=vol-down ;;
      vol-up) action=vol-up ;;
      vol-set) action=vol-set ;;
      *)
        echo "Unknown wake target '$target' for key '$key'" >&2
        sleep 1
        continue
        ;;
    esac
    if idle; then
      if [ "$action" = "vol-set" ]; then
        vol_pct=$(cat /tmp/alisa-standalone/wake_vol.txt 2>/dev/null || true)
        rm -f /tmp/alisa-standalone/wake_vol.txt 2>/dev/null || true
        case "$vol_pct" in
          ''|*[!0-9]*) ;;
          *) "$DOT_WAKE_CLIENT" vol-set "$vol_pct" >/dev/null 2>&1 || true ;;
        esac
      else
        "$DOT_WAKE_CLIENT" "$action" "$DOT_WAKE_STATE" >/dev/null 2>&1 || true
      fi
    fi
    # Brief yield after triggering call/volume before checking idle again
    sleep 1
    continue
  elif [ "$code" -eq 1 ]; then
    # Normal exit (e.g. call started and replaced microphone socket)
    fail_count=0
    fail_backoff=2
    sleep 1
  else
    # Recoverable error (e.g. exit 3/4/5) — retry with bounded backoff instead of dying forever (P0-03)
    if [ $((t1 - t0)) -ge 60 ]; then
      fail_count=0
      fail_backoff=2
    fi
    fail_count=$((fail_count + 1))
    echo "listener exited with code $code (attempt $fail_count); retrying in ${fail_backoff}s" >&2
    sleep "$fail_backoff"
    fail_backoff=$((fail_backoff * 2))
    [ "$fail_backoff" -gt 15 ] && fail_backoff=15
    if [ "$fail_count" -ge 8 ]; then
      # Escalate to service.sh watch loop which has its own backoff
      exit "$code"
    fi
  fi
done
