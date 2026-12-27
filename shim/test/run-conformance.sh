#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Chameleon's devices against the real kernel's. evdev_conformance.c runs on
# the host against Chameleon's keyboard and touchscreen and, in the reference
# VM (refvm.sh), against uinput devices with the same capabilities;
# kms_conformance.c runs against Chameleon's card and against vkms;
# render_conformance.c against Chameleon's render node and virtio-gpu's.
# Each pair of transcripts must be identical.
# Needs what run-host-test.sh needs, plus what refvm.sh needs.
# CACHE (default ~/.cache/chameleon-refvm) keeps the downloaded kernel.
set -e
cd "$(dirname "$0")/../.."
CACHE=${CACHE:-$HOME/.cache/chameleon-refvm}
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
CFLAGS="-O1 -g -Wall -Wextra -Wno-missing-field-initializers -fPIC -DCHAM_HOST_TEST $(pkg-config --cflags libdrm)"
cc $CFLAGS -shared -fvisibility=hidden -Ishim/include/libdrm -o "$OUT/libchameleon.so" shim/core/interpose.c \
    shim/core/crash.c shim/core/ahb.c shim/core/wlsync.c -ldl -lpthread -Wl,-soname,libchameleon.so
cc $CFLAGS -Ishim/include/libdrm -o "$OUT/chameleon-kernel" shim/core/main.c shim/core/card.c shim/core/kms.c \
    shim/core/link.c shim/core/evdev.c shim/core/input.c shim/core/keymap.c shim/core/clipboard.c shim/core/text.c \
    shim/core/ahb.c shim/core/wlpath.c shim/core/dmabuf.c shim/core/first_fence.c shim/core/syncobj.c shim/core/report.c -ldl -lpthread
cc $CFLAGS -shared -fvisibility=hidden -o "$OUT/libchameleon_udev.so" shim/udev/*.c -Wl,-soname,libchameleon_udev.so
cc $CFLAGS -shared -fvisibility=hidden -Ishim/include -o "$OUT/libgbm.so" shim/gbm/gbm.c -L"$OUT" -lchameleon \
    -Wl,-soname,libgbm.so
cc -O1 -g -Wall -Wextra -o "$OUT/probe" shim/test/evdev_conformance.c
cc -O1 -g -Wall -Wextra -Ishim/include -o "$OUT/kms_probe" shim/test/kms_conformance.c "$OUT/libgbm.so" \
    -Wl,-rpath,"$OUT"
cc -O1 -g -Wall -Wextra -Ishim/include -o "$OUT/render_probe" shim/test/render_conformance.c "$OUT/libgbm.so" \
    -Wl,-rpath,"$OUT"
mkdir -p "$OUT/vm" "$OUT/runtime" "$OUT/runtime-kms" && chmod 700 "$OUT/runtime" "$OUT/runtime-kms"
# The devices' service, as the launcher starts it (it exits with this
# script): one with the evdev probe's stub app, one with no app.
XDG_RUNTIME_DIR="$OUT/runtime" CHAMELEON_SOCKET="$OUT/presenter" "$OUT/chameleon-kernel" $$ 2>/dev/null
XDG_RUNTIME_DIR="$OUT/runtime-kms" CHAMELEON_SOCKET="$OUT/presenter-none" CHAMELEON_WAIT=0 CHAMELEON_CURSOR_PLANE=1 \
    "$OUT/chameleon-kernel" $$ \
    2>/dev/null
cc -O1 -Wall -Wextra -static -DREF_KERNEL -o "$OUT/vm/probe" shim/test/evdev_conformance.c
cc -O1 -Wall -Wextra -static -DREF_KERNEL -o "$OUT/vm/kms_probe" shim/test/kms_conformance.c
cc -O1 -Wall -Wextra -static -DREF_KERNEL -o "$OUT/vm/render_probe" shim/test/render_conformance.c
run_host() {
    CHAMELEON_DRM_PATH="$OUT/card0" CHAMELEON_SOCKET="$OUT/presenter" XDG_RUNTIME_DIR="$OUT/runtime" \
        LD_PRELOAD="$OUT/libchameleon.so:$OUT/libchameleon_udev.so" "$OUT/probe" "$@"
}
run_host dump "$OUT/vm/caps.bin" 2>/dev/null
run_host 2>/dev/null > "$OUT/chameleon.txt"
REFVM_DRM= sh shim/test/refvm.sh "$CACHE" "$OUT/vm" ./probe run caps.bin > "$OUT/kernel.txt"
grep -q '^@@@ exit 0$' "$OUT/kernel.txt" || { echo "the reference VM run failed:"; cat "$OUT/kernel.txt"; exit 1; }
sed -i '/^@@@ exit/d' "$OUT/kernel.txt"
# Known differences, each for a reason:
# - a revoked node polls POLLHUP without POLLERR: Chameleon's nodes are pipes,
#   and no pipe or socket can poll both;
# - Chameleon's devices can't be removed yet (no hotplug).
sed -i -e 's/^revoked poll revents 0x18$/revoked poll revents 0x10/' -e '/^== removal$/,$d' "$OUT/kernel.txt"
sed -i '/^== removal$/,$d' "$OUT/chameleon.txt"
failed=
if diff -u "$OUT/kernel.txt" "$OUT/chameleon.txt" > "$OUT/diff.txt"; then
    echo "PASSED: Chameleon's evdev devices match the kernel's ($(wc -l < "$OUT/kernel.txt") lines)"
else
    echo "FAILED: evdev differences from the kernel (- kernel, + Chameleon):"
    cat "$OUT/diff.txt"
    [ -z "$KEEP" ] || cp "$OUT/kernel.txt" "$OUT/chameleon.txt" "$KEEP"
    failed=1
fi

CHAMELEON_DRM_PATH="$OUT/card0" XDG_RUNTIME_DIR="$OUT/runtime-kms" \
    LD_PRELOAD="$OUT/libchameleon.so" "$OUT/kms_probe" 2>/dev/null > "$OUT/kms-chameleon.txt"
REFVM_DRM= sh shim/test/refvm.sh "$CACHE" "$OUT/vm" ./kms_probe > "$OUT/kms-kernel.txt"
grep -q '^@@@ exit 0$' "$OUT/kms-kernel.txt" || { echo "the reference VM run failed:"; cat "$OUT/kms-kernel.txt"; exit 1; }
sed -i '/^@@@ exit/d' "$OUT/kms-kernel.txt"
# DIRTYFB is compared with virtio-gpu: Chameleon's card, like virtio-gpu's,
# must be told when a framebuffer changed (.dirty), which vkms has no need of
# (it reads framebuffers itself) and answers ENOSYS.
REFVM_DRM=virtio sh shim/test/refvm.sh "$CACHE" "$OUT/vm" ./kms_probe > "$OUT/kms-virtio.txt"
grep -q '^@@@ exit 0$' "$OUT/kms-virtio.txt" || { echo "the reference VM run failed:"; cat "$OUT/kms-virtio.txt"; exit 1; }
section() { awk '/^== /{on = ($0 == "== DIRTYFB")} on' "$1"; }
section "$OUT/kms-virtio.txt" > "$OUT/dirty-virtio.txt"
[ -s "$OUT/dirty-virtio.txt" ] || { echo "virtio-gpu gave no DIRTYFB section"; exit 1; }
awk -v f="$OUT/dirty-virtio.txt" '/^== /{if (on) skip = 0; on = ($0 == "== DIRTYFB"); if (on) {while ((getline l < f) > 0) print l; skip = 1}} !skip' \
    "$OUT/kms-kernel.txt" > "$OUT/kms-kernel2.txt" && mv "$OUT/kms-kernel2.txt" "$OUT/kms-kernel.txt"
# Known difference: FIONREAD on the card is answered by its pipe (a byte
# count) instead of ENOTTY, so that this ioctl, frequent on sockets, never
# pays for a look at the card.
sed -i 's/^\(FIONREAD  *\)Inappropriate ioctl for device$/\1ok/' "$OUT/kms-kernel.txt"
if diff -u "$OUT/kms-kernel.txt" "$OUT/kms-chameleon.txt" > "$OUT/kms-diff.txt"; then
    echo "PASSED: Chameleon's card matches vkms, DIRTYFB virtio-gpu ($(wc -l < "$OUT/kms-kernel.txt") lines)"
else
    echo "FAILED: card differences from the kernel (- vkms, + Chameleon):"
    cat "$OUT/kms-diff.txt"
    [ -z "$KEEP" ] || cp "$OUT/kms-kernel.txt" "$OUT/kms-chameleon.txt" "$KEEP"
    failed=1
fi

CHAMELEON_DRM_PATH="$OUT/card0" XDG_RUNTIME_DIR="$OUT/runtime-kms" \
    LD_PRELOAD="$OUT/libchameleon.so" "$OUT/render_probe" > "$OUT/render-chameleon.txt" 2>"$OUT/render-chameleon.err" ||
    { echo "the render probe failed on Chameleon's node:"; cat "$OUT/render-chameleon.txt" "$OUT/render-chameleon.err"; exit 1; }
REFVM_DRM=virtio sh shim/test/refvm.sh "$CACHE" "$OUT/vm" ./render_probe > "$OUT/render-kernel.txt"
grep -q '^@@@ exit 0$' "$OUT/render-kernel.txt" ||
    { echo "the reference VM run failed:"; cat "$OUT/render-kernel.txt"; exit 1; }
sed -i '/^@@@ exit/d' "$OUT/render-kernel.txt"
if diff -u "$OUT/render-kernel.txt" "$OUT/render-chameleon.txt" > "$OUT/render-diff.txt"; then
    echo "PASSED: Chameleon's render node matches virtio-gpu's ($(wc -l < "$OUT/render-kernel.txt") lines)"
else
    echo "FAILED: render node differences from the kernel (- virtio-gpu, + Chameleon):"
    cat "$OUT/render-diff.txt"
    [ -z "$KEEP" ] || cp "$OUT/render-kernel.txt" "$OUT/render-chameleon.txt" "$KEEP"
    failed=1
fi
[ -z "$failed" ]
