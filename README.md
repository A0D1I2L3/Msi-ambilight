# msi-ambilight

Screen-synced lighting for the four RGB zones of the **MSI MysticLight
MS-1565** keyboard (USB `1462:1601`) on Wayland.

Each zone shows the average color of the matching vertical strip of the
screen: zone 1 is the leftmost quarter, zone 4 the rightmost. It is a small
C daemon that talks to the keyboard's hidraw node directly, so **OpenRGB is
not required**.

- **Cheap:** about 0.2–0.3 % of one CPU core at 20 fps.
- **Correct colors:** averages in linear light, not gamma-encoded sRGB.
- **Smooth:** exponential temporal smoothing with a per-zone update
  threshold, so static screens produce almost no USB traffic.
- **Restores your colors:** when you toggle it off, it paints a configurable
  four-zone color set instead of leaving the last frame.

## Requirements

- Linux with a Wayland compositor that implements `wlr-screencopy`
  (Hyprland, Sway, river, Wayfire, …).
- The MS-1565 keyboard.
- Build tools: a C compiler (`cc`/`gcc`), `make`, and the
  `wayland-client` development headers. `pkg-config` is optional.
- No Python, GTK/Qt, OpenRGB, PipeWire or external screenshot tool.

On Arch:

```bash
sudo pacman -S --needed base-devel wayland
```

## Portability

- **Runtime:** Linux and `libwayland-client`, which is present on every
  Wayland system. The daemon links only libc, libm and libwayland-client.
- **Compositor:** capture uses `wlr-screencopy`, implemented by
  wlroots-based compositors (Hyprland, Sway, river, Wayfire, …). GNOME and
  KDE do not expose it. Supporting them would require a PipeWire capture
  path, which adds far more dependencies than this whole tool, so it is
  intentionally out of scope.
- **Build:** CI builds against both glibc (Ubuntu) and musl (Alpine). The
  helper scripts are POSIX `sh`, not bash.
- **Protocol bindings:** the generated Wayland files are committed, so
  `wayland-scanner` is only needed if you change the protocol XML
  (`make regen-protocol`).

## Build and install

```bash
./install.sh
```

or manually:

```bash
make
make install
```

`make install` puts the daemon and toggle in `~/.local/bin`, adds the
**MSI Ambilight** launcher entry, and creates
`~/.config/msi-ambilight/config` if it does not exist yet. Use
`make install PREFIX=/usr/local` for a system-wide location.

### Prebuilt binary

Tagged releases include a tarball with the binary, toggle script, config
template, udev rule and docs. It is built on Ubuntu 22.04 (x86_64) for broad
glibc compatibility and still needs `libwayland-client` at runtime.

### hidraw permissions

The daemon needs read/write access to `/dev/hidraw*`. `install.sh` installs
this udev rule when it can, otherwise run the commands it prints:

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

## Usage

```bash
msi-ambilight-toggle              # toggle on/off (notification shows state)
msi-ambilight-toggle start        # start with defaults
msi-ambilight-toggle start --fps 30 --brightness 80
msi-ambilight-toggle stop
msi-ambilight-toggle status
msi-ambilight --test              # identify zones: 1 red, 2 green, 3 blue, 4 white
msi-ambilight --off               # backlight off
msi-ambilight --restore           # paint restore_colors and exit
```

Click **MSI Ambilight** in the application launcher, or bind the toggle in
your compositor.

Hyprland:

```
bind = SUPER SHIFT, K, exec, msi-ambilight-toggle
```

Sway:

```
bindsym $mod+Shift+k exec msi-ambilight-toggle
```

Optional autostart (Hyprland):

```
exec-once = msi-ambilight
```

Only one daemon can run at a time; a second instance exits immediately.

## Configuration

`~/.config/msi-ambilight/config` (all keys optional):

| key              | default | meaning |
|------------------|---------|---------|
| `fps`            | `20`    | capture/update rate, 1–60 |
| `brightness`     | `70`    | maximum brightness, percent |
| `saturation`     | `1.25`  | saturation boost, `1.0` = neutral |
| `smoothing`      | `0.70`  | temporal EMA, 0–0.95 (higher = softer) |
| `threshold`      | `3`     | per-channel change needed before a zone is re-sent |
| `reverse`        | `0`     | set to `1` if zones appear mirrored |
| `y_invert`       | `0`     | force vertical inversion (rare) |
| `output`         | auto    | monitor name, e.g. `DP-1` |
| `device`         | auto    | hidraw path, e.g. `/dev/hidraw1` |
| `restore_colors` | empty   | colors painted when the daemon exits |

`restore_colors` accepts:

```ini
restore_colors = off                          # backlight off
restore_colors = FF8800                       # one color, all zones
restore_colors = 00FF00 FF0000 FF00FF 00FFFF  # zones 1..4
```

Leave it empty to keep the last synced colors when toggling off.

CLI flags override the file: `--fps`, `--brightness`, `--saturation`,
`--smoothing`, `--threshold`, `--reverse`, `--output`, `--device`.

## How it works

### Capture

`wlr-screencopy` makes the compositor copy an output into a shared-memory
buffer. The client only samples a coarse grid from that buffer, so the
expensive full-frame work stays in the compositor and client CPU usage is
negligible. A 1920×1080 output is captured at native resolution by default;
downscaled screencopy buffers are not accepted by every compositor.

### Averaging pipeline

1. **Box sampling.** Each zone is a screen strip (for 1920 px, 480 px wide).
   An even grid of about 48×40 points per strip approximates a box-filter
   average at a fraction of the cost of averaging every pixel.

2. **Average in linear light.** sRGB values are decoded with the standard
   transfer function (`s <= 0.04045 ? s/12.92 : ((s+0.055)/1.055)^2.4`)
   before averaging. Averaging gamma-encoded pixels biases the result dark:
   a bright object on a dark background nearly disappears. Hyperion/HyperHDR
   also do their color math in linear light for this reason.

3. **Brightness** is a scale in linear space, then the result is encoded back
   to sRGB once.

4. **Saturation boost** is applied around perceptual luminance
   (`0.2126 R + 0.7152 G + 0.0722 B`) in sRGB space. This is the same idea as
   Hyperion's `saturationGain` (typically 1.2–1.5).

5. **Temporal smoothing** is an exponential moving average:
   `value += (new - value) * (1 - smoothing)`. At 20 fps, `0.70` is roughly
   160 ms, which removes flicker without visible lag.

6. **Delta threshold.** Writing one zone takes two 64-byte HID feature
   reports, and each report blocks for a few milliseconds. Zones whose color
   changed by less than `threshold` are not written at all, making a static
   desktop essentially free.

### Keyboard protocol

The daemon sends the same feature reports as OpenRGB's
`MSIKeyboard1565Controller`:

```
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
  Without systemd-logind, use the `input` group rule described there.
- **`already running`** — one instance is active; use
  `msi-ambilight-toggle status`.
- **`compositor does not support wlr-screencopy`** — the compositor is not
  wlroots-based or has screencopy disabled.
- **Zones reversed** — set `reverse = 1` (or run `--reverse`).
- **Colors look washed out** — raise `saturation`; **too dim** — raise
  `brightness`; **too flickery** — raise `smoothing`.
- **Check actual cost** — `ps -o %cpu,rss -p "$(cat
  "${XDG_RUNTIME_DIR:-/tmp}/msi-ambilight.pid")"`.

## License

MIT. See [LICENSE](LICENSE).
