<p align="center">
  <img src="branding/logo.svg" width="168" alt="Project Chameleon logo: a chameleon wrapped around a Wayland-style disc">
</p>

<h1 align="center">Project Chameleon</h1>

<p align="center">
  <b>DRM/KMS, GBM, EGL and Vulkan for Termux.</b><br>
  Linux compositors run on a phone as they do on a PC.
</p>

<p align="center">
  <img src="branding/screenshots/vkcube.jpg" width="100%" alt="The Plasma desktop on a phone: Konsole next to vkcube, a Vulkan program in a Wayland window on the phone's Mali-G77 driver">
</p>

Chameleon gives Termux the device interfaces Linux desktops are built on: a
DRM/KMS display, GBM buffers, EGL and Vulkan drivers, and udev and evdev
input. Each one is backed by a public Android API. KWin starts on its DRM
backend as it does on a PC, a full Plasma session runs on top, and
everything drawn on the GPU uses the phone's own driver.

<p align="center">
  arm64 · Android 10 or newer · Termux · no root
</p>

<p align="center">
  <a href="https://github.com/HarryL0L/Project-Chameleon/releases/latest"><b>Get the latest release</b></a>
  &nbsp;·&nbsp;
  <a href="#getting-started">Getting started</a>
  &nbsp;·&nbsp;
  <a href="https://github.com/HarryL0L/Project-Chameleon/actions/workflows/build.yml"><img src="https://github.com/HarryL0L/Project-Chameleon/actions/workflows/build.yml/badge.svg" alt="Build" valign="middle"></a>
</p>

> [!NOTE]
> **This is the experimental branch.** New work lands here first and is
> tested on real phones before it reaches
> [`main`](https://github.com/HarryL0L/Project-Chameleon/tree/main), so things
> can change or break between commits. `main` has the older state and gets
> these changes when this branch is merged into it.

## What works today

Seen on a Mali-G77 phone on Android 13; the Vulkan items also on an
Adreno 618 on Android 17:

- A full Plasma 6.8 session: start, rotation, the keyboard resizing the
  desktop, 60 and 120 Hz, screen off and on, long stretches in the
  background, logout.
- Qt Quick apps (plasmashell, System Settings) and Firefox on the GPU,
  including WebGL in Firefox.
- Vulkan programs in Wayland and X11 windows, on the phone's driver or on a
  driver of your own below Chameleon's (Mesa's Turnip or PanVK built for
  Android).
- X11 apps through Xwayland, which draws on the GPU when it is built with
  glamor.
- A cursor plane, page flips timed on the panel's vsync, and a render
  node next to the card, as on a PC.
- Typing with the Android keyboard (Gboard, HeliBoard, AOSP), with
  suggestions, emoji and pasted text.
- Clipboard text both ways between Android and the desktop.
- Screen and window recording through KWin's PipeWire screencast, when
  PipeWire runs in the session.

<p align="center">
  <img src="branding/screenshots/firefox-webgl.jpg" width="100%" alt="Firefox in a Plasma session on a phone, running the WebGL Aquarium demo with 500 fish at 100 frames a second">
</p>

GNOME Shell (Mutter), sway and Weston have run on the same device layer
too, but get far less testing than KWin, which every change is tried with
on phones.

### Not there yet

- Windows of Vulkan drivers other than Chameleon's don't show.
- Desktop OpenGL on the GPU needs setting up by hand: Mesa's zink runs on
  Chameleon's Vulkan driver, but needs a newer Vulkan below it than many
  phones' own drivers have.
- An X11 window can flash black while it is being resized.
- A keyboard's autocorrection can still double a word in some apps.

## How it works

Linux desktop software expects a kernel with a display, a GPU and input
devices behind standard interfaces: DRM/KMS, GBM, EGL, Vulkan, udev and
evdev. Android has none of those for an app. Chameleon provides them in
Termux, backed by public Android APIs, so the software above needs no
Chameleon-specific code. That goes for any compositor with a DRM backend:
KWin, wlroots compositors such as sway, Weston, Mutter.

- **KWin runs on its normal DRM backend with no Chameleon-specific
  patches**, with a whole Plasma session on top. It is not nested in
  another compositor.
- **The compositor and GPU apps render on the phone's own GPU driver**
  (Mali, Adreno, …), through OpenGL ES and Vulkan.
- **A GPU app's window reaches the compositor without a copy**, as an
  `AHardwareBuffer`. The finished desktop frame then takes one GPU copy on
  its way to Android's display, so the path is not zero-copy end to end.
- **Programs that draw on the CPU work as on any Linux desktop**: `wl_shm`
  windows are uploaded by the compositor, and desktop OpenGL falls back to
  Mesa's software renderer.
- **X11 apps run through Xwayland, which draws on the GPU** when it is
  built with glamor. Vulkan programs get X11 windows too.
- **Input comes back as real devices**: touchscreen or trackpad, mouse,
  hardware keyboards, and the Android on-screen keyboard as the desktop's
  input method.

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="branding/architecture-dark.svg">
    <img src="branding/architecture-light.svg" width="100%" alt="Three layers. Linux as packaged: a compositor (KWin, wlroots, Weston, Mutter), Wayland apps, Vulkan apps. Chameleon, the device layer: chameleon-kernel, libgbm, an EGL vendor, a Vulkan driver. Android, without root: the Chameleon app, the GPU driver, SurfaceFlinger. Between Linux and Chameleon are the standard interfaces DRM/KMS, GBM, EGL and GLES, Vulkan, udev and evdev, and the input method; between Chameleon and Android are AHardwareBuffer, sync fences, ASurfaceControl and AImageReader.">
  </picture>
</p>

Only standard interfaces face upward, and one socket protocol faces
downward, to the Chameleon app. Nothing in between knows which compositor
is running.

| Piece | Stands in for | What it does |
|---|---|---|
| `chameleon-kernel` | the kernel | One process per session. Serves the card `/dev/dri/card0` with atomic modesetting, a primary and a cursor plane and vsync-timed page flips; its render node `renderD128`; the evdev input devices; and the link to the app. |
| `libchameleon.so`, `libchameleon_udev.so` | device nodes, udev, sysfs | Preloaded into every program of the session. Opening the card, its ioctls, `/dev/input/event*`, udev listings and hotplug events all behave as on Linux and are answered by `chameleon-kernel`. |
| `libgbm.so` | Mesa's libgbm | Every `gbm_bo` is an `AHardwareBuffer`. Its dma-buf is the one inside the gralloc handle, so the usual gbm → PRIME → framebuffer → EGL import path works unchanged. |
| `libEGL_chameleon.so` | Mesa's EGL driver | A glvnd vendor on Android's `libEGL` and `libGLESv2`. Adds the GBM and Wayland platforms, dma-buf import and export, images of `gbm_bo`s as native pixmaps (Xorg's glamor), and the card as an `EGLDevice`. |
| `libvulkan_chameleon.so` | Mesa's Vulkan driver | A driver for the Vulkan loader on Android's `libvulkan`. Names the card's nodes and gives programs Wayland and X11 windows. |
| `chameleon-ime` | an on-screen keyboard | The Android keyboard as the compositor's input method (`input-method-v1`). |
| `chameleon-init` | `systemd --user` | The session's first process. Adopts and reaps programs that detach, so none becomes an orphan of Android's init (some phones' process cleaners kill those). Stops what is left when the session ends, before the card goes. Puts the session on the phone's faster cores. |
| The Chameleon app | the monitor and the input hardware | Shows each frame through `ASurfaceControl` and sends touch, mouse, keys, keyboard text, window size and refresh rate back. |

### One frame

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="branding/frame-dark.svg">
    <img src="branding/frame-light.svg" width="100%" alt="One frame in five steps. Render: the compositor draws into a GPU buffer. Commit: an atomic commit on the card, with a fence. Present: the app copies the frame on the GPU and hands the copy to Android. Display: shown at the panel's next vsync. Page flip: the compositor is told, timed on that vsync.">
  </picture>
</p>

The compositor's buffer is an `AHardwareBuffer`, and its commit carries the
render fence. The app copies the frame on the GPU into a buffer of its own,
releases the compositor's buffer and queues the copy with
`ASurfaceTransaction`. The page-flip event is stamped from Android's present
fences, so the compositor plans its next frame on the panel's real vsync.
While the app is closed or in the background, simulated flips keep the
session running.

### Starting a session

`chameleon startplasma-wayland` does this, in order:

1. Runs itself below `chameleon-init`, in a D-Bus session.
2. Starts the app's broker and `chameleon-kernel`. The app is an ordinary
   Android app and cannot open Termux's files, so a small broker from its
   APK listens on a socket in Termux and passes connections to the app over
   Binder.
3. Preloads the device layer into the session, puts Chameleon's `libgbm`,
   EGL vendor and Vulkan driver first, and clears `DISPLAY` and
   `WAYLAND_DISPLAY`.
4. Runs the command. With no display variables set, a compositor finds
   `/dev/dri/card0` in udev and picks its DRM backend by itself. Nothing in
   plasma-workspace changes and `--drm` is never passed.

<details>
<summary><b>Display</b>: the card, modes, planes and page flips</summary>

- One connector with an EDID (the phone's physical size, the app's window
  size and the panel's refresh rate as its own mode), one CRTC, a primary plane
  and a cursor plane. The cursor is its own Android layer, so moving the
  pointer doesn't redraw the desktop.
- Lower resolutions such as 1920x1080 and 1280x720 are listed next to the
  phone's own, as for a laptop's panel, so any desktop can offer them. The
  picture is scaled to the screen with its shape kept, touches land on what
  they show, and in portrait the sizes are turned sideways.
- Atomic commits behave as the kernel's do: `TEST_ONLY`, `EBUSY` while a
  flip is pending, fences in and events out. Each open file has its own DRM
  state, released when its last copy closes, even in a process that died.
- The older calls work too, through the same path as the kernel serves
  them: `SETCRTC`, `PAGE_FLIP`, the legacy cursor, `SETPLANE`, DPMS and the
  other properties by `SETPROPERTY`, `ADDFB`/`GETFB`, and waiting for or
  counting vblanks. A program that sets a mode and flips pages the old way
  runs as its own display master. A framebuffer drawn into while it is
  shown (Xorg's front buffer) is shown again when `DIRTYFB` says it
  changed, as on cards that must be told (virtio-gpu); its GPU work is
  finished first.
- Dumb buffers work: memory a program maps through the card and draws into
  on the CPU, without GBM or EGL. The card copies it into a buffer Android
  can show when its framebuffer goes on screen and when `DIRTYFB` says it
  changed. PRIME exports and imports such a buffer too, which is how
  Mesa's software renderer shares its frames with a compositor.
- Leases work as the kernel's do: the display master can lease the CRTC,
  connector and planes to a new file (`CREATE_LEASE`), which then sees and
  drives only those, and `LIST_LESSEES`, `GET_LEASE` and `REVOKE_LEASE` work
  too. Hyprland asks for an empty one, to get a second file for drawing.
- Sync objects work as the kernel's binary ones do (`DRM_CAP_SYNCOBJ`):
  create, share between processes, take or give a sync file, wait, reset
  and signal. Compositors such as Smithay-based ones then hand their render
  fence to the card instead of waiting for the GPU each frame. Timeline
  syncobjs are not offered.
- **Screen size:** rotating the phone, or the keyboard shrinking the
  desktop, changes the connector's mode and sends a hotplug event, exactly
  like a monitor whose modes changed. The compositor re-reads the connector
  and switches. A change of refresh rate (120 to 60 Hz in battery saver) is
  followed the same way.
- **Back from the background:** Android destroys the app's surface while it
  is hidden. The app keeps the last frame and shows it again on return.
- The card and the input devices are compared line by line with a real
  Linux 7.3 kernel (vkms, virtio-gpu, uinput) booted in QEMU, on every
  push.

Code: [`shim/core/`](shim/core/) · protocol: [`common/chameleon_proto.h`](common/chameleon_proto.h)
</details>

<details>
<summary><b>GPU</b>: buffers, OpenGL ES and Vulkan</summary>

- **Buffers:** every GPU buffer of the session is an `AHardwareBuffer`
  with a dma-buf. Any of them can be shared through the card's nodes by
  PRIME, also after the process that made it has gone, as on a real GPU.
- **Wayland apps (EGL):** each `wl_egl_window` renders into an
  `AImageReader`, a real Android window, so the driver's own buffer
  handling applies. Every frame then goes to the compositor as a
  `zwp_linux_dmabuf_v1` buffer, uncopied, paced by frame callbacks.
- **Qt without a rebuild:** Android's driver speaks OpenGL ES only, while
  Termux's Qt is built for desktop OpenGL. Qt already switches to OpenGL ES
  on EGL implementations without desktop GL, and the vendor triggers that
  path, so stock Qt Quick apps (plasmashell, System Settings) render on the
  GPU.
- **Firefox:** finds `libgbm.so.1` and the render node, and shares WebGL
  frames through `EGL_MESA_image_dma_buf_export`.
- **Vulkan:** programs get the phone's driver through Chameleon's, with
  Wayland and X11 windows on a swapchain of its own, as a Linux driver's
  (Android's own swapchain where the phone's driver can't do that). With
  `CHAMELEON_VULKAN_DRIVER=/path/driver.so` and Termux's `libadrenotools`
  package, another Android-built driver runs below it instead, which can
  give a phone a newer Vulkan than its own driver has.
- **X11:** Xwayland draws with glamor on the same driver, and a Vulkan
  program's X11 window hands its frames to Xwayland through DRI3 and
  Present.
- **Fences:** a session buffer's dma-buf answers `poll` and the sync-file
  export and import calls as a kernel's does, so a compositor can wait for
  a frame the GPU is still drawing. GPU timestamp queries are answered from
  Android's fences.
- **Driver quirks** are worked around in the EGL vendor, not required of
  the phone: a GLSL construct strict drivers reject, extensions that
  misbehave, context attributes a driver mishandles.
- **Scope:** desktop OpenGL, OpenGL ES in X11 windows and windows under a
  compositor that isn't on Chameleon still go to Mesa.

Code: [`shim/gbm/`](shim/gbm/), [`shim/vendor/`](shim/vendor/), [`shim/egl/`](shim/egl/), [`shim/gles/`](shim/gles/), [`shim/vulkan/`](shim/vulkan/)
</details>

<details>
<summary><b>Input</b>: touch, pointer, keys and the Android keyboard</summary>

- The app sends touch points, trackpad fingers, mouse motion, buttons,
  wheels and hardware keys over the socket. `chameleon-kernel` serves them
  as evdev devices (touchscreen, keyboard, mouse, touchpad, tablet), which
  the compositor's libinput reads like real hardware, so the desktop's
  input settings apply.
- In trackpad mode the whole window is the pad, also where the keyboard
  covers the desktop: tap to click, two-finger tap for the right button,
  two-finger drag to scroll.
- The Android keyboard's text goes to `chameleon-ime` whenever a text field
  has the focus: the word being composed, suggestions, emoji, any language.
  Enter and Backspace arrive as keys. Elsewhere (X11 apps) the text is
  typed as keys of the desktop's layout.
- The package makes `chameleon-ime` KWin's default virtual keyboard; System
  Settings lists it as "Chameleon (Android keyboard)".
- Shortcuts Android keeps for itself, such as Alt+Tab and Meta, need the
  app's optional accessibility service.

Code: [`shim/core/evdev.c`](shim/core/evdev.c), [`shim/core/input.c`](shim/core/input.c), [`shim/core/text.c`](shim/core/text.c), [`shim/ime/`](shim/ime/), [`shim/udev/`](shim/udev/)
</details>

<details>
<summary><b>Clipboard</b>: copy on one side, paste on the other</summary>

- Text copied in a desktop app can be pasted in Android apps and the other
  way round (*Clipboard sharing* in the app's settings, on by default).
- `chameleon-kernel` joins the compositor's clipboard as a clipboard
  manager does, with `ext_data_control_v1`. X11 apps share it through
  Xwayland.
- The text travels through pipes between the desktop app and the Chameleon
  app, never through `chameleon-kernel`.
- Android lets only the app in front read its clipboard, so Android text is
  offered when Chameleon has the focus. Desktop text reaches Android at any
  time.
- Only text is shared. Passwords stay hidden both ways: a desktop password
  manager's copy is marked sensitive on Android, and Android's sensitive
  text stays out of Klipper's history.

Code: [`shim/core/clipboard.c`](shim/core/clipboard.c), [`ClipboardShare.java`](android/app/src/main/java/io/github/harryl0l/chameleon/ClipboardShare.java)
</details>

<details>
<summary><b>When something goes wrong</b>: what Chameleon reports</summary>

- The app shows a card when no desktop runs, when the desktop has stopped
  but its session still runs, when it doesn't respond, and when the app and
  the Termux package are from different releases.
- The terminal says when the app's window came back and how fast the
  compositor answered, and each program says once when it lost the card.
- A crash in a program that renders with Android's driver logs the last
  GL call, the last texture upload and a symbolised backtrace.
- Every 5 seconds the service logs how many frames were committed,
  presented and shown on the vsync.

For a bug report, three commands:

```sh
chameleon --debug-log startplasma-wayland   # records the session into a file
chameleon --report                          # what the card was asked so far
chameleon --probe                           # tests the graphics stack
```

`--debug-log` writes `~/chameleon-debug-DATE-TIME.log` (under 28 MiB): the
phone's model and Android version, the probe's result, everything the
session prints, and the report at the end. Read it before sharing it.

</details>

## What a phone needs

Chameleon uses only public Android APIs and the phone's own GPU driver. No
root and no access to the real `/dev/dri`. Vulkan is optional: without it
everything else works the same.

**System**

| | Needed for |
|---|---|
| arm64 (aarch64), **Android 10** (API 29) or newer | the app (`ASurfaceControl`) and Termux |
| Termux from [GitHub](https://github.com/termux/termux-app/releases) or [F-Droid](https://f-droid.org/packages/com.termux/) | KWin, Plasma and the shim run in it |
| `AHardwareBuffer` (API 26) that can be allocated as RGBA8888 / RGBX8888 with `GPU_SAMPLED_IMAGE \| GPU_COLOR_OUTPUT`, and sent over a Unix socket | every frame: KWin's output and app buffers |
| a dmabuf inside the gralloc handle (`AHardwareBuffer_getNativeHandle`) | buffers are matched across processes by it |
| `AImageReader` from `libmediandk` (API 26) | GPU rendering for Wayland apps; without it apps fall back to Mesa |
| Android sync fences (sync_file) | acquire/release fences between KWin, apps and the app |

**EGL** (1.4 or newer)

| Extension | | Needed for |
|---|---|---|
| `EGL_KHR_image_base`, `EGL_ANDROID_image_native_buffer` | required | `AHardwareBuffer` → `EGLImage` (KWin's buffers, app buffers) |
| `EGL_ANDROID_get_native_client_buffer` | required | the same, from an `AHardwareBuffer` handle |
| `EGL_KHR_no_config_context` | required | KWin refuses to start without it |
| `EGL_KHR_surfaceless_context` | required | KWin refuses to start without it |
| `EGL_ANDROID_native_fence_sync` + `EGL_KHR_wait_sync` | recommended | fences for KWin's commits; without them KWin falls back to `glFinish()` |
| `EGL_KHR_fence_sync` | recommended | sync objects |

**OpenGL ES** (what KWin checks, `EglContext::checkSupported`)

| Requirement | | Needed for |
|---|---|---|
| **OpenGL ES 3.0** or newer (or 2.0 + `GL_OES_texture_3D`) | required | KWin's renderer; 3.2 recommended |
| `GL_OES_EGL_image` (`glEGLImageTargetTexture2DOES`) | required | textures from `EGLImage`s |
| `GL_EXT_unpack_subimage` | required, or OpenGL ES 3.0 | KWin's texture uploads; core in ES 3.0, where Chameleon adds the name KWin asks for (Adreno, PowerVR and newer Mali drivers don't list it) |
| `GL_EXT_read_format_bgra` | required | KWin's screenshots / read-backs |
| `GL_OES_EGL_image_external` | optional | external-only buffer formats |

**Vulkan** (optional)

| Requirement | Needed for |
|---|---|
| A Vulkan driver with `VK_KHR_android_surface` and `VK_KHR_swapchain` | Vulkan programs and their windows |
| `VK_ANDROID_external_memory_android_hardware_buffer`, `VK_KHR_external_semaphore_fd`, `VK_KHR_external_fence_fd` (Vulkan 1.1) | windows on Chameleon's own swapchain; without them, Android's |
| `libadrenotools` from Termux, Android 9 or newer | only for a GPU driver of your own below Chameleon's |

Qt, GTK and other apps need nothing beyond this.

Run `chameleon-probe` in Termux to check a phone; it needs no session. It
lists every EGL and OpenGL ES item above as PASS, FAIL or WARN, renders
into an `AHardwareBuffer`, passes it across a socket and renders an
`AImageReader` frame. `chameleon --probe` is a different test: it runs the
whole stack as a session's programs see it, the card, OpenGL ES and Vulkan.

## Getting started

You need Termux (from [GitHub](https://github.com/termux/termux-app/releases)
or [F-Droid](https://f-droid.org/packages/com.termux/)) with KWin's Wayland
compositor installed, and a phone that meets the list above. Termux's own
repository doesn't have that KWin yet; the
[release page](https://github.com/HarryL0L/Project-Chameleon/releases/latest)
has the packages and the steps to install them.

1. Download `chameleon.apk` and the `chameleon` package from the
   [latest release](https://github.com/HarryL0L/Project-Chameleon/releases/latest).
   For a development build, take the `chameleon-<commit>` artifact of the
   latest
   [Actions run](https://github.com/HarryL0L/Project-Chameleon/actions/workflows/build.yml)
   and unzip it.
2. Install `chameleon.apk` and open **Chameleon**. Uninstall a Chameleon
   app from v0.1.0 or from a build before 0.2.0 first: the signing key
   changed with 0.2.0, and builds signed with different keys can't replace
   each other.

   On a phone that keeps the desktop on its slowest cores (Samsung's One
   UI), take `chameleon-shareduid.apk` instead: the same app, but it shares
   Termux's user and runs inside Termux's process, so Android counts the
   desktop's programs as the app in front while Chameleon's window is shown.
   It is signed with Termux's public test key, so it installs only next to
   Termux from GitHub (not F-Droid), and only one of the two apps can be
   installed at a time. A crash in Chameleon's window then also ends
   Termux's app.
3. In Termux, install the package (run `termux-setup-storage` once first, so
   Termux can read `/sdcard`):

   ```sh
   apt install /sdcard/Download/chameleon_*_aarch64.deb
   ```

4. Start KWin with a terminal, or a full Plasma session:

   ```sh
   chameleon kwin_wayland konsole
   chameleon startplasma-wayland
   ```

5. Switch to the app. Tap the Chameleon icon (drag it anywhere) for its
   buttons: the keyboard, and the settings, where you choose direct touch
   or trackpad, the orientation, and whether the keyboard shrinks the
   desktop or covers it.

Open the app before starting the session, or within 30 seconds: the screen
takes its size from the app's first report.

**Smoothness:** some phones slow down apps that aren't on the maker's game
list. Adding both **Chameleon** and **Termux** there can help.

**A GPU driver of your own:** put the driver's path in front, for one program
or a whole session:

```sh
CHAMELEON_VULKAN_DRIVER=$HOME/drivers/turnip.so chameleon startplasma-wayland
```

The driver must be an Android build (the kind emulators load), not a Linux
one. If it can't be loaded, Chameleon says why and uses the phone's driver.

Every switch, such as `CHAMELEON_LOG=0` for fewer lines in the terminal,
is listed in [`docs/VARIABLES.md`](docs/VARIABLES.md); the details of each
piece are in [`shim/README.md`](shim/README.md).
Questions people ask often (phones, GPUs, proot, other desktops) are
answered in [`docs/FAQ.md`](docs/FAQ.md).

## Repository layout

| Path | What |
|---|---|
| [`android/`](android/) | The Chameleon app: presenter (C++, `ASurfaceControl`), input, settings; two flavours (standard, sharedUid) |
| [`common/`](common/) | Socket protocol shared by both sides |
| [`shim/core/`](shim/core/) | `chameleon-kernel`: fake KMS device, presenter link, input, screen size, clipboard, apps' GPU buffers; `libchameleon.so`: the card node, crash reporter |
| [`shim/udev/`](shim/udev/) | `libchameleon_udev.so`: udev, the sysfs entries and the `/dev/input` nodes of Chameleon's devices |
| [`shim/ime/`](shim/ime/) | `chameleon-ime`: the Android keyboard as the compositor's input method |
| [`shim/init/`](shim/init/) | `chameleon-init`: the session's init, adopts and reaps the programs that detach in it |
| [`shim/log/`](shim/log/) | `chameleon-log`: the recorder of `chameleon --debug-log` |
| [`shim/probe/`](shim/probe/) | The test behind `chameleon --probe`: the card, OpenGL ES and Vulkan as a session's programs see them |
| [`shim/gbm/`](shim/gbm/) | Fake `libgbm.so` on `AHardwareBuffer` |
| [`shim/vendor/`](shim/vendor/), [`shim/egl/`](shim/egl/), [`shim/gles/`](shim/gles/) | `libEGL_chameleon.so`, the glvnd EGL vendor; `vendor/window.c`: an app's window, for EGL and Vulkan |
| [`shim/vulkan/`](shim/vulkan/) | `libvulkan_chameleon.so`, the card's Vulkan driver on Android's, with Wayland and X11 windows |
| [`shim/chameleon`](shim/chameleon), [`shim/chameleon-vendor-install`](shim/chameleon-vendor-install) | Launchers |
| [`shim/test/`](shim/test/) | Host tests: fake KMS with real libdrm, input and screen size with real libwayland, vendor with real glvnd, Vulkan with the real loader on lavapipe; conformance tests against a real Linux kernel in QEMU |
| [`probe/`](probe/) | `ahb_probe`, installed as `chameleon-probe`: checks a phone's EGL / AHardwareBuffer / fence support |
| [`packaging/`](packaging/) | Termux `.deb` packaging |
| [`branding/`](branding/) | Logo, launcher-icon and diagram generators, screenshots |

## Building

Everything builds on GitHub Actions ([`build.yml`](.github/workflows/build.yml)).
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

## Roadmap

- [x] KWin without Chameleon patches on a KMS card served by a per-session kernel service
- [x] OpenGL ES for the compositor and Wayland apps on the phone's driver
- [x] Touch, trackpad, mouse, keyboards and the Android keyboard
- [x] Screen resize, rotation and refresh-rate changes
- [x] Clipboard sharing with Android
- [x] Render node and buffer sharing between any programs of the session
- [x] Firefox acceleration
- [x] Cursor plane and vsync-timed page flips
- [x] Screen recording through PipeWire
- [x] Vulkan with Wayland windows, on the phone's driver or your own
- [x] Vulkan for X11 windows, and GPU rendering in Xwayland (glamor)
- [x] The card's older modesetting calls and dumb buffers
- [x] Fences on the session's buffers, and GPU timestamps
- [x] A session recorder, a report and a probe for bug reports
- [ ] Windows of programs on a separate Mesa driver (Termux's Turnip or PanVK)
- [ ] Each app window as an Android window of its own

## Releases

A new version comes about every two months. If something isn't ready by the
freeze, it waits for the next one.

| Step | When | What happens |
|---|---|---|
| Freeze | 2 weeks before the release | Only fixes go in from here. A beta comes out for testing |
| Release | the planned date | The new version, for example 0.3.0 |
| Fix releases | about 1, 3 and 6 weeks later | Only fixes, for example 0.3.1. Skipped when there is nothing to fix |

| Version | Beta | Release |
|---|---|---|
| 0.3.0 | 10 January 2027 | 24 January 2027 |
| 0.4.0 | 14 March 2027 | 28 March 2027 |

These dates are planned and can move, for example when a serious bug turns up
in the beta.

`main` holds the latest release and `experimental` holds the next one. Install
the app and the Termux package from the same release.

## Notes

- Not affiliated with KDE, Termux or Google. The "W" disc in the logo is a
  stylised nod to Wayland, not the official Wayland logo.
- Licence: GPL-2.0-or-later, like KWin, whose process `libchameleon.so`
  runs in. Each source file says so (`SPDX-License-Identifier`), and
  [LICENSE](LICENSE) holds the GPL version 2 text.
- `shim/include/` holds unmodified headers from libdrm, Mesa (`gbm.h`),
  libglvnd and Khronos (Vulkan), which keep their own licences
  ([sources and versions](shim/include/README.md)).
