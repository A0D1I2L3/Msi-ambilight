/*
 * Optional Wayland capture backend using wlr-screencopy.
 *
 * This works with compositors that implement zwlr_screencopy_manager_v1
 * (wlroots-based compositors such as Sway, river, Wayfire and Hyprland).
 * It is a convenience backend only; callers with another frame source can
 * use msa_renderer_process() directly and ignore this file.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "msi_ambilight_wayland.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <wayland-client.h>

#include "wlr-screencopy-client.h"

#define CAPTURE_MAX_OUTPUTS 16

typedef struct capture_output
{
    struct wl_output *object;
    char              name[64];
} capture_output;

struct msa_capture
{
    struct wl_display                 *display;
    struct wl_registry                *registry;
    struct wl_shm                     *shm;
    struct zwlr_screencopy_manager_v1 *manager;

    capture_output  outputs[CAPTURE_MAX_OUTPUTS];
    int             output_count;

    struct wl_output *output;
    char              output_name[64];

    struct wl_buffer *buffer;
    uint8_t          *data;
    size_t            size;
    int               width;
    int               height;
    int               stride;
};

typedef struct frame_state
{
    msa_capture                        *capture;
    struct zwlr_screencopy_frame_v1    *frame;
    int                                 ready;
    int                                 failed;
    int                                 flags;
} frame_state;

static void set_error(char *buffer, size_t size, const char *format, ...)
{
    va_list args;

    if(!buffer || size == 0)
    {
        return;
    }

    va_start(args, format);
    vsnprintf(buffer, size, format, args);
    va_end(args);
}

static void destroy_buffer(msa_capture *capture)
{
    if(!capture)
    {
        return;
    }

    if(capture->buffer)
    {
        wl_buffer_destroy(capture->buffer);
        capture->buffer = NULL;
    }
    if(capture->data)
    {
        munmap(capture->data, capture->size);
        capture->data = NULL;
    }
    capture->size   = 0;
    capture->width  = 0;
    capture->height = 0;
    capture->stride = 0;
}

static int ensure_buffer(msa_capture *capture, uint32_t format,
                         uint32_t width, uint32_t height, uint32_t stride)
{
    struct wl_shm_pool *pool;
    uint32_t            shm_format;
    size_t              size;
    int                 fd;

    if(!capture || width == 0 || height == 0 ||
       stride < (uint64_t)width * 4)
    {
        return -1;
    }
    if(width > (uint32_t)INT32_MAX || height > (uint32_t)INT32_MAX ||
       stride > (uint32_t)INT32_MAX)
    {
        return -1;
    }

    if(capture->buffer &&
       capture->width == (int)width &&
       capture->height == (int)height &&
       capture->stride == (int)stride)
    {
        return 0;
    }

    destroy_buffer(capture);

    size = (size_t)stride * (size_t)height;
    if(height != 0 && size / height != stride)
    {
        return -1;
    }
    if(size > (size_t)INT32_MAX)
    {
        return -1;
    }

    fd = memfd_create("msi-ambilight", MFD_CLOEXEC);
    if(fd < 0)
    {
        return -1;
    }
    if(ftruncate(fd, (off_t)size) < 0)
    {
        close(fd);
        return -1;
    }

    capture->data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if(capture->data == MAP_FAILED)
    {
        capture->data = NULL;
        close(fd);
        return -1;
    }

    pool = wl_shm_create_pool(capture->shm, fd, (int32_t)size);
    if(!pool)
    {
        munmap(capture->data, size);
        capture->data = NULL;
        close(fd);
        return -1;
    }

    shm_format = (format == WL_SHM_FORMAT_ARGB8888)
                     ? WL_SHM_FORMAT_ARGB8888
                     : WL_SHM_FORMAT_XRGB8888;

    capture->buffer = wl_shm_pool_create_buffer(pool, 0, width, height,
                                                stride, shm_format);
    wl_shm_pool_destroy(pool);
    close(fd);

    if(!capture->buffer)
    {
        munmap(capture->data, size);
        capture->data = NULL;
        return -1;
    }

    capture->size   = size;
    capture->width  = (int)width;
    capture->height = (int)height;
    capture->stride = (int)stride;
    return 0;
}

/* ------------------------------------------------------------------ */
/* frame events                                                       */
/* ------------------------------------------------------------------ */

static void frame_buffer(void *data, struct zwlr_screencopy_frame_v1 *frame,
                         uint32_t format, uint32_t width, uint32_t height,
                         uint32_t stride)
{
    frame_state *state = data;

    if(ensure_buffer(state->capture, format, width, height, stride) != 0)
    {
        state->failed = 1;
        return;
    }
    zwlr_screencopy_frame_v1_copy(frame, state->capture->buffer);
}

static void frame_flags(void *data, struct zwlr_screencopy_frame_v1 *frame,
                        uint32_t flags)
{
    frame_state *state = data;
    (void)frame;
    state->flags = (int)flags;
}

static void frame_ready(void *data, struct zwlr_screencopy_frame_v1 *frame,
                        uint32_t sec_hi, uint32_t sec_lo, uint32_t nsec)
{
    frame_state *state = data;
    (void)frame;
    (void)sec_hi;
    (void)sec_lo;
    (void)nsec;
    state->ready = 1;
}

static void frame_failed(void *data, struct zwlr_screencopy_frame_v1 *frame)
{
    frame_state *state = data;
    (void)frame;
    state->failed = 1;
}

static void frame_damage(void *data, struct zwlr_screencopy_frame_v1 *frame,
                         uint32_t x, uint32_t y, uint32_t width,
                         uint32_t height)
{
    (void)data;
    (void)frame;
    (void)x;
    (void)y;
    (void)width;
    (void)height;
}

static void frame_dmabuf(void *data, struct zwlr_screencopy_frame_v1 *frame,
                         uint32_t format, uint32_t width, uint32_t height)
{
    (void)data;
    (void)frame;
    (void)format;
    (void)width;
    (void)height;
}

static void frame_buffer_done(void *data,
                              struct zwlr_screencopy_frame_v1 *frame)
{
    (void)data;
    (void)frame;
}

static const struct zwlr_screencopy_frame_v1_listener frame_listener =
{
    .buffer       = frame_buffer,
    .flags        = frame_flags,
    .ready        = frame_ready,
    .failed       = frame_failed,
    .damage       = frame_damage,
    .linux_dmabuf = frame_dmabuf,
    .buffer_done  = frame_buffer_done,
};

/* ------------------------------------------------------------------ */
/* output events                                                      */
/* ------------------------------------------------------------------ */

static void output_geometry(void *data, struct wl_output *output, int32_t x,
                            int32_t y, int32_t physical_width,
                            int32_t physical_height, int32_t subpixel,
                            const char *make, const char *model,
                            int32_t transform)
{
    (void)data;
    (void)output;
    (void)x;
    (void)y;
    (void)physical_width;
    (void)physical_height;
    (void)subpixel;
    (void)make;
    (void)model;
    (void)transform;
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags,
                        int32_t width, int32_t height, int32_t refresh)
{
    (void)data;
    (void)output;
    (void)flags;
    (void)width;
    (void)height;
    (void)refresh;
}

static void output_done(void *data, struct wl_output *output)
{
    (void)data;
    (void)output;
}

static void output_scale(void *data, struct wl_output *output, int32_t factor)
{
    (void)data;
    (void)output;
    (void)factor;
}

static void output_name(void *data, struct wl_output *output, const char *name)
{
    msa_capture *capture = data;
    int          i;

    for(i = 0; i < capture->output_count; i++)
    {
        if(capture->outputs[i].object == output)
        {
            snprintf(capture->outputs[i].name,
                     sizeof(capture->outputs[i].name), "%s", name);
            return;
        }
    }
}

static void output_description(void *data, struct wl_output *output,
                               const char *description)
{
    (void)data;
    (void)output;
    (void)description;
}

static const struct wl_output_listener output_listener =
{
    .geometry    = output_geometry,
    .mode        = output_mode,
    .done        = output_done,
    .scale       = output_scale,
    .name        = output_name,
    .description = output_description,
};

static void registry_global(void *data, struct wl_registry *registry,
                            uint32_t name, const char *interface,
                            uint32_t version)
{
    msa_capture *capture = data;

    if(!strcmp(interface, "wl_shm") && !capture->shm)
    {
        capture->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    }
    else if(!strcmp(interface, "zwlr_screencopy_manager_v1") &&
            !capture->manager)
    {
        uint32_t bind_version = version < 3 ? version : 3;
        capture->manager = wl_registry_bind(
            registry, name, &zwlr_screencopy_manager_v1_interface,
            bind_version);
    }
    else if(!strcmp(interface, "wl_output") &&
            capture->output_count < CAPTURE_MAX_OUTPUTS)
    {
        uint32_t bind_version = version < 4 ? version : 4;
        struct wl_output *output = wl_registry_bind(
            registry, name, &wl_output_interface, bind_version);

        if(output)
        {
            capture_output *entry =
                &capture->outputs[capture->output_count++];
            entry->object = output;
            entry->name[0] = '\0';
            wl_output_add_listener(output, &output_listener, capture);
        }
    }
}

static void registry_remove(void *data, struct wl_registry *registry,
                            uint32_t name)
{
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener registry_listener =
{
    .global = registry_global,
    .global_remove = registry_remove,
};

/* ------------------------------------------------------------------ */
/* dispatching                                                        */
/* ------------------------------------------------------------------ */

static int dispatch_timeout(msa_capture *capture, int timeout_ms)
{
    struct pollfd pollfd;

    pollfd.fd     = wl_display_get_fd(capture->display);
    pollfd.events = POLLIN;

    while(wl_display_prepare_read(capture->display) != 0)
    {
        if(wl_display_dispatch_pending(capture->display) < 0)
        {
            return -1;
        }
    }

    if(wl_display_flush(capture->display) < 0 && errno != EAGAIN)
    {
        wl_display_cancel_read(capture->display);
        return -1;
    }

    int result = poll(&pollfd, 1, timeout_ms);
    if(result > 0)
    {
        if(wl_display_read_events(capture->display) < 0)
        {
            return -1;
        }
        return wl_display_dispatch_pending(capture->display);
    }

    wl_display_cancel_read(capture->display);
    if(result < 0 && errno != EINTR)
    {
        return -1;
    }
    return 0;
}

static long elapsed_ms(const struct timespec *start)
{
    struct timespec now;
    long            seconds;
    long            nanoseconds;

    clock_gettime(CLOCK_MONOTONIC, &now);
    seconds     = now.tv_sec - start->tv_sec;
    nanoseconds = now.tv_nsec - start->tv_nsec;
    return seconds * 1000L + nanoseconds / 1000000L;
}

/* ------------------------------------------------------------------ */
/* public API                                                         */
/* ------------------------------------------------------------------ */

msa_capture *msa_capture_open(const char *output, char *error,
                              size_t error_size)
{
    msa_capture *capture;
    int          i;

    capture = calloc(1, sizeof(*capture));
    if(!capture)
    {
        set_error(error, error_size, "out of memory");
        return NULL;
    }

    capture->display = wl_display_connect(NULL);
    if(!capture->display)
    {
        set_error(error, error_size,
                  "cannot connect to Wayland (is WAYLAND_DISPLAY set?)");
        msa_capture_close(capture);
        return NULL;
    }

    capture->registry = wl_display_get_registry(capture->display);
    if(!capture->registry)
    {
        set_error(error, error_size, "cannot get Wayland registry");
        msa_capture_close(capture);
        return NULL;
    }

    wl_registry_add_listener(capture->registry, &registry_listener, capture);
    if(wl_display_roundtrip(capture->display) < 0 ||
       wl_display_roundtrip(capture->display) < 0)
    {
        set_error(error, error_size, "Wayland display error");
        msa_capture_close(capture);
        return NULL;
    }

    if(!capture->manager)
    {
        set_error(error, error_size,
                  "compositor does not provide wlr-screencopy");
        msa_capture_close(capture);
        return NULL;
    }
    if(!capture->shm)
    {
        set_error(error, error_size, "compositor does not provide wl_shm");
        msa_capture_close(capture);
        return NULL;
    }
    if(capture->output_count == 0)
    {
        set_error(error, error_size, "no Wayland output found");
        msa_capture_close(capture);
        return NULL;
    }

    capture->output = NULL;
    if(output && *output)
    {
        for(i = 0; i < capture->output_count; i++)
        {
            if(!strcmp(capture->outputs[i].name, output))
            {
                capture->output = capture->outputs[i].object;
                break;
            }
        }

        if(!capture->output)
        {
            char available[512];
            size_t used = 0;

            available[0] = '\0';
            for(i = 0; i < capture->output_count; i++)
            {
                int written = snprintf(available + used,
                                       sizeof(available) - used, "%s%s",
                                       used ? ", " : "",
                                       capture->outputs[i].name[0]
                                           ? capture->outputs[i].name
                                           : "(unnamed)");
                if(written < 0 ||
                   (size_t)written >= sizeof(available) - used)
                {
                    break;
                }
                used += (size_t)written;
            }

            set_error(error, error_size,
                      "output '%s' not found (available: %s)", output,
                      available);
            msa_capture_close(capture);
            return NULL;
        }
    }
    else
    {
        capture->output = capture->outputs[0].object;
    }

    for(i = 0; i < capture->output_count; i++)
    {
        if(capture->outputs[i].object == capture->output)
        {
            snprintf(capture->output_name, sizeof(capture->output_name),
                     "%s", capture->outputs[i].name[0]
                               ? capture->outputs[i].name
                               : "(unnamed)");
            break;
        }
    }

    return capture;
}

void msa_capture_close(msa_capture *capture)
{
    int i;

    if(!capture)
    {
        return;
    }

    destroy_buffer(capture);

    if(capture->manager)
    {
        zwlr_screencopy_manager_v1_destroy(capture->manager);
    }
    if(capture->shm)
    {
        wl_shm_destroy(capture->shm);
    }
    for(i = 0; i < capture->output_count; i++)
    {
        if(capture->outputs[i].object)
        {
            wl_output_destroy(capture->outputs[i].object);
        }
    }
    if(capture->registry)
    {
        wl_registry_destroy(capture->registry);
    }
    if(capture->display)
    {
        wl_display_disconnect(capture->display);
    }
    free(capture);
}

const char *msa_capture_output_name(const msa_capture *capture)
{
    return capture ? capture->output_name : NULL;
}

int msa_capture_frame(msa_capture *capture, msa_frame *frame, int timeout_ms)
{
    frame_state state;
    struct timespec start;
    int attempts = 0;

    if(!capture || !frame)
    {
        return -1;
    }

    memset(&state, 0, sizeof(state));
    state.capture = capture;
    state.frame = zwlr_screencopy_manager_v1_capture_output(
        capture->manager, 0, capture->output);
    if(!state.frame)
    {
        return -1;
    }

    zwlr_screencopy_frame_v1_add_listener(state.frame, &frame_listener,
                                          &state);
    if(wl_display_flush(capture->display) < 0)
    {
        zwlr_screencopy_frame_v1_destroy(state.frame);
        return -1;
    }

    clock_gettime(CLOCK_MONOTONIC, &start);

    while(!state.ready && !state.failed)
    {
        int elapsed = (int)elapsed_ms(&start);
        int slice = 100;
        int result;

        if(timeout_ms >= 0 && elapsed >= timeout_ms && attempts > 0)
        {
            break;
        }

        if(timeout_ms >= 0)
        {
            int remaining = timeout_ms - elapsed;
            if(remaining < 0) remaining = 0;
            if(slice > remaining) slice = remaining;
        }

        result = dispatch_timeout(capture, slice);
        attempts++;

        if(result < 0)
        {
            zwlr_screencopy_frame_v1_destroy(state.frame);
            return -1;
        }
        if(timeout_ms == 0)
        {
            break;
        }
    }

    zwlr_screencopy_frame_v1_destroy(state.frame);

    if(state.failed || !state.ready)
    {
        return 0;
    }

    memset(frame, 0, sizeof(*frame));
    frame->data     = capture->data;
    frame->width    = capture->width;
    frame->height   = capture->height;
    frame->stride   = capture->stride;
    frame->format   = MSA_PIXEL_XRGB8888;
    frame->y_invert = (state.flags & 1) ? 1 : 0;
    return 1;
}
