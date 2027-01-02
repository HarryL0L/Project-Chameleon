# Questions people ask often

Short answers. "Seen" means someone ran it on a phone and reported it; the
rest is said as what it is.

## Does it run on my phone?

It needs:

- an **arm64** phone (64-bit; 32-bit-only phones and Termux builds don't work),
- **Android 10** or newer,
- **Termux** from [GitHub](https://github.com/termux/termux-app/releases) or
  [F-Droid](https://f-droid.org/packages/com.termux/),
- the Chameleon app and package from the
  [latest release](https://github.com/HarryL0L/Project-Chameleon/releases/latest).

No root. Chameleon uses only public Android APIs and the phone's own GPU
driver. To check a phone before installing a desktop, install the package
and run `chameleon --probe`: it tests the graphics stack and says what is
missing.

## Which GPUs work?

Any GPU whose Android driver does OpenGL ES 3 is meant to work, since
Chameleon draws through the phone's own driver. What has been seen so far:

- **Mali** (Mali-G77 on Android 13, Mali-G68 on a Galaxy tablet): the full Plasma
  session; most testing happens here.
- **Adreno** (Adreno 618 on Android 17): Plasma and Vulkan programs, on
  Qualcomm's driver and on a Turnip driver built for Android.
- **Xclipse** (Xclipse 920, Exynos 2200): Plasma runs with a development
  build newer than 0.2.0. Version 0.2.0 fails on these phones (KWin says
  "Found no render device"), because their real GPU nodes clashed with
  Chameleon's. Until the next release, take the `chameleon-<commit>`
  artifact of the latest
  [Actions run](https://github.com/HarryL0L/Project-Chameleon/actions/workflows/build.yml).

PowerVR and others: nobody has reported yet. A report with `chameleon --probe`
output is welcome.

## Do I need root? Does root help?

No and no. Nothing in Chameleon uses root.

## Does it work in proot, chroot or a glibc distro (Debian, Ubuntu, Arch)?

Not yet. The pieces that load into every program are built for Termux
(Android's C library), and Android's GPU driver can't be loaded into glibc
programs. Display and input could later work for a distro with software
rendering; see [issue #20](https://github.com/HarryL0L/Project-Chameleon/issues/20).

## Where do I get KDE? `startplasma-wayland` or `kwin_wayland` isn't found

Termux's own repository has KDE only for X11 (`kwin-x11`). Chameleon needs
KWin's Wayland compositor. The
[KDE packages page](https://github.com/HarryL0L/Project-Chameleon/releases/tag/kde)
has KDE Plasma with it, and the commands to install it. The page is updated
on its own, not with Chameleon's releases, and its links stay the same.

## KDE stopped working after `pkg upgrade`, or its packages don't install

Termux updated something the KDE packages are built against, or replaced one
of them with its own. Run the commands on the
[KDE packages page](https://github.com/HarryL0L/Project-Chameleon/releases/tag/kde)
again: they install its newest build over what is there. If that doesn't
help, the page is waiting for a rebuild.

The KDE archive attached to Chameleon 0.2.0 is too old for today's Termux.
Use the page instead.

## How is this different from Termux:X11?

Termux:X11 is an X server shown in an Android app; programs draw with
Mesa's drivers or on the CPU, and there is no Wayland compositor below
them. Chameleon gives Termux the devices a Linux desktop is built on
(a DRM/KMS card, GBM, EGL, Vulkan, evdev input), so Wayland compositors
such as KWin run as they do on a PC, drawing on the phone's own GPU driver.
The two can be installed side by side.

## Does GNOME, XFCE, sway, Hyprland, Weston or COSMIC work?

KWin (Plasma) is what every change is tried with. GNOME Shell, sway, Weston,
Hyprland and COSMIC have run on the same device layer, with far less
testing. They need builds with their DRM backend and libinput; Termux's own
sway and Weston packages are built without them, so they don't start on
Chameleon as packaged. XFCE is an X11 desktop: it has run on a
plain Xorg on Chameleon's card, which also needs a build of its own.

## Desktop OpenGL apps run slowly or say llvmpipe

Android drivers do OpenGL ES, not desktop OpenGL, so desktop OpenGL apps
(glxgears, many X11 programs) fall back to Mesa's software renderer. Mesa's
zink can run them on Chameleon's Vulkan driver, but needs a newer Vulkan
below it than many phones' own drivers have, for example a Turnip or PanVK
driver built for Android:

```sh
CHAMELEON_VULKAN_DRIVER=$HOME/drivers/driver.so MESA_LOADER_DRIVER_OVERRIDE=zink glxgears
```

## Chromium, Brave or an Electron app is blank or flickers on a Qualcomm phone

Start it with:

```sh
chromium-browser --disable-angle-features=bgraTexImageFormatsBroken
```

ANGLE, the graphics layer inside these programs, stops using BGRA images on
Qualcomm's own OpenGL ES driver, and the Linux builds need them. The flag
turns that rule off. Seen to help on Adreno 618 and Adreno 735. It isn't
needed on Mali. Reported to ANGLE as
[issue 597654374](https://issues.angleproject.org/issues/597654374).

## Chromium with `--use-angle=vulkan` falls back to software drawing

Set the screen brightness in KDE to 100%, or add
`--force-color-profile=srgb`:

```sh
chromium-browser --use-angle=vulkan --force-color-profile=srgb
```

Below 100% KWin dims the picture itself, and Chromium then takes the screen
for an HDR one and picks a deeper colour format, which ANGLE can't take in
through Vulkan on Linux. Without `--use-angle=vulkan` Chromium doesn't have
this problem, and is drawn by the GPU as well.

## Can I use my own GPU driver (Turnip, PanVK)?

Yes, for Vulkan. Put the driver's path in front of a program or a whole
session:

```sh
CHAMELEON_VULKAN_DRIVER=$HOME/drivers/turnip.so chameleon startplasma-wayland
```

It must be an Android build of the driver (the kind emulators load), not a
Linux one. If it can't be loaded, or doesn't know the phone's GPU, Chameleon
says so and uses the phone's driver; `chameleon --probe vulkan` with the
variable in front shows it. OpenGL ES stays on the phone's driver.

## Games, Wine, Box64, Steam?

Not tested by anyone here yet. Vulkan programs run on Chameleon's driver;
whether a given game or translation layer works is unknown until someone
tries it.

## Is there a pacman package?

Not yet; only the `.deb`. Termux installs that set up with pacman can't
install it directly.

## The desktop stops by itself

Press Ctrl+C in Termux to end what is left of it, then start it again.

If it happens while another app is in front, Android most likely closed part
of it to save memory or battery. In Android's settings, let both Termux and
Chameleon run in the background without battery limits; the name of that
setting differs between phones, and [dontkillmyapp.com](https://dontkillmyapp.com)
has it for most makers.

If it keeps happening, start it with `chameleon --debug-log startplasma-wayland`
and [report it](#how-do-i-report-a-problem) with that log.

## Everything is slow on a Samsung phone

Samsung's One UI can keep the desktop on the phone's slowest cores while
Chameleon is in front, because the desktop runs in Termux. Use
`chameleon-shareduid.apk` instead of `chameleon.apk`: Android then counts the
desktop as the app in front. It needs Termux from GitHub, not F-Droid, and
the normal Chameleon app has to be uninstalled first. Releases after 0.2.0
include it. On a Galaxy S22 it raised vkmark from about 650 to about 4000.

If that isn't possible, keeping Termux open in a pop-up window over the
desktop helps too.

## The desktop is slow or stutters

Some phones slow down apps that aren't on the maker's game list. Adding
both Chameleon and Termux there can help. Some phones also lower the
refresh rate a few seconds after the last touch, whatever an app asks for.

## How do I report a problem?

Open an issue with the "It doesn't work" form. It asks for the output of
`chameleon --probe` and a log made with `chameleon --debug-log`, which
usually show what went wrong.
