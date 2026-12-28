#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
#
# build.sh - cross-compile the guest GPU tests for 64-bit Windows on Linux.
#
#   tools/gpu-tests/windows/build.sh [OUTDIR]       (default tools/gpu-tests/build/windows)
#
# Needs the mingw-w64 cross compiler (x86_64-w64-mingw32-gcc, -dlltool, -nm)
# and the Vulkan headers (libvulkan-dev, or VULKAN_INCLUDE=DIR holding
# vulkan/ and vk_video/). Nothing from Windows or NVIDIA is needed: the
# Vulkan import library is generated from the functions the programs call,
# and CUDA, NVENC and NVDEC are opened at run time. The programs are linked
# statically, so the guest needs only the NVIDIA driver.
#
# OUTDIR receives the .exe files plus run.ps1 and setup-guest.ps1, ready to
# copy into the guest. WERROR=1 adds -Werror.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$(cd "$HERE/.." && pwd)"
OUT="${1:-$SRC/build/windows}"
CROSS="${CROSS:-x86_64-w64-mingw32-}"
VULKAN_INCLUDE="${VULKAN_INCLUDE:-/usr/include}"

# Portable Vulkan tests (no Linux file descriptors, fork or sockets).
VK_PROGS="vk_lat vk_semlat vk_pairs vk_upload vk_mapbw vk_churn vk_bigalloc vk_raster vk_game vk_compr vk_alloc"

CFLAGS=(-std=gnu11 -O2 -Wall -Wextra -pthread -D__USE_MINGW_ANSI_STDIO=1
    -D_POSIX_THREAD_SAFE_FUNCTIONS)
if [ "${WERROR:-0}" = 1 ]; then
    CFLAGS+=(-Werror)
fi
LDFLAGS=(-static -pthread)

die() {
    echo "build.sh: $*" >&2
    exit 2
}

for tool in gcc dlltool nm; do
    command -v "${CROSS}$tool" >/dev/null ||
        die "${CROSS}$tool not found (install gcc-mingw-w64-x86-64 and binutils-mingw-w64-x86-64)"
done
for dir in vulkan vk_video; do
    [ -d "$VULKAN_INCLUDE/$dir" ] ||
        die "$VULKAN_INCLUDE/$dir not found (install libvulkan-dev or set VULKAN_INCLUDE)"
done

mkdir -p "$OUT/obj" "$OUT/include"
# Only the Vulkan headers: the rest of the host's /usr/include is for Linux.
ln -sfn "$VULKAN_INCLUDE/vulkan" "$OUT/include/vulkan"
ln -sfn "$VULKAN_INCLUDE/vk_video" "$OUT/include/vk_video"
INCLUDES=(-I"$OUT/include" -isystem "$SRC/third_party/nv-codec-headers/include")

compile() {
    local src="$1" obj="$2"

    "${CROSS}gcc" "${CFLAGS[@]}" "${INCLUDES[@]}" -c "$src" -o "$obj"
}

vk_objs=()
for prog in $VK_PROGS; do
    compile "$SRC/$prog.c" "$OUT/obj/$prog.o"
    vk_objs+=("$OUT/obj/$prog.o")
done
compile "$HERE/d3d11_test.c" "$OUT/obj/d3d11_test.o"
vk_objs+=("$OUT/obj/d3d11_test.o")
compile "$SRC/nv_video.c" "$OUT/obj/nv_video.o"
compile "$SRC/cu_alloc.c" "$OUT/obj/cu_alloc.o"

# Import library for vulkan-1.dll with exactly the functions the programs use.
{
    echo "LIBRARY vulkan-1.dll"
    echo "EXPORTS"
    "${CROSS}nm" -u "${vk_objs[@]}" | awk '$1 == "U" && $2 ~ /^vk[A-Z]/ { print $2 }' | sort -u
} >"$OUT/obj/vulkan-1.def"
"${CROSS}dlltool" -d "$OUT/obj/vulkan-1.def" -l "$OUT/obj/libvulkan-1.a" -D vulkan-1.dll

for prog in $VK_PROGS; do
    "${CROSS}gcc" "${LDFLAGS[@]}" -o "$OUT/$prog.exe" "$OUT/obj/$prog.o" "$OUT/obj/libvulkan-1.a"
done
"${CROSS}gcc" "${LDFLAGS[@]}" -o "$OUT/d3d11_test.exe" "$OUT/obj/d3d11_test.o" \
    "$OUT/obj/libvulkan-1.a" -ld3d11 -ldxgi
"${CROSS}gcc" "${LDFLAGS[@]}" -o "$OUT/nv_video.exe" "$OUT/obj/nv_video.o" -ld3d11
"${CROSS}gcc" "${LDFLAGS[@]}" -o "$OUT/cu_alloc.exe" "$OUT/obj/cu_alloc.o"

cp "$HERE/run.ps1" "$HERE/setup-guest.ps1" "$OUT/"
echo "built: $(cd "$OUT" && echo ./*.exe)"
