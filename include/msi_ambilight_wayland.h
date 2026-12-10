/*
 * Optional Wayland capture backend for msi-ambilight.
 *
 * This is a separate library (libmsi-ambilight-wayland) because it needs
 * libwayland-client and a compositor that implements wlr-screencopy.  The
 * core control/render library does not depend on it.
 */

#ifndef MSI_AMBILIGHT_WAYLAND_H
#define MSI_AMBILIGHT_WAYLAND_H

#include "msi_ambilight.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct msa_capture msa_capture;

/* output may be NULL/empty to select the first output.  Requires a
 * compositor implementing wlr-screencopy (wlroots-based compositors such as
 * Sway, river, Wayfire and Hyprland).  Returns NULL and fills error on
 * failure. */
msa_capture *msa_capture_open(const char *output, char *error,
                              size_t error_size);
void         msa_capture_close(msa_capture *capture);
const char  *msa_capture_output_name(const msa_capture *capture);

/* Captures one frame into frame.  timeout_ms < 0 waits forever, 0 is a
 * non-blocking poll.  Returns 1 on success, 0 on timeout/failed capture and
 * -1 on a fatal display error.  frame->data is valid until the next call.
 * The returned frame uses MSA_PIXEL_XRGB8888. */
int msa_capture_frame(msa_capture *capture, msa_frame *frame, int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* MSI_AMBILIGHT_WAYLAND_H */
