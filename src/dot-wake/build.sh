#!/usr/bin/env bash
# Rebuilds ARMhf listener, dot-stop-detector, and vqe_tap.so from source into payload/.
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$DIR/../.." && pwd)"
LIBS_TMP="$(mktemp -d /tmp/mini1-sherpa-libs.XXXXXX)"
trap 'rm -rf "$LIBS_TMP"' EXIT

echo "=== 1. Running host C++ unit tests ==="
clang++ -std=c++17 -Wall -Wextra -Werror -I"$DIR/include" "$DIR/test_matchers.cpp" -o /tmp/test_public_matchers
/tmp/test_public_matchers
rm -f /tmp/test_public_matchers

echo "=== 2. Extracting Sherpa ARMhf libs from payload/dot-wake/runtime.tar.gz ==="
tar -xzf "$ROOT/payload/dot-wake/runtime.tar.gz" -C "$LIBS_TMP"

echo "=== 3. Ensuring ARMhf cross-compiler image ==="
if ! docker image inspect mini1-armhf-cxx:latest >/dev/null 2>&1; then
  docker build -t mini1-armhf-cxx:latest -f "$DIR/Dockerfile.armhf" "$DIR"
fi

echo "=== 4. Cross-compiling ARMhf binaries ==="
docker run --rm -v "$DIR:/work" -v "$LIBS_TMP:/libs:ro" mini1-armhf-cxx:latest bash -euo pipefail -c '
  arm-linux-gnueabihf-g++ -O2 -std=c++17 -Wall -Wextra \
    -I/work/include /work/listener.cpp \
    -L/libs -Wl,-rpath,\$ORIGIN \
    -lsherpa-onnx-c-api -lonnxruntime -lpthread -lm -ldl \
    -o /work/listener

  arm-linux-gnueabihf-g++ -O2 -std=c++17 -Wall -Wextra \
    -I/work/include /work/incall-detector.cpp \
    -lpthread -lm -ldl \
    -o /work/dot-stop-detector

  arm-linux-gnueabihf-gcc -shared -fPIC -O2 -Wall -Wextra -Werror \
    -fno-stack-protector -nostdlib \
    /work/vqe_tap.c -lgcc \
    -o /work/vqe_tap.so

  arm-linux-gnueabihf-strip /work/listener /work/dot-stop-detector /work/vqe_tap.so
'

mv "$DIR/listener" "$ROOT/payload/dot-wake/listener"
mv "$DIR/dot-stop-detector" "$ROOT/payload/dot-connect-stop/dot-stop-detector"
mv "$DIR/vqe_tap.so" "$ROOT/payload/alisa-standalone/vqe_tap.so"
chmod 755 "$ROOT/payload/dot-wake/listener" "$ROOT/payload/dot-connect-stop/dot-stop-detector"
chmod 700 "$ROOT/payload/alisa-standalone/vqe_tap.so"
echo "Done!"
