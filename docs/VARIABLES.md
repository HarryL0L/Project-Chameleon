# Environment variables

Every variable that Chameleon itself reads and that is meant to be set by
hand. None of them is needed for a normal session: the defaults are what
Chameleon is tested with.

Put a variable in front of the command that starts the session:

```sh
CHAMELEON_LOG=0 chameleon startplasma-wayland
```

The programs of the session inherit it. Those marked *program* can also be
set for one program inside a running session; all others are read when the
session starts.

## Log

| Variable | What it does |
|---|---|
| `CHAMELEON_LOG=0` | Leaves out the lines that only tell what goes on (a program opened the card, the mode changed, frame counts every 5 s). Errors, refusals and warnings are still printed. Not set: every line. *program* |
| `CHAMELEON_DEBUG_DIR=DIR` | Where `chameleon --debug-log` puts its file. Default: the home directory. |
| `CHAMELEON_CRASH=0` | No crash report (signal, last GL call, backtrace) when a program using the card crashes. *program* |

`CHAMELEON_LOG` covers only Chameleon's own lines, those that start with
`chameleon`. KWin, Plasma and the apps print what they always print; Qt and
KDE programs have
[`QT_LOGGING_RULES`](https://doc.qt.io/qt-6/qloggingcategory.html) for that.

For more than the normal log, record the session with
`chameleon --debug-log startplasma-wayland`. The recording has every line,
whatever `CHAMELEON_LOG` says.

## Screen

| Variable | What it does |
|---|---|
| `CHAMELEON_WAIT=SECONDS` | How long a start waits for the Chameleon app to tell its screen. Default: 30. |
| `CHAMELEON_MODE=WxH@HZ` | The screen to assume when the app hasn't told by then, such as `1080x2400@120`. Default: `1080x1920@60`. |
| `CHAMELEON_DPI=N` | Pixels per inch, for the monitor size that desktops choose their default scale by. Default: 400. |
| `CHAMELEON_RESIZE=0` | The desktop keeps its first size and the app scales it, instead of following the app's window (rotation, keyboard). |
| `CHAMELEON_CURSOR_PLANE=0` | No cursor plane: the desktop draws the pointer into its frames. `1` offers the plane even to an app that doesn't know it. Default: when the app can show it. |

## GPU

| Variable | What it does |
|---|---|
| `CHAMELEON_VULKAN_DRIVER=/path/driver.so` | An Android build of another Vulkan driver (Turnip, PanVK) in place of the phone's own. *program* |
| `CHAMELEON_VULKAN=0` | The session without Chameleon's Vulkan driver. |
| `CHAMELEON_VULKAN=all` | Every installed Vulkan driver is listed next to Chameleon's. By default only a software one is. |
| `CHAMELEON_EGL_QT=mesa` | Leaves the windows of Qt programs built for desktop OpenGL to Mesa. *program* |
| `CHAMELEON_EGL_DEFAULT=1` | Chameleon's EGL also answers for the default display, which it otherwise leaves to the other drivers. *program* |

## CPU

| Variable | What it does |
|---|---|
| `CHAMELEON_CPUS=all` | The session on every core. By default it runs on all but the slowest kind. |
| `CHAMELEON_CPUS=4-7` | The session on these cores. Lists such as `4-6,7` work too. |

## For finding a problem

These turn off one thing Chameleon does, to see whether it is the cause. If
one of them helps, please
[report it](https://github.com/HarryL0L/Project-Chameleon/issues): it should
have worked without.

| Variable | What it does |
|---|---|
| `CHAMELEON_SYNC_WAIT=1` | Programs wait for the GPU before they hand a frame on, instead of handing on its fence. *program* |
| `CHAMELEON_EARLY_FLIP=0` | A frame counts as shown only when Android has taken it. |
| `CHAMELEON_ANDROID_QUEUE=1` or `2` | How many frames may wait in Android. Default: chosen by what the phone's Android can do. |
| `CHAMELEON_PRESENT_WAIT=1` | Offers Vulkan programs waiting for a frame to be shown (`VK_KHR_present_id`, `VK_KHR_present_wait`). A game may answer faster to input, but one that waits for every frame can run at half the frame rate in a Wayland window. *program* |
| `CHAMELEON_VULKAN_WSI=android` | Vulkan windows on Android's own swapchain instead of Chameleon's. *program* |
| `CHAMELEON_ANDROID_NAMESPACE=0` | Android's libraries are loaded among the program's own instead of apart from them. *program* |
| `CHAMELEON_GL_HIDE="NAME NAME"` | OpenGL ES extensions to hide from programs, in place of the default; empty hides none. By default only `GL_EXT_disjoint_timer_query` is hidden, where its times can't be made right. *program* |
| `CHAMELEON_GL_BOUNCE=0` | Textures are uploaded straight from the program's memory, without the copy that some drivers need for tagged pointers. *program* |
| `CHAMELEON_GL_UPLOAD_UNBIND=0` | The framebuffer stays bound while a texture is uploaded. *program* |
| `CHAMELEON_EGL_KEEP="robust priority"` | Passes a program's wish for a robust or a high-priority GPU context on to the driver. By default both are dropped: a Mali driver crashed with them. *program* |
| `CHAMELEON_OWN_FILES=refuse` | When Android refuses a program a look at one of its own open files, it stays refused. By default it is answered, since Chromium stops otherwise. *program* |

## Names and paths

Set by Chameleon itself; there is seldom a reason to change them.

| Variable | What it does |
|---|---|
| `CHAMELEON_SOCKET=PATH` | The socket between the session and the app. |
| `CHAMELEON_WAYLAND_SOCKET=PATH` | The compositor's Wayland socket, for one that Chameleon doesn't find by itself. |
| `CHAMELEON_DRM_CARD=N`, `CHAMELEON_DRM_RENDER=N` | The numbers of the card's nodes, `/dev/dri/cardN` and `/dev/dri/renderDN`. Default: the first ones the phone doesn't use itself. |

Chameleon also sets `LIBSEAT_BACKEND=noop` and `XDG_SESSION_TYPE=tty` for a
session, unless they are already set.
