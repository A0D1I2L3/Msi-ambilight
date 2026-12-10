/* Small self-contained tests for the platform-independent core. */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "msi_ambilight.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;

#define CHECK(condition)                                                     \
    do                                                                       \
    {                                                                        \
        if(!(condition))                                                     \
        {                                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,          \
                    #condition);                                             \
            failures++;                                                      \
        }                                                                    \
    } while(0)

static void fill_frame(uint32_t *pixels, int width, int height,
                       uint32_t color)
{
    int i;

    for(i = 0; i < width * height; i++)
    {
        pixels[i] = color;
    }
}

static void test_defaults(void)
{
    msa_config config;

    CHECK(!strcmp(msa_version(), MSA_VERSION_STRING));

    msa_config_init(&config);
    CHECK(config.fps == 20);
    CHECK(config.brightness == 70);
    CHECK(config.saturation > 1.24 && config.saturation < 1.26);
    CHECK(config.smoothing > 0.69 && config.smoothing < 0.71);
    CHECK(config.threshold == 3);
    CHECK(config.reverse == 0);
    CHECK(config.y_invert == 0);
    CHECK(config.restore == 0);
    CHECK(config.device[0] == '\0');
    CHECK(config.output[0] == '\0');

    config.fps = 999;
    config.brightness = -5;
    config.smoothing = 2.0;
    config.threshold = 999;
    msa_config_validate(&config);
    CHECK(config.fps == 60);
    CHECK(config.brightness == 0);
    CHECK(config.smoothing <= 0.95);
    CHECK(config.threshold == 255);
}

static void test_color_parsing(void)
{
    msa_config config;
    msa_rgb    color;

    CHECK(msa_config_parse_color("#FF8000", &color) == 0);
    CHECK(color.r == 255 && color.g == 128 && color.b == 0);

    CHECK(msa_config_parse_color("00ff10", &color) == 0);
    CHECK(color.r == 0 && color.g == 255 && color.b == 16);

    CHECK(msa_config_parse_color("12345", &color) != 0);
    CHECK(msa_config_parse_color("GGGGGG", &color) != 0);
    CHECK(msa_config_parse_color("#1234567", &color) != 0);

    msa_config_init(&config);
    CHECK(msa_config_parse_restore_colors(&config, "off") == 0);
    CHECK(config.restore == 1);
    CHECK(config.restore_colors[0].r == 0);
    CHECK(config.restore_colors[3].b == 0);

    CHECK(msa_config_parse_restore_colors(&config, "112233") == 0);
    CHECK(config.restore == 1);
    CHECK(config.restore_colors[0].r == 0x11);
    CHECK(config.restore_colors[3].r == 0x11);
    CHECK(config.restore_colors[3].g == 0x22);
    CHECK(config.restore_colors[3].b == 0x33);

    CHECK(msa_config_parse_restore_colors(
              &config, "010203 040506 070809 0A0B0C") == 0);
    CHECK(config.restore_colors[0].r == 1);
    CHECK(config.restore_colors[3].b == 12);

    CHECK(msa_config_parse_restore_colors(&config, "010203 040506") != 0);
    CHECK(config.restore == 0);

    CHECK(msa_config_parse_restore_colors(&config, "nope") != 0);
    CHECK(config.restore == 0);
}

static void test_config_file(void)
{
    char        path[] = "/tmp/msi-ambilight-test-XXXXXX";
    int         fd;
    FILE       *file;
    msa_config  config;

    fd = mkstemp(path);
    CHECK(fd >= 0);
    if(fd < 0)
    {
        return;
    }

    file = fdopen(fd, "w");
    CHECK(file != NULL);
    if(file)
    {
        fputs("# test config\n"
              "fps = 30\n"
              "brightness = 55\n"
              "saturation = 1.5\n"
              "smoothing = 0.5\n"
              "threshold = 9\n"
              "reverse = 1\n"
              "y_invert = 1\n"
              "output = DP-9\n"
              "device = /dev/null\n"
              "restore_colors = 112233 445566 778899 AABBCC\n", file);
        fclose(file);
    }

    msa_config_init(&config);
    CHECK(msa_config_load(&config, path) == 0);
    CHECK(config.fps == 30);
    CHECK(config.brightness == 55);
    CHECK(config.saturation > 1.49 && config.saturation < 1.51);
    CHECK(config.smoothing > 0.49 && config.smoothing < 0.51);
    CHECK(config.threshold == 9);
    CHECK(config.reverse == 1);
    CHECK(config.y_invert == 1);
    CHECK(!strcmp(config.output, "DP-9"));
    CHECK(!strcmp(config.device, "/dev/null"));
    CHECK(config.restore == 1);
    CHECK(config.restore_colors[3].b == 0xCC);

    unlink(path);
    CHECK(msa_config_load(&config, path) != 0);
}

static void test_invalid_restore_file(void)
{
    char       path[] = "/tmp/msi-ambilight-bad-XXXXXX";
    int        fd;
    FILE      *file;
    msa_config config;

    fd = mkstemp(path);
    CHECK(fd >= 0);
    if(fd < 0)
    {
        return;
    }
    file = fdopen(fd, "w");
    CHECK(file != NULL);
    if(file)
    {
        fputs("restore_colors = not-a-color\n", file);
        fclose(file);
    }

    msa_config_init(&config);
    CHECK(msa_config_load(&config, path) != 0);
    CHECK(config.restore == 0);
    unlink(path);
}

static void test_renderer(void)
{
    enum { WIDTH = 8, HEIGHT = 4 };
    uint32_t    pixels[WIDTH * HEIGHT];
    msa_frame   frame;
    msa_config  config;
    msa_renderer *renderer;
    msa_rgb     out[MSA_ZONE_COUNT];

    memset(&frame, 0, sizeof(frame));
    frame.data   = (const uint8_t *)pixels;
    frame.width  = WIDTH;
    frame.height = HEIGHT;
    frame.stride = WIDTH * 4;
    frame.format = MSA_PIXEL_XRGB8888;

    msa_config_init(&config);
    config.brightness = 100;
    config.saturation = 1.0;
    config.smoothing  = 0.0;

    /* Solid red: all four zones red. */
    fill_frame(pixels, WIDTH, HEIGHT, 0x00FF0000);
    renderer = msa_renderer_new(&config);
    CHECK(renderer != NULL);
    CHECK(msa_renderer_process(renderer, &frame, out) == 1);
    for(int zone = 0; zone < MSA_ZONE_COUNT; zone++)
    {
        CHECK(out[zone].r > 250);
        CHECK(out[zone].g == 0);
        CHECK(out[zone].b == 0);
    }
    msa_renderer_free(renderer);

    /* Left half red, right half blue. */
    for(int y = 0; y < HEIGHT; y++)
    {
        for(int x = 0; x < WIDTH; x++)
        {
            pixels[y * WIDTH + x] = (x < WIDTH / 2) ? 0x00FF0000
                                                    : 0x000000FF;
        }
    }

    renderer = msa_renderer_new(&config);
    CHECK(renderer != NULL);
    CHECK(msa_renderer_process(renderer, &frame, out) == 1);
    CHECK(out[0].r > 250 && out[0].b == 0);
    CHECK(out[3].b > 250 && out[3].r == 0);
    msa_renderer_free(renderer);

    /* Reversing swaps the left and right zones. */
    config.reverse = 1;
    renderer = msa_renderer_new(&config);
    CHECK(renderer != NULL);
    CHECK(msa_renderer_process(renderer, &frame, out) == 1);
    CHECK(out[0].b > 250 && out[0].r == 0);
    CHECK(out[3].r > 250 && out[3].b == 0);
    msa_renderer_free(renderer);
    config.reverse = 0;

    /* Smoothing blends a white frame over a black frame. */
    config.smoothing = 0.5;
    renderer = msa_renderer_new(&config);
    CHECK(renderer != NULL);
    fill_frame(pixels, WIDTH, HEIGHT, 0x00000000);
    CHECK(msa_renderer_process(renderer, &frame, out) == 0);
    fill_frame(pixels, WIDTH, HEIGHT, 0x00FFFFFF);
    CHECK(msa_renderer_process(renderer, &frame, out) == 1);
    CHECK(out[0].r >= 120 && out[0].r <= 136);
    msa_renderer_free(renderer);

    /* Bad frames are rejected. */
    renderer = msa_renderer_new(&config);
    CHECK(renderer != NULL);
    frame.stride = 2;
    CHECK(msa_renderer_process(renderer, &frame, out) == -1);
    frame.stride = WIDTH * 4;
    frame.format = (msa_pixel_format)99;
    CHECK(msa_renderer_process(renderer, &frame, out) == -1);
    msa_renderer_free(renderer);
}

static void test_sync_without_device(void)
{
    msa_config config;
    msa_sync  *sync;
    msa_rgb   colors[MSA_ZONE_COUNT] = { { 1, 2, 3 } };

    msa_config_init(&config);
    sync = msa_sync_new(NULL, &config);
    CHECK(sync != NULL);
    CHECK(msa_sync_apply(sync, colors) == -1);
    CHECK(msa_sync_apply_restore(sync) == -1);
    msa_sync_free(sync);
}

int main(void)
{
    test_defaults();
    test_color_parsing();
    test_config_file();
    test_invalid_restore_file();
    test_renderer();
    test_sync_without_device();

    if(failures)
    {
        fprintf(stderr, "%d test(s) failed\n", failures);
        return 1;
    }
    printf("all core tests passed\n");
    return 0;
}
