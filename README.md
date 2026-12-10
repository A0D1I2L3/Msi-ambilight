# msi-ambilight

A plain C library and small command-line tool for the four RGB zones of the
**MSI MysticLight MS-1565** keyboard (USB `1462:1601`) on Linux.

The core library has **no display-server dependency**. It can discover and
control the keyboard, turn screen pixels into four zone colors, and write only
the zones that changed. The optional Wayland backend adds a frame source for
compositors implementing `wlr-screencopy` (Sway, river, Wayfire, Hyprland,
and other wlroots-based compositors). Nothing in the code is specific to one
compositor or desktop setup.

- **Small:** the daemon costs roughly 0.2–0.3 % of one CPU core at 20 fps.
- **Correct colors:** averages in linear light, not gamma-encoded sRGB.
- **Smooth:** exponential temporal smoothing and a per-zone delta threshold,
  so a static desktop produces almost no USB traffic.
- **Portable API:** use the core with any pixel source (PipeWire, X11, video,
  a test pattern), or use the included Wayland capture backend.
- **Restores your colors:** on exit the CLI can paint a configurable four-zone
  color set instead of leaving the last frame.

## Components

| Component | pkg-config name | Purpose |
|---|---|---|
| `libmsi-ambilight` | `msi-ambilight` | config, hidraw control, color rendering, thresholded writes |
| `libmsi-ambilight-wayland` | `msi-ambilight-wayland` | optional `wlr-screencopy` frame source |
| `msi-ambilight` | — | foreground/background daemon and management CLI |

The CLI uses both libraries. Library users can ignore the Wayland backend
completely and feed `msa_renderer_process()` from their own capture path.

## Requirements

For the core library:

- Linux with hidraw support.
- A C compiler (`cc`/`gcc`/`clang`) and `make`.
- libc and libm. No Python, GTK/Qt, OpenRGB or external screenshot tool.

For the included Wayland backend and CLI:

- `wayland-client` development headers.
- A compositor implementing `zwlr_screencopy_manager_v1`.

On Arch:

```bash
sudo pacman -S --needed base-devel wayland
```

On Debian/Ubuntu:

```bash
sudo apt install build-essential libwayland-dev pkg-config
```

On Alpine:

```bash
sudo apk add build-base wayland-dev pkgconf
```

If you only want the core library, it builds without any Wayland headers.
On Alpine, add `linux-headers` for the kernel UAPI headers used by the
hidraw backend (`sudo apk add build-base linux-headers`).

## Build and test

```bash
make            # core + Wayland backend + CLI, in build/
make core       # only the display-server-independent core library
make test       # core unit tests and CLI smoke test
```

Manual install:

```bash
sudo make install          # /usr/local
make install-user          # ~/.local, no root needed
sudo make install-core     # only the core library, header and .pc file
```

`make install` installs the CLI, both libraries, both headers, pkg-config
files, the desktop entry, docs, the config template and the udev rule template.
It creates `~/.config/msi-ambilight/config` if it does not exist yet.
`DESTDIR` and `PREFIX` are supported for packaging.

## CLI usage

```bash
msi-ambilight                 # run in the foreground
msi-ambilight start           # start in the background
msi-ambilight stop            # stop the background instance
msi-ambilight restart         # restart it
msi-ambilight toggle          # toggle it
msi-ambilight status          # print running/stopped
msi-ambilight --test          # identify zones: 1 red, 2 green, 3 blue, 4 white
msi-ambilight --off           # turn the backlight off
msi-ambilight --restore       # paint restore_colors and exit
```

The same binary is installed as `msi-ambilight-toggle` for convenience, so a
keybinding can call it directly:

```bash
msi-ambilight-toggle
msi-ambilight-toggle start --fps 30 --brightness 80
```

Start `msi-ambilight` from your compositor's or session's autostart mechanism,
or use `msi-ambilight start`. Bind `msi-ambilight-toggle` to a key in whatever
way your compositor supports. Only one instance can run at a time; a second
foreground instance exits immediately, and `start`/`toggle` notice it.

Options override the config file:

```text
--fps N            capture rate, 1-60 (default 20)
--brightness N     maximum brightness 0-100 (default 70)
--saturation F     saturation boost (default 1.25)
--smoothing F      temporal smoothing 0-0.95 (default 0.70)
--threshold N      per-channel change needed to resend (default 3)
--reverse          mirror zone order
--y-invert         force bottom-up frames
--output NAME      Wayland output name (default: first output)
--device PATH      hidraw device (default: auto-detect)
--config PATH      configuration file (default: user config)
--no-config        ignore the configuration file
```

## Configuration

`~/.config/msi-ambilight/config` (all keys optional):

| key | default | meaning |
|---|---|---|
| `fps` | `20` | capture/update rate, 1–60 |
| `brightness` | `70` | maximum brightness, percent |
| `saturation` | `1.25` | saturation boost, `1.0` = neutral |
| `smoothing` | `0.70` | temporal EMA, 0–0.95 (higher = softer) |
| `threshold` | `3` | per-channel change needed before a zone is re-sent |
| `reverse` | `0` | set to `1` if zones appear mirrored |
| `y_invert` | `0` | force vertical inversion (rare) |
| `output` | auto | Wayland output name, e.g. `DP-1` |
| `device` | auto | hidraw path, e.g. `/dev/hidraw1` |
| `restore_colors` | empty | colors painted when the instance exits |

`restore_colors` accepts:

```ini
restore_colors = off                          # backlight off
restore_colors = FF8800                       # one color, all zones
restore_colors = 00FF00 FF0000 FF00FF 00FFFF  # zones 1..4
```

Leave it empty to keep the last synced colors when stopping.

## Library usage

Include the core header and link with `msi-ambilight`:

```c
#include <msi_ambilight.h>

msa_config cfg;
msa_config_init(&cfg);
msa_config_load(&cfg, NULL);          /* optional user config */

char error[256];
msa_device *device = msa_device_open(NULL, error, sizeof(error));
if(!device)
{
    fprintf(stderr, "%s\n", error);
    return 1;
}

msa_sync *sync = msa_sync_new(device, &cfg);

msa_rgb colors[MSA_ZONE_COUNT] =
{
    { 255, 0,   0   },
    { 0,   255, 0   },
    { 0,   0,   255 },
    { 255, 255, 255 },
};
msa_sync_apply(sync, colors);

msa_sync_free(sync);
msa_device_close(device);
```

Build it with:

```bash
cc app.c $(pkg-config --cflags --libs msi-ambilight)
```

### Rendering frames from any source

`msa_renderer_process()` needs only a borrowed XRGB8888 buffer. This is the
part that is independent of Wayland, Hyprland, X11 or any capture API:

```c
msa_frame frame =
{
    .data     = pixels,             /* uint8_t *, top row first by default */
    .width    = width,
    .height   = height,
    .stride   = stride,             /* bytes per row */
    .format   = MSA_PIXEL_XRGB8888,
    .y_invert = 0,
};

msa_renderer *renderer = msa_renderer_new(&cfg);
msa_rgb zones[MSA_ZONE_COUNT];

if(msa_renderer_process(renderer, &frame, zones) >= 0)
{
    msa_sync_apply(sync, zones);
}

msa_renderer_free(renderer);
```

A producer can be PipeWire, an X11 capture, a video decoder, a test pattern,
or anything else that can fill an XRGB8888 buffer.

### Optional Wayland capture

```c
#include <msi_ambilight_wayland.h>

msa_capture *capture = msa_capture_open(NULL, error, sizeof(error));
msa_frame    frame;

while(msa_capture_frame(capture, &frame, 1000) > 0)
{
    if(msa_renderer_process(renderer, &frame, zones) >= 0)
    {
        msa_sync_apply(sync, zones);
    }
}

msa_capture_close(capture);
```

Build this path with:

```bash
cc app.c $(pkg-config --cflags --libs msi-ambilight-wayland)
```

Use `pkg-config --static` for static linking. The Wayland library is separate,
so a program that only needs keyboard control or color rendering never links
against `libwayland-client`.

### API at a glance

| Function group | Purpose |
|---|---|
| `msa_config_*` | defaults, validation, config-file and color parsing |
| `msa_device_*` | find/open the keyboard and write zones |
| `msa_renderer_*` | frame → four colors, linear-light averaging, smoothing |
| `msa_sync_*` | delta thresholding, restore colors, safe device writes |
| `msa_capture_*` | optional `wlr-screencopy` frames (separate header/library) |

All stateful objects (`msa_device`, `msa_renderer`, `msa_sync`, `msa_capture`)
are created and freed by their matching `_new`/`_open` and `_free`/`_close`
functions. They are not internally thread-safe; use one set per thread or add
your own locking.

## Backends and portability

The core library is Linux-specific only because the hardware is reached
through hidraw. It does not know about Wayland or any compositor.

The included capture backend uses `wlr-screencopy`, which is implemented by
wlroots-based compositors. This is a protocol, not a Hyprland-specific API;
the same code path works on Sway, river, Wayfire, Hyprland and others. GNOME
and KDE do not expose `wlr-screencopy`; on those desktops, use the core library
with a PipeWire/portal or X11 frame source of your choice. No compositor
configuration is read from the environment or from a desktop-specific file.

## hidraw permissions

The library needs read/write access to `/dev/hidraw*`. Install the included
udev rule:

```bash
sudo make install-udev
```

or manually:

```bash
sudo install -m 644 data/60-msi-ambilight.rules /etc/udev/rules.d/
sudo udevadm control --reload
sudo udevadm trigger --subsystem-match=hidraw
```

The rule uses systemd-logind's `uaccess` tag. On systems without
systemd-logind, use the group rule at the bottom of the file instead, then:

```bash
sudo usermod -aG input "$USER"
```

and log out and back in.

## How it works

### Capture

`wlr-screencopy` makes the compositor copy an output into a shared-memory
buffer. The client only samples a coarse grid from that buffer, so the expensive
full-frame work stays in the compositor and client CPU usage is negligible.

### Averaging pipeline

1. **Box sampling.** Each zone is a screen strip. An even grid of about 48×40
   points per strip approximates a box-filter average at a fraction of the cost
   of averaging every pixel.

2. **Average in linear light.** sRGB values are decoded with the standard
   transfer function (`s <= 0.04045 ? s/12.92 : ((s+0.055)/1.055)^2.4`) before
   averaging. Averaging gamma-encoded pixels biases the result dark: a bright
   object on a dark background nearly disappears.

3. **Brightness** is a scale in linear space, then the result is encoded back
   to sRGB once.

4. **Saturation boost** is applied around perceptual luminance
   (`0.2126 R + 0.7152 G + 0.0722 B`) in sRGB space.

5. **Temporal smoothing** is an exponential moving average:
   `value += (new - value) * (1 - smoothing)`.

6. **Delta threshold.** Writing one zone takes two 64-byte HID feature
   reports, and each report blocks for a few milliseconds. Zones whose color
   changed by less than `threshold` are not written at all, making a static
   desktop essentially free.

### Keyboard protocol

The library sends the same feature reports as OpenRGB's
`MSIKeyboard1565Controller`:

```text
zone select:  02 01 <mask>                     mask: 01 02 04 08
mode/color:   02 02 01 EE 02 00 00 0F 01 00 | 00 R G B 64 R G B ...
              ^  ^  ^  ^^^^^ ^  ^     ^     keyframe (t,R,G,B) x2
              |  |  |  speed |  |     |
              |  |  mode = steady (1)  |
              |  packet id            report id
```

The firmware exposes only four zones and no per-LED Direct mode, which is why
per-LED effects tools cannot drive this keyboard.

## Troubleshooting

- **`cannot open /dev/hidrawN`** — install the udev rule above and re-login.
  Without systemd-logind, use the group rule described there.
- **`already running`** — one instance is active; use
  `msi-ambilight status`.
- **`compositor does not provide wlr-screencopy`** — the compositor is not
  wlroots-based or has screencopy disabled. Use the core library with another
  frame source.
- **Zones reversed** — set `reverse = 1` (or run `--reverse`).
- **Colors look washed out** — raise `saturation`; **too dim** — raise
  `brightness`; **too flickery** — raise `smoothing`.
- **Check actual cost** —
  `ps -o %cpu,rss -p "$(cat "${XDG_RUNTIME_DIR:-/tmp}/msi-ambilight.pid")"`.

## License

MIT. See [LICENSE](LICENSE).
