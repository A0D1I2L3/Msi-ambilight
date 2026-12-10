/*
 * msi-ambilight - C library for the MSI MysticLight MS-1565 RGB keyboard
 *
 * The core library is display-server independent:
 *
 *   msa_config     configuration defaults, validation and file parsing
 *   msa_device     hidraw discovery and the four-zone HID protocol
 *   msa_renderer   screen frame -> four zone colors (linear-light averaging)
 *   msa_sync       delta thresholding and safe writes to the device
 *
 * A caller that already has pixels (PipeWire, X11, a video file, a test
 * pattern, ...) only needs msa_renderer + msa_sync.  The optional Wayland
 * capture backend lives in <msi_ambilight_wayland.h>.
 */

#ifndef MSI_AMBILIGHT_H
#define MSI_AMBILIGHT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MSA_VERSION_MAJOR 1
#define MSA_VERSION_MINOR 0
#define MSA_VERSION_PATCH 0
#define MSA_VERSION_STRING "1.0.0"

#define MSA_ZONE_COUNT 4
#define MSA_DEVICE_VID 0x1462
#define MSA_DEVICE_PID 0x1601

/* One keyboard zone color. */
typedef struct msa_rgb
{
    uint8_t r;
    uint8_t g;
    uint8_t b;
} msa_rgb;

/* Pixel layout of a frame handed to msa_renderer_process().
 * XRGB8888 is the layout used by wl_shm and most screen capture APIs:
 * little-endian 0xXXRRGGBB. */
typedef enum msa_pixel_format
{
    MSA_PIXEL_XRGB8888 = 1
} msa_pixel_format;

/* A borrowed view of one image. data is valid until the producer says
 * otherwise; the renderer never writes to it. */
typedef struct msa_frame
{
    const uint8_t     *data;
    int                width;
    int                height;
    int                stride;   /* bytes per row */
    msa_pixel_format   format;
    int                y_invert; /* 1 if the frame is bottom-up */
} msa_frame;

/* All keys are optional.  Use msa_config_init(), then optionally
 * msa_config_load(), then override with your own values. */
typedef struct msa_config
{
    int      fps;             /* capture rate, 1..60 */
    int      brightness;      /* 0..100, applied in linear light */
    double   saturation;      /* 0..10, 1.0 = neutral */
    double   smoothing;       /* 0..0.95 EMA, higher = smoother */
    int      threshold;       /* per-channel delta needed to resend */
    int      reverse;         /* 1 = mirror zone order */
    int      y_invert;        /* 1 = force bottom-up frames */
    int      restore;         /* 1 = default restore_colors are valid */
    msa_rgb  restore_colors[MSA_ZONE_COUNT];
    char     device[128];     /* empty = auto-detect */
    char     output[128];     /* empty = first Wayland output */
} msa_config;

const char *msa_version(void);

/* ------------------------------------------------------------------ */
/* configuration                                                      */
/* ------------------------------------------------------------------ */

void msa_config_init(msa_config *config);
void msa_config_validate(msa_config *config);

/* Writes $XDG_CONFIG_HOME/msi-ambilight/config (or ~/.config/...).
 * Returns 0 on success, -1 if no config directory can be determined. */
int msa_config_default_path(char *buffer, size_t size);

/* Overlays the file on top of the current config.  If path is NULL the
 * default path is used.  Returns 0 on success, -1 on an explicit file that
 * cannot be read or contains an invalid restore_colors value.  A missing
 * default file is not an error. */
int msa_config_load(msa_config *config, const char *path);

/* "#RRGGBB" or "RRGGBB".  Returns 0 on success, -1 on bad input. */
int msa_config_parse_color(const char *text, msa_rgb *color);

/* "off"/"black", one color for all zones, or exactly four colors.
 * Returns 0 on success, -1 on bad input. */
int msa_config_parse_restore_colors(msa_config *config, const char *text);

/* ------------------------------------------------------------------ */
/* hidraw device                                                      */
/* ------------------------------------------------------------------ */

typedef struct msa_device msa_device;

/* Scans /sys/class/hidraw for 1462:1601.
 * Returns 0 and fills path on success, -1 if not found. */
int msa_device_find(char *path, size_t size);

/* Opens path, or auto-detects when path is NULL/empty.
 * Returns NULL and fills error on failure. */
msa_device *msa_device_open(const char *path, char *error, size_t error_size);
void        msa_device_close(msa_device *device);
const char *msa_device_path(const msa_device *device);

/* Zone 0 is the leftmost.  Returns 0 on success, -1 on error. */
int msa_device_set_zone(msa_device *device, int zone, msa_rgb color);
int msa_device_set_all(msa_device *device,
                       const msa_rgb colors[MSA_ZONE_COUNT]);
int msa_device_off(msa_device *device);

/* ------------------------------------------------------------------ */
/* frame -> zone colors                                               */
/* ------------------------------------------------------------------ */

typedef struct msa_renderer msa_renderer;

/* config may be NULL to use defaults.  The renderer copies the config. */
msa_renderer *msa_renderer_new(const msa_config *config);
void          msa_renderer_free(msa_renderer *renderer);

/* Forget temporal smoothing state.  The next processed frame is used as-is. */
void msa_renderer_reset(msa_renderer *renderer);

/* Returns 1 if the resulting image is not black, 0 if black, -1 on a bad
 * frame.  out receives four colors in display order (after reverse). */
int msa_renderer_process(msa_renderer *renderer, const msa_frame *frame,
                         msa_rgb out[MSA_ZONE_COUNT]);

/* ------------------------------------------------------------------ */
/* thresholded device writes                                          */
/* ------------------------------------------------------------------ */

typedef struct msa_sync msa_sync;

/* device is borrowed.  config may be NULL to use defaults. */
msa_sync *msa_sync_new(msa_device *device, const msa_config *config);
void      msa_sync_free(msa_sync *sync);

/* Forget which colors were last written. */
void msa_sync_reset(msa_sync *sync);

/* Writes only zones whose color changed by more than threshold.
 * Returns the number of zones written (0..MSA_ZONE_COUNT) or -1 on error. */
int msa_sync_apply(msa_sync *sync, const msa_rgb colors[MSA_ZONE_COUNT]);

/* Applies config.restore_colors if config.restore is set.
 * Returns the number of zones written (0..MSA_ZONE_COUNT) or -1 on error. */
int msa_sync_apply_restore(msa_sync *sync);

#ifdef __cplusplus
}
#endif

#endif /* MSI_AMBILIGHT_H */
