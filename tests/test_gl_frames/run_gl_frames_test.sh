#!/bin/sh
# Builds and runs test_gl_frames.cpp in Linux / WSL: OpenGL is the system's Mesa with Zink, Vulkan its lavapipe, shown
# without dma-bufs (icd_without_dmabuf.c), as Qualcomm's driver on a phone is; then the same with a phone's fences.
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
real=${TEST_REAL_ICD:-/usr/lib/x86_64-linux-gnu/libvulkan_lvp.so}
gcc -O1 -Wall -fPIC -shared "$here/icd_without_dmabuf.c" -o "$out/libicd.so" -ldl -lpthread
printf '{"file_format_version":"1.0.0","ICD":{"library_path":"%s","api_version":"1.4.0"}}' "$out/libicd.so" > "$out/icd.json"
g++ -std=c++20 -O1 -g -Wall -Wextra -Wno-missing-field-initializers "$here/test_gl_frames.cpp" -o "$out/test" -ldl -lvulkan
for fences in 0 1; do
    echo "=== fences: $fences"
    TEST_FENCES=$fences TEST_REAL_ICD=$real VK_ICD_FILENAMES=$out/icd.json MESA_LOADER_DRIVER_OVERRIDE=zink LIBGL_ALWAYS_SOFTWARE=1 "$out/test"
done
