#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Builds chameleon-kernel, libchameleon.so and libgbm.so for the desktop
# (memfd instead of AHardwareBuffer) and runs kms_test.c against the fake
# device with the system's real libdrm, and the input and output paths
# against a real Wayland server.
# Needs: cc, libdrm-dev, libwayland-dev, libegl-dev, libgles-dev, libudev-dev, libinput-dev,
# libvulkan-dev, mesa-vulkan-drivers (lavapipe), vulkan-validationlayers, vulkan-tools,
# libxcb1-dev, libxcb-dri3-0, libxcb-present0, libx11-xcb1.
set -e
cd "$(dirname "$0")/../.."
if [ -z "$OUT" ]; then
    OUT=$(mktemp -d)
    trap 'rm -rf "$OUT"' EXIT
fi
mkdir -p "$OUT"
CFLAGS="-O1 -g -Wall -Wextra -Wno-missing-field-initializers -fPIC -DCHAM_HOST_TEST $(pkg-config --cflags libdrm)"
LIB_SRC="shim/core/interpose.c shim/core/crash.c shim/core/ahb.c shim/core/wlsync.c"
KERNEL_SRC="shim/core/main.c shim/core/card.c shim/core/kms.c shim/core/link.c shim/core/evdev.c shim/core/input.c \
    shim/core/keymap.c shim/core/clipboard.c shim/core/text.c shim/core/ahb.c shim/core/wlpath.c shim/core/dmabuf.c shim/core/first_fence.c shim/core/syncobj.c shim/core/report.c"
cc $CFLAGS -shared -fvisibility=hidden -Ishim/include/libdrm -o "$OUT/libchameleon.so" $LIB_SRC -ldl -lpthread \
    -Wl,-soname,libchameleon.so
cc $CFLAGS -Ishim/include/libdrm -o "$OUT/chameleon-kernel" $KERNEL_SRC -ldl -lpthread
# A test's chameleon-kernel, as the launcher starts one for a session: it
# returns once it answers, and exits with this script. Each test has its own
# runtime directory (the service's sockets) and presenter socket.
start_kernel() {
    mkdir -p "$1" && chmod 700 "$1"
    XDG_RUNTIME_DIR="$1" CHAMELEON_SOCKET="$2" CHAMELEON_WAIT=${3:-30} "$OUT/chameleon-kernel" $$
}
cc $CFLAGS -shared -fvisibility=hidden -Ishim/include -o "$OUT/libgbm.so" shim/gbm/gbm.c -L"$OUT" -lchameleon \
    -Wl,-soname,libgbm.so
cc $CFLAGS -Ishim/include -o "$OUT/kms_test" shim/test/kms_test.c "$OUT/libgbm.so" $(pkg-config --libs libdrm) -lpthread \
    -Wl,-rpath,"$OUT"
# The standard names of gbm and libdrm, as the launcher makes them.
mkdir -p "$OUT/names"
ln -sf "$OUT/libgbm.so" "$OUT/names/libgbm.so.1"
ln -sf "$(pkg-config --variable=libdir libdrm)/libdrm.so" "$OUT/names/libdrm.so.2"
start_kernel "$OUT/runtime-kms" "$OUT/presenter" 5
CHAMELEON_DRM_PATH="$OUT/card0" CHAMELEON_SOCKET="$OUT/presenter" XDG_RUNTIME_DIR="$OUT/runtime-kms" \
    KMS_TEST_REPORT="exec '$OUT/chameleon-kernel' --report > '$OUT/report.txt'" \
    LD_LIBRARY_PATH="$OUT/names" LD_PRELOAD="$OUT/libchameleon.so" "$OUT/kms_test"
# The report of that session's card (chameleon --report): requests by name,
# the refusals kms_test provoked and the card's reasons.
for want in '^chameleon report: ' '^frames: [1-9][0-9]* commits' '^card requests: [1-9][0-9]*, [1-9][0-9]* refused' \
    '^  MODE_ATOMIC  *[1-9]' ' x MODE_ATOMIC: Invalid argument (kms_test)' ' x commit, .*: ' ' x test commit, .*: ' \
    ' x ioctl 0x.* (not one of the card.s): Invalid argument' \
    ' x framebuffer, Invalid argument: kms_test: a format no plane shows$' \
    ' x framebuffer, Invalid argument: kms_test: a row shorter than the width$' \
    ' x framebuffer, Invalid argument: kms_test: bigger than its buffer$' \
    '^fences of finished frames: [1-9][0-9]* left in the mailbox, [1-9][0-9]* given in a call' \
    '^buffers: [0-9]* known, .* looked for buffers to free [1-9][0-9]* times (.* [1-9][0-9]* freed; [1-9][0-9]* lookups did not look'; do
    if grep -q -- "$want" "$OUT/report.txt"; then
        echo "ok: the report has: $want"
    else
        echo "FAIL: the report lacks: $want"
        cat "$OUT/report.txt"
        exit 1
    fi
done
# The same card where the phone's allocator gives no row length for a buffer
# only the GPU touches (as Samsung's does): framebuffers must still be made.
# And where it has no deep formats: gbm then has none. Nor does its GPU
# driver give fences as files.
(
    export FAKE_AHB_NO_STRIDE=1 FAKE_AHB_NO_DEEP=1 CHAM_TEST_NO_FENCE=1
    start_kernel "$OUT/runtime-kms2" "$OUT/presenter2" 5
    CHAMELEON_DRM_PATH="$OUT/card13" CHAMELEON_SOCKET="$OUT/presenter2" XDG_RUNTIME_DIR="$OUT/runtime-kms2" \
        LD_LIBRARY_PATH="$OUT/names" LD_PRELOAD="$OUT/libchameleon.so" "$OUT/kms_test"
)
# And on a kernel whose dmabufs all share one inode (before Linux 5.3): each
# buffer goes by a file of its own.
(
    export CHAM_TEST_SHARED_INO=1
    start_kernel "$OUT/runtime-kms3" "$OUT/presenter3" 5
    CHAMELEON_DRM_PATH="$OUT/card14" CHAMELEON_SOCKET="$OUT/presenter3" XDG_RUNTIME_DIR="$OUT/runtime-kms3" \
        LD_LIBRARY_PATH="$OUT/names" LD_PRELOAD="$OUT/libchameleon.so" "$OUT/kms_test" 2> "$OUT/kms3.txt"
    if ! grep -q "this kernel's dmabufs can't be told apart" "$OUT/kms3.txt"; then
        echo "FAIL: buffers on a kernel with one inode for every dmabuf don't go by files of their own"
        exit 1
    fi
)
if XDG_RUNTIME_DIR="$OUT/nowhere" "$OUT/chameleon-kernel" --report 2>/dev/null; then
    echo "FAIL: a report without a session"
    exit 1
fi
# The recorder of chameleon --debug-log: every line with its time, passed on
# unchanged, and a long session's file kept small with its start and its end.
cc -O1 -g -Wall -Wextra -o "$OUT/chameleon-log" shim/log/log.c
seq 1 200000 | sed 's/$/ a line of a session/' > "$OUT/log-in.txt"
"$OUT/chameleon-log" "$OUT/log.txt" 400000 < "$OUT/log-in.txt" > "$OUT/log-out.txt"
log_check() {
    if eval "$2"; then
        echo "ok: the recorder: $1"
    else
        echo "FAIL: the recorder: $1"
        exit 1
    fi
}
log_check "passes everything on" 'head -n 200000 "$OUT/log-out.txt" | cmp -s - "$OUT/log-in.txt"'
log_check "says where the file is" 'tail -n 1 "$OUT/log-out.txt" | grep -q "the debug log is $OUT/log.txt"'
log_check "the file is under its limit" '[ "$(wc -c < "$OUT/log.txt")" -le 400000 ]'
log_check "and not much under it" '[ "$(wc -c < "$OUT/log.txt")" -ge 200000 ]'
log_check "it starts with the start" 'head -n 1 "$OUT/log.txt" | grep -q "^\[ *[0-9]*\.[0-9][0-9][0-9]\] 1 a line of a session$"'
log_check "it ends with the end" 'tail -n 1 "$OUT/log.txt" | grep -q "\] 200000 a line of a session$"'
log_check "it says what is left out" '[ "$(grep -c "bytes of the session are left out here" "$OUT/log.txt")" = 1 ]'
log_check "its lines are whole and in order" \
    'grep -v "left out here" "$OUT/log.txt" | sed "s/^\[[^]]*\] //" | awk "{ if (\$1 <= last || NF != 6) exit 1; last = \$1 }"'
log_check "the working files are gone" '[ ! -e "$OUT/log.txt.0" ] && [ ! -e "$OUT/log.txt.1" ]'
printf 'short\nno newline at the end' | "$OUT/chameleon-log" "$OUT/log2.txt" > /dev/null
log_check "a short session whole" '[ "$(sed "s/^\[[^]]*\] //" "$OUT/log2.txt" | tr "\n" "|")" = "short|no newline at the end|" ]'
# The launcher's pick of the card's node numbers, against a stand-in
# /dev/dri: a node apps may open is the phone's (its GPU driver's) and is
# passed over; a locked one (many phones' card0) is no one's, so its number
# is the card's. As the launcher runs, never as root (root opens anything).
PICK=$(mktemp -d) && chmod 755 "$PICK" # where the launcher's user can reach it
sed -n '/^if \[ -z "\${CHAMELEON_DRM_CARD:-}" \]/,/export CHAMELEON_DRM_RENDER=/p' shim/chameleon |
    sed "s|/dev/dri/|$PICK/dri/|g" > "$PICK/pick.sh"
printf 'fi\necho "$CHAMELEON_DRM_CARD $CHAMELEON_DRM_RENDER"\n' >> "$PICK/pick.sh"
pick() {
    rm -rf "$PICK/dri" && mkdir -m 755 "$PICK/dri"
    for node in $2; do
        touch "$PICK/dri/${node%:*}" && chmod "${node#*:}" "$PICK/dri/${node%:*}"
    done
    if [ "$(id -u)" = 0 ]; then
        got=$(env -u CHAMELEON_DRM_CARD -u CHAMELEON_DRM_RENDER setpriv --reuid=65534 --regid=65534 --clear-groups sh < "$PICK/pick.sh")
    else
        got=$(env -u CHAMELEON_DRM_CARD -u CHAMELEON_DRM_RENDER sh < "$PICK/pick.sh")
    fi
    if [ "$got" = "$3" ]; then
        echo "ok: the card's numbers: $1 ($got)"
    else
        echo "FAIL: the card's numbers: $1: $got, not $3"
        exit 1
    fi
}
pick "no DRM nodes" "" "0 128"
pick "a locked card0, as many phones have" "card0:000" "0 128"
pick "the phone's own nodes" "card0:666 card1:666 renderD128:666 renderD129:666" "2 130"
pick "the phone's own nodes and a locked one after them" "card0:666 card1:000 renderD128:666" "1 129"
rm -rf "$PICK"
# The launcher's part: the session's output and exit status through the
# recorder, which doesn't wait for a program that outlives the session.
mkdir -p "$OUT/dl/home"
sed "1s|.*|#!/bin/sh|; s|/system/bin/getprop|$OUT/dl/getprop|" shim/chameleon > "$OUT/dl/chameleon"
printf '#!/bin/sh\ncase "$1" in *.release) echo 17 ;; *.oneui) echo 90000 ;; esac\n' > "$OUT/dl/getprop"
printf '#!/bin/sh\necho "the probe: $*"\n' > "$OUT/dl/chameleon-probe"
printf '#!/bin/sh\nshift\nexec "$@"\n' > "$OUT/dl/chameleon-init"
cp "$OUT/chameleon-log" "$OUT/dl/"
chmod +x "$OUT/dl/chameleon" "$OUT/dl/chameleon-init" "$OUT/dl/getprop" "$OUT/dl/chameleon-probe"
status=0
XDG_RUNTIME_DIR="$OUT/dl/run" CHAMELEON_DEBUG_DIR="$OUT/dl/home" "$OUT/dl/chameleon" --debug-log \
    sh -c 'echo "to stdout, log $CHAMELEON_DEBUG_LOG"; echo to stderr >&2; (sleep 20; echo late) & exit 7' \
    > "$OUT/dl/out.txt" 2>&1 || status=$?
DL=$(ls "$OUT"/dl/home/chameleon-debug-*.log)
log_check "the session's exit status" '[ "$status" = 7 ]'
log_check "the session knows its log" 'grep -q "\] to stdout, log $DL$" "$DL"'
log_check "stderr too" 'grep -q "\] to stderr$" "$DL"'
log_check "what was run and on what" 'grep -q "\] chameleon: debug log of: sh -c" "$DL" && grep -q "\] chameleon: system: " "$DL"'
log_check "the phone's Android and One UI versions, and no line for what it doesn't have" \
    'grep -q "\] chameleon: ro.build.version.release: 17$" "$DL" && grep -q "\] chameleon: ro.build.version.oneui: 90000$" "$DL" && ! grep -q "ro.soc.model" "$DL"'
probed=$(LD_PRELOAD="$OUT/dl/libchameleon.so" "$OUT/dl/chameleon" --probe vulkan 2>/dev/null)
log_check "the probe starts with the same" \
    'echo "$probed" | grep -q "^chameleon: ro.build.version.oneui: 90000$" && echo "$probed" | grep -q "^chameleon: LD_PRELOAD: .*/libchameleon.so$" && [ "$(echo "$probed" | tail -n 1)" = "the probe: vulkan" ]'
log_check "the terminal gets the same, and the file's place" \
    'grep -q "^to stderr$" "$OUT/dl/out.txt" && grep -q "the debug log is $DL" "$OUT/dl/out.txt"'
log_check "no wait for a program that stays" '! grep -q "\\] late$" "$DL"'
log_check "the pipe is gone" '[ -z "$(ls "$OUT/dl/run")" ]'
# ...and of a session that lasts: the busiest processes every 5 s, and KWin's
# own frame timing file summed up (and removed, having been asked for here).
# The busy one starts after the first count, as a session's programs do.
mkdir -p "$OUT/dl/home2"
(cd "$OUT/dl/home" && XDG_RUNTIME_DIR="$OUT/dl/run" CHAMELEON_DEBUG_DIR="$OUT/dl/home2" HOME="$OUT/dl/home" \
    "$OUT/dl/chameleon" --debug-log sh -c 'printf "h\n1000,1100,10,500,100,8000000,0,0,3000000\n1000,9000000,10,500,100,8000000,0,0,3000000\n" > "kwin perf statistics DSI-1.csv"; sleep 1; timeout 30 sh -c "while :; do :; done" & sleep 7; kill $!' \
    > "$OUT/dl/out2.txt" 2>&1) || true
log_check "the busiest processes" 'grep -q "chameleon: cpu time: the last 5 s (100% = one core):.* sh [1-9][0-9]*%" "$OUT/dl/out2.txt"'
log_check "KWin's frame timing file, summed up and removed" \
    'grep -q "chameleon:   2 frames at 8.00 ms a refresh: 50.0% on time, 50.0% late though drawn in time" "$OUT/dl/out2.txt" && [ -z "$(ls "$OUT/dl/home" | grep csv)" ] && [ -z "$(ls "$OUT/dl/run")" ]'
# One session at a time: the service refuses a path another one serves, and
# the launcher says so before it starts anything of a second session.
guard_check() {
    if eval "$2"; then
        echo "ok: one session: $1"
    else
        echo "FAIL: one session: $1"
        exit 1
    fi
}
start_kernel "$OUT/runtime-two" "$OUT/presenter-two" 1
guard_check "a second service on the same path is refused" \
    '! start_kernel "$OUT/runtime-two" "$OUT/presenter-two" 1 2> "$OUT/two.txt" &&
     grep -q "another chameleon-kernel already serves" "$OUT/two.txt"'
guard_check "the first one still answers" 'XDG_RUNTIME_DIR="$OUT/runtime-two" "$OUT/chameleon-kernel" --report > /dev/null'
ln -sf "$OUT/chameleon-kernel" "$OUT/dl/chameleon-kernel"
for f in libchameleon.so libchameleon_udev.so libgbm.so libEGL_chameleon.so; do
    : > "$OUT/dl/$f" # the launcher only looks whether they are there
done
status=0
XDG_RUNTIME_DIR="$OUT/runtime-two" DBUS_SESSION_BUS_ADDRESS=none CHAMELEON_INIT=$$ "$OUT/dl/chameleon" \
    sh -c 'echo it ran' > "$OUT/dl/two.txt" 2>&1 || status=$?
guard_check "the launcher refuses a second session" \
    '[ "$status" = 2 ] && grep -q "a session is already running" "$OUT/dl/two.txt" && ! grep -q "it ran" "$OUT/dl/two.txt"'
# The probe of the session's graphics stack (chameleon --probe): the card's
# part against a service, and a part that crashes and one that hangs, which
# it must report with the step they were at and outlive. (What it finds of
# EGL and Vulkan depends on the machine's drivers; a phone's are its subject.)
cc -O1 -g -Wall -Wextra -Ishim/include -o "$OUT/chameleon-probe" shim/probe/probe.c -ldl
start_kernel "$OUT/runtime-probe" "$OUT/presenter-probe" 1
status=0
CHAMELEON_PROBE_TEST=1 CHAMELEON_DRM_PATH="$OUT/card9" XDG_RUNTIME_DIR="$OUT/runtime-probe" \
    LD_PRELOAD="$OUT/libchameleon.so" "$OUT/chameleon-probe" card > "$OUT/probe.txt" 2>&1 || status=$?
for want in '^probe:   ok   /dev/dri/card0 opens$' '^probe:   ok   /dev/dri/renderD128 opens$' \
    '^probe:   info capability DUMB_BUFFER = 1$' '^probe:   ok   client capability ATOMIC$' \
    '^probe:   none client capability PLANE_COLOR_PIPELINE: ' \
    '^probe:   FAIL .*: CRASHED (signal 11, .*) while: a step of the probe.s own test$' \
    '^probe:   FAIL .*: HUNG for 1 s while: another step of the probe.s own test$' \
    '^probe: == done in .* s: 2 failed, 2 optional things not there$'; do
    if grep -q -- "$want" "$OUT/probe.txt"; then
        echo "ok: the probe says: $want"
    else
        echo "FAIL: the probe doesn't say: $want"
        cat "$OUT/probe.txt"
        exit 1
    fi
done
log_check "the probe's exit status says something failed" '[ "$status" = 1 ]'
# CHAMELEON_LOG=0 leaves out the lines that only tell what goes on, keeps
# those about what is wrong, and changes nothing in a recorded session.
quiet_check() {
    if eval "$2"; then
        echo "ok: CHAMELEON_LOG: $1"
    else
        echo "FAIL: CHAMELEON_LOG: $1"
        tail -n 20 "$OUT"/said-*.txt
        exit 1
    fi
}
for kind in plain quiet recorded; do
    case $kind in
    plain) set -- ;;
    quiet) set -- CHAMELEON_LOG=0 ;;
    recorded) set -- CHAMELEON_LOG=0 CHAMELEON_DEBUG_LOG=/dev/null ;;
    esac
    mkdir -p "$OUT/runtime-$kind" && chmod 700 "$OUT/runtime-$kind"
    env "$@" XDG_RUNTIME_DIR="$OUT/runtime-$kind" CHAMELEON_SOCKET="$OUT/presenter-$kind" CHAMELEON_WAIT=1 \
        "$OUT/chameleon-kernel" $$ 2> "$OUT/said-$kind.txt"
    env "$@" CHAMELEON_DRM_PATH="$OUT/card9" XDG_RUNTIME_DIR="$OUT/runtime-$kind" \
        LD_PRELOAD="$OUT/libchameleon.so" "$OUT/chameleon-probe" card > /dev/null 2>&1 || true
done
quiet_check "without it, both kinds of line" \
    'grep -q "opened the render node" "$OUT/said-plain.txt" && grep -q "no app yet" "$OUT/said-plain.txt"'
quiet_check "0: what is wrong only" \
    '! grep -q "opened the" "$OUT/said-quiet.txt" && grep -q "no app yet" "$OUT/said-quiet.txt"'
quiet_check "0 in a recorded session: all of it" 'grep -q "opened the render node" "$OUT/said-recorded.txt"'
# udev monitors are Chameleon's; libinput's udev backend starts on them.
cc $CFLAGS -shared -fvisibility=hidden -o "$OUT/libchameleon_udev.so" shim/udev/*.c -Wl,-soname,libchameleon_udev.so
cc -O1 -g -Wall -Wextra -o "$OUT/udev_test" shim/test/udev_test.c $(pkg-config --cflags --libs libinput libudev)
LD_PRELOAD="$OUT/libchameleon_udev.so" "$OUT/udev_test"
# A program says so when its view of the card can't be the session's: the
# numbers aren't the launcher's, or the device tree can't be made. A
# program with everything right says nothing.
tree_check() {
    if eval "$2"; then
        echo "ok: the card's device tree: $1"
    else
        echo "FAIL: the card's device tree: $1"
        exit 1
    fi
}
mkdir -p "$OUT/tree-alone" && chmod 700 "$OUT/tree-alone"
CHAMELEON_DRM_CARD=0 CHAMELEON_DRM_RENDER=128 XDG_RUNTIME_DIR="$OUT/tree-alone" LD_PRELOAD="$OUT/libchameleon_udev.so" \
    readlink /sys/dev/char/226:0 2>&1 > /dev/null | { grep "chameleon:" || :; } > "$OUT/tree-alone.txt"
tree_check "without chameleon-kernel it says the paths are the system's" \
    'grep -q "readlink: sysfs: chameleon-kernel.s devices don.t answer here (.*), so /sys/dev/char/226:0 and the like are the system.s" "$OUT/tree-alone.txt"'
start_kernel "$OUT/tree-run" "$OUT/presenter-tree" 1
CHAMELEON_DRM_CARD=0 CHAMELEON_DRM_RENDER=128 XDG_RUNTIME_DIR="$OUT/tree-run" LD_PRELOAD="$OUT/libchameleon_udev.so" \
    readlink /sys/dev/char/226:0 2>&1 > /dev/null | { grep "chameleon:" || :; } > "$OUT/tree-quiet.txt"
tree_check "nothing to say when it is right" '[ ! -s "$OUT/tree-quiet.txt" ]'
cc -O1 -Wall -Wextra -o "$OUT/small_stack_test" shim/test/small_stack_test.c -lpthread
CHAMELEON_DRM_CARD=0 CHAMELEON_DRM_RENDER=128 XDG_RUNTIME_DIR="$OUT/tree-run" LD_PRELOAD="$OUT/libchameleon_udev.so" \
    "$OUT/small_stack_test"
cc -O1 -g -Wall -Wextra -shared -fPIC -DPLUGIN -o "$OUT/udev_plugin.so" shim/test/udev_plugin_test.c \
    $(pkg-config --cflags --libs libudev)
cc -O1 -g -Wall -Wextra -o "$OUT/udev_plugin_test" shim/test/udev_plugin_test.c -ldl
CHAMELEON_DRM_CARD=0 CHAMELEON_DRM_RENDER=128 XDG_RUNTIME_DIR="$OUT/tree-run" LD_PRELOAD="$OUT/libchameleon_udev.so" \
    "$OUT/udev_plugin_test" "$OUT/udev_plugin.so"
env -u CHAMELEON_DRM_CARD -u CHAMELEON_DRM_RENDER XDG_RUNTIME_DIR="$OUT/tree-run" LD_PRELOAD="$OUT/libchameleon_udev.so" \
    readlink /sys/dev/char/226:0 2>&1 > /dev/null | { grep "chameleon:" || :; } > "$OUT/tree-numbers.txt"
tree_check "a program without the session's numbers says so" \
    'grep -q "readlink: sysfs: CHAMELEON_DRM_CARD=(not set), CHAMELEON_DRM_RENDER=(not set) here, so this program names the card card0 and renderD128" "$OUT/tree-numbers.txt"'
CHAMELEON_DRM_CARD=0 CHAMELEON_DRM_RENDER=128 XDG_RUNTIME_DIR=/proc/self/nowhere LD_PRELOAD="$OUT/libchameleon_udev.so" \
    readlink /sys/dev/char/226:0 2>&1 > /dev/null | { grep "chameleon:" || :; } > "$OUT/tree-fail.txt"
tree_check "a tree that can't be made says where and why" \
    'grep -q "readlink: sysfs: cannot make the card.s device tree (/proc/self/nowhere.*: .*); libdrm won.t find the card here" "$OUT/tree-fail.txt"'
cc -O1 -Wall -Wextra -o "$OUT/own_stat_test" shim/test/own_stat_test.c
CHAMELEON_TEST_STAT_REFUSED="$OUT/own-stat-file" LD_PRELOAD="$OUT/libchameleon.so" \
    "$OUT/own_stat_test" "$OUT/own-stat-file" 2> "$OUT/own-stat.txt"
grep -q "chameleon: Android refuses this program a stat of its own open file $OUT/own-stat-file; it is answered here" \
    "$OUT/own-stat.txt" || { echo "  FAIL: the answered stat is not said"; exit 1; }
CHAMELEON_OWN_FILES=refuse CHAMELEON_TEST_STAT_REFUSED="$OUT/own-stat-file" LD_PRELOAD="$OUT/libchameleon.so" \
    "$OUT/own_stat_test" "$OUT/own-stat-file" refused
cc -O1 -Wall -Wextra -o "$OUT/drm_nodes_test" shim/test/drm_nodes_test.c -lpthread
"$OUT/drm_nodes_test"
cc -O1 -Wall -Wextra -o "$OUT/glsl_fix_test" shim/test/glsl_fix_test.c shim/gles/glsl_fix.c
"$OUT/glsl_fix_test"
cc -O1 -g -Wall -Wextra -o "$OUT/input_test" shim/test/input_test.c $(pkg-config --cflags --libs wayland-server)
cc $CFLAGS -o "$OUT/chameleon-ime" shim/ime/ime.c -ldl
start_kernel "$OUT/runtime" "$OUT/presenter-input"
CHAMELEON_DRM_PATH="$OUT/card1" CHAMELEON_SOCKET="$OUT/presenter-input" XDG_RUNTIME_DIR="$OUT/runtime" \
    CHAMELEON_IME="$OUT/chameleon-ime" LD_PRELOAD="$OUT/libchameleon.so:$OUT/libchameleon_udev.so" "$OUT/input_test"
# ...or, once something reads it, to the evdev touchscreen, through real libinput.
cc -O1 -g -Wall -Wextra -o "$OUT/evdev_test" shim/test/evdev_test.c -lpthread $(pkg-config --cflags --libs libinput libudev libdrm)
start_kernel "$OUT/runtime-ev" "$OUT/presenter-evdev"
CHAMELEON_DRM_PATH="$OUT/card7" CHAMELEON_SOCKET="$OUT/presenter-evdev" XDG_RUNTIME_DIR="$OUT/runtime-ev" \
    LD_PRELOAD="$OUT/libchameleon.so:$OUT/libchameleon_udev.so" "$OUT/evdev_test"
# The same for a card on the next free numbers, as on a phone whose GPU has
# DRM nodes of its own (card0, renderD128): those stay the system's. It
# starts with the first run's tree left in its runtime directory, as a
# phone keeps the tree of an earlier session with other numbers.
mkdir -p "$OUT/runtime-ev2" && cp -a "$OUT/runtime-ev"/chameleon-sys* "$OUT/runtime-ev2/"
start_kernel "$OUT/runtime-ev2" "$OUT/presenter-evdev2"
CHAMELEON_DRM_CARD=1 CHAMELEON_DRM_RENDER=129 CHAMELEON_DRM_PATH="$OUT/card10" CHAMELEON_SOCKET="$OUT/presenter-evdev2" \
    XDG_RUNTIME_DIR="$OUT/runtime-ev2" LD_PRELOAD="$OUT/libchameleon.so:$OUT/libchameleon_udev.so" "$OUT/evdev_test"
# The same for a session that started before the app reported its screen.
start_kernel "$OUT/runtime-late" "$OUT/presenter-late" 1
EVDEV_TEST_LATE_APP=1 CHAMELEON_DRM_PATH="$OUT/card8" CHAMELEON_SOCKET="$OUT/presenter-late" \
    XDG_RUNTIME_DIR="$OUT/runtime-late" \
    LD_PRELOAD="$OUT/libchameleon.so:$OUT/libchameleon_udev.so" "$OUT/evdev_test"
# The session's init adopts and reaps what detaches below it.
cc -O1 -g -Wall -Wextra -o "$OUT/chameleon-init" shim/init/init.c
cc -O1 -g -Wall -Wextra -o "$OUT/init_test" shim/test/init_test.c
"$OUT/init_test" "$OUT/chameleon-init"
# A forked child doesn't need the dynamic linker for overridden calls.
cc -O1 -g -Wall -Wextra -o "$OUT/fork_test" shim/test/fork_test.c
mkdir -p "$OUT/ld-debug"
LD_BIND_NOW=1 LD_DEBUG=symbols LD_DEBUG_OUTPUT="$OUT/ld-debug/log" \
    LD_PRELOAD="$OUT/libchameleon.so:$OUT/libchameleon_udev.so" "$OUT/fork_test" "$OUT/ld-debug/log"
# The glvnd EGL vendor, driven through the system's (glvnd) libEGL/libGLESv2
# with a stand-in for Android's EGL/GLES driver.
cc -O1 -g -Wall -Wextra -fPIC -shared -Wl,-Bsymbolic -o "$OUT/fake_android_gl.so" shim/test/fake_android_gl.c
cc -O1 -g -Wall -Wextra -Wno-missing-field-initializers -fPIC -fvisibility=hidden -Ishim/include \
    -Ishim/include/libdrm $(pkg-config --cflags libdrm) -shared -o "$OUT/libEGL_chameleon.so" \
    shim/vendor/vendor.c shim/vendor/bridge.c shim/vendor/wayland.c shim/vendor/window.c shim/egl/egl.c shim/gles/gles.c shim/gles/gles_forward.c \
    shim/gles/glsl_fix.c -ldl -Wl,--version-script=shim/vendor/vendor.map -Wl,-z,nodelete
cc -O1 -g -Wall -Wextra -o "$OUT/vendor_test" shim/test/vendor_test.c -lEGL -lGLESv2 -ldl
# The drivers hand addresses of their own code to other libraries, so a
# dlclose() must leave them loaded.
cat > "$OUT/stay.c" <<'EOT'
#include <dlfcn.h>
#include <stdio.h>
int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        void *h = dlopen(argv[i], RTLD_NOW | RTLD_LOCAL);
        if (!h || dlclose(h) || !dlopen(argv[i], RTLD_NOW | RTLD_NOLOAD)) {
            printf("FAIL: %s is unloaded by dlclose()\n", argv[i]);
            return 1;
        }
        printf("ok: %s stays loaded after dlclose()\n", argv[i]);
    }
    return 0;
}
EOT
cc -O1 -g -Wall -Wextra -o "$OUT/stay" "$OUT/stay.c" -ldl
printf '{"file_format_version": "1.0.0", "ICD": {"library_path": "%s"}}\n' "$OUT/libEGL_chameleon.so" \
    > "$OUT/chameleon-vendor.json"
__EGL_VENDOR_LIBRARY_FILENAMES="$OUT/chameleon-vendor.json" CHAMELEON_ANDROID_EGL="$OUT/fake_android_gl.so" \
    CHAMELEON_ANDROID_GLES="$OUT/fake_android_gl.so" "$OUT/vendor_test"
# A driver whose fences tell no time keeps the timer query hidden.
__EGL_VENDOR_LIBRARY_FILENAMES="$OUT/chameleon-vendor.json" CHAMELEON_ANDROID_EGL="$OUT/fake_android_gl.so" \
    CHAMELEON_ANDROID_GLES="$OUT/fake_android_gl.so" FAKE_FENCE_NO_TIME=1 "$OUT/vendor_test"
# An OpenGL ES 3.1 driver with the border clamp under its EXT name only.
__EGL_VENDOR_LIBRARY_FILENAMES="$OUT/chameleon-vendor.json" CHAMELEON_ANDROID_EGL="$OUT/fake_android_gl.so" \
    CHAMELEON_ANDROID_GLES="$OUT/fake_android_gl.so" FAKE_GL_ES31=1 "$OUT/vendor_test"
start_kernel "$OUT/runtime-vendor" "$OUT/presenter-none" 0
__EGL_VENDOR_LIBRARY_FILENAMES="$OUT/chameleon-vendor.json" CHAMELEON_ANDROID_EGL="$OUT/fake_android_gl.so" \
    CHAMELEON_ANDROID_GLES="$OUT/fake_android_gl.so" XDG_RUNTIME_DIR="$OUT/runtime-vendor" \
    CHAMELEON_DRM_PATH="$OUT/card2" CHAMELEON_SOCKET="$OUT/presenter-none" VENDOR_TEST_SESSION=1 \
    CHAMELEON_ANDROID_NATIVEWINDOW="$OUT/fake_android_gl.so" CHAMELEON_ANDROID_MEDIANDK="$OUT/fake_android_gl.so" \
    VENDOR_TEST_GBM="$OUT/libgbm.so" LD_PRELOAD="$OUT/libchameleon.so" "$OUT/vendor_test"
# GPU rendering for Wayland apps: the vendor's Wayland platform against a
# real libwayland-server compositor, buffers registered with chameleon-kernel
# (which learns the socket from the compositor's bind()).
cc -O1 -g -Wall -Wextra -Wno-missing-field-initializers $(pkg-config --cflags libdrm) -o "$OUT/wayland_client_test" \
    shim/test/wayland_client_test.c -lEGL -lvulkan $(pkg-config --libs wayland-server wayland-client wayland-egl) \
    -ldl -lpthread
cc -O1 -Wall -Wextra -fPIC -shared -o "$OUT/fake_qtgui.so" shim/test/fake_qtgui.c
FAKE="$OUT/fake_android_gl.so"
# wayland_test RUNTIME EXTRA_PRELOAD [VAR=value...]: a session of its own each.
wayland_test() {
    start_kernel "$1" "$OUT/presenter-none" 0
    rt=$1 extra=$2
    shift 2
    env XDG_RUNTIME_DIR="$rt" WAYLAND_DISPLAY=wayland-cwl "$@" \
        __EGL_VENDOR_LIBRARY_FILENAMES="$OUT/chameleon-vendor.json" CHAMELEON_ANDROID_EGL="$FAKE" \
        CHAMELEON_ANDROID_GLES="$FAKE" CHAMELEON_ANDROID_NATIVEWINDOW="$FAKE" CHAMELEON_ANDROID_MEDIANDK="$FAKE" \
        CHAMELEON_DRM_PATH="$OUT/card3" CHAMELEON_SOCKET="$OUT/presenter-none" \
        LD_PRELOAD="$OUT/libchameleon.so$extra" "$OUT/wayland_client_test"
}
wayland_test "$OUT/runtime-wl" ""
# ...a Qt built for desktop OpenGL is steered to OpenGL ES (or left to Mesa
# with CHAMELEON_EGL_QT=mesa).
wayland_test "$OUT/runtime-wl2" ":$OUT/fake_qtgui.so" EXPECT_DESKTOP_GL_QT=1
wayland_test "$OUT/runtime-wl3" ":$OUT/fake_qtgui.so" EXPECT_DESKTOP_GL_QT=1 CHAMELEON_EGL_QT=mesa
# ...and programs told to wait for the GPU themselves whatever the compositor does.
wayland_test "$OUT/runtime-wl4" "" CHAMELEON_SYNC_WAIT=1 FENCE_TEST_FORCE_WAIT=1
# The card's Vulkan driver, under the system's Vulkan loader, with Mesa's
# lavapipe standing in for Android's driver: alone, with the Khronos
# validation layer checking every call made through it, and in a session,
# where it names the card's nodes. Then a real program: vulkaninfo asks it
# everything there is to ask.
cc -O1 -g -Wall -Wextra -Wno-missing-field-initializers -fPIC -fvisibility=hidden -Ishim/include \
    -Ishim/include/libdrm $(pkg-config --cflags libdrm) -shared -o "$OUT/libvulkan_chameleon.so" \
    shim/vulkan/vulkan.c shim/vulkan/wsi.c shim/vulkan/dmabuf.c shim/vendor/window.c shim/vendor/bridge.c -ldl -lm -lpthread \
    -Wl,--version-script=shim/vulkan/vulkan.map -Wl,-z,nodelete
cc -O1 -g -Wall -Wextra -fPIC -shared -o "$OUT/fake_android_vulkan.so" shim/test/fake_android_vulkan.c -ldl
"$OUT/stay" "$OUT/libEGL_chameleon.so" "$OUT/libvulkan_chameleon.so" || exit 1
cc -O1 -g -Wall -Wextra -Wno-missing-field-initializers -o "$OUT/vulkan_test" shim/test/vulkan_test.c -lvulkan -ldl
printf '{"file_format_version": "1.0.1", "ICD": {"library_path": "%s", "api_version": "1.4.0"}}\n' \
    "$OUT/libvulkan_chameleon.so" > "$OUT/chameleon-vulkan.json"
# vulkan [VAR=value...] PROGRAM...: only this driver, on the stand-in.
vulkan() {
    env VK_DRIVER_FILES="$OUT/chameleon-vulkan.json" CHAMELEON_ANDROID_VULKAN="$OUT/fake_android_vulkan.so" \
        VULKAN_TEST_ICD="$OUT/libvulkan_chameleon.so" "$@"
}
vulkan "$OUT/vulkan_test"
if ! vulkan VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation "$OUT/vulkan_test" > "$OUT/vulkan-validation.log" 2>&1 ||
    grep -q "Validation Error\|VUID-" "$OUT/vulkan-validation.log"; then
    cat "$OUT/vulkan-validation.log"
    echo "vulkan_test under the validation layer: FAILED"
    exit 1
fi
grep "VK_LAYER_KHRONOS_validation\|vulkan_test:" "$OUT/vulkan-validation.log"
start_kernel "$OUT/runtime-vk" "$OUT/presenter-none" 0
vulkan_session() {
    vulkan XDG_RUNTIME_DIR="$OUT/runtime-vk" CHAMELEON_DRM_PATH="$OUT/card4" CHAMELEON_SOCKET="$OUT/presenter-none" \
        LD_PRELOAD="$OUT/libchameleon.so" "$@"
}
vulkan_session VULKAN_TEST_CARD=1 "$OUT/vulkan_test"
vulkan_session vulkaninfo > "$OUT/vulkaninfo.txt"
if ! grep -q "renderMajor *= 226" "$OUT/vulkaninfo.txt" || ! grep -q "renderMinor *= 128" "$OUT/vulkaninfo.txt"; then
    echo "vulkaninfo doesn't show the card's render node: FAILED"
    exit 1
fi
echo "  ok    vulkaninfo: $(grep -c . "$OUT/vulkaninfo.txt") lines, the card's render node 226:128 among them"
# The filter the launcher gives the session's loader: with another driver for
# the same GPU installed, programs see the card's driver and Mesa's software
# one, not that driver.
cp "$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -n 1)" "$OUT/other_icd.json"
SELECT=$(sed -n 's/.*export VK_LOADER_DRIVERS_SELECT="\(.*\)"$/\1/p' shim/chameleon)
gpus() {
    env VK_ADD_DRIVER_FILES="$OUT/chameleon-vulkan.json:$OUT/other_icd.json" \
        CHAMELEON_ANDROID_VULKAN="$OUT/fake_android_vulkan.so" "$@" vulkaninfo --summary 2>/dev/null | grep -c "^GPU[0-9]"
}
if [ -z "$SELECT" ] || [ "$(gpus)" != 3 ] || [ "$(gpus VK_LOADER_DRIVERS_SELECT="$SELECT")" != 2 ]; then
    echo "the session's driver filter '$SELECT' doesn't leave the card's driver and lavapipe: FAILED"
    exit 1
fi
echo "  ok    the session's driver filter ($SELECT): 2 of 3 drivers, the card's and the software one"
# libseat's backend: the launcher names noop unless the user named one.
SEAT=$(sed -n '/^: "\${LIBSEAT_BACKEND:=/,/^export LIBSEAT_BACKEND$/p' shim/chameleon)
seat() { env -u LIBSEAT_BACKEND "$@" sh -c "$SEAT"'
printf %s "$LIBSEAT_BACKEND"'; }
if [ -z "$SEAT" ] || [ "$(seat)" != noop ] || [ "$(seat LIBSEAT_BACKEND=seatd)" != seatd ]; then
    echo "the session's libseat backend: FAILED"
    exit 1
fi
echo "  ok    the session's libseat backend: noop, or the one the user named"
# The session's type: tty, as after a console login, unless the user named one.
STYPE=$(sed -n '/^: "\${XDG_SESSION_TYPE:=/,/^export XDG_SESSION_TYPE$/p' shim/chameleon)
stype() { env -u XDG_SESSION_TYPE "$@" sh -c "$STYPE"'
printf %s "$XDG_SESSION_TYPE"'; }
if [ -z "$STYPE" ] || [ "$(stype)" != tty ] || [ "$(stype XDG_SESSION_TYPE=x11)" != x11 ]; then
    echo "the session's type: FAILED"
    exit 1
fi
echo "  ok    the session's type: tty, or the one the user named"
# CHAMELEON_VULKAN_DRIVER: Android's Vulkan is opened through libadrenotools
# (a stand-in here, found below $PREFIX as on a phone) with the named file as
# its driver, given as a directory and a name, and with a directory that has
# its two hook libraries and nothing else: links to them in the session's
# runtime directory. Where that can't be done, or the driver isn't loaded or
# finds no GPU, the program is told why and runs on the phone's own driver.
cc -O1 -g -Wall -Wextra -fPIC -fvisibility=hidden -Ishim/include -shared -o "$OUT/fake_adrenotools.so" shim/test/fake_adrenotools.c -ldl
AT="$(cd "$OUT" && pwd -P)/adrenotools"
rm -rf "$AT/run"
mkdir -p "$AT/usr/lib" "$AT/driver" "$AT/none" "$AT/run" "$AT/log"
cp "$OUT/fake_adrenotools.so" "$AT/usr/lib/libadrenotools.so"
cc -Wall -Wextra -fPIC -fvisibility=hidden -shared -DFAKE_LIBLOG -Wl,-soname,liblog.so -o "$AT/log/liblog.so" shim/test/fake_adrenotools.c
echo 'int other_driver;' | cc -shared -fPIC -x c -o "$AT/driver/libvulkan_other.so" -
# other_driver WHAT TOLD ASKED [VAR=value...]: vulkan_test passes, the program
# was told TOLD and the library was asked ASKED (nothing, if empty).
other_driver() {
    what=$1 told=$2 asked=$3
    shift 3
    rm -f "$AT/asked"
    if ! vulkan PREFIX="$AT/usr" XDG_RUNTIME_DIR="$AT/run" FAKE_ADRENOTOOLS_LOG="$AT/asked" "$@" "$OUT/vulkan_test" > "$AT/out" 2>&1 ||
        ! grep -qF "chameleon: vulkan: $told" "$AT/out" || [ "$(cat "$AT/asked" 2>/dev/null)" != "$asked" ]; then
        grep "chameleon:\|FAIL" "$AT/out" || true
        cat "$AT/asked" 2>/dev/null || true
        echo "CHAMELEON_VULKAN_DRIVER, $what: FAILED"
        exit 1
    fi
    echo "  ok    CHAMELEON_VULKAN_DRIVER, $what"
}
ASKED="features 1 tmp (none) hooks $AT/run/chameleon-vulkan-hooks dir $AT/driver/ name libvulkan_other.so redirect (none) mapping (none)"
other_driver "a driver file: Android's Vulkan opened with it" "the driver $AT/driver/libvulkan_other.so is loaded and drives " \
    "$ASKED" CHAMELEON_VULKAN_DRIVER="$AT/none/../driver/libvulkan_other.so"
if [ "$(ls "$AT/run/chameleon-vulkan-hooks" | tr '\n' ' ')" != "libhook_impl.so libmain_hook.so " ] ||
    [ "$(readlink "$AT/run/chameleon-vulkan-hooks/libhook_impl.so")" != "$AT/usr/lib/libhook_impl.so" ] ||
    [ "$(readlink "$AT/run/chameleon-vulkan-hooks/libmain_hook.so")" != "$AT/usr/lib/libmain_hook.so" ]; then
    ls -l "$AT/run/chameleon-vulkan-hooks"
    echo "CHAMELEON_VULKAN_DRIVER, the hook libraries' directory: FAILED"
    exit 1
fi
echo "  ok    CHAMELEON_VULKAN_DRIVER, the hook libraries' directory: links to the two, nothing else"
other_driver "a second program: the directory as it is" "the driver $AT/driver/libvulkan_other.so is loaded and drives " \
    "$ASKED" CHAMELEON_VULKAN_DRIVER="$AT/driver/libvulkan_other.so"
other_driver "no such file: the phone's own driver" "CHAMELEON_VULKAN_DRIVER=$AT/driver/missing.so: No such file or directory; using the phone's own driver" \
    "" CHAMELEON_VULKAN_DRIVER="$AT/driver/missing.so"
other_driver "a directory: the phone's own driver" "CHAMELEON_VULKAN_DRIVER=$AT/driver: not a file; using the phone's own driver" \
    "" CHAMELEON_VULKAN_DRIVER="$AT/driver"
other_driver "libadrenotools not installed: the phone's own driver" "CHAMELEON_VULKAN_DRIVER needs libadrenotools" \
    "" CHAMELEON_VULKAN_DRIVER="$AT/driver/libvulkan_other.so" PREFIX="$AT/none"
other_driver "no runtime directory: the phone's own driver" "CHAMELEON_VULKAN_DRIVER: cannot make \$XDG_RUNTIME_DIR/chameleon-vulkan-hooks: No such file or directory; using the phone's own driver" \
    "" CHAMELEON_VULKAN_DRIVER="$AT/driver/libvulkan_other.so" XDG_RUNTIME_DIR=
other_driver "libadrenotools fails: the linker's reason, the phone's own driver" "libadrenotools cannot open Android's Vulkan with $AT/driver/libvulkan_other.so (/nowhere/libhook_impl.so: " \
    "$ASKED" CHAMELEON_VULKAN_DRIVER="$AT/driver/libvulkan_other.so" FAKE_ADRENOTOOLS_FAIL=1
# also LINE...: the last program was told these too, and passed nothing of
# them over in silence: Android's log has its lines still.
also() {
    for line; do
        if ! grep -qF "$line" "$AT/out"; then
            cat "$AT/out"
            echo "CHAMELEON_VULKAN_DRIVER, told: $line: FAILED"
            exit 1
        fi
    done
}
other_driver "the driver doesn't know the GPU: why, and the phone's own driver" \
    "the driver $AT/driver/libvulkan_other.so was loaded but finds no GPU it can drive; using the phone's own driver" \
    "$ASKED" CHAMELEON_VULKAN_DRIVER="$AT/driver/libvulkan_other.so" FAKE_DRIVER=refuses LD_LIBRARY_PATH="$AT/log"
also "vulkan:   Android's log: TU: tu_device.cc:1724: device (chip_id = 44050A99, gpu_id = 0) is unsupported" \
    "logd TU: tu_device.cc:1724" "vulkan:   nothing was heard of libadrenotools' hook library" "vulkan: the phone's own driver names the GPU "
other_driver "the driver isn't loaded: why, and the phone's own driver" \
    "the driver $AT/driver/libvulkan_other.so was not loaded, and Android's Vulkan has no GPU then; using the phone's own driver" \
    "$ASKED" CHAMELEON_VULKAN_DRIVER="$AT/driver/libvulkan_other.so" FAKE_DRIVER=missing LD_LIBRARY_PATH="$AT/log"
also "vulkan:   Android's log: hook_impl: hook_android_dlopen_ext: filename: vulkan.adreno.so" \
    "vulkan:   the linker's last complaint: /nowhere/libhook_impl.so: "
other_driver "the hook takes the phone's own driver: said" \
    "the driver $AT/driver/libvulkan_other.so was not loaded; Android's Vulkan took the phone's own (" \
    "$ASKED" CHAMELEON_VULKAN_DRIVER="$AT/driver/libvulkan_other.so" FAKE_DRIVER=own
other_driver "no log to listen to (Android 10): the phone's own driver all the same" \
    "the driver $AT/driver/libvulkan_other.so was loaded but finds no GPU it can drive; using the phone's own driver" \
    "$ASKED" CHAMELEON_VULKAN_DRIVER="$AT/driver/libvulkan_other.so" FAKE_DRIVER=refuses
# A Vulkan program's window: a real Wayland server on one side, the loader
# and this driver on the other, and the stand-in's swapchain presenting into
# the fake Android window between them. Again under the validation layer.
vulkan_window() {
    rt=$1
    shift
    wayland_test "$rt" "" VULKAN_WINDOW_TEST=1 VK_DRIVER_FILES="$OUT/chameleon-vulkan.json" \
        CHAMELEON_ANDROID_VULKAN="$OUT/fake_android_vulkan.so" "$@"
}
vulkan_window "$OUT/runtime-vkw"
if ! vulkan_window "$OUT/runtime-vkw2" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation \
    > "$OUT/vulkan-window-validation.log" 2>&1 || grep -q "Validation Error\|VUID-" "$OUT/vulkan-window-validation.log"; then
    cat "$OUT/vulkan-window-validation.log"
    echo "Vulkan windows under the validation layer: FAILED"
    exit 1
fi
grep "PASSED" "$OUT/vulkan-window-validation.log" | sed 's/^/  (validation layer) /'
# ...and on Android's own swapchain, as CHAMELEON_VULKAN_WSI=android keeps to.
vulkan_window "$OUT/runtime-vkw3" CHAMELEON_VULKAN_WSI=android
# ...and when the driver can't draw into the plain buffers the own swapchain
# has, Android's swapchain again.
vulkan_window "$OUT/runtime-vkw4" FAKE_NO_LINEAR=1
# ...and on a phone that makes no 10-bit buffers: none offered, none made.
vulkan_window "$OUT/runtime-vkw5" FAKE_AHB_NO_DEEP=1
# ...and with a driver that names no Vulkan format for a BGRA buffer (the
# stock Mali): no BGRA offered, a BGRA swapchain refused.
vulkan_window "$OUT/runtime-vkw7" FAKE_NO_BGRA=1
# ...and under a compositor that takes plain rows only (Weston's Vulkan
# renderer): EGL and Vulkan windows' buffers are made and named so.
wayland_test "$OUT/runtime-wl6" "" COMPOSITOR_ROWS_ONLY=1
vulkan_window "$OUT/runtime-vkw8" COMPOSITOR_ROWS_ONLY=1
vulkan_window "$OUT/runtime-vkw9" COMPOSITOR_ROWS_ONLY=1 CHAMELEON_VULKAN_WSI=android
# ...and under one that takes a frame's fence with it (Weston), unless told
# to wait for the GPU here.
wayland_test "$OUT/runtime-wl7" "" COMPOSITOR_EXPLICIT_SYNC=1
wayland_test "$OUT/runtime-wl8" "" COMPOSITOR_EXPLICIT_SYNC=1 CHAMELEON_SYNC_WAIT=1 FENCE_TEST_FORCE_WAIT=1
vulkan_window "$OUT/runtime-vkw10" COMPOSITOR_EXPLICIT_SYNC=1
vulkan_window "$OUT/runtime-vkw11" COMPOSITOR_EXPLICIT_SYNC=1 CHAMELEON_VULKAN_WSI=android
# ...and on a kernel whose dmabufs can't be told apart: EGL and Vulkan
# windows' buffers go by files of their own.
(
    export CHAM_TEST_SHARED_INO=1
    wayland_test "$OUT/runtime-wl5" ""
    vulkan_window "$OUT/runtime-vkw6"
)

# ...and in a recorded session (chameleon --debug-log): where the frames'
# time goes, written straight into the recorder's pipe, whatever the
# program's own output is, and summed up at the end of the file.
FT="$OUT/frame-time"
rm -rf "$FT" && mkdir "$FT" && mkfifo "$FT/pipe"
"$OUT/chameleon-log" "$FT/log.txt" < "$FT/pipe" > "$FT/terminal.txt" &
recorder=$!
exec 9> "$FT/pipe" # held open between the programs, as the launcher's session holds it
wayland_test "$OUT/runtime-ft" "" CHAMELEON_DEBUG_LOG="$FT/log.txt" CHAMELEON_DEBUG_PIPE="$FT/pipe" 2> /dev/null
vulkan_window "$OUT/runtime-ft2" CHAMELEON_DEBUG_LOG="$FT/log.txt" CHAMELEON_DEBUG_PIPE="$FT/pipe" 2> /dev/null
vulkan_window "$OUT/runtime-ft3" CHAMELEON_DEBUG_LOG="$FT/log.txt" CHAMELEON_DEBUG_PIPE="$FT/pipe" \
    CHAMELEON_VULKAN_WSI=android 2> /dev/null
exec 9>&-
kill -TERM "$recorder" # the tests' services still hold the pipe: ended as the launcher ends it
wait "$recorder"
log_check "an EGL window's frame times" \
    'grep -q "frame time: wayland_client_.*, an EGL window, .* frames in .*the GPU driver.s swap or submit [0-9.]*/[0-9.]*;" "$FT/log.txt"'
log_check "an own swapchain's" 'grep -q "frame time: .*, a Vulkan window on this driver.s swapchain, .*giving the frame.s fence to chameleon-kernel" "$FT/log.txt"'
log_check "Android's swapchain's" 'grep -q "frame time: .*, a Vulkan window on Android.s swapchain, .*taking the frame from Android.s queue" "$FT/log.txt"'
log_check "and why: new buffers, and the GPU waited for or left to the compositor" \
    'grep -q "frame whys: .*, a Vulkan window on this driver.s swapchain: .*times the frame.s buffer was a new one" "$FT/log.txt" && grep -Eq "frame whys: .*times the GPU was (not )?waited for here, since" "$FT/log.txt" && grep -q "^chameleon:   why: [0-9]* times " "$FT/log.txt"'
log_check "and what the GL and EGL calls took" \
    'grep -q "call time: wayland_client_.*: GL and EGL calls took .* ms of .* s: .* ms in [0-9]* (at most" "$FT/log.txt" && grep -q "^chameleon: what the GL and EGL calls took: wayland_client_" "$FT/log.txt"'
log_check "summed up at the end" \
    '[ "$(grep -c "^chameleon: where the time went: wayland_client_.*ms a frame$" "$FT/log.txt")" -ge 3 ] && grep -q "<- most of it$" "$FT/log.txt" && tail -n 1 "$FT/terminal.txt" | grep -q "the debug log is"'
# ...and on X11: the frames go to an X server (a stand-in with DRI3 and
# Present) as pixmaps of the session's buffers.
cc -O1 -g -Wall -Wextra -Wno-missing-field-initializers -o "$OUT/x11_window_test" shim/test/x11_window_test.c \
    -lvulkan $(pkg-config --libs xcb) -ldl -lpthread
x11_window() {
    rt=$1
    shift
    start_kernel "$rt" "$OUT/presenter-none" 0
    env XDG_RUNTIME_DIR="$rt" "$@" VK_DRIVER_FILES="$OUT/chameleon-vulkan.json" \
        CHAMELEON_ANDROID_VULKAN="$OUT/fake_android_vulkan.so" CHAMELEON_ANDROID_NATIVEWINDOW="$FAKE" \
        CHAMELEON_ANDROID_MEDIANDK="$FAKE" CHAMELEON_DRM_PATH="$OUT/card9" CHAMELEON_SOCKET="$OUT/presenter-none" \
        LD_PRELOAD="$OUT/libchameleon.so" "$OUT/x11_window_test"
}
x11_window "$OUT/runtime-x11"
if ! x11_window "$OUT/runtime-x112" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation \
    > "$OUT/x11-window-validation.log" 2>&1 || grep -q "Validation Error\|VUID-" "$OUT/x11-window-validation.log"; then
    cat "$OUT/x11-window-validation.log"
    echo "Vulkan windows on X11 under the validation layer: FAILED"
    exit 1
fi
grep "PASSED" "$OUT/x11-window-validation.log" | sed 's/^/  (validation layer) /'
x11_window "$OUT/runtime-x113" CHAMELEON_VULKAN_WSI=android
# A driver that draws into no BGRA buffers: the X11 window offers RGBA.
x11_window "$OUT/runtime-x114" FAKE_NO_BGRA=1
# Android's own libraries are opened through Termux's namespace helper where
# $PREFIX has one (a stand-in here, which writes down what it is asked for):
# those of the EGL vendor, of gbm and the windows, the Vulkan driver's, and
# libadrenotools for another driver. Not with CHAMELEON_ANDROID_NAMESPACE=0;
# and the plain way where there is no helper, as in every run above.
NS="$(cd "$OUT" && pwd -P)/ns"
mkdir -p "$NS/usr/lib" "$NS/android"
cc -O1 -g -Wall -Wextra -fPIC -fvisibility=hidden -shared -o "$NS/usr/lib/libtermux-platform-ns.so" \
    shim/test/fake_platform_ns.c -ldl
cp "$OUT/fake_adrenotools.so" "$NS/usr/lib/libadrenotools.so"
for lib in libEGL.so libGLESv2.so libnativewindow.so libmediandk.so; do
    ln -sf "$OUT/fake_android_gl.so" "$NS/android/$lib"
done
ln -sf "$OUT/fake_android_vulkan.so" "$NS/android/libvulkan.so"
# apart WHAT ASKED [VAR=value...] PROGRAM: the program passes and the helper
# was asked for the libraries ASKED, each as often as said, no others.
asked_for() {
    sort "$NS/asked" 2>/dev/null | uniq -c | awk '{printf "%s x%s ", $2, $1}'
}
apart() {
    what=$1 asked=$2
    shift 2
    rm -f "$NS/asked"
    if ! env PREFIX="$NS/usr" FAKE_PLATFORM_NS_LOG="$NS/asked" "$@" > "$NS/out" 2>&1 ||
        [ "$(asked_for)" != "$asked" ]; then
        tail -n 20 "$NS/out"
        echo "asked for: $(asked_for)"
        echo "Android's libraries apart from the program's, $what: FAILED"
        exit 1
    fi
    echo "  ok    Android's libraries apart from the program's, $what"
}
apart "the EGL vendor's, gbm's and the windows'" "libEGL.so x1 libGLESv2.so x1 libmediandk.so x2 libnativewindow.so x2 " \
    __EGL_VENDOR_LIBRARY_FILENAMES="$OUT/chameleon-vendor.json" CHAMELEON_ANDROID_EGL="$NS/android/libEGL.so" \
    CHAMELEON_ANDROID_GLES="$NS/android/libGLESv2.so" XDG_RUNTIME_DIR="$OUT/runtime-vendor" \
    CHAMELEON_DRM_PATH="$OUT/card2" CHAMELEON_SOCKET="$OUT/presenter-none" VENDOR_TEST_SESSION=1 \
    CHAMELEON_ANDROID_NATIVEWINDOW="$NS/android/libnativewindow.so" \
    CHAMELEON_ANDROID_MEDIANDK="$NS/android/libmediandk.so" \
    VENDOR_TEST_GBM="$OUT/libgbm.so" LD_PRELOAD="$OUT/libchameleon.so" "$OUT/vendor_test"
apart "the Vulkan driver's" "libvulkan.so x1 " \
    VK_DRIVER_FILES="$OUT/chameleon-vulkan.json" VULKAN_TEST_ICD="$OUT/libvulkan_chameleon.so" \
    CHAMELEON_ANDROID_VULKAN="$NS/android/libvulkan.so" "$OUT/vulkan_test"
apart "libadrenotools for another driver" "libadrenotools.so x1 " \
    VK_DRIVER_FILES="$OUT/chameleon-vulkan.json" VULKAN_TEST_ICD="$OUT/libvulkan_chameleon.so" \
    CHAMELEON_ANDROID_VULKAN="$NS/android/libvulkan.so" XDG_RUNTIME_DIR="$AT/run" \
    CHAMELEON_VULKAN_DRIVER="$AT/driver/libvulkan_other.so" "$OUT/vulkan_test"
apart "not with CHAMELEON_ANDROID_NAMESPACE=0" "" \
    VK_DRIVER_FILES="$OUT/chameleon-vulkan.json" VULKAN_TEST_ICD="$OUT/libvulkan_chameleon.so" \
    CHAMELEON_ANDROID_VULKAN="$NS/android/libvulkan.so" CHAMELEON_ANDROID_NAMESPACE=0 "$OUT/vulkan_test"
