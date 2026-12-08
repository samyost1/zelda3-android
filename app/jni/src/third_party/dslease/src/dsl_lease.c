/* SPDX-License-Identifier: MIT AND BSL-1.0
 * Copyright (c) 2026 cerroverb
 *
 * The lease request (wp_drm_lease_device_v1), ported from Monado's Wayland direct mode window:
 *   https://gitlab.freedesktop.org/monado/monado, src/xrt/compositor/main/comp_window_direct_wayland.c,
 *   commit 94407f6679c6760b4e10be4429c569e994ed40f8 (read from the GitHub mirror shinyquagsire23/monado).
 *   Copyright 2019, Collabora, Ltd. Authors Drew DeVault, Lubosz Sarnecki, Simon Zeni. BSL-1.0, LICENSES/BSL-1.0.txt.
 * Changes: no Vulkan (the caller uses the fd), the connector chosen by name, one lease device kept per display. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "dslease.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>

#include "drm-lease-v1-client-protocol.h"

#define LOG(...) fprintf(stderr, "dslease: " __VA_ARGS__)

struct lease_connector {
	struct wp_drm_lease_connector_v1 *connector;
	char *name;
	uint32_t id;
	struct lease_connector *next;
};

struct lease_device {
	struct wp_drm_lease_device_v1 *device;
	int drm_fd;
	bool done;
	struct lease_connector *connectors;
	struct lease_device *next;
};

struct dsl_lease {
	struct wl_display *display;
	struct lease_device *devices;
	struct wp_drm_lease_v1 *lease;
	int leased_fd;
	bool finished;
	uint32_t connector_id;
};

/* Monado direct_wayland_lease_device_destroy */
static void lease_device_destroy(struct lease_device *dev)
{
	struct lease_connector *conn = dev->connectors, *next_conn;
	while (conn) {
		next_conn = conn->next;
		wp_drm_lease_connector_v1_destroy(conn->connector);
		free(conn->name);
		free(conn);
		conn = next_conn;
	}
	wp_drm_lease_device_v1_destroy(dev->device);
	if (dev->drm_fd >= 0)
		close(dev->drm_fd);
	free(dev);
}

/* Monado _lease_fd */
static void lease_fd(void *data, struct wp_drm_lease_v1 *wp_drm_lease_v1, int32_t leased_fd)
{
	struct dsl_lease *lease = data;
	lease->leased_fd = leased_fd;
}

/* Monado _lease_finished */
static void lease_finished(void *data, struct wp_drm_lease_v1 *wp_drm_lease_v1)
{
	struct dsl_lease *lease = data;
	if (lease->leased_fd >= 0) {
		close(lease->leased_fd);
		lease->leased_fd = -1;
	}
	lease->finished = true;
}

static const struct wp_drm_lease_v1_listener lease_listener = {
	.lease_fd = lease_fd,
	.finished = lease_finished,
};

/* Monado _lease_connector_name */
static void connector_name(void *data, struct wp_drm_lease_connector_v1 *wp_drm_lease_connector_v1, const char *name)
{
	struct lease_connector *conn = data;
	free(conn->name);
	conn->name = strdup(name);
}

static void connector_description(void *data, struct wp_drm_lease_connector_v1 *wp_drm_lease_connector_v1,
				  const char *description)
{
}

/* Monado _lease_connector_connector_id */
static void connector_id(void *data, struct wp_drm_lease_connector_v1 *wp_drm_lease_connector_v1, uint32_t id)
{
	struct lease_connector *conn = data;
	conn->id = id;
}

static void connector_done(void *data, struct wp_drm_lease_connector_v1 *wp_drm_lease_connector_v1)
{
}

static void connector_withdrawn(void *data, struct wp_drm_lease_connector_v1 *wp_drm_lease_connector_v1)
{
}

static const struct wp_drm_lease_connector_v1_listener connector_listener = {
	.name = connector_name,
	.description = connector_description,
	.connector_id = connector_id,
	.done = connector_done,
	.withdrawn = connector_withdrawn,
};

/* Monado _drm_lease_device_drm_fd: this fd is only for reading the device, the lease brings its own. */
static void device_drm_fd(void *data, struct wp_drm_lease_device_v1 *drm_lease_device, int fd)
{
	struct lease_device *dev = data;
	dev->drm_fd = fd;
}

/* Monado _drm_lease_device_connector */
static void device_connector(void *data, struct wp_drm_lease_device_v1 *wp_drm_lease_device_v1,
			     struct wp_drm_lease_connector_v1 *wp_drm_lease_connector_v1)
{
	struct lease_device *dev = data;
	struct lease_connector *conn = calloc(1, sizeof(*conn));
	if (!conn) {
		LOG("out of memory\n");
		wp_drm_lease_connector_v1_destroy(wp_drm_lease_connector_v1);
		return;
	}
	conn->connector = wp_drm_lease_connector_v1;
	wp_drm_lease_connector_v1_add_listener(conn->connector, &connector_listener, conn);
	conn->next = dev->connectors;
	dev->connectors = conn;
}

/* Monado _drm_lease_device_done */
static void device_done(void *data, struct wp_drm_lease_device_v1 *wp_drm_lease_device_v1)
{
	struct lease_device *dev = data;
	dev->done = true;
}

static void device_released(void *data, struct wp_drm_lease_device_v1 *wp_drm_lease_device_v1)
{
}

static const struct wp_drm_lease_device_v1_listener device_listener = {
	.drm_fd = device_drm_fd,
	.connector = device_connector,
	.done = device_done,
	.released = device_released,
};

/* Monado _registry_global_cb */
static void registry_global(void *data, struct wl_registry *registry, uint32_t name, const char *interface,
			    uint32_t version)
{
	struct dsl_lease *lease = data;
	if (strcmp(interface, wp_drm_lease_device_v1_interface.name) != 0)
		return;
	struct lease_device *dev = calloc(1, sizeof(*dev));
	if (!dev) {
		LOG("out of memory\n");
		return;
	}
	dev->device = wl_registry_bind(registry, name, &wp_drm_lease_device_v1_interface, 1);
	dev->drm_fd = -1;
	wp_drm_lease_device_v1_add_listener(dev->device, &device_listener, dev);
	dev->next = lease->devices;
	lease->devices = dev;
}

static void registry_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

/* Monado comp_window_direct_wayland_flush: read what the compositor sent, waiting at most timeout_ms (Monado
 * polls with 0). Returns the events dispatched, 0 on timeout, -1 on a broken connection. Used in place of
 * wl_display_roundtrip and wl_display_dispatch so a compositor that never answers cannot hang the caller. */
static int dispatch_timeout(struct wl_display *display, int timeout_ms)
{
	while (wl_display_prepare_read(display) != 0) {
		int pending = wl_display_dispatch_pending(display);
		if (pending != 0)
			return pending;
	}
	if (wl_display_flush(display) < 0 && errno != EAGAIN) {
		wl_display_cancel_read(display);
		return -1;
	}
	struct pollfd fds[] = {{.fd = wl_display_get_fd(display), .events = POLLIN}};
	if (poll(fds, 1, timeout_ms) > 0) {
		if (wl_display_read_events(display) < 0)
			return -1;
		return wl_display_dispatch_pending(display);
	}
	wl_display_cancel_read(display);
	return 0;
}

#define ANSWER_TIMEOUT_MS 2000

static void sync_done(void *data, struct wl_callback *callback, uint32_t serial)
{
	*(bool *)data = true;
}

static const struct wl_callback_listener sync_listener = {.done = sync_done};

/* wl_display_roundtrip, its wl_display.sync and wait for the callback, with dispatch_timeout's bound. */
static int roundtrip_timeout(struct wl_display *display)
{
	bool done = false;
	struct wl_callback *callback = wl_display_sync(display);
	wl_callback_add_listener(callback, &sync_listener, &done);
	int ret = 1;
	while (!done && (ret = dispatch_timeout(display, ANSWER_TIMEOUT_MS)) > 0)
		;
	wl_callback_destroy(callback);
	return done ? 0 : (ret == 0 ? -ETIMEDOUT : -EPIPE);
}

/* Monado comp_window_direct_wayland_init: bind every lease device and wait for each one's done event. */
static int collect_devices(struct dsl_lease *lease)
{
	struct wl_registry *registry = wl_display_get_registry(lease->display);
	wl_registry_add_listener(registry, &registry_listener, lease);
	int ret = roundtrip_timeout(lease->display);
	wl_registry_destroy(registry);
	if (ret != 0) {
		LOG("the compositor did not answer\n");
		return ret;
	}
	if (!lease->devices) {
		LOG("the compositor offers no wp_drm_lease_device_v1\n");
		return -ENOTSUP;
	}
	struct lease_device *dev = lease->devices;
	while (dev) {
		if (!dev->done) {
			if (dispatch_timeout(lease->display, ANSWER_TIMEOUT_MS) <= 0) {
				LOG("the lease device did not finish listing its connectors\n");
				return -ETIMEDOUT;
			}
			continue;
		}
		dev = dev->next;
	}
	return 0;
}

/* Monado's "pick the first connector available", with the connector chosen by name when one is given. */
static struct lease_connector *find_connector(struct dsl_lease *lease, const char *connector_name,
					      struct lease_device **device)
{
	for (struct lease_device *dev = lease->devices; dev; dev = dev->next) {
		for (struct lease_connector *conn = dev->connectors; conn; conn = conn->next) {
			LOG("offered connector %s (id %u)\n", conn->name ? conn->name : "?", conn->id);
			if (!connector_name || (conn->name && strcmp(conn->name, connector_name) == 0)) {
				*device = dev;
				return conn;
			}
		}
	}
	return NULL;
}

/* Monado comp_window_direct_wayland_create_surface, the lease part. */
static int submit_request(struct dsl_lease *lease, struct lease_device *dev, struct lease_connector *conn)
{
	struct wp_drm_lease_request_v1 *request = wp_drm_lease_device_v1_create_lease_request(dev->device);
	if (!request)
		return -ENOMEM;
	wp_drm_lease_request_v1_request_connector(request, conn->connector);
	lease->lease = wp_drm_lease_request_v1_submit(request);
	wp_drm_lease_v1_add_listener(lease->lease, &lease_listener, lease);
	while (lease->leased_fd < 0 && !lease->finished) {
		if (dispatch_timeout(lease->display, ANSWER_TIMEOUT_MS) <= 0) {
			LOG("no answer to the lease request\n");
			return -ETIMEDOUT;
		}
	}
	if (lease->finished) {
		LOG("the compositor refused the lease of %s\n", conn->name);
		return -EACCES;
	}
	lease->connector_id = conn->id;
	return 0;
}

struct dsl_lease *dsl_lease_request(const char *display_name, const char *connector_name)
{
	struct dsl_lease *lease = calloc(1, sizeof(*lease));
	if (!lease)
		return NULL;
	lease->leased_fd = -1;
	lease->display = wl_display_connect(display_name);
	if (!lease->display) {
		LOG("cannot connect to Wayland display %s\n", display_name ? display_name : "(default)");
		free(lease);
		return NULL;
	}
	struct lease_device *dev = NULL;
	struct lease_connector *conn = NULL;
	if (collect_devices(lease) == 0)
		conn = find_connector(lease, connector_name, &dev);
	if (!conn)
		LOG("connector %s is not offered\n", connector_name ? connector_name : "(any)");
	if (!conn || submit_request(lease, dev, conn) != 0) {
		dsl_lease_release(lease);
		return NULL;
	}
	LOG("leased %s (connector %u), fd %d\n", conn->name, conn->id, lease->leased_fd);
	return lease;
}

int dsl_lease_fd(const struct dsl_lease *lease)
{
	return lease->leased_fd;
}

uint32_t dsl_lease_connector_id(const struct dsl_lease *lease)
{
	return lease->connector_id;
}

bool dsl_lease_alive(struct dsl_lease *lease)
{
	return dispatch_timeout(lease->display, 0) >= 0 && !lease->finished;
}

/* Monado comp_window_direct_wayland_destroy */
void dsl_lease_release(struct dsl_lease *lease)
{
	if (!lease)
		return;
	struct lease_device *dev = lease->devices, *next_dev;
	while (dev) {
		next_dev = dev->next;
		lease_device_destroy(dev);
		dev = next_dev;
	}
	if (lease->lease) {
		if (lease->leased_fd >= 0)
			close(lease->leased_fd);
		wp_drm_lease_v1_destroy(lease->lease);
	}
	if (lease->display)
		wl_display_disconnect(lease->display);
	free(lease);
}
