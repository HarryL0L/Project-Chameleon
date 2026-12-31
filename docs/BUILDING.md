# Building Chameleon

Everything builds on GitHub Actions ([`build.yml`](../.github/workflows/build.yml)).
Each push produces one artifact with the two apps and the Termux package, and
runs the host tests and the conformance tests.

Locally:

```sh
gradle -p android assembleRelease                                     # the two apps
CC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang \
    shim/build-android.sh out/chameleon                               # the shim
packaging/build-deb.sh out/chameleon out/ahb_probe 0.2.0 out/         # the Termux package
shim/test/run-host-test.sh     # host tests
shim/test/run-conformance.sh   # against a real kernel in QEMU
```

The host tests need `libdrm-dev libwayland-dev libegl-dev libgles-dev
libudev-dev libinput-dev libvulkan-dev mesa-vulkan-drivers
vulkan-validationlayers vulkan-tools libxcb1-dev libxcb-dri3-0
libxcb-present0 libx11-xcb1`; the conformance tests also need
`qemu-system-x86 busybox-static cpio zstd`.

## Repository layout

| Path | What |
|---|---|
| [`android/`](../android/) | The Chameleon app: presenter (C++, `ASurfaceControl`), input, settings; two flavours (standard, sharedUid) |
| [`common/`](../common/) | Socket protocol shared by both sides |
| [`shim/core/`](../shim/core/) | `chameleon-kernel`: fake KMS device, presenter link, input, screen size, clipboard, apps' GPU buffers; `libchameleon.so`: the card node, crash reporter |
| [`shim/udev/`](../shim/udev/) | `libchameleon_udev.so`: udev, the sysfs entries and the `/dev/input` nodes of Chameleon's devices |
| [`shim/ime/`](../shim/ime/) | `chameleon-ime`: the Android keyboard as the compositor's input method |
| [`shim/init/`](../shim/init/) | `chameleon-init`: the session's init, adopts and reaps the programs that detach in it |
| [`shim/log/`](../shim/log/) | `chameleon-log`: the recorder of `chameleon --debug-log` |
| [`shim/probe/`](../shim/probe/) | The test behind `chameleon --probe`: the card, OpenGL ES and Vulkan as a session's programs see them |
| [`shim/gbm/`](../shim/gbm/) | Fake `libgbm.so` on `AHardwareBuffer` |
| [`shim/vendor/`](../shim/vendor/), [`shim/egl/`](../shim/egl/), [`shim/gles/`](../shim/gles/) | `libEGL_chameleon.so`, the glvnd EGL vendor; `vendor/window.c`: an app's window, for EGL and Vulkan |
| [`shim/vulkan/`](../shim/vulkan/) | `libvulkan_chameleon.so`, the card's Vulkan driver on Android's, with Wayland and X11 windows |
| [`shim/chameleon`](../shim/chameleon), [`shim/chameleon-vendor-install`](../shim/chameleon-vendor-install) | Launchers |
| [`shim/test/`](../shim/test/) | Host tests: fake KMS with real libdrm, input and screen size with real libwayland, vendor with real glvnd, Vulkan with the real loader on lavapipe; conformance tests against a real Linux kernel in QEMU |
| [`probe/`](../probe/) | `ahb_probe`, installed as `chameleon-probe`: checks a phone's EGL / AHardwareBuffer / fence support |
| [`packaging/`](../packaging/) | Termux `.deb` packaging |
| [`branding/`](../branding/) | Logo, launcher-icon and diagram generators, screenshots |
