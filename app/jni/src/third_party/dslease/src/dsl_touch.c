/* SPDX-License-Identifier: MIT AND Zlib
 * Copyright (c) 2026 cerroverb
 *
 * A touchscreen read straight from its evdev node (no window gets the leased panel's touches). Ported from:
 * - SDL (zlib, Copyright (C) 1997-2025 Sam Lantinga), https://github.com/libsdl-org/SDL, branch release-2.30.x,
 *   commit 0aef2c3612294b8ed4fb9626b8426f4c9c835c6d: src/core/linux/SDL_evdev.c (SDL_EVDEV_init_touchscreen,
 *   SDL_EVDEV_Poll) and src/joystick/linux/SDL_sysjoystick.c (the scandir of /dev/input). LICENSES/Zlib-SDL.txt.
 *   Altered source: one finger (slot 0) instead of SDL's touch events, plain C in place of SDL's helpers.
 * - libevdev (MIT, Copyright (C) 2013 Red Hat, Inc.), libevdev/libevdev.c libevdev_grab, commit
 *   c3953e1bb8f813f3e248047d23fb0775b147da9f (read from the GitHub copy whot/libevdev). LICENSES/MIT-libevdev.txt.
 * - Opening the node with the openat system call is from cerroverb's MHGU Recomp AArch64 builds
 *   (github.com/cerroverb/MHGURecomp-aarch64, third_party/azahar-drm-lease/drm_lease_touch.cpp), relicensed here
 *   under MIT by its author: Steam's preloaded overlay library makes open() of input nodes fail. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "dslease.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#define LOG(...) fprintf(stderr, "dslease: " __VA_ARGS__)

struct dsl_touch {
	int fd;
	bool multi_slot;
	int current_slot;
	int min_x, range_x, min_y, range_y;
	bool out_of_sync;
	struct dsl_touch_point pending, reported;
	int raw_x, raw_y;
};

/* SDL_sysjoystick.c filter_entries for event nodes */
static int is_event_node(const struct dirent *entry)
{
	return strncmp(entry->d_name, "event", 5) == 0;
}

/* SDL_EVDEV_init_touchscreen: the axes of a multi-touch (ABS_MT_SLOT maximum above 0) or single-touch device. */
static int init_axes(struct dsl_touch *touch)
{
	struct input_absinfo abs_info;
	if (ioctl(touch->fd, EVIOCGABS(ABS_MT_SLOT), &abs_info) < 0)
		abs_info.maximum = 0;
	touch->multi_slot = abs_info.maximum != 0;
	unsigned long xreq = touch->multi_slot ? EVIOCGABS(ABS_MT_POSITION_X) : EVIOCGABS(ABS_X);
	unsigned long yreq = touch->multi_slot ? EVIOCGABS(ABS_MT_POSITION_Y) : EVIOCGABS(ABS_Y);
	if (ioctl(touch->fd, xreq, &abs_info) < 0)
		return -errno;
	touch->min_x = abs_info.minimum;
	touch->range_x = abs_info.maximum - abs_info.minimum;
	if (ioctl(touch->fd, yreq, &abs_info) < 0)
		return -errno;
	touch->min_y = abs_info.minimum;
	touch->range_y = abs_info.maximum - abs_info.minimum;
	return (touch->range_x > 0 && touch->range_y > 0) ? 0 : -EINVAL;
}

/* SDL_sysjoystick.c LINUX_ScanJoysticks's scandir loop, matched by the EVIOCGNAME of SDL_EVDEV_init_touchscreen. */
static int open_by_name(const char *device_name)
{
	struct dirent **entries = NULL;
	int count = scandir("/dev/input", &entries, is_event_node, alphasort);
	int found = -1;
	for (int i = 0; i < count; ++i) {
		char path[300], name[256] = "";
		snprintf(path, sizeof(path), "/dev/input/%s", entries[i]->d_name);
		if (found < 0) {
			int fd = (int)syscall(SYS_openat, AT_FDCWD, path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
			if (fd < 0) {
				LOG("cannot open %s: %s\n", path, strerror(errno));
			} else if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) >= 0 && strcmp(name, device_name) == 0) {
				LOG("touchscreen %s is %s\n", device_name, path);
				found = fd;
			} else {
				close(fd);
			}
		}
		free(entries[i]);
	}
	free(entries);
	return found;
}

struct dsl_touch *dsl_touch_open(const char *device_name)
{
	int fd = open_by_name(device_name);
	if (fd < 0) {
		LOG("no input device named %s\n", device_name);
		return NULL;
	}
	struct dsl_touch *touch = calloc(1, sizeof(*touch));
	if (!touch) {
		close(fd);
		return NULL;
	}
	touch->fd = fd;
	if (init_axes(touch) != 0) {
		LOG("%s has no usable touch axes\n", device_name);
		dsl_touch_close(touch);
		return NULL;
	}
	/* libevdev_grab: the compositor stops acting on these touches while we hold them. */
	if (ioctl(fd, EVIOCGRAB, (void *)1) != 0)
		LOG("cannot grab %s: %s\n", device_name, strerror(errno));
	return touch;
}

int dsl_touch_fd(const struct dsl_touch *touch)
{
	return touch->fd;
}

/* SDL_EVDEV_Poll, its touchscreen cases, for slot 0: positions and contact gathered until SYN_REPORT; after
 * SYN_DROPPED everything up to the next SYN_REPORT is skipped (SDL's out_of_sync). */
static void handle_event(struct dsl_touch *touch, const struct input_event *event)
{
	if (event->type == EV_SYN) {
		if (event->code == SYN_DROPPED) {
			touch->out_of_sync = true;
		} else if (event->code == SYN_REPORT) {
			if (!touch->out_of_sync) {
				touch->pending.x = (float)(touch->raw_x - touch->min_x) / (float)touch->range_x;
				touch->pending.y = (float)(touch->raw_y - touch->min_y) / (float)touch->range_y;
			}
			touch->out_of_sync = false;
		}
		return;
	}
	if (touch->out_of_sync)
		return;
	if (event->type == EV_KEY && event->code == BTN_TOUCH && !touch->multi_slot) {
		touch->pending.down = event->value != 0;
		return;
	}
	if (event->type != EV_ABS)
		return;
	switch (event->code) {
	case ABS_MT_SLOT:
		touch->current_slot = event->value;
		break;
	case ABS_MT_TRACKING_ID:
		if (touch->current_slot == 0)
			touch->pending.down = event->value >= 0;
		break;
	case ABS_MT_POSITION_X:
		if (touch->current_slot == 0)
			touch->raw_x = event->value;
		break;
	case ABS_MT_POSITION_Y:
		if (touch->current_slot == 0)
			touch->raw_y = event->value;
		break;
	case ABS_X:
		if (!touch->multi_slot)
			touch->raw_x = event->value;
		break;
	case ABS_Y:
		if (!touch->multi_slot)
			touch->raw_y = event->value;
		break;
	default:
		break;
	}
}

bool dsl_touch_read(struct dsl_touch *touch, struct dsl_touch_point *point)
{
	struct input_event events[32];
	ssize_t len;
	while ((len = read(touch->fd, events, sizeof(events))) > 0) {
		for (size_t i = 0; i < (size_t)len / sizeof(events[0]); ++i)
			handle_event(touch, &events[i]);
	}
	if (len < 0 && errno != EAGAIN)
		LOG("touchscreen read failed: %s\n", strerror(errno));
	bool changed = touch->pending.down != touch->reported.down ||
		       (touch->pending.down && (touch->pending.x != touch->reported.x || touch->pending.y != touch->reported.y));
	touch->reported = touch->pending;
	*point = touch->reported;
	return changed;
}

void dsl_touch_close(struct dsl_touch *touch)
{
	if (!touch)
		return;
	ioctl(touch->fd, EVIOCGRAB, (void *)0);
	close(touch->fd);
	free(touch);
}

/* No source: the inverse of dsl_rotate_32's turn, for a point in 0..1 (rotation counter-clockwise). */
void dsl_touch_to_upright(const struct dsl_touch_point *point, int rotation, float *x, float *y)
{
	switch (rotation) {
	case 90:
		*x = 1.0f - point->y;
		*y = point->x;
		break;
	case 180:
		*x = 1.0f - point->x;
		*y = 1.0f - point->y;
		break;
	case 270:
		*x = point->y;
		*y = 1.0f - point->x;
		break;
	default:
		*x = point->x;
		*y = point->y;
		break;
	}
}
