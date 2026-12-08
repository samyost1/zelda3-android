/* SPDX-License-Identifier: MIT AND Zlib
 * Copyright (c) 2026 cerroverb
 *
 * Turning a 32-bit picture by a multiple of 90 degrees, ported from SDL's software renderer:
 *   https://github.com/libsdl-org/SDL, src/render/software/SDL_rotate.c (computeSourceIncrements90 and
 *   TRANSFORM_SURFACE_90), branch release-2.30.x, commit 0aef2c3612294b8ed4fb9626b8426f4c9c835c6d.
 *   That file is from SDL_gfx, Copyright (C) 2001-2011 Andreas Schiffler, zlib license, LICENSES/Zlib-SDL_gfx.txt.
 * Altered source: plain pointers and strides in place of SDL_Surface, no flips, the angle given counter-clockwise. */
#include "dslease.h"

#include <string.h>

/* SDL computeSourceIncrements90, without the flips. angle: 0:0, 1:90, 2:180, 3:270 degrees clockwise. */
static void source_increments_90(int width, int height, int pitch, int angle, int *sincx, int *sincy, int *signx,
				 int *signy)
{
	const int bpp = 4;
	switch (angle) {
	case 0:
		*sincx = bpp;
		*sincy = pitch - width * *sincx;
		*signx = *signy = 1;
		break;
	case 1:
		*sincx = -pitch;
		*sincy = bpp - *sincx * height;
		*signx = 1;
		*signy = -1;
		break;
	case 2:
		*sincx = -bpp;
		*sincy = -width * *sincx - pitch;
		*signx = *signy = -1;
		break;
	case 3:
	default:
		*sincx = pitch;
		*sincy = -*sincx * height - bpp;
		*signx = -1;
		*signy = 1;
		break;
	}
}

/* SDL TRANSFORM_SURFACE_90 for 32-bit pixels. */
void dsl_rotate_32(const void *src, int width, int height, int src_stride, void *dst, int dst_stride, int rotation)
{
	const int angle = ((360 - rotation) / 90) % 4; /* counter-clockwise degrees to SDL's clockwise steps */
	const int dst_w = (angle & 1) ? height : width;
	const int dst_h = (angle & 1) ? width : height;
	const int dincy = dst_stride - dst_w * 4;
	int sincx, sincy, signx, signy;
	const uint8_t *sp = src;
	uint8_t *dp = dst;

	source_increments_90(width, height, src_stride, angle, &sincx, &sincy, &signx, &signy);
	if (signx < 0)
		sp += (width - 1) * 4;
	if (signy < 0)
		sp += (height - 1) * src_stride;

	for (int dy = 0; dy < dst_h; sp += sincy, dp += dincy, dy++) {
		if (sincx == 4) { /* advancing source and destination equally: SDL_memcpy */
			memcpy(dp, sp, (size_t)dst_w * 4);
			sp += dst_w * 4;
			dp += dst_w * 4;
		} else {
			for (uint8_t *de = dp + dst_w * 4; dp != de; sp += sincx, dp += 4)
				memcpy(dp, sp, 4);
		}
	}
}
