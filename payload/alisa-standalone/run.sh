#!/bin/sh
# Hardened standalone runtime with fast chat/dot mode switching, bounded crash
# recovery (no silent fallback to stock on transient exit), and verified stop.
set -eu
BASE=/data/opt/alisa-standalone
RUNTIME=/tmp/alisa-standalone
umask 077
mkdir -p "$RUNTIME"

owned_monitor() {
    [ -r "$RUNTIME/monitor.pid" ] || return 1
    task_monitor_pid=$(cat "$RUNTIME/monitor.pid" 2>/dev/null || true)
    case "$task_monitor_pid" in ""|*[!0-9]*) return 1 ;; esac
    [ -r "/proc/$task_monitor_pid/cmdline" ] || return 1
    task_monitor_command=$(tr '\000' ' ' < "/proc/$task_monitor_pid/cmdline" 2>/dev/null || true)
    case "$task_monitor_command" in *"$BASE/run.sh monitor"*) return 0 ;; *) return 1 ;; esac
}

client_alive() {
    [ -r "$RUNTIME/client.pid" ] || return 1
    cpid=$(cat "$RUNTIME/client.pid" 2>/dev/null || true)
    case "$cpid" in ""|*[!0-9]*) return 1 ;; esac
    [ -r "/proc/$cpid/cmdline" ] || return 1
    cat "/proc/$cpid/cmdline" 2>/dev/null | tr '\000' ' ' | grep -Fq "$BASE/bin/alisa-standalone"
}

monitor_ready() {
    owned_monitor || return 1
    [ -r "$RUNTIME/monitor.ready" ] || return 1
    [ "$(cat "$RUNTIME/monitor.ready" 2>/dev/null || true)" = "$task_monitor_pid" ] || return 1
    client_alive || [ -f "$RUNTIME/mode.switch" ]
}

launch_client() {
    (
        if [ -r "$BASE/runtime.env" ]; then . "$BASE/runtime.env"; fi
        cur_mode=$(cat "$BASE/mode" 2>/dev/null || echo chat)
        case "$cur_mode" in chat|dot) ;; *) cur_mode=chat ;; esac
        if [ "$cur_mode" = "chat" ]; then
            unset ALISA_DOT_ID
        fi
        export DOT_SOUND_PRESET="${DOT_SOUND_PRESET:-classic}"
        unset DOT_SOUND_CONNECTED
        if [ -r "$BASE/sounds/ended.pcm" ] && [ "$(cat /data/opt/station-panel/sounds-enabled 2>/dev/null || echo 1)" != "0" ]; then
            export DOT_SOUND_ENDED="$BASE/sounds/ended.pcm"
        else
            unset DOT_SOUND_ENDED
        fi
        printf "%s\n" "$cur_mode" > "$RUNTIME/active_mode.tmp"
        mv "$RUNTIME/active_mode.tmp" "$RUNTIME/active_mode"
        if tr '\000' '\n' < /proc/device-tree/compatible | grep -Eq '^amlogic,[[:space:]]*axg$' &&
           grep -Eq '"deviceType"[[:space:]]*:[[:space:]]*"yandexmini"' /system/vendor/quasar/quasar.cfg; then
            export ALISA_MINI1=1
            export ALISA_AGENT_DONOR=/bin/true
            export ALISA_DISABLE_NATIVE_FOCUS=1
            export ALISA_DISABLE_STUN=1
            export LD_LIBRARY_PATH="$BASE/volume-libs:/system/vendor/quasar/libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
            export ALISA_PCM_DEVICE=plughw:0,0
            export ALISA_VOLUME_FILE=/data/quasar/last_vendor_volume
        fi
        if [ -z "${ALISA_ICE_BIND_ADDRESS:-}" ]; then
            task_ice_address=$(ip -4 route get 1.1.1.1 2>/dev/null | awk '{for (i=1;i<NF;i++) if ($i=="src") {print $(i+1);exit}}') || task_ice_address=""
            case "$task_ice_address" in
                ""|*[!0-9.]*) ;;
                *) export ALISA_ICE_BIND_ADDRESS=0.0.0.0 ;;
            esac
        fi
        if [ -r "$BASE/mute_gpio.so" ] && ! grep -q '|mute-switch ' /sys/kernel/debug/gpio 2>/dev/null; then
            printf ' gpio-0 (                    |mute-switch         ) in  hi\n' > "$RUNTIME/mute-gpio"
            export ALICE_MUTE_GPIO_FILE="$RUNTIME/mute-gpio"
            export LD_PRELOAD="${LD_PRELOAD:+$LD_PRELOAD }$BASE/mute_gpio.so"
        fi
        # Route alisa-standalone through built-in sing-box VPN when enabled in web panel
        if [ "$(cat /data/opt/station-vpn/enabled 2>/dev/null || echo 0)" = "1" ] && \
           [ -r /data/opt/station-vpn/mark.so ] && [ -x /data/opt/station-vpn/vpn.sh ]; then
            /data/opt/station-vpn/vpn.sh start >/dev/null 2>&1 || true
            export ALISA_PROXY_URL="${ALISA_PROXY_URL:-socks5h://127.0.0.1:18081}"
            export LD_PRELOAD="${LD_PRELOAD:+$LD_PRELOAD }/data/opt/station-vpn/mark.so"
        fi
        exec "$BASE/bin/alisa-standalone" serve "$BASE/state"
    ) &
    task_child_pid=$!
    printf "%s\n" "$task_child_pid" > "$RUNTIME/client.pid"
}

case "${1:-}" in
    start)
        if monitor_ready; then echo "Standalone runtime is already started"; exit 0; fi
        if owned_monitor; then
            task_start_pid=$task_monitor_pid
        else
            rm -f "$RUNTIME/monitor.ready" "$RUNTIME/mode.switch"
            nohup setsid sh "$BASE/run.sh" monitor >"$RUNTIME/daemon.log" 2>&1 </dev/null &
            task_start_pid=$!
            printf "%s\n" "$task_start_pid" > "$RUNTIME/monitor.pid"
        fi
        task_wait=0
        while [ "$task_wait" -lt 90 ]; do
            if monitor_ready; then echo "Standalone runtime ready"; exit 0; fi
            if ! kill -0 "$task_start_pid" 2>/dev/null; then
                wait "$task_start_pid" 2>/dev/null || true
                rm -f "$RUNTIME/monitor.pid" "$RUNTIME/monitor.ready"
                echo "Standalone startup failed; inspect daemon.log" >&2
                exit 1
            fi
            sleep .5; task_wait=$((task_wait + 1))
        done
        echo "Standalone startup timed out" >&2
        exit 1
        ;;
    monitor)
        task_child_pid=""
        stopping_monitor=0
        cleanup() {
            trap ':' HUP INT TERM
            if [ -n "$task_child_pid" ] && kill -0 "$task_child_pid" 2>/dev/null; then
                kill -TERM "$task_child_pid" 2>/dev/null || true
                task_wait=0
                while kill -0 "$task_child_pid" 2>/dev/null && [ "$task_wait" -lt 30 ]; do
                    sleep .2; task_wait=$((task_wait + 1))
                done
                kill -KILL "$task_child_pid" 2>/dev/null || true
                wait "$task_child_pid" 2>/dev/null || true
            fi
            "$BASE/profile.sh" stock || true
            rm -f "$RUNTIME/monitor.pid" "$RUNTIME/monitor.ready" "$RUNTIME/client.pid" "$RUNTIME/mode.switch"
        }
        trap cleanup EXIT
        trap 'stopping_monitor=1; exit 0' HUP INT TERM

        # Ensure shared Sherpa runtime exists so dot-stop-detector works even if wake is OFF
        if [ -x /data/opt/dot-wake/ensure-runtime.sh ]; then
            /data/opt/dot-wake/ensure-runtime.sh >/dev/null 2>&1 || true
        fi

        "$BASE/profile.sh" bridge
        first_boot=1
        crash_count=0
        crash_backoff=1
        while [ "$stopping_monitor" -eq 0 ]; do
            rm -f "$RUNTIME/mode.switch"
            t0=$(awk '{printf "%d", $1}' /proc/uptime 2>/dev/null || echo 0)
            launch_client
            task_wait=0
            ready_ok=0
            while [ "$task_wait" -lt 48 ]; do
                kill -0 "$task_child_pid" 2>/dev/null || break
                if "$BASE/bin/alisa-standalone" status "$BASE/state" 2>/dev/null | grep -q '"agent_connected": true'; then
                    if [ "$first_boot" -eq 1 ]; then
                        "$BASE/profile.sh" commit
                        printf "%s\n" "$$" > "$RUNTIME/monitor.ready"
                        echo "Standalone runtime ready"
                        first_boot=0
                    fi
                    ready_ok=1
                    break
                fi
                sleep .25; task_wait=$((task_wait + 1))
            done

            if [ "$ready_ok" -eq 1 ]; then
                wait "$task_child_pid" || true
            else
                echo "Client failed to become ready (attempt $((crash_count + 1)))" >&2
                kill -TERM "$task_child_pid" 2>/dev/null || true
                sleep 0.3
                kill -KILL "$task_child_pid" 2>/dev/null || true
                wait "$task_child_pid" 2>/dev/null || true
            fi
            task_child_pid=""
            [ "$stopping_monitor" -eq 0 ] || exit 0

            if [ -f "$RUNTIME/mode.switch" ]; then
                crash_count=0
                crash_backoff=1
                continue
            fi

            # Unexpected client exit — recover automatically with bounded backoff (P0-02)
            t1=$(awk '{printf "%d", $1}' /proc/uptime 2>/dev/null || echo 0)
            if [ "$ready_ok" -eq 1 ] && [ $((t1 - t0)) -ge 30 ]; then
                crash_count=0
                crash_backoff=1
            fi
            crash_count=$((crash_count + 1))
            if [ "$first_boot" -eq 1 ] && [ "$crash_count" -ge 3 ]; then
                echo "Initial client boot failed 3 times; restoring stock" >&2
                exit 1
            fi
            if [ "$crash_count" -ge 6 ]; then
                echo "Client crashed $crash_count times rapidly; restoring stock" >&2
                exit 1
            fi
            echo "Client exited unexpectedly; restarting in ${crash_backoff}s (attempt $crash_count)" >&2
            sleep "$crash_backoff"
            crash_backoff=$((crash_backoff * 2))
            [ "$crash_backoff" -gt 15 ] && crash_backoff=15
        done
        ;;
    stop)
        if owned_monitor; then
            kill -TERM "$task_monitor_pid" 2>/dev/null || true
            task_wait=0
            while owned_monitor && [ "$task_wait" -lt 80 ]; do
                sleep .2
                task_wait=$((task_wait + 1))
            done
            if owned_monitor; then
                if client_alive; then
                    kill -KILL "$(cat "$RUNTIME/client.pid" 2>/dev/null || true)" 2>/dev/null || true
                fi
                kill -KILL "$task_monitor_pid" 2>/dev/null || true
                sleep 0.3
            fi
        fi
        if owned_monitor; then
            echo "Failed to stop standalone runtime" >&2
            exit 1
        fi
        rm -f "$RUNTIME/monitor.pid" "$RUNTIME/monitor.ready" "$RUNTIME/client.pid" "$RUNTIME/mode.switch"
        echo "Standalone runtime stopped"
        ;;
    status)
        exec "$BASE/bin/alisa-standalone" status "$BASE/state"
        ;;
    *) echo "Usage: run.sh start|stop|status" >&2; exit 2 ;;
esac
