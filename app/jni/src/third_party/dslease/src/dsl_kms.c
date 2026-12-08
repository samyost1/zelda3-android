/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 cerroverb
 *
 * Mode setting on a leased DRM fd and a CPU picture shown through two dumb buffers. Ported from:
 * - David Rheinsberg's DRM how-to (public domain): https://github.com/dvdhrm/docs, drm-howto/modeset.c and
 *   drm-howto/modeset-vsync.c, commit 815de035b291cfdf3c858d4420482ffa42c878a1.
 * - kmscube (MIT, Copyright (c) 2017 Rob Clark): https://gitlab.freedesktop.org/mesa/kmscube, drm-common.c and
 *   drm-atomic.c, commit 301a556b8ece755bbf4f8ec3657e66e0a1dd327f (read from the GitHub copy robclark/kmscube).
 * - Mesa (MIT, Copyright (c) 2017 Keith Packard): src/vulkan/wsi/wsi_common_display.c, commit
 *   e24dc5bd1e7fe6101bdc866fb16a15a8fcae1aae (read from the GitHub mirror mirror/mesa).
 * - wlroots (MIT, Copyright (c) 2017, 2018 Drew DeVault, (c) 2014 Jari Vetoniemi): backend/drm/drm.c and
 *   backend/drm/properties.c, commit 0855cdacb2eeeff35849e2e9c4db0aa996d78d10 (github.com/swaywm/wlroots).
 * Notices in LICENSES/. Each function names its source. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "dslease.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#define LOG(...) fprintf(stderr, "dslease: " __VA_ARGS__)

_Static_assert(sizeof(drmModeModeInfo) == sizeof(((struct dsl_kms_target *)0)->mode),
	       "dsl_kms_target.mode must hold a drmModeModeInfo");

/* kmscube init_drm: "find preferred mode or the highest resolution mode". */
static int find_mode(const drmModeConnector *connector, drmModeModeInfo *mode)
{
	int area = 0;
	const drmModeModeInfo *found = NULL;
	for (int i = 0; i < connector->count_modes; i++) {
		const drmModeModeInfo *current_mode = &connector->modes[i];
		if (current_mode->type & DRM_MODE_TYPE_PREFERRED) {
			found = current_mode;
			break;
		}
		int current_area = current_mode->hdisplay * current_mode->vdisplay;
		if (current_area > area) {
			found = current_mode;
			area = current_area;
		}
	}
	if (!found)
		return -ENOENT;
	*mode = *found;
	return 0;
}

/* dvdhrm modeset.c modeset_find_crtc, for one connector: the encoder's current CRTC, else the first CRTC one of
 * the connector's encoders can drive. Under a lease the kernel reports only leased CRTCs. */
static int find_crtc(int fd, const drmModeRes *res, const drmModeConnector *conn, uint32_t *crtc_id,
		     int *crtc_index)
{
	drmModeEncoder *enc = conn->encoder_id ? drmModeGetEncoder(fd, conn->encoder_id) : NULL;
	if (enc) {
		uint32_t current = enc->crtc_id;
		drmModeFreeEncoder(enc);
		for (int j = 0; current && j < res->count_crtcs; ++j) {
			if (res->crtcs[j] == current) {
				*crtc_id = current;
				*crtc_index = j;
				return 0;
			}
		}
	}
	for (int i = 0; i < conn->count_encoders; ++i) {
		enc = drmModeGetEncoder(fd, conn->encoders[i]);
		if (!enc)
			continue;
		for (int j = 0; j < res->count_crtcs; ++j) {
			if (enc->possible_crtcs & (1u << j)) {
				drmModeFreeEncoder(enc);
				*crtc_id = res->crtcs[j];
				*crtc_index = j;
				return 0;
			}
		}
		drmModeFreeEncoder(enc);
	}
	return -ENOENT;
}

/* kmscube drm-atomic.c get_properties and add_*_property: an object's property id by name, 0 if absent. */
static uint32_t find_property(int fd, uint32_t object_id, uint32_t object_type, const char *name, uint64_t *value)
{
	drmModeObjectProperties *props = drmModeObjectGetProperties(fd, object_id, object_type);
	if (!props)
		return 0;
	uint32_t prop_id = 0;
	for (uint32_t i = 0; i < props->count_props && !prop_id; i++) {
		drmModePropertyRes *prop = drmModeGetProperty(fd, props->props[i]);
		if (!prop)
			continue;
		if (strcmp(prop->name, name) == 0) {
			prop_id = prop->prop_id;
			if (value)
				*value = props->prop_values[i];
		}
		drmModeFreeProperty(prop);
	}
	drmModeFreeObjectProperties(props);
	return prop_id;
}

/* kmscube drm-atomic.c get_plane_id: a plane for the CRTC, the primary one when there is one. */
static uint32_t find_plane(int fd, int crtc_index)
{
	drmModePlaneRes *plane_resources = drmModeGetPlaneResources(fd);
	if (!plane_resources)
		return 0;
	uint32_t found = 0;
	bool found_primary = false;
	for (uint32_t i = 0; i < plane_resources->count_planes && !found_primary; i++) {
		uint32_t id = plane_resources->planes[i];
		drmModePlane *plane = drmModeGetPlane(fd, id);
		if (!plane)
			continue;
		if (plane->possible_crtcs & (1u << crtc_index)) {
			uint64_t type = 0;
			found = id;
			if (find_property(fd, id, DRM_MODE_OBJECT_PLANE, "type", &type) && type == DRM_PLANE_TYPE_PRIMARY)
				found_primary = true;
		}
		drmModeFreePlane(plane);
	}
	drmModeFreePlaneResources(plane_resources);
	return found;
}

/* wlroots drm.c wlr_drm_connector_get_panel_orientation with properties.c get_drm_prop_enum, as degrees
 * counter-clockwise (wl_output_transform 0/90/180/270). That wlroots commit returned early when the property
 * existed, the reverse of what it meant; here the early return is for a missing property. */
static int panel_rotation(int fd, uint32_t connector_id)
{
	uint64_t value = 0;
	uint32_t prop_id = find_property(fd, connector_id, DRM_MODE_OBJECT_CONNECTOR, "panel orientation", &value);
	if (!prop_id)
		return 0;
	drmModePropertyRes *prop = drmModeGetProperty(fd, prop_id);
	if (!prop)
		return 0;
	int rotation = 0;
	for (int i = 0; i < prop->count_enums; i++) {
		if (prop->enums[i].value != value)
			continue;
		const char *orientation = prop->enums[i].name;
		if (strcmp(orientation, "Left Side Up") == 0)
			rotation = 90;
		else if (strcmp(orientation, "Upside Down") == 0)
			rotation = 180;
		else if (strcmp(orientation, "Right Side Up") == 0)
			rotation = 270;
		else if (strcmp(orientation, "Normal") != 0)
			LOG("unknown panel orientation %s\n", orientation);
		break;
	}
	drmModeFreeProperty(prop);
	return rotation;
}

int dsl_kms_find_target(int fd, uint32_t connector_id, struct dsl_kms_target *target)
{
	memset(target, 0, sizeof(*target));
	if (drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0 ||
	    drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1) != 0) {
		LOG("atomic mode setting is unavailable: %s\n", strerror(errno));
		return -ENOTSUP;
	}
	drmModeRes *res = drmModeGetResources(fd);
	if (!res) {
		LOG("drmModeGetResources failed: %s\n", strerror(errno));
		return -errno;
	}
	drmModeConnector *conn = drmModeGetConnector(fd, connector_id);
	int ret = conn ? 0 : -ENOENT;
	drmModeModeInfo mode;
	int crtc_index = 0;
	if (ret == 0 && (ret = find_mode(conn, &mode)) != 0)
		LOG("connector %u has no mode\n", connector_id);
	if (ret == 0 && (ret = find_crtc(fd, res, conn, &target->crtc_id, &crtc_index)) != 0)
		LOG("no CRTC for connector %u\n", connector_id);
	if (ret == 0 && !(target->plane_id = find_plane(fd, crtc_index))) {
		LOG("no plane for CRTC %u\n", target->crtc_id);
		ret = -ENOENT;
	}
	if (ret == 0) {
		target->connector_id = connector_id;
		target->width = mode.hdisplay;
		target->height = mode.vdisplay;
		target->rotation = panel_rotation(fd, connector_id);
		memcpy(target->mode, &mode, sizeof(mode));
		LOG("connector %u: %ux%u@%u, CRTC %u, plane %u, rotation %d\n", connector_id, target->width,
		    target->height, mode.vrefresh, target->crtc_id, target->plane_id, target->rotation);
	}
	if (conn)
		drmModeFreeConnector(conn);
	drmModeFreeResources(res);
	return ret;
}

/* Mesa wsi_common_display.c drm_atomic_commit, "the initial setup of the display": the connector's CRTC_ID, the
 * CRTC's MODE_ID and ACTIVE. */
static int add_modeset(int fd, drmModeAtomicReq *req, const struct dsl_kms_target *target, uint64_t active,
		       uint32_t *blob_id)
{
	uint32_t conn_crtc = find_property(fd, target->connector_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", NULL);
	uint32_t crtc_mode = find_property(fd, target->crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID", NULL);
	uint32_t crtc_active = find_property(fd, target->crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE", NULL);
	if (!conn_crtc || !crtc_mode || !crtc_active) {
		LOG("the leased connector or CRTC lacks an atomic property\n");
		return -ENOTSUP;
	}
	if (drmModeCreatePropertyBlob(fd, target->mode, sizeof(drmModeModeInfo), blob_id) != 0)
		return -errno;
	drmModeAtomicAddProperty(req, target->connector_id, conn_crtc, target->crtc_id);
	drmModeAtomicAddProperty(req, target->crtc_id, crtc_mode, *blob_id);
	drmModeAtomicAddProperty(req, target->crtc_id, crtc_active, active);
	return 0;
}

/* The modeset of Mesa's drm_atomic_commit with ACTIVE 0 and no plane, committed alone. Linking the connector with
 * the CRTC left inactive is from cerroverb's commit 71a132b3b on github.com/cerroverb/azahar (branch
 * drm-leasing-link-crtc, LinkConnectorToLeasedCrtc), relicensed here under MIT by its author. */
int dsl_kms_link_connector(int fd, const struct dsl_kms_target *target)
{
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	if (!req)
		return -ENOMEM;
	uint32_t blob_id = 0;
	int ret = add_modeset(fd, req, target, 0, &blob_id);
	if (ret == 0 && drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) != 0) {
		ret = -errno;
		LOG("linking connector %u to CRTC %u failed: %s\n", target->connector_id, target->crtc_id,
		    strerror(errno));
	}
	drmModeAtomicFree(req);
	if (blob_id)
		drmModeDestroyPropertyBlob(fd, blob_id);
	return ret;
}

struct dumb_buffer {
	uint32_t stride, size, handle, fb;
	uint8_t *map;
};

struct dsl_panel {
	int fd;
	struct dsl_kms_target target;
	struct dumb_buffer bufs[2];
	unsigned int front_buf;
	bool flip_pending;
	bool active;
	uint32_t plane_props[10];
};

/* dvdhrm modeset-vsync.c modeset_destroy_fb */
static void destroy_dumb(int fd, struct dumb_buffer *buf)
{
	if (buf->map)
		munmap(buf->map, buf->size);
	if (buf->fb)
		drmModeRmFB(fd, buf->fb);
	struct drm_mode_destroy_dumb dreq = {.handle = buf->handle};
	if (buf->handle)
		drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
	memset(buf, 0, sizeof(*buf));
}

/* dvdhrm modeset-vsync.c modeset_create_fb: an XRGB8888 dumb buffer, its framebuffer and its mapping. */
static int create_dumb(int fd, uint32_t width, uint32_t height, struct dumb_buffer *buf)
{
	struct drm_mode_create_dumb creq = {.width = width, .height = height, .bpp = 32};
	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) {
		LOG("cannot create dumb buffer: %s\n", strerror(errno));
		return -errno;
	}
	buf->stride = creq.pitch;
	buf->size = creq.size;
	buf->handle = creq.handle;
	int ret = 0;
	if (drmModeAddFB(fd, width, height, 24, 32, buf->stride, buf->handle, &buf->fb)) {
		ret = -errno;
		LOG("cannot create framebuffer: %s\n", strerror(errno));
		destroy_dumb(fd, buf);
		return ret;
	}
	struct drm_mode_map_dumb mreq = {.handle = buf->handle};
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq)) {
		ret = -errno;
		LOG("cannot map dumb buffer: %s\n", strerror(errno));
		destroy_dumb(fd, buf);
		return ret;
	}
	buf->map = mmap(0, buf->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mreq.offset);
	if (buf->map == MAP_FAILED) {
		ret = -errno;
		buf->map = NULL;
		LOG("cannot mmap dumb buffer: %s\n", strerror(errno));
		destroy_dumb(fd, buf);
		return ret;
	}
	memset(buf->map, 0, buf->size);
	return 0;
}

enum plane_prop { FB_ID, CRTC_ID, SRC_X, SRC_Y, SRC_W, SRC_H, CRTC_X, CRTC_Y, CRTC_W, CRTC_H, PLANE_PROP_COUNT };
static const char *const plane_prop_names[PLANE_PROP_COUNT] = {
	"FB_ID", "CRTC_ID", "SRC_X", "SRC_Y", "SRC_W", "SRC_H", "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H",
};

struct dsl_panel *dsl_panel_open(int fd, const struct dsl_kms_target *target)
{
	struct dsl_panel *panel = calloc(1, sizeof(*panel));
	if (!panel)
		return NULL;
	panel->fd = fd;
	panel->target = *target;
	for (int i = 0; i < PLANE_PROP_COUNT; i++) {
		panel->plane_props[i] = find_property(fd, target->plane_id, DRM_MODE_OBJECT_PLANE, plane_prop_names[i], NULL);
		if (!panel->plane_props[i]) {
			LOG("plane %u has no %s property\n", target->plane_id, plane_prop_names[i]);
			free(panel);
			return NULL;
		}
	}
	for (int i = 0; i < 2; i++) {
		if (create_dumb(fd, target->width, target->height, &panel->bufs[i]) != 0) {
			dsl_panel_close(panel);
			return NULL;
		}
	}
	return panel;
}

void dsl_panel_upright_size(const struct dsl_panel *panel, int *width, int *height)
{
	bool turned = panel->target.rotation == 90 || panel->target.rotation == 270;
	*width = (int)(turned ? panel->target.height : panel->target.width);
	*height = (int)(turned ? panel->target.width : panel->target.height);
}

/* Mesa wsi_common_display.c drm_atomic_commit (kmscube drm-atomic.c drm_atomic_commit has the same plane part):
 * the modeset on the first commit, then the plane's framebuffer and position, with a flip event. */
static int commit_buffer(struct dsl_panel *panel, uint32_t fb)
{
	const struct dsl_kms_target *t = &panel->target;
	const uint32_t *prop = panel->plane_props;
	uint32_t flags = DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK;
	uint32_t blob_id = 0;
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	if (!req)
		return -ENOMEM;
	int ret = 0;
	if (!panel->active) {
		ret = add_modeset(panel->fd, req, t, 1, &blob_id);
		flags |= DRM_MODE_ATOMIC_ALLOW_MODESET;
	}
	if (ret == 0) {
		drmModeAtomicAddProperty(req, t->plane_id, prop[FB_ID], fb);
		drmModeAtomicAddProperty(req, t->plane_id, prop[CRTC_ID], t->crtc_id);
		drmModeAtomicAddProperty(req, t->plane_id, prop[SRC_X], 0);
		drmModeAtomicAddProperty(req, t->plane_id, prop[SRC_Y], 0);
		drmModeAtomicAddProperty(req, t->plane_id, prop[SRC_W], (uint64_t)t->width << 16);
		drmModeAtomicAddProperty(req, t->plane_id, prop[SRC_H], (uint64_t)t->height << 16);
		drmModeAtomicAddProperty(req, t->plane_id, prop[CRTC_X], 0);
		drmModeAtomicAddProperty(req, t->plane_id, prop[CRTC_Y], 0);
		drmModeAtomicAddProperty(req, t->plane_id, prop[CRTC_W], t->width);
		drmModeAtomicAddProperty(req, t->plane_id, prop[CRTC_H], t->height);
		if (drmModeAtomicCommit(panel->fd, req, flags, panel) != 0) {
			ret = -errno;
			LOG("atomic commit failed: %s\n", strerror(errno));
		} else {
			panel->active = true;
		}
	}
	drmModeAtomicFree(req);
	if (blob_id)
		drmModeDestroyPropertyBlob(panel->fd, blob_id);
	return ret;
}

/* dvdhrm modeset-vsync.c modeset_page_flip_event */
static void page_flip_event(int fd, unsigned int frame, unsigned int sec, unsigned int usec, void *data)
{
	struct dsl_panel *panel = data;
	panel->flip_pending = false;
}

/* dvdhrm modeset-vsync.c modeset_draw: the fd is readable when an event waits, drmHandleEvent reads it. */
int dsl_panel_handle_events(struct dsl_panel *panel)
{
	drmEventContext ev = {.version = 2, .page_flip_handler = page_flip_event};
	struct pollfd pfd = {.fd = panel->fd, .events = POLLIN};
	while (panel->flip_pending && poll(&pfd, 1, 0) > 0) {
		if (drmHandleEvent(panel->fd, &ev) != 0)
			return -errno;
	}
	return 0;
}

/* RGBA bytes to XRGB words: no source, a byte swap of R and B. */
static void rgba_to_xrgb_in_place(uint8_t *map, uint32_t stride, uint32_t width, uint32_t height)
{
	for (uint32_t y = 0; y < height; y++) {
		uint32_t *row = (uint32_t *)(map + (size_t)y * stride);
		for (uint32_t x = 0; x < width; x++) {
			uint32_t p = row[x];
			row[x] = (p & 0xff00ff00u) | ((p & 0xffu) << 16) | ((p >> 16) & 0xffu);
		}
	}
}

/* dvdhrm modeset-vsync.c modeset_draw_dev: draw into the back buffer, flip, swap on success. */
int dsl_panel_present(struct dsl_panel *panel, const void *pixels, int stride, enum dsl_format format)
{
	int ret = dsl_panel_handle_events(panel);
	if (ret != 0)
		return ret;
	if (panel->flip_pending)
		return -EBUSY;
	struct dumb_buffer *buf = &panel->bufs[panel->front_buf ^ 1];
	int width, height;
	dsl_panel_upright_size(panel, &width, &height);
	dsl_rotate_32(pixels, width, height, stride, buf->map, (int)buf->stride, panel->target.rotation);
	if (format == DSL_FORMAT_RGBA8888_BYTES)
		rgba_to_xrgb_in_place(buf->map, buf->stride, panel->target.width, panel->target.height);
	ret = commit_buffer(panel, buf->fb);
	if (ret == 0) {
		panel->front_buf ^= 1;
		panel->flip_pending = true;
	}
	return ret;
}

/* dvdhrm modeset-vsync.c modeset_cleanup: wait for a pending flip before the buffers go. The CRTC is left as it
 * is: the compositor takes it back with the lease. */
void dsl_panel_close(struct dsl_panel *panel)
{
	if (!panel)
		return;
	drmEventContext ev = {.version = 2, .page_flip_handler = page_flip_event};
	struct pollfd pfd = {.fd = panel->fd, .events = POLLIN};
	while (panel->flip_pending && poll(&pfd, 1, 100) > 0)
		drmHandleEvent(panel->fd, &ev);
	for (int i = 0; i < 2; i++)
		destroy_dumb(panel->fd, &panel->bufs[i]);
	free(panel);
}
