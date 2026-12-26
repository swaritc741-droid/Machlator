#!/bin/sh
# FSR 4 Lite on the PC's software Vulkan (Mesa's lavapipe). In Linux or WSL: sh tests/test_fsr4lite/run_fsr4lite_test.sh [quick | bad | npu]
set -e
here=$(cd "$(dirname "$0")" && pwd)
eng=$here/../../runtime/third_party/fsr4lite
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
for f in "$eng/fsr412_lite.c" "$eng/fsr4lite_bridge.c" "$here/fake_npu.c"; do
    gcc -std=gnu11 -O2 -g -fopenmp -w -I"$eng" -c "$f" -o "$out/$(basename "$f").o"
done
g++ -std=c++20 -O2 -g -fopenmp -Wall -Wextra -Wno-missing-field-initializers -I"$eng" "$here/fsr4lite_test.cpp" "$out"/*.o -o "$out/t" -lvulkan -lpthread -lm
"$out/t" "$@"
