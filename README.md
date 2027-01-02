<p align="center">
  <img src="branding/logo.svg" width="168" alt="Project Chameleon logo: a chameleon wrapped around a Wayland-style disc">
</p>

<h1 align="center">Project Chameleon</h1>

<p align="center">
  <b>Run a real Linux desktop on an Android phone.</b><br>
  In Termux, without root, drawn by the phone's own GPU.
</p>

<p align="center">
  <img src="branding/screenshots/desktops.jpg" width="100%" alt="Six desktops running on Chameleon on one phone, side by side: GNOME, sway, COSMIC, Xfce, Hyprland and KDE Plasma">
</p>

Linux desktops need a screen, a graphics card and input devices to run on,
and Android gives an app none of them. Chameleon adds them to Termux, so
KDE Plasma and other desktops start on a phone the way they do on a PC.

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

## What works

- **KDE Plasma**, the desktop every change is tried with: rotation, 60 and
  120 Hz, long stretches in the background.
- **Other desktops:** GNOME, Hyprland, COSMIC, sway, Weston and Xfce have run
  too, but get far less testing. They need packages built for a real display,
  see the [FAQ](docs/FAQ.md).
- **Apps on the GPU:** Qt apps, Firefox with WebGL, and Vulkan programs, on the
  phone's own driver or on a Turnip or PanVK built for Android.
- **X11 apps** through Xwayland.
- **Touch, trackpad, mouse and keyboards**, and typing with the Android
  keyboard, with suggestions and emoji.
- **Clipboard** text both ways between Android and the desktop.
- **Screen recording**, when PipeWire runs in the session.

<p align="center">
  <img src="branding/screenshots/firefox-webgl.jpg" width="100%" alt="Firefox in a Plasma session on a phone, running the WebGL Aquarium demo with 500 fish at 100 frames a second">
</p>

### Not there yet

- Windows of Vulkan drivers other than Chameleon's don't show.
- Desktop OpenGL on the GPU needs setting up by hand: Mesa's zink runs on
  Chameleon's Vulkan driver, but needs a newer Vulkan below it than many
  phones' own drivers have.
- An X11 window can flash black while it is being resized.
- A keyboard's autocorrection can still double a word in some apps.

## What a phone needs

- arm64 and **Android 10** or newer
- **Termux** from [GitHub](https://github.com/termux/termux-app/releases) or
  [F-Droid](https://f-droid.org/packages/com.termux/)
- a GPU driver with **OpenGL ES 3**; Vulkan is optional
- no root

Once the package is installed, `chameleon-probe` checks the phone and says
what is missing. Phones and GPUs seen so far are in the [FAQ](docs/FAQ.md),
and every extension used is in [How Chameleon works](docs/HOW-IT-WORKS.md#what-a-phone-needs-in-detail).

## Getting started

You need Termux (from [GitHub](https://github.com/termux/termux-app/releases)
or [F-Droid](https://f-droid.org/packages/com.termux/)) with KWin's Wayland
compositor installed, and a phone that meets the list above. Termux's own
repository doesn't have that KWin yet; the
[KDE packages page](https://github.com/HarryL0L/Project-Chameleon/releases/tag/kde)
has KDE Plasma with it and the commands to install or update it.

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
is listed in [`docs/VARIABLES.md`](docs/VARIABLES.md).

## If something goes wrong

The [FAQ](docs/FAQ.md) answers the questions people ask most.

For a bug report, three commands:

```sh
chameleon --debug-log startplasma-wayland   # records the session into a file
chameleon --report                          # what the card was asked so far
chameleon --probe                           # tests the graphics stack
```

`--debug-log` writes `~/chameleon-debug-DATE-TIME.log` (under 28 MiB): the
phone's model and Android version, the probe's result, everything the
session prints, and the report at the end. Read it before sharing it.

## How it works

Linux desktop software talks to a screen, a GPU and input devices through
standard interfaces: DRM/KMS, GBM, EGL, Vulkan, udev and evdev. Chameleon
provides those in Termux and backs each one with a public Android API. The
desktop needs no Chameleon-specific code, and its frames end up in an
ordinary Android app.

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="branding/architecture-dark.svg">
    <img src="branding/architecture-light.svg" width="100%" alt="Three layers. Linux as packaged: a compositor (KWin, wlroots, Weston, Mutter), Wayland apps, Vulkan apps. Chameleon, the device layer: chameleon-kernel, libgbm, an EGL vendor, a Vulkan driver. Android, without root: the Chameleon app, the GPU driver, SurfaceFlinger. Between Linux and Chameleon are the standard interfaces DRM/KMS, GBM, EGL and GLES, Vulkan, udev and evdev, and the input method; between Chameleon and Android are AHardwareBuffer, sync fences, ASurfaceControl and AImageReader.">
  </picture>
</p>

- [How Chameleon works](docs/HOW-IT-WORKS.md): each piece in detail
- [Building](docs/BUILDING.md): the source folders, building and the tests
- [`shim/README.md`](shim/README.md): notes on the code of the Termux side

## Planned

- Windows of programs on a separate Mesa driver (Termux's Turnip or PanVK)
- Each app window as an Android window of its own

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
