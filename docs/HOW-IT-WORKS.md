# How Chameleon works

The technical side: the pieces, the way of a frame, and what each part does.
To install and use Chameleon, see the [README](../README.md).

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
    <source media="(prefers-color-scheme: dark)" srcset="../branding/architecture-dark.svg">
    <img src="../branding/architecture-light.svg" width="100%" alt="Three layers. Linux as packaged: a compositor (KWin, wlroots, Weston, Mutter), Wayland apps, Vulkan apps. Chameleon, the device layer: chameleon-kernel, libgbm, an EGL vendor, a Vulkan driver. Android, without root: the Chameleon app, the GPU driver, SurfaceFlinger. Between Linux and Chameleon are the standard interfaces DRM/KMS, GBM, EGL and GLES, Vulkan, udev and evdev, and the input method; between Chameleon and Android are AHardwareBuffer, sync fences, ASurfaceControl and AImageReader.">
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

## One frame

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="../branding/frame-dark.svg">
    <img src="../branding/frame-light.svg" width="100%" alt="One frame in five steps. Render: the compositor draws into a GPU buffer. Commit: an atomic commit on the card, with a fence. Present: the app copies the frame on the GPU and hands the copy to Android. Display: shown at the panel's next vsync. Page flip: the compositor is told, timed on that vsync.">
  </picture>
</p>

The compositor's buffer is an `AHardwareBuffer`, and its commit carries the
render fence. The app copies the frame on the GPU into a buffer of its own,
releases the compositor's buffer and queues the copy with
`ASurfaceTransaction`. The page-flip event is stamped from Android's present
fences, so the compositor plans its next frame on the panel's real vsync.
While the app is closed or in the background, simulated flips keep the
session running.

## Starting a session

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

## Display: the card, modes, planes and page flips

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

Code: [`shim/core/`](../shim/core/) · protocol: [`common/chameleon_proto.h`](../common/chameleon_proto.h)

## GPU: buffers, OpenGL ES and Vulkan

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

Code: [`shim/gbm/`](../shim/gbm/), [`shim/vendor/`](../shim/vendor/), [`shim/egl/`](../shim/egl/), [`shim/gles/`](../shim/gles/), [`shim/vulkan/`](../shim/vulkan/)

## Input: touch, pointer, keys and the Android keyboard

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

Code: [`shim/core/evdev.c`](../shim/core/evdev.c), [`shim/core/input.c`](../shim/core/input.c), [`shim/core/text.c`](../shim/core/text.c), [`shim/ime/`](../shim/ime/), [`shim/udev/`](../shim/udev/)

## Clipboard: copy on one side, paste on the other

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

Code: [`shim/core/clipboard.c`](../shim/core/clipboard.c), [`ClipboardShare.java`](../android/app/src/main/java/io/github/harryl0l/chameleon/ClipboardShare.java)

## When something goes wrong: what Chameleon reports

- The app shows a card when no desktop runs, when the desktop has stopped
  but its session still runs, when it doesn't respond, and when the app and
  the Termux package are from different releases.
- The terminal says when the app's window came back and how fast the
  compositor answered, and each program says once when it lost the card.
- A crash in a program that renders with Android's driver logs the last
  GL call, the last texture upload and a symbolised backtrace.
- Every 5 seconds the service logs how many frames were committed,
  presented and shown on the vsync.

## What a phone needs, in detail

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
