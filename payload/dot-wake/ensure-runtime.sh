#!/bin/sh
# Ensures the shared Sherpa-ONNX ARMhf runtime is unpacked once in /tmp/sherpa-rt
# (and symlinked at /tmp/dot-wake-rt for compatibility) so disabling wake never
# breaks in-call dot-stop-detector.
set -eu
BASE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
RT=/tmp/sherpa-rt
COMPAT=/tmp/dot-wake-rt
LOCK=/tmp/sherpa-rt.lock

is_ready() {
  [ -r "$RT/libonnxruntime.so" ] && [ -r "$RT/libsherpa-onnx-c-api.so" ] && [ -x "$RT/ld-linux-armhf.so.3" ]
}

if is_ready; then
  ln -sfn "$RT" "$COMPAT"
  printf '%s\n' "$RT"
  exit 0
fi

# Simple POSIX lock with stale-owner cleanup
i=0
while ! mkdir "$LOCK" 2>/dev/null; do
  if [ -r "$LOCK/pid" ]; then
    lp=$(cat "$LOCK/pid" 2>/dev/null || true)
    case "$lp" in
      ''|*[!0-9]*) rm -rf "$LOCK" 2>/dev/null || true ;;
      *) kill -0 "$lp" 2>/dev/null || rm -rf "$LOCK" 2>/dev/null || true ;;
    esac
  fi
  sleep 0.2
  i=$((i + 1))
  [ "$i" -lt 100 ] || { echo "Timed out waiting for sherpa runtime lock" >&2; exit 1; }
done
printf '%s\n' "$$" > "$LOCK/pid"
trap 'rm -rf "$LOCK" 2>/dev/null || true' EXIT

if ! is_ready; then
  umask 022
  tmp=$(mktemp -d "${TMPDIR:-/tmp}/sherpa-rt.XXXXXX")
  if ! (gzip -dc "$BASE/runtime.tar.gz" | tar -xf - -C "$tmp"); then
    rm -rf "$tmp"
    exit 1
  fi
  rm -rf "$RT"
  mv "$tmp" "$RT"
fi
ln -sfn "$RT" "$COMPAT"
printf '%s\n' "$RT"
