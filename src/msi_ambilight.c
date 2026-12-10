/*
 * Core library: configuration, hidraw control, color rendering and
 * thresholded synchronization.  This file does not depend on Wayland.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "msi_ambilight.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/hidraw.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* small helpers                                                      */
/* ------------------------------------------------------------------ */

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

static void trim(char *text)
{
    char  *start = text;
    size_t length;

    while(*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n')
    {
        start++;
    }
    memmove(text, start, strlen(start) + 1);

    length = strlen(text);
    while(length > 0)
    {
        char c = text[length - 1];
        if(c != ' ' && c != '\t' && c != '\r' && c != '\n')
        {
            break;
        }
        text[--length] = '\0';
    }
}

static int hex_digit(char c)
{
    if(c >= '0' && c <= '9') return c - '0';
    if(c >= 'a' && c <= 'f') return c - 'a' + 10;
    if(c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* ------------------------------------------------------------------ */
/* configuration                                                      */
/* ------------------------------------------------------------------ */

const char *msa_version(void)
{
    return MSA_VERSION_STRING;
}

void msa_config_init(msa_config *config)
{
    if(!config)
    {
        return;
    }

    memset(config, 0, sizeof(*config));
    config->fps        = 20;
    config->brightness = 70;
    config->saturation = 1.25;
    config->smoothing  = 0.70;
    config->threshold  = 3;
    config->reverse    = 0;
    config->y_invert   = 0;
    config->restore    = 0;
}

void msa_config_validate(msa_config *config)
{
    if(!config)
    {
        return;
    }

    if(config->fps < 1)   config->fps = 1;
    if(config->fps > 60)  config->fps = 60;

    if(config->brightness < 0)   config->brightness = 0;
    if(config->brightness > 100) config->brightness = 100;

    if(config->saturation < 0.0)  config->saturation = 0.0;
    if(config->saturation > 10.0) config->saturation = 10.0;

    if(config->smoothing < 0.0)  config->smoothing = 0.0;
    if(config->smoothing > 0.95) config->smoothing = 0.95;

    if(config->threshold < 0)   config->threshold = 0;
    if(config->threshold > 255) config->threshold = 255;
}

int msa_config_default_path(char *buffer, size_t size)
{
    const char *xdg;
    const char *home;

    if(!buffer || size == 0)
    {
        return -1;
    }

    xdg = getenv("XDG_CONFIG_HOME");
    if(xdg && *xdg)
    {
        if(snprintf(buffer, size, "%s/msi-ambilight/config", xdg) >= (int)size)
        {
            return -1;
        }
        return 0;
    }

    home = getenv("HOME");
    if(!home || !*home)
    {
        return -1;
    }

    if(snprintf(buffer, size, "%s/.config/msi-ambilight/config", home) >=
       (int)size)
    {
        return -1;
    }
    return 0;
}

int msa_config_parse_color(const char *text, msa_rgb *color)
{
    int i;

    if(!text || !color)
    {
        return -1;
    }

    if(*text == '#')
    {
        text++;
    }
    if(strlen(text) != 6)
    {
        return -1;
    }

    for(i = 0; i < 3; i++)
    {
        int high = hex_digit(text[i * 2]);
        int low  = hex_digit(text[i * 2 + 1]);

        if(high < 0 || low < 0)
        {
            return -1;
        }
        ((uint8_t *)color)[i] = (uint8_t)((high << 4) | low);
    }
    return 0;
}

int msa_config_parse_restore_colors(msa_config *config, const char *text)
{
    char     buffer[512];
    char    *save = NULL;
    char    *token;
    msa_rgb  colors[MSA_ZONE_COUNT];
    int      count = 0;

    if(!config)
    {
        return -1;
    }

    config->restore = 0;
    memset(config->restore_colors, 0, sizeof(config->restore_colors));

    if(!text)
    {
        return 0;
    }

    if(strlen(text) >= sizeof(buffer))
    {
        return -1;
    }
    snprintf(buffer, sizeof(buffer), "%s", text);
    trim(buffer);

    if(!*buffer)
    {
        return 0;
    }

    if(!strcasecmp(buffer, "off") || !strcasecmp(buffer, "black"))
    {
        config->restore = 1; /* already zeroed */
        return 0;
    }

    memset(colors, 0, sizeof(colors));
    token = strtok_r(buffer, " ,\t\r\n", &save);
    while(token)
    {
        if(count >= MSA_ZONE_COUNT)
        {
            return -1;
        }
        if(msa_config_parse_color(token, &colors[count]) != 0)
        {
            return -1;
        }
        count++;
        token = strtok_r(NULL, " ,\t\r\n", &save);
    }

    if(count == 1)
    {
        int zone;
        for(zone = 1; zone < MSA_ZONE_COUNT; zone++)
        {
            colors[zone] = colors[0];
        }
    }
    else if(count != MSA_ZONE_COUNT)
    {
        return -1;
    }

    memcpy(config->restore_colors, colors, sizeof(colors));
    config->restore = 1;
    return 0;
}

int msa_config_load(msa_config *config, const char *path)
{
    char  default_path[512];
    char  line[512];
    FILE *file;
    int   explicit_path = path != NULL;
    int   invalid = 0;
    int   close_result;

    if(!config)
    {
        return -1;
    }

    if(!path)
    {
        if(msa_config_default_path(default_path, sizeof(default_path)) != 0)
        {
            return 0;
        }
        path = default_path;
    }

    file = fopen(path, "re");
    if(!file)
    {
        if(!explicit_path && errno == ENOENT)
        {
            return 0;
        }
        return -1;
    }

    while(fgets(line, sizeof(line), file))
    {
        char *equals;
        char *key;
        char *value;

        trim(line);
        if(!*line || *line == '#')
        {
            continue;
        }

        equals = strchr(line, '=');
        if(!equals)
        {
            continue;
        }
        *equals = '\0';
        key   = line;
        value = equals + 1;
        trim(key);
        trim(value);

        if(!*key)
        {
            continue;
        }

        if(!strcmp(key, "fps"))             config->fps = atoi(value);
        else if(!strcmp(key, "brightness")) config->brightness = atoi(value);
        else if(!strcmp(key, "saturation")) config->saturation = atof(value);
        else if(!strcmp(key, "smoothing"))  config->smoothing = atof(value);
        else if(!strcmp(key, "threshold"))  config->threshold = atoi(value);
        else if(!strcmp(key, "reverse"))    config->reverse = atoi(value);
        else if(!strcmp(key, "y_invert"))   config->y_invert = atoi(value);
        else if(!strcmp(key, "device"))
            snprintf(config->device, sizeof(config->device), "%s", value);
        else if(!strcmp(key, "output"))
            snprintf(config->output, sizeof(config->output), "%s", value);
        else if(!strcmp(key, "restore_colors"))
        {
            if(msa_config_parse_restore_colors(config, value) != 0)
            {
                invalid = 1;
            }
        }
        /* Unknown keys are ignored so newer configs stay readable. */
    }

    close_result = fclose(file);
    msa_config_validate(config);

    if(close_result != 0)
    {
        return -1;
    }
    return invalid ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* hidraw device                                                      */
/* ------------------------------------------------------------------ */

struct msa_device
{
    int  fd;
    char path[128];
};

int msa_device_find(char *path, size_t size)
{
    DIR           *directory;
    struct dirent *entry;

    if(!path || size == 0)
    {
        return -1;
    }

    directory = opendir("/sys/class/hidraw");
    if(!directory)
    {
        return -1;
    }

    while((entry = readdir(directory)) != NULL)
    {
        char  uevent_path[512];
        char  line[256];
        FILE *file;
        int   match = 0;

        if(strncmp(entry->d_name, "hidraw", 6) != 0)
        {
            continue;
        }

        if(snprintf(uevent_path, sizeof(uevent_path),
                    "/sys/class/hidraw/%s/device/uevent",
                    entry->d_name) >= (int)sizeof(uevent_path))
        {
            continue;
        }

        file = fopen(uevent_path, "re");
        if(!file)
        {
            continue;
        }

        while(fgets(line, sizeof(line), file))
        {
            unsigned bus;
            unsigned vid;
            unsigned pid;

            if(sscanf(line, "HID_ID=%x:%x:%x", &bus, &vid, &pid) == 3 &&
               vid == MSA_DEVICE_VID && pid == MSA_DEVICE_PID)
            {
                match = 1;
                break;
            }
        }
        fclose(file);

        if(match)
        {
            if(snprintf(path, size, "/dev/%s", entry->d_name) >= (int)size)
            {
                closedir(directory);
                return -1;
            }
            closedir(directory);
            return 0;
        }
    }

    closedir(directory);
    return -1;
}

msa_device *msa_device_open(const char *path, char *error, size_t error_size)
{
    char        automatic_path[128];
    msa_device *device;
    int         fd;

    if(!path || !*path)
    {
        if(msa_device_find(automatic_path, sizeof(automatic_path)) != 0)
        {
            set_error(error, error_size,
                      "MSI MysticLight MS-1565 (1462:1601) not found");
            return NULL;
        }
        path = automatic_path;
    }

    fd = open(path, O_RDWR | O_CLOEXEC);
    if(fd < 0)
    {
        set_error(error, error_size, "cannot open %s: %s", path,
                  strerror(errno));
        return NULL;
    }

    device = calloc(1, sizeof(*device));
    if(!device)
    {
        close(fd);
        set_error(error, error_size, "out of memory");
        return NULL;
    }

    device->fd = fd;
    snprintf(device->path, sizeof(device->path), "%s", path);
    return device;
}

void msa_device_close(msa_device *device)
{
    if(!device)
    {
        return;
    }
    if(device->fd >= 0)
    {
        close(device->fd);
    }
    free(device);
}

const char *msa_device_path(const msa_device *device)
{
    return device ? device->path : NULL;
}

static int hid_send(msa_device *device, const uint8_t packet[64])
{
    uint8_t buffer[64];

    if(!device || device->fd < 0)
    {
        return -1;
    }

    memset(buffer, 0, sizeof(buffer));
    memcpy(buffer, packet, sizeof(buffer));

    if(ioctl(device->fd, HIDIOCSFEATURE(64), buffer) < 0)
    {
        return -1;
    }
    return 0;
}

int msa_device_set_zone(msa_device *device, int zone, msa_rgb color)
{
    static const uint8_t masks[MSA_ZONE_COUNT] = { 0x01, 0x02, 0x04, 0x08 };
    uint8_t select_packet[64];
    uint8_t color_packet[64];

    if(!device || zone < 0 || zone >= MSA_ZONE_COUNT)
    {
        return -1;
    }

    /* packet 1: select the zone */
    memset(select_packet, 0, sizeof(select_packet));
    select_packet[0] = 0x02;
    select_packet[1] = 0x01;
    select_packet[2] = masks[zone];
    if(hid_send(device, select_packet) != 0)
    {
        return -1;
    }

    /* packet 2: steady mode + two identical color keyframes */
    memset(color_packet, 0, sizeof(color_packet));
    color_packet[0]  = 0x02;   /* report id             */
    color_packet[1]  = 0x02;   /* packet id             */
    color_packet[2]  = 0x01;   /* mode = steady/static  */
    color_packet[3]  = 0xEE;   /* speed low             */
    color_packet[4]  = 0x02;   /* speed high            */
    color_packet[7]  = 0x0F;
    color_packet[8]  = 0x01;
    color_packet[9]  = 0x00;   /* wave direction        */
    color_packet[10] = 0x00;   /* keyframe 0: t=0       */
    color_packet[11] = color.r;
    color_packet[12] = color.g;
    color_packet[13] = color.b;
    color_packet[14] = 100;    /* keyframe 1: t=100     */
    color_packet[15] = color.r;
    color_packet[16] = color.g;
    color_packet[17] = color.b;
    return hid_send(device, color_packet);
}

int msa_device_set_all(msa_device *device,
                       const msa_rgb colors[MSA_ZONE_COUNT])
{
    int zone;
    int result = 0;

    if(!device || !colors)
    {
        return -1;
    }

    for(zone = 0; zone < MSA_ZONE_COUNT; zone++)
    {
        if(msa_device_set_zone(device, zone, colors[zone]) != 0)
        {
            result = -1;
        }
    }
    return result;
}

int msa_device_off(msa_device *device)
{
    msa_rgb black = { 0, 0, 0 };
    int     zone;

    if(!device)
    {
        return -1;
    }

    for(zone = 0; zone < MSA_ZONE_COUNT; zone++)
    {
        if(msa_device_set_zone(device, zone, black) != 0)
        {
            return -1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* frame -> zone colors                                               */
/* ------------------------------------------------------------------ */

struct msa_renderer
{
    msa_config config;
    double     decode_lut[256];
    double     state[MSA_ZONE_COUNT][3];
    int        reset;
};

static void init_decode_lut(double lut[256])
{
    int i;

    for(i = 0; i < 256; i++)
    {
        double srgb = i / 255.0;
        lut[i] = (srgb <= 0.04045)
                     ? (srgb / 12.92)
                     : pow((srgb + 0.055) / 1.055, 2.4);
    }
}

static uint8_t encode_srgb(double linear)
{
    double srgb;
    int    value;

    if(linear <= 0.0)
    {
        return 0;
    }
    if(linear >= 1.0)
    {
        return 255;
    }

    srgb = (linear <= 0.0031308)
               ? (linear * 12.92)
               : (1.055 * pow(linear, 1.0 / 2.4) - 0.055);
    value = (int)lround(srgb * 255.0);
    if(value < 0)   value = 0;
    if(value > 255) value = 255;
    return (uint8_t)value;
}

msa_renderer *msa_renderer_new(const msa_config *config)
{
    msa_renderer *renderer = calloc(1, sizeof(*renderer));

    if(!renderer)
    {
        return NULL;
    }

    if(config)
    {
        renderer->config = *config;
    }
    else
    {
        msa_config_init(&renderer->config);
    }
    msa_config_validate(&renderer->config);
    init_decode_lut(renderer->decode_lut);
    renderer->reset = 1;
    return renderer;
}

void msa_renderer_free(msa_renderer *renderer)
{
    free(renderer);
}

void msa_renderer_reset(msa_renderer *renderer)
{
    if(renderer)
    {
        renderer->reset = 1;
    }
}

int msa_renderer_process(msa_renderer *renderer, const msa_frame *frame,
                         msa_rgb out[MSA_ZONE_COUNT])
{
    msa_rgb computed[MSA_ZONE_COUNT];
    double  brightness;
    int     width;
    int     height;
    int     inverted;
    int     strip_width;
    int     any = 0;
    int     zone;

    if(!renderer || !frame || !out || !frame->data)
    {
        return -1;
    }
    if(frame->format != MSA_PIXEL_XRGB8888)
    {
        return -1;
    }

    width  = frame->width;
    height = frame->height;
    if(width <= 0 || height <= 0 || width < MSA_ZONE_COUNT ||
       frame->stride < 0 ||
       (size_t)frame->stride < (size_t)width * 4)
    {
        return -1;
    }

    inverted     = frame->y_invert || renderer->config.y_invert;
    brightness   = renderer->config.brightness / 100.0;
    strip_width  = width / MSA_ZONE_COUNT;

    for(zone = 0; zone < MSA_ZONE_COUNT; zone++)
    {
        int    x0 = zone * strip_width;
        int    x1 = (zone == MSA_ZONE_COUNT - 1) ? width
                                                 : (zone + 1) * strip_width;
        int    step_x = (x1 - x0) / 48;
        int    step_y = height / 40;
        long   count = 0;
        double sum_r = 0.0;
        double sum_g = 0.0;
        double sum_b = 0.0;
        double linear[3];
        double rgb[3];
        double luminance;
        int    channel;

        if(step_x < 1) step_x = 1;
        if(step_y < 1) step_y = 1;

        for(int y = 0; y < height; y += step_y)
        {
            int             row = inverted ? (height - 1 - y) : y;
            const uint8_t  *line = frame->data + (size_t)row * frame->stride;

            for(int x = x0; x < x1; x += step_x)
            {
                uint32_t pixel;
                memcpy(&pixel, line + (size_t)x * 4, sizeof(pixel));

                sum_r += renderer->decode_lut[(pixel >> 16) & 0xFF];
                sum_g += renderer->decode_lut[(pixel >> 8) & 0xFF];
                sum_b += renderer->decode_lut[pixel & 0xFF];
                count++;
            }
        }

        if(count == 0)
        {
            count = 1;
        }

        linear[0] = sum_r / count * brightness;
        linear[1] = sum_g / count * brightness;
        linear[2] = sum_b / count * brightness;

        rgb[0] = encode_srgb(linear[0]);
        rgb[1] = encode_srgb(linear[1]);
        rgb[2] = encode_srgb(linear[2]);

        /* Saturation boost around perceptual luminance, in sRGB space. */
        luminance = 0.2126 * rgb[0] + 0.7152 * rgb[1] + 0.0722 * rgb[2];
        for(channel = 0; channel < 3; channel++)
        {
            double value = luminance +
                           (rgb[channel] - luminance) *
                               renderer->config.saturation;
            if(value < 0.0)   value = 0.0;
            if(value > 255.0) value = 255.0;
            ((uint8_t *)&computed[zone])[channel] = (uint8_t)lround(value);
        }
    }

    for(zone = 0; zone < MSA_ZONE_COUNT; zone++)
    {
        int source = renderer->config.reverse
                         ? (MSA_ZONE_COUNT - 1 - zone)
                         : zone;
        int channel;

        for(channel = 0; channel < 3; channel++)
        {
            double value = ((uint8_t *)&computed[source])[channel];

            if(renderer->reset)
            {
                renderer->state[zone][channel] = value;
            }
            else
            {
                double alpha = 1.0 - renderer->config.smoothing;
                renderer->state[zone][channel] +=
                    (value - renderer->state[zone][channel]) * alpha;
            }

            value = renderer->state[zone][channel];
            if(value < 0.0)   value = 0.0;
            if(value > 255.0) value = 255.0;
            ((uint8_t *)&out[zone])[channel] = (uint8_t)lround(value);

            if(((uint8_t *)&out[zone])[channel] > 6)
            {
                any = 1;
            }
        }
    }

    renderer->reset = 0;
    return any;
}

/* ------------------------------------------------------------------ */
/* thresholded device writes                                          */
/* ------------------------------------------------------------------ */

struct msa_sync
{
    msa_device *device;
    int         threshold;
    int         restore;
    msa_rgb     restore_colors[MSA_ZONE_COUNT];
    msa_rgb     sent[MSA_ZONE_COUNT];
    int         sent_valid[MSA_ZONE_COUNT];
};

msa_sync *msa_sync_new(msa_device *device, const msa_config *config)
{
    msa_sync  *sync = calloc(1, sizeof(*sync));
    msa_config defaults;

    if(!sync)
    {
        return NULL;
    }

    if(!config)
    {
        msa_config_init(&defaults);
        config = &defaults;
    }

    sync->device     = device;
    sync->threshold  = config->threshold;
    sync->restore    = config->restore;
    memcpy(sync->restore_colors, config->restore_colors,
           sizeof(sync->restore_colors));
    return sync;
}

void msa_sync_free(msa_sync *sync)
{
    free(sync);
}

void msa_sync_reset(msa_sync *sync)
{
    if(!sync)
    {
        return;
    }
    memset(sync->sent, 0, sizeof(sync->sent));
    memset(sync->sent_valid, 0, sizeof(sync->sent_valid));
}

int msa_sync_apply(msa_sync *sync, const msa_rgb colors[MSA_ZONE_COUNT])
{
    int written = 0;
    int result = 0;
    int zone;

    if(!sync || !sync->device || !colors)
    {
        return -1;
    }

    for(zone = 0; zone < MSA_ZONE_COUNT; zone++)
    {
        int delta = 255;
        int channel;

        if(sync->sent_valid[zone])
        {
            delta = 0;
            for(channel = 0; channel < 3; channel++)
            {
                int difference =
                    abs((int)((const uint8_t *)&colors[zone])[channel] -
                        (int)((const uint8_t *)&sync->sent[zone])[channel]);
                if(difference > delta)
                {
                    delta = difference;
                }
            }
        }

        if(delta > sync->threshold)
        {
            if(msa_device_set_zone(sync->device, zone, colors[zone]) == 0)
            {
                sync->sent[zone] = colors[zone];
                sync->sent_valid[zone] = 1;
                written++;
            }
            else
            {
                result = -1;
            }
        }
    }

    return result < 0 ? -1 : written;
}

int msa_sync_apply_restore(msa_sync *sync)
{
    if(!sync || !sync->device)
    {
        return -1;
    }
    if(!sync->restore)
    {
        return 0;
    }
    return msa_device_set_all(sync->device, sync->restore_colors) == 0
               ? MSA_ZONE_COUNT
               : -1;
}
