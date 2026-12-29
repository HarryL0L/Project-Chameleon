#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Builds Chameleon's Termux side for Android arm64 with the NDK:
#   CC=$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang shim/build-android.sh out/
set -e
cd "$(dirname "$0")/.."
OUT=${1:-out}
mkdir -p "$OUT"
: "${CC:?set CC to the NDK aarch64-linux-android29-clang}"
CFLAGS="-O2 -g -Wall -Wextra -Wno-missing-field-initializers -fPIC -fvisibility=hidden -fno-emulated-tls \
    -Ishim/include -Ishim/include/libdrm \
    -Wl,-z,max-page-size=16384"
# Every command here links. Segments aligned to 16 KiB load on kernels with
# 16 KiB pages (Android 15 and newer can have them) as well as on 4 KiB ones.
# The card node, gbm's buffers and Wayland clients' implicit sync in every
# program of the session; the card itself, input, the app link and apps'
# buffers in chameleon-kernel.
LIB_SRC="shim/core/interpose.c shim/core/crash.c shim/core/ahb.c shim/core/wlsync.c"
KERNEL_SRC="shim/core/main.c shim/core/card.c shim/core/kms.c shim/core/link.c shim/core/evdev.c shim/core/input.c \
    shim/core/keymap.c shim/core/clipboard.c shim/core/text.c shim/core/ahb.c shim/core/wlpath.c shim/core/dmabuf.c shim/core/first_fence.c shim/core/syncobj.c shim/core/report.c"
"$CC" $CFLAGS -shared -o "$OUT/libchameleon.so" $LIB_SRC -ldl -Wl,-soname,libchameleon.so
"$CC" $CFLAGS -fPIE -pie -o "$OUT/chameleon-kernel" $KERNEL_SRC -ldl
"$CC" $CFLAGS -shared -o "$OUT/libchameleon_udev.so" shim/udev/*.c -Wl,-soname,libchameleon_udev.so
"$CC" $CFLAGS -shared -o "$OUT/libgbm.so" shim/gbm/gbm.c -L"$OUT" -lchameleon -Wl,-soname,libgbm.so
# glvnd EGL vendor (EGL + GLES on Android's driver); not linked to
# libchameleon.so, since it is loaded into every program glvnd routes to it.
# Both drivers stay loaded once loaded (-z nodelete): they hand addresses of
# their own code to libchameleon.so and Android's libraries (buffer release,
# GPU wait, listeners), which a dlclose() would leave pointing nowhere.
"$CC" $CFLAGS -shared -o "$OUT/libEGL_chameleon.so" shim/vendor/vendor.c shim/vendor/bridge.c shim/vendor/wayland.c shim/vendor/window.c shim/egl/egl.c \
    shim/gles/gles.c shim/gles/gles_forward.c shim/gles/glsl_fix.c -ldl \
    -Wl,--version-script=shim/vendor/vendor.map -Wl,-soname,libEGL_chameleon.so -Wl,-z,nodelete
# The card's Vulkan driver for the Vulkan loader, on Android's (vk_forward.h
# is generated: shim/vulkan/gen_vk.py), with the windows' code of the EGL
# vendor and, like it, not linked to libchameleon.so.
"$CC" $CFLAGS -shared -o "$OUT/libvulkan_chameleon.so" shim/vulkan/vulkan.c shim/vulkan/wsi.c shim/vulkan/dmabuf.c shim/vendor/window.c \
    shim/vendor/bridge.c -ldl -lm -Wl,--version-script=shim/vulkan/vulkan.map -Wl,-soname,libvulkan_chameleon.so -Wl,-z,nodelete
# Chameleon's input method, started by the compositor (packaging/kwinrc).
"$CC" $CFLAGS -o "$OUT/chameleon-ime" shim/ime/ime.c -ldl
# The session's init: adopts and reaps the programs that detach in it.
"$CC" $CFLAGS -o "$OUT/chameleon-init" shim/init/init.c
# The recorder of `chameleon --debug-log`.
"$CC" $CFLAGS -o "$OUT/chameleon-log" shim/log/log.c
# The test of the session's graphics stack (chameleon --probe).
"$CC" $CFLAGS -Ishim/include -o "$OUT/chameleon-probe" shim/probe/probe.c -ldl
cp shim/chameleon shim/chameleon-vendor-install "$OUT/"

# The fake libgbm.so must export exactly what Termux's Mesa libgbm does: a
# missing symbol breaks KWin at load time. The vendor exports only its entry.
NM="$(dirname "$CC")/llvm-nm"
"$NM" -D --defined-only "$OUT/libEGL_chameleon.so" | awk '{print $3}' | grep -v '^__\(bss\|end\|edata\)' > "$OUT/.exports"
if [ "$(cat "$OUT/.exports")" != "__egl_Main" ]; then
    echo "build-android.sh: libEGL_chameleon.so must export only __egl_Main, not:" >&2
    cat "$OUT/.exports" >&2
    exit 1
fi
for f in libEGL_chameleon.so libvulkan_chameleon.so; do
    if ! "${NM%nm}readelf" -d "$OUT/$f" | grep -q 'FLAGS_1.*NODELETE'; then
        echo "build-android.sh: $f must stay loaded once loaded (-z nodelete)" >&2
        exit 1
    fi
done
if "$NM" -D --undefined-only "$OUT/libEGL_chameleon.so" | grep -q 'cham_'; then
    echo "build-android.sh: libEGL_chameleon.so must not depend on libchameleon.so" >&2
    exit 1
fi
# The Vulkan driver is loaded next to the Vulkan loader: a Vulkan function's
# name among its exports would take the loader's place for other libraries.
"$NM" -D --defined-only "$OUT/libvulkan_chameleon.so" | awk '{print $3}' | grep -v '^__' | sort | tr '\n' ' ' > "$OUT/.exports"
if [ "$(cat "$OUT/.exports")" != "vk_icdGetInstanceProcAddr vk_icdGetPhysicalDeviceProcAddr vk_icdNegotiateLoaderICDInterfaceVersion " ]; then
    echo "build-android.sh: libvulkan_chameleon.so must export only the loader's three entry points, not:" >&2
    cat "$OUT/.exports" >&2
    exit 1
fi
"$NM" -D --defined-only "$OUT/libgbm.so" | awk '{print $3}' | grep -v '^__' | sort > "$OUT/.exports"
if ! diff -u shim/exports/libgbm.so.txt "$OUT/.exports"; then
    echo "build-android.sh: libgbm.so exports differ from shim/exports/libgbm.so.txt" >&2
    exit 1
fi
rm -f "$OUT/.exports"
echo "shim built in $OUT (exports verified)"
