/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 cerroverb
 *
 * dslease: a second panel leased from a Wayland compositor (wp_drm_lease_device_v1), a CPU picture shown on it
 * through KMS dumb buffers, and the panel's touchscreen read from evdev. Each function in src/ names the
 * human-written, permissively licensed code it was ported from (LICENSES/ holds their notices).
 *
 * Functions return 0 or a pointer on success, and a negative errno value or NULL on failure (with a line on stderr).
 */
#ifndef DSLEASE_H
#define DSLEASE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The lease: dsl_lease.c */
struct dsl_lease;

/* Connects to the Wayland display named display_name (NULL: $WAYLAND_DISPLAY) and leases the connector named
 * connector_name (for example "DSI-1"; NULL: the first one offered). Blocks until the compositor grants or refuses. */
struct dsl_lease *dsl_lease_request(const char *display_name, const char *connector_name);
/* The leased DRM file descriptor: a DRM master that holds only the leased connector, CRTC and plane. */
int dsl_lease_fd(const struct dsl_lease *lease);
uint32_t dsl_lease_connector_id(const struct dsl_lease *lease);
/* Reads the compositor's events without blocking. False once the compositor has revoked the lease. */
bool dsl_lease_alive(struct dsl_lease *lease);
void dsl_lease_release(struct dsl_lease *lease);

/* Mode setting on the lease: dsl_kms.c */
struct dsl_kms_target {
	uint32_t connector_id, crtc_id, plane_id;
	uint32_t width, height; /* the mode's scanout size */
	int rotation;           /* the panel's mounting, degrees counter-clockwise (0, 90, 180, 270) */
	uint8_t mode[68];       /* the drmModeModeInfo picked (68 bytes), kept opaque so callers need no libdrm */
};

/* Picks the connector's mode, the CRTC and plane, and reads the panel orientation. */
int dsl_kms_find_target(int fd, uint32_t connector_id, struct dsl_kms_target *target);
/* Links the connector to the CRTC with the mode, the CRTC left inactive, so a Vulkan VK_KHR_display swapchain on
 * the lease finds a CRTC for the connector. Not needed before dsl_panel_open, whose first commit does it. */
int dsl_kms_link_connector(int fd, const struct dsl_kms_target *target);

/* A CPU picture on the leased panel, two dumb buffers flipped with atomic commits: dsl_kms.c */
struct dsl_panel;

enum dsl_format {
	DSL_FORMAT_XRGB8888, /* 32-bit words 0xXXRRGGBB (DRM_FORMAT_XRGB8888, SDL_PIXELFORMAT_XRGB8888) */
	DSL_FORMAT_RGBA8888_BYTES, /* bytes R, G, B, A (DRM_FORMAT_ABGR8888, SDL_PIXELFORMAT_RGBA32) */
};

struct dsl_panel *dsl_panel_open(int fd, const struct dsl_kms_target *target);
/* The picture's upright size: the scanout size, turned by the panel's rotation. */
void dsl_panel_upright_size(const struct dsl_panel *panel, int *width, int *height);
/* Copies an upright picture of exactly the upright size into the back buffer, turned by the panel's rotation, and
 * queues a flip. Never waits for the panel: returns -EBUSY while the last flip has not been shown yet. */
int dsl_panel_present(struct dsl_panel *panel, const void *pixels, int stride, enum dsl_format format);
/* The DRM fd to poll for the flip event, and the call that handles it. */
int dsl_panel_handle_events(struct dsl_panel *panel);
void dsl_panel_close(struct dsl_panel *panel);

/* Turning pictures: dsl_rotate.c. rotation in degrees counter-clockwise; dst is width x height for 0 and 180,
 * height x width for 90 and 270. Strides in bytes. */
void dsl_rotate_32(const void *src, int width, int height, int src_stride, void *dst, int dst_stride, int rotation);

/* The panel's touchscreen: dsl_touch.c */
struct dsl_touch;

struct dsl_touch_point {
	bool down;
	float x, y; /* 0..1 across the device's own axes (the panel's scanout axes on the AYN Thor) */
};

/* Opens and grabs the evdev touchscreen whose name is device_name (for example "bottom_touchscreen"). */
struct dsl_touch *dsl_touch_open(const char *device_name);
int dsl_touch_fd(const struct dsl_touch *touch);
/* Reads all pending events without blocking. True when the first finger's state changed since the last call. */
bool dsl_touch_read(struct dsl_touch *touch, struct dsl_touch_point *point);
void dsl_touch_close(struct dsl_touch *touch);
/* Turns a point in the device's axes into the upright picture's 0..1 axes, for a panel mounted at rotation. */
void dsl_touch_to_upright(const struct dsl_touch_point *point, int rotation, float *x, float *y);

#ifdef __cplusplus
}
#endif

#endif
