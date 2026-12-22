#!/bin/sh
# Mini 1 native top LED ring controller using /system/vendor/quasar/led_util.
# Hardened with PID+starttime verification for ack_led.pid, bounded waits (P1-06),
# and explicit hardware LED black-frame flush (unmute.led) since SIGTERM leaves
# the last I2C RGB frame latched on Mini 1.
set -fu
PAT=/system/vendor/quasar/ledpatterns
LED_UTIL=/system/vendor/quasar/led_util
ACK_PID_FILE=/tmp/alisa-standalone/ack_led.pid
LED_MUTE_FILE=/tmp/alisa-standalone/led.muted
LED_VOL_FILE=/tmp/alisa-standalone/led.volume
led_pid=""
cur_pat=""
cleared_hw=0
# New call indicator session starts unmuted
rm -f "$LED_MUTE_FILE" "$LED_VOL_FILE" 2>/dev/null || true

pid_starttime() {
    p="$1"
    [ -r "/proc/$p/stat" ] || return 1
    awk '{ sub(/^.*\)[[:space:]]*/, ""); print $20 }' "/proc/$p/stat" 2>/dev/null
}

kill_bounded() {
    kp="$1"
    [ -n "$kp" ] || return 0
    kill -TERM "$kp" 2>/dev/null || true
    w=0
    while kill -0 "$kp" 2>/dev/null && [ "$w" -lt 15 ]; do
        sleep 0.02
        w=$((w + 1))
    done
    if kill -0 "$kp" 2>/dev/null; then
        kill -KILL "$kp" 2>/dev/null || true
    fi
    wait "$kp" 2>/dev/null || true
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
            cat "/proc/$ack_p/cmdline" 2>/dev/null | tr '\000' ' ' | grep -Fq 'led_util' || return 0
        fi
        kill -TERM "$ack_p" 2>/dev/null || true
    fi
}

clear_led_hw() {
    # led_util does not clear /dev/i2c-0 LED registers on SIGTERM; play 1 black frame (unmute.led).
    if [ -r "$PAT/unmute.led" ]; then
        LD_LIBRARY_PATH=/system/vendor/quasar/libs "$LED_UTIL" "$PAT/unmute.led" >/dev/null 2>&1 &
        cp=$!
        sleep 0.08
        kill_bounded "$cp"
    fi
}

stop_led() {
    stop_ack_led
    had_led=0
    if [ -n "$led_pid" ]; then
        kill_bounded "$led_pid"
        led_pid=""
        cur_pat=""
        had_led=1
    fi
    if [ "$had_led" -eq 1 ] || [ "$cleared_hw" -eq 0 ]; then
        clear_led_hw
        cleared_hw=1
    fi
}

set_pat() {
    want="$1"
    stop_ack_led
    if [ "$cur_pat" = "$want" ] && [ -n "$led_pid" ] && kill -0 "$led_pid" 2>/dev/null; then
        return 0
    fi
    if [ -n "$led_pid" ]; then
        kill_bounded "$led_pid"
        led_pid=""
        cur_pat=""
    fi
    if [ -n "$want" ] && [ -r "$PAT/$want" ]; then
        LD_LIBRARY_PATH=/system/vendor/quasar/libs "$LED_UTIL" "$PAT/$want" >/dev/null 2>&1 &
        led_pid=$!
        cur_pat="$want"
        cleared_hw=0
    fi
}

trap 'stop_led; rm -f "$LED_MUTE_FILE" "$LED_VOL_FILE" 2>/dev/null || true; exit 0' EXIT TERM INT HUP

while IFS= read -r cmd; do
    if [ "${ALISA_DISABLE_LED:-0}" = 1 ]; then
        case "$cmd" in
            F\ *) printf "FRAME\n" ;;
            B) printf "BLUE\n" ;;
            0) printf "STOCK\n" ;;
        esac
        continue
    fi
    case "$cmd" in
        B)
            if [ -e "$LED_MUTE_FILE" ]; then
                stop_led
            elif [ -e "$LED_VOL_FILE" ]; then
                set_pat "volume.led"
            else
                set_pat "alice_pro_thinking.led"
            fi
            printf "BLUE\n"
            ;;
        0)
            stop_led
            rm -f "$LED_MUTE_FILE" "$LED_VOL_FILE" 2>/dev/null || true
            printf "STOCK\n"
            ;;
        "F 0 0 0 0 0 0 0 0 0")
            if [ -e "$LED_MUTE_FILE" ]; then
                stop_led
            elif [ -e "$LED_VOL_FILE" ]; then
                set_pat "volume.led"
            else
                set_pat "alice_listening.led"
            fi
            printf "FRAME\n"
            ;;
        F\ *)
            if [ -e "$LED_MUTE_FILE" ]; then
                stop_led
            elif [ -e "$LED_VOL_FILE" ]; then
                set_pat "volume.led"
            else
                set_pat "alice_speaking.led"
            fi
            printf "FRAME\n"
            ;;
    esac
done
