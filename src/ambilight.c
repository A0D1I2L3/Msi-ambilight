/*
 * msi-ambilight - screen-synced lighting for MSI MysticLight MS-1565 (4 zones)
 *
 * Capture path: wlr-screencopy (Wayland). The compositor copies the output
 * into a shared-memory buffer; we only sample a coarse grid of pixels, so
 * client CPU stays near zero.
 *
 * Averaging pipeline (see README):
 *   1. Box-sample each zone strip on an even grid
 *   2. Decode sRGB -> linear light before averaging (prevents dark bias and
 *      desaturation that plain gamma-space averaging causes)
 *   3. Average in linear light, apply brightness scale
 *   4. Encode back to sRGB, apply saturation boost around luminance
 *   5. Temporal smoothing (exponential moving average) to avoid flicker
 *   6. Delta threshold: only zones that changed are written to the keyboard
 *
 * HID protocol: MSI MS-1565 feature reports (64 bytes), same as OpenRGB's
 * MSIKeyboard1565Controller.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <wayland-client.h>

#include "wlr-screencopy-client.h"

#define ZONES 4
#define VID 0x1462
#define PID 0x1601

/* ------------------------------------------------------------------ */
/* config                                                             */
/* ------------------------------------------------------------------ */

typedef struct
{
    int      fps;
    int      brightness;     /* 0..100, scales linear light */
    double   saturation;     /* 1.0 = neutral */
    double   smoothing;      /* 0..0.95, higher = smoother */
    int      threshold;      /* per-channel delta needed to resend */
    int      reverse;        /* flip zone order */
    int      y_invert;       /* force row inversion */
    int      rotate;         /* 0 = strips left->right */
    int      restore;        /* 1 = paint restore_rgb on exit */
    uint8_t  restore_rgb[ZONES][3];
    char     device[64];
    char     output[64];
} config_t;

static config_t cfg =
{
    .fps        = 20,
    .brightness = 70,
    .saturation = 1.25,
    .smoothing  = 0.70,
    .threshold  = 3,
    .reverse    = 0,
    .y_invert   = 0,
    .rotate     = 0,
    .restore    = 0,
    .device     = "",
    .output     = "",
};

/* ------------------------------------------------------------------ */
/* HID output                                                         */
/* ------------------------------------------------------------------ */

#define HIDIOCSFEATURE_64 0xC0404806UL

static int         hid_fd = -1;
static uint8_t     sent[ZONES][3];
static int         sent_valid[ZONES];

static int find_hidraw(char *out, size_t outsz)
{
    for(int i = 0; i < 32; i++)
    {
        char path[64];
        snprintf(path, sizeof(path), "/sys/class/hidraw/hidraw%d/device/uevent", i);

        FILE *f = fopen(path, "re");
        if(!f)
        {
            continue;
        }

        char line[256];
        int  match = 0;
        while(fgets(line, sizeof(line), f))
        {
            unsigned bus, vid, pid;
            if(sscanf(line, "HID_ID=%x:%x:%x", &bus, &vid, &pid) == 3)
            {
                if(vid == VID && pid == PID)
                {
                    match = 1;
                }
            }
        }
        fclose(f);

        if(match)
        {
            snprintf(out, outsz, "/dev/hidraw%d", i);
            return 0;
        }
    }
    return -1;
}

static void hid_send(const uint8_t *pkt)
{
    uint8_t buf[64];
    memset(buf, 0, sizeof(buf));
    memcpy(buf, pkt, 64);

    if(ioctl(hid_fd, HIDIOCSFEATURE_64, buf) < 0)
    {
        /* fail silently; device may be busy */
    }
}

static void hid_set_zone(int zone, const uint8_t rgb[3])
{
    static const uint8_t masks[ZONES] = { 0x01, 0x02, 0x04, 0x08 };

    /* packet 1: select the zone */
    uint8_t sel[64];
    memset(sel, 0, sizeof(sel));
    sel[0] = 0x02;
    sel[1] = 0x01;
    sel[2] = masks[zone];
    hid_send(sel);

    /* packet 2: steady mode + color keyframes */
    uint8_t pkt[64];
    memset(pkt, 0, sizeof(pkt));
    pkt[0]  = 0x02;   /* report id            */
    pkt[1]  = 0x02;   /* packet id            */
    pkt[2]  = 0x01;   /* mode = steady/static */
    pkt[3]  = 0xEE;   /* speed low            */
    pkt[4]  = 0x02;   /* speed high           */
    pkt[7]  = 0x0F;
    pkt[8]  = 0x01;
    pkt[9]  = 0x00;   /* wave direction       */
    pkt[10] = 0x00;   /* keyframe 0: t=0      */
    pkt[11] = rgb[0];
    pkt[12] = rgb[1];
    pkt[13] = rgb[2];
    pkt[14] = 100;    /* keyframe 1: t=100    */
    pkt[15] = rgb[0];
    pkt[16] = rgb[1];
    pkt[17] = rgb[2];
    hid_send(pkt);
}

/* ------------------------------------------------------------------ */
/* shared frame state between capture and HID threads                  */
/* ------------------------------------------------------------------ */

static pthread_mutex_t lock      = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  new_frame = PTHREAD_COND_INITIALIZER;
static uint8_t         target[ZONES][3];
static int             have_frame;
static volatile int    running = 1;

static void *hid_thread(void *arg)
{
    (void)arg;
    uint8_t local[ZONES][3];

    while(running)
    {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 200000000L;
        if(until.tv_nsec >= 1000000000L)
        {
            until.tv_sec++;
            until.tv_nsec -= 1000000000L;
        }

        pthread_mutex_lock(&lock);
        while(!have_frame && running)
        {
            if(pthread_cond_timedwait(&new_frame, &lock, &until) != 0)
            {
                break;
            }
        }
        if(!running)
        {
            pthread_mutex_unlock(&lock);
            break;
        }
        if(!have_frame)
        {
            pthread_mutex_unlock(&lock);
            continue;
        }
        memcpy(local, target, sizeof(local));
        have_frame = 0;
        pthread_mutex_unlock(&lock);

        for(int z = 0; z < ZONES; z++)
        {
            int delta = 255;
            if(sent_valid[z])
            {
                delta = 0;
                for(int c = 0; c < 3; c++)
                {
                    int d = abs((int)local[z][c] - (int)sent[z][c]);
                    if(d > delta)
                    {
                        delta = d;
                    }
                }
            }
            if(delta > cfg.threshold)
            {
                hid_set_zone(z, local[z]);
                memcpy(sent[z], local[z], 3);
                sent_valid[z] = 1;
            }
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Wayland screencopy                                                 */
/* ------------------------------------------------------------------ */

#define MAX_OUTPUTS 8

typedef struct
{
    struct wl_output *obj;
    char              name[64];
} output_entry;

static output_entry outputs[MAX_OUTPUTS];
static int          output_count;
static struct wl_output *output;

static struct wl_display                    *display;
static struct wl_shm                        *shm;
static struct zwlr_screencopy_manager_v1    *screencopy_mgr;
static struct wl_buffer                     *frame_buf;

static int  buf_w, buf_h, buf_stride, buf_format;
static int  frame_ready, frame_failed, frame_flags;
static int  got_geometry;

static uint8_t *frame_data;

static int ensure_buffer(uint32_t fmt, uint32_t w, uint32_t h, uint32_t s)
{
    (void)fmt;

    if(frame_buf && (int)w == buf_w && (int)h == buf_h && (int)s == buf_stride)
    {
        return 1;
    }

    size_t size = (size_t)s * h;
    int fd = memfd_create("ambilight", MFD_CLOEXEC);
    if(fd < 0)
    {
        return 0;
    }
    if(ftruncate(fd, size) < 0)
    {
        close(fd);
        return 0;
    }

    frame_data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if(frame_data == MAP_FAILED)
    {
        frame_data = NULL;
        close(fd);
        return 0;
    }

    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    frame_buf = wl_shm_pool_create_buffer(pool, 0, w, h, s,
                                          WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);

    buf_w      = (int)w;
    buf_h      = (int)h;
    buf_stride = (int)s;

    return 1;
}

static void buf_ev(void *d, struct zwlr_screencopy_frame_v1 *f,
                   uint32_t fmt, uint32_t w, uint32_t h, uint32_t s)
{
    (void)d;
    buf_format = fmt;

    if(!ensure_buffer(fmt, w, h, s))
    {
        zwlr_screencopy_frame_v1_destroy(f);
        return;
    }

    zwlr_screencopy_frame_v1_copy(f, frame_buf);
}

static void flags_ev(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t fl)
{
    (void)d; (void)f;
    frame_flags = fl;
}

static void ready_ev(void *d, struct zwlr_screencopy_frame_v1 *f,
                     uint32_t a, uint32_t b, uint32_t c)
{
    (void)d; (void)f; (void)a; (void)b; (void)c;
    frame_ready = 1;
}

static void failed_ev(void *d, struct zwlr_screencopy_frame_v1 *f)
{
    (void)d; (void)f;
    frame_failed = 1;
}

static void damage_ev(void *d, struct zwlr_screencopy_frame_v1 *f,
                      uint32_t a, uint32_t b, uint32_t c, uint32_t e)
{
    (void)d; (void)f; (void)a; (void)b; (void)c; (void)e;
}

static void dmabuf_ev(void *d, struct zwlr_screencopy_frame_v1 *f,
                      uint32_t a, uint32_t b, uint32_t c)
{
    (void)d; (void)f; (void)a; (void)b; (void)c;
}

static void bdone_ev(void *d, struct zwlr_screencopy_frame_v1 *f)
{
    (void)d; (void)f;
}

static const struct zwlr_screencopy_frame_v1_listener frame_listener =
{
    .buffer       = buf_ev,
    .flags        = flags_ev,
    .ready        = ready_ev,
    .failed       = failed_ev,
    .damage       = damage_ev,
    .linux_dmabuf = dmabuf_ev,
    .buffer_done  = bdone_ev,
};

static void out_geometry(void *d, struct wl_output *o, int32_t x, int32_t y,
                         int32_t pw, int32_t ph, int32_t subpixel,
                         const char *make, const char *model, int32_t transform)
{
    (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph;
    (void)subpixel; (void)make; (void)model; (void)transform;
    got_geometry = 1;
}

static void out_mode(void *d, struct wl_output *o, uint32_t flags, int32_t w, int32_t h, int32_t refresh)
{
    (void)d; (void)o; (void)flags; (void)w; (void)h; (void)refresh;
}

static void out_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void out_scale(void *d, struct wl_output *o, int32_t f) { (void)d; (void)o; (void)f; }
static void out_name(void *d, struct wl_output *o, const char *name)
{
    (void)d;
    for(int i = 0; i < output_count; i++)
    {
        if(outputs[i].obj == o)
        {
            snprintf(outputs[i].name, sizeof(outputs[i].name), "%s", name);
        }
    }
}
static void out_description(void *d, struct wl_output *o, const char *desc)
{
    (void)d; (void)o; (void)desc;
}

static const struct wl_output_listener output_listener =
{
    .geometry    = out_geometry,
    .mode        = out_mode,
    .done        = out_done,
    .scale       = out_scale,
    .name        = out_name,
    .description = out_description,
};

static void reg_global(void *d, struct wl_registry *r, uint32_t name,
                       const char *iface, uint32_t ver)
{
    (void)d;

    if(!strcmp(iface, "wl_shm") && !shm)
    {
        shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    }
    else if(!strcmp(iface, "zwlr_screencopy_manager_v1") && !screencopy_mgr)
    {
        screencopy_mgr = wl_registry_bind(r, name,
                                          &zwlr_screencopy_manager_v1_interface,
                                          ver < 3 ? ver : 3);
    }
    else if(!strcmp(iface, "wl_output") && output_count < MAX_OUTPUTS)
    {
        struct wl_output *o =
            wl_registry_bind(r, name, &wl_output_interface, ver < 4 ? ver : 4);
        outputs[output_count].obj = o;
        outputs[output_count].name[0] = '\0';
        wl_output_add_listener(o, &output_listener, NULL);
        output_count++;
    }
}

static void reg_remove(void *d, struct wl_registry *r, uint32_t n)
{
    (void)d; (void)r; (void)n;
}

static const struct wl_registry_listener reg_listener = { reg_global, reg_remove };

static int dispatch_timeout(int ms)
{
    struct pollfd pfd =
    {
        .fd     = wl_display_get_fd(display),
        .events = POLLIN,
    };

    while(wl_display_prepare_read(display) != 0)
    {
        if(wl_display_dispatch_pending(display) < 0)
        {
            return -1;
        }
    }
    wl_display_flush(display);

    int r = poll(&pfd, 1, ms);
    if(r > 0)
    {
        wl_display_read_events(display);
        return wl_display_dispatch_pending(display);
    }

    wl_display_cancel_read(display);
    if(r < 0 && errno != EINTR)
    {
        return -1;
    }
    return 0;
}

static uint8_t capture_frame(void)
{
    frame_ready  = 0;
    frame_failed = 0;
    frame_flags  = 0;

    struct zwlr_screencopy_frame_v1 *fr =
        zwlr_screencopy_manager_v1_capture_output(screencopy_mgr, 0, output);

    zwlr_screencopy_frame_v1_add_listener(fr, &frame_listener, NULL);
    wl_display_flush(display);

    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);

    while(!frame_ready && !frame_failed)
    {
        if(dispatch_timeout(100) < 0)
        {
            break;
        }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if((now.tv_sec - start.tv_sec) * 1000 +
           (now.tv_nsec - start.tv_nsec) / 1000000 > 500)
        {
            break;
        }
    }

    zwlr_screencopy_frame_v1_destroy(fr);

    if(frame_failed || !frame_ready)
    {
        return 0;
    }
    return (frame_flags & 1) ? 2 : 1;
}

/* ------------------------------------------------------------------ */
/* averaging                                                          */
/* ------------------------------------------------------------------ */

static double srgb_decode_lut[256];

static void init_lut(void)
{
    for(int i = 0; i < 256; i++)
    {
        double s = i / 255.0;
        srgb_decode_lut[i] = (s <= 0.04045) ? (s / 12.92)
                                            : pow((s + 0.055) / 1.055, 2.4);
    }
}

static uint8_t srgb_encode(double lin)
{
    if(lin <= 0.0)
    {
        return 0;
    }
    if(lin >= 1.0)
    {
        return 255;
    }
    double s = (lin <= 0.0031308) ? (lin * 12.92)
                                  : (1.055 * pow(lin, 1.0 / 2.4) - 0.055);
    int v = (int)lround(s * 255.0);
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

/* Compute the zone colors from the captured frame.
   Returns 1 if the screen is not black. */
static int compute_zones(uint8_t out[ZONES][3], int inverted)
{
    int w = buf_w;
    int h = buf_h;

    if(!frame_data || w <= 0 || h <= 0 || buf_stride <= 0)
    {
        return 0;
    }

    int sw = w / ZONES;
    int step_x = sw / 48;
    int step_y = h / 40;
    if(step_x < 2) step_x = 2;
    if(step_y < 2) step_y = 2;

    int any = 0;

    for(int z = 0; z < ZONES; z++)
    {
        int x0 = z * sw;
        int x1 = (z == ZONES - 1) ? w : (z + 1) * sw;

        double sr = 0.0, sg = 0.0, sb = 0.0;
        long   n  = 0;

        for(int y = 0; y < h; y += step_y)
        {
            int row = inverted ? (h - 1 - y) : y;
            const uint32_t *line =
                (const uint32_t *)(frame_data + (size_t)row * buf_stride);

            for(int x = x0; x < x1; x += step_x)
            {
                uint32_t px = line[x];
                sr += srgb_decode_lut[(px >> 16) & 0xFF];
                sg += srgb_decode_lut[(px >> 8) & 0xFF];
                sb += srgb_decode_lut[px & 0xFF];
                n++;
            }
        }

        if(n == 0)
        {
            n = 1;
        }

        double lin[3] =
        {
            sr / n * (cfg.brightness / 100.0),
            sg / n * (cfg.brightness / 100.0),
            sb / n * (cfg.brightness / 100.0),
        };

        double rgb[3] =
        {
            srgb_encode(lin[0]),
            srgb_encode(lin[1]),
            srgb_encode(lin[2]),
        };

        /* saturation boost around perceptual luminance */
        double lum = 0.2126 * rgb[0] + 0.7152 * rgb[1] + 0.0722 * rgb[2];
        for(int c = 0; c < 3; c++)
        {
            double v = lum + (rgb[c] - lum) * cfg.saturation;
            if(v < 0.0) v = 0.0;
            if(v > 255.0) v = 255.0;
            out[z][c] = (uint8_t)lround(v);
            if(out[z][c] > 6)
            {
                any = 1;
            }
        }
    }

    return any;
}

static void smooth(uint8_t dst[ZONES][3], const uint8_t src[ZONES][3], int reset)
{
    static double state[ZONES][3];

    double a = 1.0 - cfg.smoothing;

    for(int z = 0; z < ZONES; z++)
    {
        for(int c = 0; c < 3; c++)
        {
            if(reset)
            {
                state[z][c] = src[z][c];
            }
            else
            {
                state[z][c] += (src[z][c] - state[z][c]) * a;
            }
            double v = state[z][c];
            dst[z][c] = (uint8_t)(v < 0.0 ? 0.0 : (v > 255.0 ? 255.0 : v + 0.5));
        }
    }
}

/* ------------------------------------------------------------------ */
/* config / CLI                                                       */
/* ------------------------------------------------------------------ */

static void trim(char *s)
{
    char *p = s;
    while(*p == ' ' || *p == '\t')
    {
        p++;
    }
    memmove(s, p, strlen(p) + 1);

    size_t n = strlen(s);
    while(n > 0 && (s[n - 1] == '\n' || s[n - 1] == ' ' || s[n - 1] == '\t'))
    {
        s[--n] = '\0';
    }
}

static int hex_digit(char c)
{
    if(c >= '0' && c <= '9') return c - '0';
    if(c >= 'a' && c <= 'f') return c - 'a' + 10;
    if(c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Parse "#RRGGBB" or "RRGGBB". */
static int parse_hex_rgb(const char *s, uint8_t out[3])
{
    if(*s == '#') s++;
    if(strlen(s) != 6) return 0;

    for(int i = 0; i < 3; i++)
    {
        int hi = hex_digit(s[i * 2]);
        int lo = hex_digit(s[i * 2 + 1]);
        if(hi < 0 || lo < 0) return 0;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 1;
}

/*
 * restore_colors accepts:
 *   off | black        -> all zones off
 *   RRGGBB             -> same color for all four zones
 *   RRGGBB RRGGBB RRGGBB RRGGBB   -> zones 1..4
 * Empty / missing leaves the keyboard on its last synced colors.
 */
static void parse_restore_colors(const char *val)
{
    cfg.restore = 0;
    memset(cfg.restore_rgb, 0, sizeof(cfg.restore_rgb));

    if(!*val) return;

    if(!strcasecmp(val, "off") || !strcasecmp(val, "black"))
    {
        cfg.restore = 1;   /* already zeroed = black */
        return;
    }

    char buf[256];
    snprintf(buf, sizeof(buf), "%s", val);

    uint8_t cols[ZONES][3];
    int n = 0;
    char *save = NULL;
    char *tok = strtok_r(buf, " ,\t", &save);

    while(tok)
    {
        if(n >= ZONES)
        {
            fprintf(stderr, "msi-ambilight: restore_colors: too many values, using first %d\n", ZONES);
            break;
        }
        if(!parse_hex_rgb(tok, cols[n]))
        {
            fprintf(stderr, "msi-ambilight: restore_colors: bad color '%s'\n", tok);
            return;
        }
        n++;
        tok = strtok_r(NULL, " ,\t", &save);
    }

    if(n == 1)
    {
        for(int z = 0; z < ZONES; z++) memcpy(cols[z], cols[0], 3);
    }
    else if(n != ZONES)
    {
        fprintf(stderr, "msi-ambilight: restore_colors: need 1 or %d colors\n", ZONES);
        return;
    }

    memcpy(cfg.restore_rgb, cols, sizeof(cols));
    cfg.restore = 1;
}

static void load_config(void)
{
    const char *home = getenv("HOME");
    if(!home)
    {
        return;
    }

    char path[512];
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if(xdg && *xdg)
    {
        snprintf(path, sizeof(path), "%s/msi-ambilight/config", xdg);
    }
    else
    {
        snprintf(path, sizeof(path), "%s/.config/msi-ambilight/config", home);
    }

    FILE *f = fopen(path, "re");
    if(!f)
    {
        return;
    }

    char line[512];
    while(fgets(line, sizeof(line), f))
    {
        char *eq = strchr(line, '=');
        if(!eq)
        {
            continue;
        }
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        trim(key);
        trim(val);

        if(!strcmp(key, "fps"))              cfg.fps = atoi(val);
        else if(!strcmp(key, "brightness"))  cfg.brightness = atoi(val);
        else if(!strcmp(key, "saturation"))  cfg.saturation = atof(val);
        else if(!strcmp(key, "smoothing"))   cfg.smoothing = atof(val);
        else if(!strcmp(key, "threshold"))   cfg.threshold = atoi(val);
        else if(!strcmp(key, "reverse"))     cfg.reverse = atoi(val);
        else if(!strcmp(key, "y_invert"))    cfg.y_invert = atoi(val);
        else if(!strcmp(key, "device"))      snprintf(cfg.device, sizeof(cfg.device), "%s", val);
        else if(!strcmp(key, "output"))      snprintf(cfg.output, sizeof(cfg.output), "%s", val);
        else if(!strcmp(key, "restore_colors")) parse_restore_colors(val);
    }
    fclose(f);

    if(cfg.fps < 1) cfg.fps = 1;
    if(cfg.fps > 60) cfg.fps = 60;
    if(cfg.brightness < 0) cfg.brightness = 0;
    if(cfg.brightness > 100) cfg.brightness = 100;
    if(cfg.smoothing < 0.0) cfg.smoothing = 0.0;
    if(cfg.smoothing > 0.95) cfg.smoothing = 0.95;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
        "usage: %s [options]\n"
        "  --fps N            capture/update rate (default 20)\n"
        "  --brightness N     max brightness 0-100 (default 70)\n"
        "  --saturation F     color saturation boost (default 1.25)\n"
        "  --smoothing F      0..0.95 temporal smoothing (default 0.70)\n"
        "  --threshold N      per-channel change needed to resend (default 3)\n"
        "  --reverse          flip zone order\n"
        "  --output NAME      monitor name (default: first output)\n"
        "  --device PATH      hidraw device (default: auto-detect)\n"
        "  --test             identify zones (lights each zone in turn)\n"
        "  --off              turn the keyboard backlight off\n"
        "  --restore          apply restore_colors from the config\n",
        argv0);
}

/* ------------------------------------------------------------------ */
/* test / off                                                         */
/* ------------------------------------------------------------------ */

static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static void mode_test(void)
{
    static const uint8_t cols[ZONES][3] =
    {
        { 255, 0,   0   },
        { 0,   255, 0   },
        { 0,   0,   255 },
        { 255, 255, 255 },
    };

    printf("Lighting each zone for 1.5 s: zone 1 red, 2 green, 3 blue, 4 white\n");
    fflush(stdout);
    for(int z = 0; z < ZONES; z++)
    {
        hid_set_zone(z, cols[z]);
        sleep_ms(1500);
    }
    printf("done\n");
}

static void mode_off(void)
{
    uint8_t black[3] = { 0, 0, 0 };
    for(int z = 0; z < ZONES; z++)
    {
        hid_set_zone(z, black);
    }
}

static void apply_restore(void)
{
    if(!cfg.restore)
    {
        return;
    }
    for(int z = 0; z < ZONES; z++)
    {
        hid_set_zone(z, cfg.restore_rgb[z]);
    }
}

/* ------------------------------------------------------------------ */
/* main                                                               */
/* ------------------------------------------------------------------ */

static void on_signal(int sig)
{
    (void)sig;
    running = 0;
}

int main(int argc, char **argv)
{
    int test = 0;
    int off  = 0;
    int restore_only = 0;

    load_config();

    for(int i = 1; i < argc; i++)
    {
        if(!strcmp(argv[i], "--test"))            test = 1;
        else if(!strcmp(argv[i], "--off"))        off = 1;
        else if(!strcmp(argv[i], "--restore"))    restore_only = 1;
        else if(!strcmp(argv[i], "--reverse"))    cfg.reverse = 1;
        else if(!strcmp(argv[i], "--fps") && i + 1 < argc)          cfg.fps = atoi(argv[++i]);
        else if(!strcmp(argv[i], "--brightness") && i + 1 < argc)   cfg.brightness = atoi(argv[++i]);
        else if(!strcmp(argv[i], "--saturation") && i + 1 < argc)   cfg.saturation = atof(argv[++i]);
        else if(!strcmp(argv[i], "--smoothing") && i + 1 < argc)    cfg.smoothing = atof(argv[++i]);
        else if(!strcmp(argv[i], "--threshold") && i + 1 < argc)    cfg.threshold = atoi(argv[++i]);
        else if(!strcmp(argv[i], "--device") && i + 1 < argc)       snprintf(cfg.device, sizeof(cfg.device), "%s", argv[++i]);
        else if(!strcmp(argv[i], "--output") && i + 1 < argc)       snprintf(cfg.output, sizeof(cfg.output), "%s", argv[++i]);
        else if(!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(argv[0]); return 0; }
        else { usage(argv[0]); return 1; }
    }

    char dev[64];
    if(cfg.device[0])
    {
        snprintf(dev, sizeof(dev), "%s", cfg.device);
    }
    else if(find_hidraw(dev, sizeof(dev)) < 0)
    {
        fprintf(stderr, "msi-ambilight: MSI MysticLight MS-1565 (1462:1601) not found\n");
        return 1;
    }

    hid_fd = open(dev, O_RDWR);
    if(hid_fd < 0)
    {
        fprintf(stderr, "msi-ambilight: cannot open %s: %s\n", dev, strerror(errno));
        return 1;
    }

    if(off)
    {
        mode_off();
        return 0;
    }

    if(test)
    {
        mode_test();
        return 0;
    }

    if(restore_only)
    {
        apply_restore();
        return 0;
    }

    /* single instance lock */
    char lockpath[512];
    const char *rt = getenv("XDG_RUNTIME_DIR");
    snprintf(lockpath, sizeof(lockpath), "%s/msi-ambilight.lock",
             rt ? rt : "/tmp");
    int lockfd = open(lockpath, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if(lockfd < 0 || flock(lockfd, LOCK_EX | LOCK_NB) != 0)
    {
        fprintf(stderr, "msi-ambilight: already running\n");
        return 0;
    }

    init_lut();

    signal(SIGPIPE, SIG_IGN);

    display = wl_display_connect(NULL);
    if(!display)
    {
        fprintf(stderr, "msi-ambilight: cannot connect to Wayland (is WAYLAND_DISPLAY set?)\n");
        return 1;
    }

    struct wl_registry *reg = wl_display_get_registry(display);
    wl_registry_add_listener(reg, &reg_listener, NULL);
    wl_display_roundtrip(display);
    wl_display_roundtrip(display);

    if(!screencopy_mgr)
    {
        fprintf(stderr, "msi-ambilight: compositor does not support wlr-screencopy\n");
        return 1;
    }
    if(output_count == 0)
    {
        fprintf(stderr, "msi-ambilight: no output found\n");
        return 1;
    }
    if(!shm)
    {
        fprintf(stderr, "msi-ambilight: no wl_shm\n");
        return 1;
    }

    /* Pick the requested output, or the first one. */
    output = NULL;
    if(cfg.output[0])
    {
        for(int i = 0; i < output_count; i++)
        {
            if(!strcmp(outputs[i].name, cfg.output))
            {
                output = outputs[i].obj;
            }
        }
        if(!output)
        {
            fprintf(stderr, "msi-ambilight: output '%s' not found\n", cfg.output);
            return 1;
        }
    }
    else
    {
        output = outputs[0].obj;
    }

    signal(SIGINT,  on_signal);
    signal(SIGTERM, on_signal);

    pthread_t hid_tid;
    if(pthread_create(&hid_tid, NULL, hid_thread, NULL) != 0)
    {
        fprintf(stderr, "msi-ambilight: cannot start HID thread\n");
        return 1;
    }

    long period_ns = 1000000000L / cfg.fps;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);

    int first = 1;

    while(running)
    {
        uint8_t res = capture_frame();

        if(res)
        {
            uint8_t src[ZONES][3];
            uint8_t dst[ZONES][3];

            int inverted = cfg.y_invert || (res == 2);
            compute_zones(src, inverted);

            if(cfg.reverse)
            {
                uint8_t tmp[3];
                memcpy(tmp, src[0], 3); memcpy(src[0], src[3], 3); memcpy(src[3], tmp, 3);
                memcpy(tmp, src[1], 3); memcpy(src[1], src[2], 3); memcpy(src[2], tmp, 3);
            }

            smooth(dst, src, first);
            first = 0;

            pthread_mutex_lock(&lock);
            memcpy(target, dst, sizeof(target));
            have_frame = 1;
            pthread_cond_signal(&new_frame);
            pthread_mutex_unlock(&lock);
        }

        next.tv_nsec += period_ns;
        while(next.tv_nsec >= 1000000000L)
        {
            next.tv_sec++;
            next.tv_nsec -= 1000000000L;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);

        /* if we fell behind (e.g. screencopy stalled), resync */
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if(now.tv_sec > next.tv_sec ||
           (now.tv_sec == next.tv_sec && now.tv_nsec > next.tv_nsec + period_ns))
        {
            next = now;
        }
    }

    pthread_join(hid_tid, NULL);

    apply_restore();

    wl_display_disconnect(display);
    close(hid_fd);

    return 0;
}
