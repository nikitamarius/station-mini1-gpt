#!/bin/sh
# Serialized call/mode/volume dispatcher for Yandex Station Mini 1.
# Fixes P1-05 (call/handoff races), P1-06 (LED PID/starttime arbitration),
# P2-01 (monotonic volume + Go/shell rounding parity), and P2-02 (ALSA verification).
set -eu
BASE=/data/opt/alisa-standalone
RUNTIME=/tmp/alisa-standalone
BIN="$BASE/bin/alisa-standalone"
ACTION="${1:-status}"
STATE="$BASE/state"
case "$ACTION" in
    vol-set|vol-up|vol-down|handoff-dot|handoff-chat) ;;
    *) [ -n "${2:-}" ] && STATE="$2" ;;
esac

ACK_PID_FILE="$RUNTIME/ack_led.pid"
GEN_FILE="$RUNTIME/call.gen"
LOCK_DIR="$RUNTIME/dispatch.lock"
SOUNDS_DIR="$BASE/sounds"
PANEL_BIN="/data/opt/station-panel/station-panel"
SOUNDS_FLAG="/data/opt/station-panel/sounds-enabled"
GREET_FLAG="/data/opt/station-panel/greetings-enabled"
mkdir -p "$RUNTIME"

sounds_enabled() {
    [ "$(cat "$SOUNDS_FLAG" 2>/dev/null || echo 1)" != "0" ]
}

greetings_enabled() {
    [ "$(cat "$GREET_FLAG" 2>/dev/null || echo 1)" != "0" ]
}

play_wav() {
    wf="$1"
    [ -r "$wf" ] || return 0
    LD_LIBRARY_PATH="/system/vendor/quasar/libs" \
        /system/workdir/bin/aplay -q -D default --buffer-time=80000 --period-time=20000 "$wf" >/dev/null 2>&1 || true
}

play_wav_bg() {
    wf="$1"
    [ -r "$wf" ] || return 0
    ( play_wav "$wf" ) >/dev/null 2>&1 &
}

# Play short feedback cues via ALSA dmixer_auto (hw:0,2) so they mix cleanly
# even while alisa-standalone holds plughw:0,0 exclusively during a voice call.
play_wav_mix() {
    wf="$1"
    [ -r "$wf" ] || return 0
    LD_LIBRARY_PATH="/system/vendor/quasar/libs" \
        /system/workdir/bin/aplay -q -D dmixer_auto "$wf" >/dev/null 2>&1 || \
        play_wav "$wf"
}

play_wav_mix_bg() {
    wf="$1"
    [ -r "$wf" ] || return 0
    ( play_wav_mix "$wf" ) >/dev/null 2>&1 &
}

spawn_live_greeting() {
    my_gen="$1"
    mode="$2"
    # OpenAI Dot already greets automatically on connect; injecting wake audio causes a double greeting.
    # ChatGPT Voice stays silent until it hears speech, so inject wake audio only for "chat".
    if [ "$mode" = "dot" ] || ! greetings_enabled; then
        rm -f "$RUNTIME/wake_utt.pcm" 2>/dev/null || true
        return 0
    fi
    src=""
    # Prefer the user's own real voice utterance captured by listener.cpp (<15s fresh)
    if [ -r "$RUNTIME/wake_utt.pcm" ]; then
        claimed="$RUNTIME/wake_utt.${my_gen}.pcm"
        if mv -f "$RUNTIME/wake_utt.pcm" "$claimed" 2>/dev/null; then
            src="$claimed"
        fi
    fi
    # Fallback when opened via web dashboard button (never played locally; sent upstream only)
    if [ -z "$src" ]; then
        if [ "$mode" = "dot" ]; then
            src="$SOUNDS_DIR/trigger_dot.pcm"
        else
            src="$SOUNDS_DIR/trigger_chat.pcm"
        fi
    fi
    [ -r "$src" ] && [ -x "$PANEL_BIN" ] || return 0
    (
        trap 'rm -f "$RUNTIME/wake_utt.${my_gen}.pcm" 2>/dev/null || true' EXIT
        i=0
        while [ "$i" -lt 180 ]; do
            [ "$(read_gen)" = "$my_gen" ] || exit 0
            st=$("$BIN" status "$STATE" 2>/dev/null || true)
            case "$st" in
                *'"phase": "active"'*)
                    sleep 0.25
                    [ "$(read_gen)" = "$my_gen" ] || exit 0
                    "$PANEL_BIN" --inject-mic "$src" "$my_gen" >/dev/null 2>&1 || true
                    exit 0
                    ;;
                *'"phase": "idle"'*)
                    [ "$i" -ge 20 ] && exit 0
                    ;;
            esac
            sleep 0.1
            i=$((i + 1))
        done
    ) >/dev/null 2>&1 &
}

pid_starttime() {
    p="$1"
    [ -r "/proc/$p/stat" ] || return 1
    # Field 22 in /proc/pid/stat (after last ')' to handle comm with spaces)
    awk '{ sub(/^.*\)[[:space:]]*/, ""); print $20 }' "/proc/$p/stat" 2>/dev/null
}

bump_gen() {
    g=$(cat "$GEN_FILE" 2>/dev/null || echo 0)
    case "$g" in ''|*[!0-9]*) g=0 ;; esac
    g=$((g + 1))
    printf "%d\n" "$g" > "$GEN_FILE.tmp"
    mv "$GEN_FILE.tmp" "$GEN_FILE"
    printf "%d\n" "$g"
}

read_gen() {
    g=$(cat "$GEN_FILE" 2>/dev/null || echo 0)
    case "$g" in ''|*[!0-9]*) g=0 ;; esac
    printf "%d\n" "$g"
}

LOCK_OWNED=0

release_lock() {
    if [ "$LOCK_OWNED" -eq 1 ]; then
        if [ -r "$LOCK_DIR/pid" ] && [ "$(cat "$LOCK_DIR/pid" 2>/dev/null || true)" = "$$" ]; then
            rm -rf "$LOCK_DIR" 2>/dev/null || true
        fi
        LOCK_OWNED=0
    fi
}

acquire_lock() {
    i=0
    while ! mkdir "$LOCK_DIR" 2>/dev/null; do
        if [ -r "$LOCK_DIR/pid" ]; then
            lp=$(cat "$LOCK_DIR/pid" 2>/dev/null || true)
            case "$lp" in
                ''|*[!0-9]*) rm -rf "$LOCK_DIR" 2>/dev/null || true ;;
                *) kill -0 "$lp" 2>/dev/null || rm -rf "$LOCK_DIR" 2>/dev/null || true ;;
            esac
        fi
        sleep 0.1
        i=$((i + 1))
        if [ "$i" -ge 100 ]; then
            echo "dispatch lock timeout" >&2
            return 1
        fi
    done
    printf "%s\n" "$$" > "$LOCK_DIR/pid"
    LOCK_OWNED=1
    trap release_lock EXIT
}

clear_led_hw() {
    if [ -r /system/vendor/quasar/ledpatterns/unmute.led ]; then
        LD_LIBRARY_PATH=/system/vendor/quasar/libs /system/vendor/quasar/led_util /system/vendor/quasar/ledpatterns/unmute.led >/dev/null 2>&1 &
        cp=$!
        sleep 0.08
        kill -TERM "$cp" 2>/dev/null || true
        sleep 0.04
        kill -KILL "$cp" 2>/dev/null || true
        wait "$cp" 2>/dev/null || true
    fi
}

stop_ack_led() {
    if [ -r "$ACK_PID_FILE" ]; then
        read -r ack_p ack_st < "$ACK_PID_FILE" 2>/dev/null || { ack_p=""; ack_st=""; }
        rm -f "$ACK_PID_FILE"
        case "$ack_p" in ''|*[!0-9]*) return 0 ;; esac
        if [ -n "$ack_st" ]; then
            cur_st=$(pid_starttime "$ack_p" 2>/dev/null || true)
            [ "$cur_st" = "$ack_st" ] || return 0
        else
            # Never blindly kill by PID without starttime: verify cmdline is led_util (P1-06)
            cat "/proc/$ack_p/cmdline" 2>/dev/null | tr '\000' ' ' | grep -Fq 'led_util' || return 0
        fi
        kill -TERM "$ack_p" 2>/dev/null || true
    fi
}

start_ack_led() {
    stop_ack_led
    # Immediate visual acknowledgment (< 100 ms) while call connects.
    # Start led_util synchronously so ack_led.pid is guaranteed published before return.
    LD_LIBRARY_PATH=/system/vendor/quasar/libs /system/vendor/quasar/led_util /system/vendor/quasar/ledpatterns/alice_listening.led >/dev/null 2>&1 &
    lp=$!
    st=$(pid_starttime "$lp" 2>/dev/null || echo "")
    printf "%d %s\n" "$lp" "$st" > "$ACK_PID_FILE.tmp"
    mv "$ACK_PID_FILE.tmp" "$ACK_PID_FILE"
    # Watchdog ensures ack LED can never stay stuck if open fails unexpectedly
    (
        i=0
        while [ "$i" -lt 24 ]; do
            cur_st=$(pid_starttime "$lp" 2>/dev/null || true)
            [ -n "$cur_st" ] && [ "$cur_st" = "$st" ] || exit 0
            sleep 0.5
            i=$((i + 1))
        done
        cur_st=$(pid_starttime "$lp" 2>/dev/null || true)
        if [ -n "$cur_st" ] && [ "$cur_st" = "$st" ]; then
            kill -TERM "$lp" 2>/dev/null || true
            sleep 0.03
            clear_led_hw
        fi
        if [ -r "$ACK_PID_FILE" ]; then
            read -r fp fst < "$ACK_PID_FILE" 2>/dev/null || { fp=""; fst=""; }
            if [ "$fp" = "$lp" ]; then
                rm -f "$ACK_PID_FILE"
            fi
        fi
    ) >/dev/null 2>&1 &
}

wait_agent_connected() {
    want="$1"
    i=0
    while [ "$i" -lt 65 ]; do
        if [ "$(cat "$RUNTIME/active_mode" 2>/dev/null || true)" = "$want" ] && \
           "$BIN" status "$STATE" 2>/dev/null | grep -q '"agent_connected": true'; then
            return 0
        fi
        sleep 0.15
        i=$((i + 1))
    done
    return 1
}

ensure_mode() {
    want="$1"
    cur=$(cat "$RUNTIME/active_mode" 2>/dev/null || cat "$BASE/mode" 2>/dev/null || echo chat)
    printf "%s\n" "$want" > "$BASE/mode.tmp"
    mv "$BASE/mode.tmp" "$BASE/mode"
    if [ "$cur" != "$want" ]; then
        # Wait briefly if a call is currently stopping so Dot /stop completes before switching (P1-02)
        w=0
        while [ "$w" -lt 20 ]; do
            st=$("$BIN" status "$STATE" 2>/dev/null || true)
            case "$st" in
                *'"phase": "stopping"'*) sleep 0.15; w=$((w + 1)) ;;
                *) break ;;
            esac
        done
        touch "$RUNTIME/mode.switch"
        if [ -r "$RUNTIME/client.pid" ]; then
            old_pid=$(cat "$RUNTIME/client.pid" 2>/dev/null || true)
            case "$old_pid" in
                ''|*[!0-9]*) ;;
                *) kill -TERM "$old_pid" 2>/dev/null || true ;;
            esac
        fi
        wait_agent_connected "$want"
        return $?
    fi
    # Even when cur == want, verify client is actually ready before open (P1-05)
    wait_agent_connected "$want"
}

# Exact nearest-integer sqrt(v) for v in 0..10000; matches Go math.Round(math.Sqrt(v)) everywhere (P2-01)
isqrt_pct() {
    v="$1"
    [ "$v" -lt 0 ] && v=0
    [ "$v" -gt 10000 ] && v=10000
    i=0
    while [ $(( (i + 1) * (i + 1) )) -le "$v" ]; do
        i=$((i + 1))
    done
    # Tie/round-to-nearest: compare (v - i^2) against ((i+1)^2 - v)
    rem=$((v - i * i))
    span=$((2 * i + 1))
    if [ $((rem * 2)) -ge "$span" ]; then
        i=$((i + 1))
    fi
    printf "%d\n" "$i"
}

set_volume_pct() {
    nxt="$1"
    incall_flag="${2:-}"
    [ "$nxt" -lt 0 ] && nxt=0
    [ "$nxt" -gt 100 ] && nxt=100
    if [ "$nxt" -eq 0 ]; then
        master=0
    else
        master=$((25 + (nxt * 75) / 100))
    fi
    vendor=$((nxt * nxt))
    if ! /system/vendor/quasar/set_volume.sh "$master" >/dev/null 2>&1; then
        echo "set_volume.sh failed for master=$master" >&2
        return 1
    fi
    vol_tmp="/data/quasar/last_vendor_volume.sh.$$.tmp"
    printf "%d\n" "$vendor" > "$vol_tmp"
    mv -f "$vol_tmp" /data/quasar/last_vendor_volume

    # Subtle volume confirmation tick via dmixer_auto (audible both idle AND during calls!)
    if [ "$nxt" -gt 0 ] && [ "$incall_flag" != "--quiet" ] && sounds_enabled; then
        play_wav_mix_bg "$SOUNDS_DIR/vol_tick.wav"
    fi

    # Flash volume LED ring (direct when idle; coordinated via led.volume overlay during a call)
    if [ "$incall_flag" != "--quiet" ]; then
        in_call=0
        if [ "$incall_flag" = "--incall" ]; then
            in_call=1
        else
            st=$("$BIN" status "$STATE" 2>/dev/null || true)
            case "$st" in
                *'"phase": "active"'*|*'"phase": "connecting"'*) in_call=1 ;;
            esac
        fi
        if [ "$in_call" -eq 1 ]; then
            tok="$$.$(date +%s 2>/dev/null || echo 0)"
            printf "%s\n" "$tok" > "$RUNTIME/led.volume.tmp" 2>/dev/null && \
                mv -f "$RUNTIME/led.volume.tmp" "$RUNTIME/led.volume" 2>/dev/null || true
            (
                sleep 0.9
                cur_tok=$(cat "$RUNTIME/led.volume" 2>/dev/null || true)
                [ "$cur_tok" = "$tok" ] && rm -f "$RUNTIME/led.volume" 2>/dev/null || true
            ) >/dev/null 2>&1 &
        else
            (
                LD_LIBRARY_PATH=/system/vendor/quasar/libs /system/vendor/quasar/led_util /system/vendor/quasar/ledpatterns/volume.led >/dev/null 2>&1 &
                p=$!
                sleep 0.9
                kill -TERM "$p" 2>/dev/null || true
                sleep 0.1
                kill -KILL "$p" 2>/dev/null || true
                clear_led_hw
            ) >/dev/null 2>&1 &
        fi
    fi
}

adjust_volume() {
    delta="$1"
    incall_flag="${2:-}"
    raw=$(cat /data/quasar/last_vendor_volume 2>/dev/null || echo 1225)
    case "$raw" in ''|*[!0-9]*) raw=1225 ;; esac
    cur=$(isqrt_pct "$raw")
    if [ "$delta" -lt 0 ]; then
        if [ "$cur" -le 10 ]; then
            nxt=$((cur - 5))
            [ "$nxt" -lt 0 ] && nxt=0
        else
            nxt=$((cur + delta))
            [ "$nxt" -lt 10 ] && nxt=10
        fi
    else
        if [ "$cur" -ge 95 ]; then
            nxt=100
        else
            nxt=$((cur + delta))
            [ "$nxt" -gt 95 ] && nxt=95
        fi
    fi
    set_volume_pct "$nxt" "$incall_flag"
}

open_with_ack_locked() {
    mode="$1"
    cmd="$2"
    my_gen=$(bump_gen)
    rm -f "$RUNTIME/led.muted" 2>/dev/null || true
    start_ack_led
    wav_pid=""
    if sounds_enabled; then
        if [ "$mode" = "dot" ]; then
            ( play_wav "$SOUNDS_DIR/wake_dot.wav" ) >/dev/null 2>&1 &
            wav_pid=$!
        else
            ( play_wav "$SOUNDS_DIR/wake_chat.wav" ) >/dev/null 2>&1 &
            wav_pid=$!
        fi
    fi
    if ! ensure_mode "$mode"; then
        [ -n "$wav_pid" ] && wait "$wav_pid" 2>/dev/null || true
        rm -f "$RUNTIME/wake_utt.pcm" 2>/dev/null || true
        stop_ack_led
        sleep 0.03
        clear_led_hw
        return 1
    fi
    # Ensure wake chime releases ALSA hw:0,0 before alisa-standalone opens plughw:0,0
    if [ -n "$wav_pid" ]; then
        wait "$wav_pid" 2>/dev/null || true
    fi
    if ! "$BIN" "$cmd" "$STATE"; then
        rm -f "$RUNTIME/wake_utt.pcm" 2>/dev/null || true
        stop_ack_led
        sleep 0.03
        clear_led_hw
        return 1
    fi
    spawn_live_greeting "$my_gen" "$mode"
    return 0
}

open_with_ack() {
    acquire_lock
    open_with_ack_locked "$1" "$2"
}

handoff_to() {
    target_mode="$1"
    acquire_lock
    my_gen=$(bump_gen)
    release_lock

    # Wait up to 4.5s for active call to finish closing; abort on cancel OR timeout (P1-05)
    idle_ok=0
    i=0
    while [ "$i" -lt 30 ]; do
        [ "$(read_gen)" = "$my_gen" ] || exit 0
        if "$BIN" status "$STATE" 2>/dev/null | grep -Eq '"phase"[[:space:]]*:[[:space:]]*"idle"'; then
            idle_ok=1
            break
        fi
        sleep 0.15
        i=$((i + 1))
    done
    if [ "$idle_ok" -ne 1 ]; then
        echo "handoff timed out waiting for idle" >&2
        exit 1
    fi

    # Re-verify generation and idle state under the dispatch lock before opening (P1-05)
    acquire_lock
    [ "$(read_gen)" = "$my_gen" ] || exit 0
    if ! "$BIN" status "$STATE" 2>/dev/null | grep -Eq '"phase"[[:space:]]*:[[:space:]]*"idle"'; then
        echo "handoff aborted: call no longer idle" >&2
        exit 1
    fi
    open_with_ack_locked "$target_mode" open
}

case "$ACTION" in
    open-chat)
        open_with_ack chat open
        ;;
    open-dot)
        open_with_ack dot open
        ;;
    new-chat)
        open_with_ack chat new
        ;;
    handoff-dot)
        handoff_to dot
        ;;
    handoff-chat)
        handoff_to chat
        ;;
    vol-down)
        adjust_volume -15 "${2:-}"
        exit $?
        ;;
    vol-up)
        adjust_volume 15 "${2:-}"
        exit $?
        ;;
    vol-set)
        pct="${2:-}"
        case "$pct" in ''|*[!0-9]*) echo "invalid volume percent" >&2; exit 2 ;; esac
        set_volume_pct "$pct" "${3:-}"
        exit $?
        ;;
    close)
        acquire_lock
        bump_gen >/dev/null
        rm -f "$RUNTIME/mic.inject" "$RUNTIME"/wake_utt*.pcm 2>/dev/null || true
        # Suppress trailing 125ms heartbeat LED respawns while WebRTC/Dot tears down
        : > "$RUNTIME/led.muted" 2>/dev/null || true
        stop_ack_led
        # Immediately kill any active call LED ring and flush all-black frame to I2C LEDs
        for lp in $(pidof led_util 2>/dev/null || true); do
            kill -TERM "$lp" 2>/dev/null || true
        done
        sleep 0.03
        clear_led_hw
        "$BIN" close "$STATE"
        ;;
    *)
        exec "$BIN" "$@"
        ;;
esac
