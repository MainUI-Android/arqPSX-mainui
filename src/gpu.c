/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The GPU, ported to C from Mednafen's PS1 module (gpu.cpp, gpu_common.inc, gpu_polygon.cpp,
 * gpu_sprite.cpp, gpu_line.cpp; Copyright (C) 2011-2017 Mednafen Team, GPL-2.0-or-later). */
// (for sched_getaffinity)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <math.h>
#include <stdio.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "psx.h"
#include "pgxp/pgxp_main.h"
#include "pgxp/pgxp_gpu.h"
#include "pgxp/pgxp_mem.h"
#include "pgxp/pgxp_value.h"
#include "glr.h"

#define ALWAYS static inline __attribute__((always_inline))

enum { CMD_NONE = 0, CMD_FBWRITE = 1, CMD_FBREAD = 2, CMD_QUAD = 4, CMD_PLINE = 8 };

static const uint32_t dotRatios[5] = { 10, 8, 5, 4, 7 };
enum { HVIS_MAX = 2800, HVIS = 2640, HVIS_OFFS = (HVIS_MAX - HVIS) / 2, DRXBO = 32, FB_WIDTH = 768 };

static inline int32_t sx11(uint32_t v) {
	return (int32_t) (v << 21) >> 21;
}

#define VRAM(g, x, y) (g)->vram[((y) & 511) * 1024 + ((x) & 1023)]

ALWAYS void plotAt(struct Gpu* g, uint16_t* dest, int blend, bool maskEval, bool textured, uint16_t fore) {
	if (blend >= 0 && (fore & 0x8000)) {
		uint32_t bg = *dest, pix = 0;
		switch (blend) {
		case 0:
			bg |= 0x8000;
			pix = ((fore + bg) - ((fore ^ bg) & 0x0421)) >> 1;
			break;
		case 1: {
			bg &= ~0x8000u;
			uint32_t sum = fore + bg, carry = (sum - ((fore ^ bg) & 0x8421)) & 0x8420;
			pix = (sum - carry) | (carry - (carry >> 5));
			break;
		}
		case 2: {
			bg |= 0x8000;
			uint32_t f = fore & ~0x8000u;
			uint32_t diff = bg - f + 0x108420, borrow = (diff - ((bg ^ f) & 0x108420)) & 0x108420;
			pix = (diff - borrow) & (borrow - (borrow >> 5));
			break;
		}
		case 3: {
			bg &= ~0x8000u;
			uint32_t f = ((fore >> 2) & 0x1CE7) | 0x8000;
			uint32_t sum = f + bg, carry = (sum - ((f ^ bg) & 0x8421)) & 0x8420;
			pix = (sum - carry) | (carry - (carry >> 5));
			break;
		}
		}
		if (!maskEval || !(*dest & 0x8000)) {
			*dest = (textured ? pix : (pix & 0x7FFF)) | g->maskSet;
		}
	} else if (!maskEval || !(*dest & 0x8000)) {
		*dest = (textured ? fore : (fore & 0x7FFF)) | g->maskSet;
	}
}

ALWAYS void plot(struct Gpu* g, int blend, bool maskEval, bool textured, uint32_t x, uint32_t y, uint16_t fore) {
	plotAt(g, &g->vram[(y & 511) * 1024 + x], blend, maskEval, textured, fore);
}

// A pixel of the high-resolution VRAM.
#define HIRES(g, x, y) (g)->hires[(size_t) (y) * (1024 * (g)->hiresScale) + (x)]

// Upscaled with more drawing threads, each draws its own 16-row pieces of the VRAMs: whether native
// row y is this one's, and whether any of rows y0-y1 are.
static inline bool hiresMine(const struct Gpu* g, int32_t y) {
	return g->hiresParts < 2 || ((y & 511) >> 4) % g->hiresParts == g->hiresPart;
}

static inline bool hiresAny(const struct Gpu* g, int32_t y0, int32_t y1) {
	if (g->hiresParts < 2) return true;
	if (y1 - y0 >= 16 * g->hiresParts) return true;
	for (int32_t c = y0 >> 4; c <= y1 >> 4; c++) {
		if ((c & 31) % g->hiresParts == g->hiresPart) return true;
	}
	return false;
}

static const int8_t ditherTable[4][4] = { { -4, 0, -3, 1 }, { 2, -2, 3, -1 }, { -3, 1, -4, 0 }, { 3, -1, 2, -2 } };

ALWAYS uint16_t modTexel(struct Gpu* g, uint16_t texel, int32_t r, int32_t gr, int32_t b, int dx, int dy) {
	uint16_t out = texel & 0x8000;
	out |= g->ditherLut[dy][dx][((texel & 0x1F) * r) >> 4];
	out |= g->ditherLut[dy][dx][((texel & 0x3E0) * gr) >> 9] << 5;
	out |= g->ditherLut[dy][dx][((texel & 0x7C00) * b) >> 14] << 10;
	return out;
}

// The CLUT cache reloads when the palette moves or more entries are needed than it holds: 8-bit to
// 4-bit keeps it (ps1-tests clut-cache on hardware).
ALWAYS void updateClut(struct Gpu* g, bool draw, int texMode, uint16_t raw) {
	if (texMode < 2) {
		uint32_t tag = raw & 0x7FFF, count = texMode ? 256 : 16;
		if (g->clutTag != tag || g->clutCount < count) {
			const uint16_t* line = &g->vram[((raw >> 6) & 0x1FF) * 1024];
			uint32_t cx = (raw & 0x3F) << 4;
			g->drawTime -= count;
			for (uint32_t i = 0; draw && i < count; i++) {
				g->clut[i] = line[(cx + i) & 0x3FF];
			}
			g->clutTag = tag;
			g->clutCount = count;
		}
	}
}

static void recalcWindow(struct Gpu* g) {
	g->window.xAnd = ~(g->tww << 3);
	g->window.xAdd = ((g->twx & g->tww) << 3) + (g->texPageX << (2 - (g->texMode < 2 ? g->texMode : 2)));
	g->window.yAnd = ~(g->twh << 3);
	g->window.yAdd = ((g->twy & g->twh) << 3) + g->texPageY;
}

// (Without draw, only the cache's tags and the time.)
ALWAYS uint16_t texel(struct Gpu* g, bool draw, int texMode, uint32_t u, uint32_t v) {
	uint32_t uExt = (u & g->window.xAnd) + g->window.xAdd;
	uint32_t fx = (uExt >> (2 - texMode)) & 1023;
	uint32_t fy = (v & g->window.yAnd) + g->window.yAdd;
	uint32_t gro = fy * 1024 + fx;
	if (draw && g->roughTime) {
		// The Fast mode draws from VRAM itself, without the texture cache
		uint16_t w = g->vram[gro & (512 * 1024 - 1)];
		if (texMode != 2) {
			w = texMode == 0 ? (w >> ((uExt & 3) * 4)) & 0xF : (w >> ((uExt & 1) * 8)) & 0xFF;
			w = g->clut[w];
		}
		return w;
	}
	uint32_t index = texMode == 0 ? (((gro >> 2) & 3) | ((gro >> 8) & 0xFC)) : (((gro >> 2) & 7) | ((gro >> 7) & 0xF8));
	struct { uint16_t data[4]; uint32_t tag; }* c = (void*) &g->texCache[index];
	if (c->tag != (gro & ~3u)) {
		g->drawTime -= 4;
		if (draw) memcpy(c->data, &g->vram[(gro & ~3u) & (512 * 1024 - 1)], 8);
		c->tag = gro & ~3u;
	}
	if (!draw) return 0;
	uint16_t w = c->data[gro & 3];
	if (texMode != 2) {
		w = texMode == 0 ? (w >> ((uExt & 3) * 4)) & 0xF : (w >> ((uExt & 1) * 8)) & 0xFF;
		w = g->clut[w];
	}
	return w;
}

ALWAYS bool skipDisplayedField(const struct Gpu* g) {
	// Exact mode must preserve the console's field writes and their timing even
	// when the frontend is shown a progressive picture (menus drawn a field at a time).
	return (g->displayMode & 0x24) == 0x24 && !g->drawDisplayed && (!g->progressive || !g->roughTime);
}

ALWAYS bool lineSkip(struct Gpu* g, unsigned y) {
	return skipDisplayedField(g) && (y & 1) == ((g->displayY + g->fieldReadout) & 1);
}

static void invalidateTexCache(struct Gpu* g) {
	// (The Fast and Balanced modes don't keep the texture cache)
	if (g->roughTime) return;
	for (int i = 0; i < 256; i++) {
		g->texCache[i].tag = ~0u;
	}
}

static void invalidateCache(struct Gpu* g) {
	g->clutTag = ~0u;
	invalidateTexCache(g);
}

// Triangles

enum { COORD_FBS = 12, COORD_POST_PADDING = 12 };

struct Interp { uint32_t u, v, r, g, b; };
struct Deltas { uint32_t dudx, dvdx, drdx, dgdx, dbdx, dudy, dvdy, drdy, dgdy, dbdy; };

static inline int64_t polyXfp(uint32_t x) {
	return (int64_t) (((uint64_t) x << 32) + ((1ull << 32) - (1 << 11)));
}

static inline int64_t polyXfpStep(int32_t dx, int32_t dy) {
	int64_t ex = (int64_t) ((uint64_t) (int64_t) dx << 32);
	if (ex < 0) ex -= dy - 1;
	if (ex > 0) ex += dy - 1;
	return ex / dy;
}

#define CALCIS(x, y) (((B->x - A->x) * (C->y - B->y)) - ((C->x - B->x) * (B->y - A->y)))
ALWAYS bool deltas(struct Deltas* d, const struct GpuVertex* A, const struct GpuVertex* B, const struct GpuVertex* C, bool gouraud, bool textured) {
	int32_t denom = CALCIS(x, y);
	if (!denom) return false;
	if (gouraud) {
		d->drdx = (uint32_t) ((int32_t) (CALCIS(r, y)) * (1 << COORD_FBS) / denom) << COORD_POST_PADDING;
		d->drdy = (uint32_t) ((int32_t) (CALCIS(x, r)) * (1 << COORD_FBS) / denom) << COORD_POST_PADDING;
		d->dgdx = (uint32_t) ((int32_t) (CALCIS(g, y)) * (1 << COORD_FBS) / denom) << COORD_POST_PADDING;
		d->dgdy = (uint32_t) ((int32_t) (CALCIS(x, g)) * (1 << COORD_FBS) / denom) << COORD_POST_PADDING;
		d->dbdx = (uint32_t) ((int32_t) (CALCIS(b, y)) * (1 << COORD_FBS) / denom) << COORD_POST_PADDING;
		d->dbdy = (uint32_t) ((int32_t) (CALCIS(x, b)) * (1 << COORD_FBS) / denom) << COORD_POST_PADDING;
	}
	if (textured) {
		d->dudx = (uint32_t) ((int32_t) (CALCIS(u, y)) * (1 << COORD_FBS) / denom) << COORD_POST_PADDING;
		d->dudy = (uint32_t) ((int32_t) (CALCIS(x, u)) * (1 << COORD_FBS) / denom) << COORD_POST_PADDING;
		d->dvdx = (uint32_t) ((int32_t) (CALCIS(v, y)) * (1 << COORD_FBS) / denom) << COORD_POST_PADDING;
		d->dvdy = (uint32_t) ((int32_t) (CALCIS(x, v)) * (1 << COORD_FBS) / denom) << COORD_POST_PADDING;
	}
	return true;
}
#undef CALCIS

// The same for the high-resolution VRAM, its coordinates too large for 32-bit products.
#define CALCIS(x, y) ((int64_t) (int32_t) (B->x - A->x) * (int32_t) (C->y - B->y) - (int64_t) (int32_t) (C->x - B->x) * (int32_t) (B->y - A->y))
#define STEP(n) ((uint32_t) (int32_t) ((n) * (1 << COORD_FBS) / denom) << COORD_POST_PADDING)
ALWAYS bool deltasWide(struct Deltas* d, const struct GpuVertex* A, const struct GpuVertex* B, const struct GpuVertex* C, bool gouraud, bool textured) {
	int64_t denom = CALCIS(x, y);
	if (!denom) return false;
	if (gouraud) {
		d->drdx = STEP(CALCIS(r, y));
		d->drdy = STEP(CALCIS(x, r));
		d->dgdx = STEP(CALCIS(g, y));
		d->dgdy = STEP(CALCIS(x, g));
		d->dbdx = STEP(CALCIS(b, y));
		d->dbdy = STEP(CALCIS(x, b));
	}
	if (textured) {
		d->dudx = STEP(CALCIS(u, y));
		d->dudy = STEP(CALCIS(x, u));
		d->dvdx = STEP(CALCIS(v, y));
		d->dvdy = STEP(CALCIS(x, v));
	}
	return true;
}
#undef STEP
#undef CALCIS

ALWAYS void addDx(struct Interp* i, const struct Deltas* d, uint32_t n, bool gouraud, bool textured) {
	if (textured) { i->u += d->dudx * n; i->v += d->dvdx * n; }
	if (gouraud) { i->r += d->drdx * n; i->g += d->dgdx * n; i->b += d->dbdx * n; }
}

ALWAYS void addDy(struct Interp* i, const struct Deltas* d, uint32_t n, bool gouraud, bool textured) {
	if (textured) { i->u += d->dudy * n; i->v += d->dvdy * n; }
	if (gouraud) { i->r += d->drdy * n; i->g += d->dgdy * n; i->b += d->dbdy * n; }
}

// Spans 8 pixels at a time in the compiler's vectors (NEON on ARM, SSE2 on x86): texels are fetched
// one by one in order as before, then shading, blending, the mask test and the write for all 8, with
// plot()'s results (-DVECTOR_SPANS=0 turns them off). A channel's ((t & mask) * c) >> n is
// ((t >> shift) & 31) * c >> 4.
#ifndef VECTOR_SPANS
#define VECTOR_SPANS 1
#endif

typedef uint16_t V16 __attribute__((vector_size(16)));
typedef int16_t S16 __attribute__((vector_size(16)));
typedef uint32_t V32 __attribute__((vector_size(32)));
typedef uint32_t V4 __attribute__((vector_size(16)));
typedef uint8_t V8 __attribute__((vector_size(8)));

// The dither offsets of 8 pixels in a row from a pixel at x & 3, for each y & 3.
static S16 ditherRows[4][4];

static void ditherRowsMake(void) {
	static bool made;
	if (made) return;
	made = true;
	for (int y = 0; y < 4; y++)
		for (int x = 0; x < 4; x++)
			for (int k = 0; k < 8; k++) ditherRows[y][x][k] = ditherTable[y][(x + k) & 3];
}

ALWAYS V16 vsel(V16 m, V16 a, V16 b) {
	return (a & m) | (b & ~m);
}

ALWAYS V16 clamp31(S16 v) {
#if defined(__aarch64__)
	return (V16) vminq_s16(vmaxq_s16((int16x8_t) v, vdupq_n_s16(0)), vdupq_n_s16(31));
#else
	v &= ~(v >> 15);
	return vsel((V16) (v > 31), (V16) {} + 31, (V16) v);
#endif
}

ALWAYS V16 shadeChannel(V16 t, V16 c, S16 off) {
	return clamp31(((S16) (((t & 31) * c) >> 4) + off) >> 3);
}

ALWAYS V16 blendChannel(int blend, V16 f, V16 b) {
	f &= 31;
	b &= 31;
	switch (blend) {
	case 0: return (b + f) >> 1;
	case 1: return clamp31((S16) (b + f));
	case 2: return (b - f) & (V16) (b > f);
	default: return clamp31((S16) (b + (f >> 2)));
	}
}

ALWAYS V16 finish(struct Gpu* g, V16 fore, V16 active, V16 bg, int blend, bool maskEval, bool textured) {
	V16 pix = fore;
	if (blend >= 0) {
		V16 mixed = blendChannel(blend, fore, bg) | blendChannel(blend, fore >> 5, bg >> 5) << 5 | blendChannel(blend, fore >> 10, bg >> 10) << 10;
		pix = vsel((V16) ((S16) fore < 0), mixed | 0x8000, fore);
	}
	if (!textured) pix &= 0x7FFF;
	pix |= g->maskSet;
	if (maskEval) active &= (V16) ((S16) bg >= 0);
	return vsel(active, pix, bg);
}

ALWAYS V16 modulate(V16 t, V16 r, V16 gr, V16 b, S16 off) {
	return (t & 0x8000) | shadeChannel(t, r, off) | shadeChannel(t >> 5, gr, off) << 5 | shadeChannel(t >> 10, b, off) << 10;
}

// Whether a span could fetch texels from its own pixels; then it goes pixel by pixel.
ALWAYS bool texOverlap(struct Gpu* g, int texMode, int y, int32_t x, int32_t w) {
	uint32_t pw = 64u << texMode;
	return ((uint32_t) (y - (int) g->texPageY) & 511) < 256 &&
	       (((uint32_t) (x - (int32_t) g->texPageX) & 1023) < pw || ((g->texPageX - (uint32_t) x) & 1023) < (uint32_t) w);
}

ALWAYS void drawSpan(struct Gpu* g, bool hires, bool draw, int y, int32_t xStart, int32_t xBound, struct Interp ig, const struct Deltas* d,
                     bool gouraud, bool textured, int blend, bool texMult, int texMode, bool maskEval) {
	if (lineSkip(g, hires ? y / g->hiresScale : y) || (hires && !hiresMine(g, y / g->hiresScale))) return;
	if (!hires && draw && ((g->drawParity >= 0 && (y & 1) != g->drawParity) || !hiresMine(g, y))) return;
	int32_t xAdjust = xStart, w = xBound - xStart, x = hires ? xStart : sx11(xStart);
	int32_t clipX0 = hires ? g->clipX0 * g->hiresScale : g->clipX0, clipX1 = hires ? (g->clipX1 + 1) * g->hiresScale - 1 : g->clipX1;
	if (x < clipX0) {
		int32_t delta = clipX0 - x;
		xAdjust += delta;
		x += delta;
		w -= delta;
	}
	if (x + w > clipX1 + 1) w = clipX1 + 1 - x;
	if (w <= 0) return;
	addDx(&ig, d, xAdjust, gouraud, textured);
	addDy(&ig, d, y, gouraud, textured);
	if (gouraud || textured) g->drawTime -= w * 2;
	else if (blend >= 0 || maskEval) g->drawTime -= w + ((w + 1) >> 1);
	else g->drawTime -= w;
	if (!draw && !textured) return;
	if (VECTOR_SPANS && draw && w >= 8 && !(textured && !hires && texOverlap(g, texMode, y, x, w))) {
		uint16_t* dest = hires ? &HIRES(g, x, y) : &g->vram[(y & 511) * 1024 + x];
		bool dith = g->dither && (textured ? texMult : gouraud);
		S16 off = dith ? ditherRows[y & 3][x & 3] : (S16) {};
		V16 c0 = (V16) {} + (uint16_t) (ig.r >> (COORD_FBS + COORD_POST_PADDING));
		V16 c1 = (V16) {} + (uint16_t) (ig.g >> (COORD_FBS + COORD_POST_PADDING));
		V16 c2 = (V16) {} + (uint16_t) (ig.b >> (COORD_FBS + COORD_POST_PADDING));
		// (upscaled, neighbouring pixels mostly share a texel: it's fetched again only when it changes)
		uint32_t lastU = ~0u, lastV = ~0u;
		uint16_t last = 0;
		// The Fast and Balanced modes' texels straight from VRAM (texel()), and the colours, worked out
		// for 8 pixels at once; only the reads are one by one
		const V32 steps = { 0, 1, 2, 3, 4, 5, 6, 7 };
		bool wide = !hires && g->roughTime;
#if defined(__aarch64__)
		// (a 4-bit texture's 16 colours, for looking up 8 at once)
		uint8x16x2_t clut16 = {};
		if (textured && texMode == 0) clut16 = vld1q_u8_x2((const uint8_t*) g->clut);
#endif
		do {
			V16 fore = {}, active = ~(V16) {}, tex = {};
			// (the texels gathered in an array, then taken into a vector at once)
			uint16_t texels[8];
			if (wide) {
				if (textured) {
					V32 u = (ig.u + steps * d->dudx) >> (COORD_FBS + COORD_POST_PADDING);
					V32 v = (ig.v + steps * d->dvdx) >> (COORD_FBS + COORD_POST_PADDING);
					V32 uExt = (u & g->window.xAnd) + g->window.xAdd;
					V32 at = (((v & g->window.yAnd) + g->window.yAdd) * 1024 + ((uExt >> (2 - texMode)) & 1023)) & (512 * 1024 - 1);
					bool done = false;
#if defined(__aarch64__)
					// The 8 texels' halfwords within 4 (4-bit) or 8 of a row, as mostly: those read at once,
					// the 8 picked out of them, then their colours
					const uint32_t* const lanes = (const uint32_t*) &at;
					uint32x4_t a0 = vld1q_u32(lanes), a1 = vld1q_u32(lanes + 4);
					uint32_t lo = vminvq_u32(vminq_u32(a0, a1)), hi = vmaxvq_u32(vmaxq_u32(a0, a1));
					if (texMode != 0 && hi - lo <= 7 && (lo & 1023) <= 1016) {
						uint8x16_t bytes = vld1q_u8((const uint8_t*) &g->vram[lo]);
						if (texMode == 1) {
							uint8_t index[8];
							vst1_u8(index, vqtbl1_u8(bytes, (uint8x8_t) __builtin_convertvector((at - lo) * 2 + (uExt & 1), V8)));
							for (int k = 0; k < 8; k++) texels[k] = g->clut[index[k]];
							done = true;
						} else {
							uint8x8_t half = (uint8x8_t) __builtin_convertvector((at - lo) * 2, V8);
							uint8x8x2_t pair = vzip_u8(half, vadd_u8(half, vdup_n_u8(1)));
							tex = (V16) vqtbl1q_u8(bytes, vcombine_u8(pair.val[0], pair.val[1]));
							goto fetched;
						}
					}
					if (texMode == 0) {
						if (hi - lo <= 3 && (lo & 1023) <= 1020) {
							uint8x8_t bytes = vld1_u8((const uint8_t*) &g->vram[lo]);
							uint8x8x2_t nibbles = vzip_u8(vand_u8(bytes, vdup_n_u8(15)), vshr_n_u8(bytes, 4));
							uint8x8_t pick = (uint8x8_t) __builtin_convertvector((at - lo) * 4 + (uExt & 3), V8);
							uint8x8_t index = vshl_n_u8(vqtbl1_u8(vcombine_u8(nibbles.val[0], nibbles.val[1]), pick), 1);
							uint8x8x2_t pair = vzip_u8(index, vadd_u8(index, vdup_n_u8(1)));
							tex = (V16) vqtbl2q_u8(clut16, vcombine_u8(pair.val[0], pair.val[1]));
							done = true;
							goto fetched;
						}
					}
#endif
					if (!done) {
						V32 words;
						for (int k = 0; k < 8; k++) words[k] = g->vram[at[k]];
						if (texMode == 2) {
							for (int k = 0; k < 8; k++) texels[k] = (uint16_t) words[k];
						} else {
							V32 index = texMode == 0 ? (words >> ((uExt & 3) * 4)) & 0xF : (words >> ((uExt & 1) * 8)) & 0xFF;
#if defined(__aarch64__)
							if (texMode == 0) {
								uint8x8_t i2 = vshl_n_u8((uint8x8_t) __builtin_convertvector(index, V8), 1);
								uint8x8x2_t pair = vzip_u8(i2, vadd_u8(i2, vdup_n_u8(1)));
								tex = (V16) vqtbl2q_u8(clut16, vcombine_u8(pair.val[0], pair.val[1]));
								goto fetched;
							}
#endif
							for (int k = 0; k < 8; k++) texels[k] = g->clut[index[k]];
						}
					}
					memcpy(&tex, texels, sizeof tex);
#if defined(__aarch64__)
				fetched:;
#endif
				}
				if (gouraud) {
					c0 = __builtin_convertvector((ig.r + steps * d->drdx) >> (COORD_FBS + COORD_POST_PADDING), V16);
					c1 = __builtin_convertvector((ig.g + steps * d->dgdx) >> (COORD_FBS + COORD_POST_PADDING), V16);
					c2 = __builtin_convertvector((ig.b + steps * d->dbdx) >> (COORD_FBS + COORD_POST_PADDING), V16);
				}
				addDx(&ig, d, 8, gouraud, textured);
			}
			for (int k = 0; !wide && k < 8; k++) {
				if (textured && hires) {
					uint32_t tu = ig.u >> (COORD_FBS + COORD_POST_PADDING), tv = ig.v >> (COORD_FBS + COORD_POST_PADDING);
					if (tu != lastU || tv != lastV) {
						last = texel(g, true, texMode, tu, tv);
						lastU = tu;
						lastV = tv;
					}
					texels[k] = last;
				} else if (textured) {
					texels[k] = texel(g, true, texMode, ig.u >> (COORD_FBS + COORD_POST_PADDING), ig.v >> (COORD_FBS + COORD_POST_PADDING));
				}
				if (gouraud) {
					c0[k] = (uint16_t) (ig.r >> (COORD_FBS + COORD_POST_PADDING));
					c1[k] = (uint16_t) (ig.g >> (COORD_FBS + COORD_POST_PADDING));
					c2[k] = (uint16_t) (ig.b >> (COORD_FBS + COORD_POST_PADDING));
				}
				addDx(&ig, d, 1, gouraud, textured);
			}
			if (textured) {
				if (wide) fore = tex;
				else memcpy(&fore, texels, sizeof fore);
				active = (V16) (fore != 0);
				if (texMult) fore = modulate(fore, c0, c1, c2, off);
			} else if (dith) {
				fore = 0x8000 | clamp31(((S16) c0 + off) >> 3) | clamp31(((S16) c1 + off) >> 3) << 5 | clamp31(((S16) c2 + off) >> 3) << 10;
			} else {
				fore = 0x8000 | c0 >> 3 | (c1 >> 3) << 5 | (c2 >> 3) << 10;
			}
			V16 bg;
			memcpy(&bg, dest, sizeof bg);
			bg = finish(g, fore, active, bg, blend, maskEval, textured);
			memcpy(dest, &bg, sizeof bg);
			dest += 8;
			x += 8;
			w -= 8;
		} while (w >= 8);
		if (w <= 0) return;
	}
	do {
		uint32_t r = ig.r >> (COORD_FBS + COORD_POST_PADDING);
		uint32_t gg = ig.g >> (COORD_FBS + COORD_POST_PADDING);
		uint32_t b = ig.b >> (COORD_FBS + COORD_POST_PADDING);
		if (textured) {
			uint16_t t = texel(g, draw, texMode, ig.u >> (COORD_FBS + COORD_POST_PADDING), ig.v >> (COORD_FBS + COORD_POST_PADDING));
			if (draw && t) {
				if (texMult) {
					int dx = x & 3, dy = y & 3;
					if (!g->dither) { dx = 3; dy = 2; }
					t = modTexel(g, t, r, gg, b, dx, dy);
				}
				if (hires) plotAt(g, &HIRES(g, x, y), blend, maskEval, true, t);
				else plot(g, blend, maskEval, true, x, y, t);
			}
		} else {
			uint16_t pix = 0x8000;
			if (gouraud && g->dither) {
				pix |= g->ditherLut[y & 3][x & 3][r] | g->ditherLut[y & 3][x & 3][gg] << 5 | g->ditherLut[y & 3][x & 3][b] << 10;
			} else {
				pix |= (r >> 3) | (gg >> 3) << 5 | (b >> 3) << 10;
			}
			if (hires) plotAt(g, &HIRES(g, x, y), blend, maskEval, false, pix);
			else plot(g, blend, maskEval, false, x, y, pix);
		}
		x++;
		addDx(&ig, d, 1, gouraud, textured);
	} while (--w > 0);
}

static inline void swapVertex(struct GpuVertex* a, struct GpuVertex* b) {
	struct GpuVertex t = *a;
	*a = *b;
	*b = t;
}

// The Fast mode's drawing time for a triangle (from its top to its bottom): its area within the drawing area at the
// rate drawSpan charges.
static void roughTriangle(struct Gpu* g, const struct GpuVertex* v, int32_t top, int32_t bottom, bool gouraud, bool textured, int blend, bool maskEval) {
	int64_t area2 = (int64_t) (v[1].x - v[0].x) * (v[2].y - v[0].y) - (int64_t) (v[2].x - v[0].x) * (v[1].y - v[0].y);
	if (area2 < 0) area2 = -area2;
	int32_t x0 = v[0].x, x1 = v[0].x;
	for (int i = 1; i < 3; i++) {
		if (v[i].x < x0) x0 = v[i].x;
		if (v[i].x > x1) x1 = v[i].x;
	}
	int32_t y0 = top > g->clipY0 ? top : g->clipY0, y1 = bottom < g->clipY1 + 1 ? bottom : g->clipY1 + 1;
	if (x0 < g->clipX0) x0 = g->clipX0;
	if (x1 > g->clipX1 + 1) x1 = g->clipX1 + 1;
	if (x1 <= x0 || y1 <= y0) return;
	int64_t pixels = area2 / 2, box = (int64_t) (x1 - x0) * (y1 - y0);
	if (pixels > box) pixels = box;
	// 480i draws every other line, as lineSkip says
	if ((g->displayMode & 0x24) == 0x24 && !g->drawDisplayed && !g->progressive) pixels >>= 1;
	if (gouraud || textured) g->drawTime -= (int32_t) (pixels * 2);
	else if (blend >= 0 || maskEval) g->drawTime -= (int32_t) (pixels + ((pixels + 1) >> 1));
	else g->drawTime -= (int32_t) pixels;
}

// Sorts the vertices top to bottom; the one the interpolation starts from.
static unsigned sortTriangle(struct GpuVertex* v) {
	unsigned cv = 0;
	if (v[1].x <= v[0].x) cv = v[2].x <= v[1].x ? 4 : 2;
	else if (v[2].x < v[0].x) cv = 4;
	else cv = 1;
	if (v[2].y < v[1].y) {
		swapVertex(&v[2], &v[1]);
		cv = ((cv >> 1) & 2) | ((cv << 1) & 4) | (cv & 1);
	}
	if (v[1].y < v[0].y) {
		swapVertex(&v[1], &v[0]);
		cv = ((cv >> 1) & 1) | ((cv << 1) & 2) | (cv & 4);
	}
	if (v[2].y < v[1].y) {
		swapVertex(&v[2], &v[1]);
		cv = ((cv >> 1) & 2) | ((cv << 1) & 4) | (cv & 1);
	}
	return cv >> 1;
}

ALWAYS void drawTriangle(struct Gpu* g, bool hires, bool draw, struct GpuVertex* v, bool gouraud, bool textured, int blend, bool texMult, int texMode,
                         bool maskEval) {
	struct Deltas d;
	if (abs(v[2].x - v[0].x) >= 1024 || abs(v[2].x - v[1].x) >= 1024 || abs(v[1].x - v[0].x) >= 1024) return;
	if (draw && g->hiresParts > 1) {
		int32_t top = v[0].y, bottom = v[0].y;
		for (int i = 1; i < 3; i++) {
			if (v[i].y < top) top = v[i].y;
			if (v[i].y > bottom) bottom = v[i].y;
		}
		if (top < g->clipY0) top = g->clipY0;
		if (bottom > g->clipY1) bottom = g->clipY1;
		if (bottom < top || !hiresAny(g, top, bottom)) return;
	}
	int32_t scale = hires ? g->hiresScale : 1, clipY0 = g->clipY0 * scale, clipY1 = (g->clipY1 + 1) * scale - 1;
	for (int i = 0; hires && i < 3; i++) {
		v[i].x *= scale;
		v[i].y *= scale;
	}
	if (!draw && g->roughTime) {
		// (the time doesn't need the vertices sorted, only the top and bottom)
		int32_t top = v[0].y, bottom = v[0].y;
		for (int i = 1; i < 3; i++) {
			if (v[i].y < top) top = v[i].y;
			if (v[i].y > bottom) bottom = v[i].y;
		}
		if (top != bottom && bottom - top < 512) roughTriangle(g, v, top, bottom, gouraud, textured, blend, maskEval);
		return;
	}
	unsigned core = sortTriangle(v);
	if (v[0].y == v[2].y || v[2].y - v[0].y >= 512 * scale) return;
	if (!(hires ? deltasWide(&d, &v[0], &v[1], &v[2], gouraud, textured) : deltas(&d, &v[0], &v[1], &v[2], gouraud, textured))) return;

	struct Interp ig;
	if (textured) {
		ig.u = ((v[core].u << COORD_FBS) + (1 << (COORD_FBS - 1))) << COORD_POST_PADDING;
		ig.v = ((v[core].v << COORD_FBS) + (1 << (COORD_FBS - 1))) << COORD_POST_PADDING;
	}
	ig.r = ((v[core].r << COORD_FBS) + (1 << (COORD_FBS - 1))) << COORD_POST_PADDING;
	ig.g = ((v[core].g << COORD_FBS) + (1 << (COORD_FBS - 1))) << COORD_POST_PADDING;
	ig.b = ((v[core].b << COORD_FBS) + (1 << (COORD_FBS - 1))) << COORD_POST_PADDING;
	addDx(&ig, &d, -v[core].x, gouraud, textured);
	addDy(&ig, &d, -v[core].y, gouraud, textured);

	int64_t baseCoord = polyXfp(v[0].x);
	int64_t baseStep = polyXfpStep(v[2].x - v[0].x, v[2].y - v[0].y);
	int64_t boundUs, boundLs;
	bool right;
	if (v[1].y == v[0].y) {
		boundUs = 0;
		right = v[1].x > v[0].x;
	} else {
		boundUs = polyXfpStep(v[1].x - v[0].x, v[1].y - v[0].y);
		right = boundUs > baseStep;
	}
	boundLs = v[2].y == v[1].y ? 0 : polyXfpStep(v[2].x - v[1].x, v[2].y - v[1].y);

	struct { uint64_t xCoord[2], xStep[2]; int32_t yCoord, yBound; bool dec; } part[2];
	unsigned vo = core ? 1 : 0, vp = core == 2 ? 3 : 0;
	{
		typeof(part[0])* tp = &part[vo];
		tp->yCoord = v[0 ^ vo].y;
		tp->yBound = v[1 ^ vo].y;
		tp->xCoord[right] = polyXfp(v[0 ^ vo].x);
		tp->xStep[right] = boundUs;
		tp->xCoord[!right] = baseCoord + ((v[vo].y - v[0].y) * baseStep);
		tp->xStep[!right] = baseStep;
		tp->dec = vo;
	}
	{
		typeof(part[0])* tp = &part[vo ^ 1];
		tp->yCoord = v[1 ^ vp].y;
		tp->yBound = v[2 ^ vp].y;
		tp->xCoord[right] = polyXfp(v[1 ^ vp].x);
		tp->xStep[right] = boundLs;
		tp->xCoord[!right] = baseCoord + ((v[1 ^ vp].y - v[0].y) * baseStep);
		tp->xStep[!right] = baseStep;
		tp->dec = vp;
	}
	for (int i = 0; i < 2; i++) {
		int32_t yi = part[i].yCoord, yb = part[i].yBound;
		uint64_t lc = part[i].xCoord[0], ls = part[i].xStep[0], rc = part[i].xCoord[1], rs = part[i].xStep[1];
		if (part[i].dec) {
			// (the rows below the drawing area at once, while the 11-bit wrap leaves them as they are)
			int32_t n = yi - (clipY1 + 1 > yb ? clipY1 + 1 : yb);
			if (n > 0 && (hires || (yi <= 1024 && yi - n >= -1024))) {
				yi -= n;
				lc -= (uint64_t) n * ls;
				rc -= (uint64_t) n * rs;
				g->drawTime -= 2 * n;
			}
			while (yi > yb) {
				yi--;
				lc -= ls;
				rc -= rs;
				int32_t y = hires ? yi : sx11(yi);
				if (y < clipY0) break;
				if (y > clipY1) {
					g->drawTime -= 2;
					continue;
				}
				drawSpan(g, hires, draw, yi, (int32_t) (lc >> 32), (int32_t) (rc >> 32), ig, &d, gouraud, textured, blend, texMult, texMode, maskEval);
			}
		} else {
			// (the rows above it at once, the same way)
			int32_t n = (clipY0 < yb ? clipY0 : yb) - yi;
			if (n > 0 && (hires || yi >= -1024)) {
				yi += n;
				lc += (uint64_t) n * ls;
				rc += (uint64_t) n * rs;
				g->drawTime -= 2 * n;
			}
			while (yi < yb) {
				int32_t y = hires ? yi : sx11(yi);
				if (y > clipY1) break;
				if (y < clipY0) {
					g->drawTime -= 2;
				} else {
					drawSpan(g, hires, draw, yi, (int32_t) (lc >> 32), (int32_t) (rc >> 32), ig, &d, gouraud, textured, blend, texMult, texMode, maskEval);
				}
				yi++;
				lc += ls;
				rc += rs;
			}
		}
	}
}

#define DISPATCH_MASK(F, ...) do { if (maskEval) F(__VA_ARGS__, true); else F(__VA_ARGS__, false); } while (0)
#define DISPATCH_TEXMODE(F, ...) do { \
	switch (texMode) { \
	case 0: DISPATCH_MASK(F, __VA_ARGS__, 0); break; \
	case 1: DISPATCH_MASK(F, __VA_ARGS__, 1); break; \
	default: DISPATCH_MASK(F, __VA_ARGS__, 2); break; \
	} } while (0)
#define DISPATCH_TEXMULT(F, ...) do { if (texMult) DISPATCH_TEXMODE(F, __VA_ARGS__, true); else DISPATCH_TEXMODE(F, __VA_ARGS__, false); } while (0)
#define DISPATCH_BLEND(D, F, ...) do { \
	switch (blend) { \
	case 0: D(F, __VA_ARGS__, 0); break; \
	case 1: D(F, __VA_ARGS__, 1); break; \
	case 2: D(F, __VA_ARGS__, 2); break; \
	case 3: D(F, __VA_ARGS__, 3); break; \
	default: D(F, __VA_ARGS__, -1); break; \
	} } while (0)
#define UNTEXTURED(F, ...) DISPATCH_MASK(F, __VA_ARGS__, false, 0)

// Each triangle variant a function of its own, from a table: the same code as inlined in one place,
// in pieces a compiler handles quickly. The variants: high-resolution pass, drawn (or only timed),
// Gouraud, textured, blend (0-3, 4 none), texture blending, texture depth (0-2) and mask test.
typedef void TriangleVariant(struct Gpu*, struct GpuVertex*);
#define TRI_FN(h, d, gr, tx, bi, tm, md, mk) \
	static __attribute__((noinline)) void tri##h##d##gr##tx##bi##tm##md##mk(struct Gpu* g, struct GpuVertex* v) { \
		drawTriangle(g, h, d, v, gr, tx, (bi) == 4 ? -1 : (bi), tm, md, mk); \
	}
#define TRI_PTR(h, d, gr, tx, bi, tm, md, mk) tri##h##d##gr##tx##bi##tm##md##mk,
#define TRI_MK(X, h, d, gr, tx, bi, tm, md) X(h, d, gr, tx, bi, tm, md, 0) X(h, d, gr, tx, bi, tm, md, 1)
#define TRI_MD(X, h, d, gr, bi, tm) TRI_MK(X, h, d, gr, 1, bi, tm, 0) TRI_MK(X, h, d, gr, 1, bi, tm, 1) TRI_MK(X, h, d, gr, 1, bi, tm, 2)
#define TRI_TM(X, h, d, gr, bi) TRI_MD(X, h, d, gr, bi, 0) TRI_MD(X, h, d, gr, bi, 1)
#define TRI_BI(X, h, d, gr) TRI_TM(X, h, d, gr, 0) TRI_TM(X, h, d, gr, 1) TRI_TM(X, h, d, gr, 2) TRI_TM(X, h, d, gr, 3) TRI_TM(X, h, d, gr, 4)
#define TRI_UBI(X, h, d, gr) \
	TRI_MK(X, h, d, gr, 0, 0, 0, 0) TRI_MK(X, h, d, gr, 0, 1, 0, 0) TRI_MK(X, h, d, gr, 0, 2, 0, 0) TRI_MK(X, h, d, gr, 0, 3, 0, 0) \
	TRI_MK(X, h, d, gr, 0, 4, 0, 0)
#define TRI_ALL(X, B) B(X, 1, 1, 0) B(X, 1, 1, 1) B(X, 0, 0, 0) B(X, 0, 0, 1) B(X, 0, 1, 0) B(X, 0, 1, 1)
TRI_ALL(TRI_FN, TRI_BI)
TRI_ALL(TRI_FN, TRI_UBI)
static TriangleVariant* const texturedTriangles[] = { TRI_ALL(TRI_PTR, TRI_BI) };
static TriangleVariant* const untexturedTriangles[] = { TRI_ALL(TRI_PTR, TRI_UBI) };

// The variant's place: the pass (high resolution, timed only, drawn), Gouraud and the blend.
static int triangleKind(struct Gpu* g, bool gouraud, int blend) {
	int pass = g->hiresPass ? 0 : !g->drawPixels ? 1 : 2;
	return (pass * 2 + gouraud) * 5 + (blend >= 0 && blend <= 3 ? blend : 4);
}

// Drawing, or (on the emulation's thread while another draws) only its time and cache tags.
static void triangleTextured(struct Gpu* g, struct GpuVertex* v, bool gouraud, int blend, bool texMult, int texMode, bool maskEval) {
	int depth = texMode == 0 || texMode == 1 ? texMode : 2;
	texturedTriangles[((triangleKind(g, gouraud, blend) * 2 + texMult) * 3 + depth) * 2 + maskEval](g, v);
}

static void triangleUntextured(struct Gpu* g, struct GpuVertex* v, bool gouraud, int blend, bool maskEval) {
	untexturedTriangles[triangleKind(g, gouraud, blend) * 2 + maskEval](g, v);
}

static void setTpage(struct Gpu* g, uint32_t w) {
	uint32_t x = (w & 0xF) * 64, y = (w & 0x10) * 16, mode = (w >> 7) & 3;
	g->abr = (w >> 5) & 3;
	if (!mode != !g->texMode || x != g->texPageX || y != g->texPageY) {
		invalidateTexCache(g);
	}
	// Without "allow texture disable" a write clears the bit (ps1-tests gp0-e1 on hardware).
	bool disable = g->texDisableAllowChange && ((w >> 11) & 1);
	if (disable != g->texDisable) invalidateTexCache(g);
	g->texDisable = disable;
	g->texPageX = x;
	g->texPageY = y;
	g->texMode = mode;
	recalcWindow(g);
}

static int glSkip(const struct Gpu* g) {
	return skipDisplayedField(g) ? (int) ((g->displayY + g->fieldReadout) & 1) : -1;
}

static struct GlrState glState(const struct Gpu* g, int blend, int texMode, uint32_t clut) {
	return (struct GlrState) { g->clipX0, g->clipY0, g->clipX1, g->clipY1, g->texPageX, g->texPageY, (uint32_t) texMode,
		g->tww, g->twh, g->twx, g->twy, g->maskSet != 0, g->maskEval != 0, g->dither, blend, clut, glSkip(g) };
}

static void glTriangle(struct Gpu* g, struct GpuVertex* v, bool gouraud, bool textured, int blend, bool texMult, int texMode, uint32_t clut) {
	unsigned core = sortTriangle(v);
	if (v[0].y == v[2].y || v[2].y - v[0].y >= 512) return;
	if (abs(v[2].x - v[0].x) >= 1024 || abs(v[2].x - v[1].x) >= 1024 || abs(v[1].x - v[0].x) >= 1024) return;
	struct Deltas d = { 0 };
	if (!deltas(&d, &v[0], &v[1], &v[2], gouraud, textured)) return;
	struct Interp ig = { 0 };
	if (textured) {
		ig.u = ((v[core].u << COORD_FBS) + (1 << (COORD_FBS - 1))) << COORD_POST_PADDING;
		ig.v = ((v[core].v << COORD_FBS) + (1 << (COORD_FBS - 1))) << COORD_POST_PADDING;
	}
	ig.r = ((v[core].r << COORD_FBS) + (1 << (COORD_FBS - 1))) << COORD_POST_PADDING;
	ig.g = ((v[core].g << COORD_FBS) + (1 << (COORD_FBS - 1))) << COORD_POST_PADDING;
	ig.b = ((v[core].b << COORD_FBS) + (1 << (COORD_FBS - 1))) << COORD_POST_PADDING;
	addDx(&ig, &d, -v[core].x, gouraud, textured);
	addDy(&ig, &d, -v[core].y, gouraud, textured);
	struct GlrPlane planes[5] = { { ig.u, d.dudx, d.dudy }, { ig.v, d.dvdx, d.dvdy }, { ig.r, d.drdx, d.drdy },
	                              { ig.g, d.dgdx, d.dgdy }, { ig.b, d.dbdx, d.dbdy } };
	int32_t xy[3][2] = { { v[0].x, v[0].y }, { v[1].x, v[1].y }, { v[2].x, v[2].y } };
	struct GlrState s = glState(g, blend, texMode, clut);
	// PGXP: drawn at its vertices' precise positions where they're known (each its own, so neighbours
	// sharing it meet); with every w known and texture correction on, in perspective
	struct GlrPrecise precise;
	bool usePrecise = v[0].precise || v[1].precise || v[2].precise;
	if (usePrecise) {
		bool known = v[0].validW && v[1].validW && v[2].validW;
		precise.perspective = PGXP_texture_correction_enabled() && known;
		precise.depth = known;
		for (int i = 0; i < 3; i++) {
			precise.x[i] = v[i].precise ? v[i].px : (float) v[i].x;
			precise.y[i] = v[i].precise ? v[i].py : (float) v[i].y;
			precise.w[i] = known ? v[i].pw : 1.0f;
			precise.u[i] = (float) v[i].u;
			precise.v[i] = (float) v[i].v;
			precise.rgb[i][0] = (float) v[i].r + 0.5f;
			precise.rgb[i][1] = (float) v[i].g + 0.5f;
			precise.rgb[i][2] = (float) v[i].b + 0.5f;
		}
	}
	int32_t uvRect[4] = { (int32_t) v[0].u, (int32_t) v[0].v, (int32_t) v[0].u, (int32_t) v[0].v };
	for (int i = 1; i < 3; i++) {
		if ((int32_t) v[i].u < uvRect[0]) uvRect[0] = (int32_t) v[i].u;
		if ((int32_t) v[i].v < uvRect[1]) uvRect[1] = (int32_t) v[i].v;
		if ((int32_t) v[i].u > uvRect[2]) uvRect[2] = (int32_t) v[i].u;
		if ((int32_t) v[i].v > uvRect[3]) uvRect[3] = (int32_t) v[i].v;
	}
	glrTriangle(g->glr, &s, xy, planes, uvRect, textured, textured && !texMult, g->dither && (textured ? texMult : gouraud), usePrecise ? &precise : NULL);
}

static void commandPolygon(struct Gpu* g, const uint32_t* cb, uint32_t cc) {
	bool quad = cc & 8, gouraud = cc & 0x10, textured = cc & 4;
	int blend = cc & 2 ? (int) g->abr : -1;
	bool texMult = textured && !(cc & 1);
	int texMode = g->texMode < 2 ? g->texMode : 2;
	bool maskEval = g->maskEval;
	// (cleared: a quad's are saved in states, so what isn't set (PGXP's positions without it, the
	// padding) is 0, not what the stack held)
	struct GpuVertex v[3];
	memset(v, 0, sizeof v);
	unsigned sv = 0;
	uint32_t cb0 = cb[0], clut = 0;
	g->drawTime -= quad && g->inCommand == CMD_QUAD ? 28 + 18 : 64 + 18;
	if (gouraud && textured) g->drawTime -= 150 * 3;
	else if (gouraud) g->drawTime -= 96 * 3;
	else if (textured) g->drawTime -= 60 * 3;
	if (quad && g->inCommand == CMD_QUAD) {
		v[0] = g->quad[1];
		v[1] = g->quad[2];
		clut = g->quadClut;
		sv = 2;
	}
	for (unsigned i = sv; i < 3; i++) {
		const struct PgxpVertex* pv = i - sv < (unsigned) g->pgxpCount ? &g->pgxp[i - sv] : NULL;
		v[i].precise = pv && pv->precise;
		v[i].validW = pv && pv->validW;
		if (pv) {
			v[i].px = pv->x;
			v[i].py = pv->y;
			v[i].pw = pv->w;
		}
		if (i == 0 || gouraud) {
			v[i].r = *cb & 0xFF;
			v[i].g = (*cb >> 8) & 0xFF;
			v[i].b = (*cb >> 16) & 0xFF;
			cb++;
		} else {
			v[i].r = v[0].r;
			v[i].g = v[0].g;
			v[i].b = v[0].b;
		}
		v[i].x = sx11((uint32_t) (int32_t) (int16_t) (*cb & 0xFFFF)) + g->offX;
		v[i].y = sx11((uint32_t) (int32_t) (int16_t) (*cb >> 16)) + g->offY;
		cb++;
		if (textured) {
			v[i].u = *cb & 0xFF;
			v[i].v = (*cb >> 8) & 0xFF;
			if (i == 0) {
				clut = (*cb >> 16) & 0xFFFF;
				updateClut(g, g->drawPixels, texMode, clut);
			}
			cb++;
		}
	}
	if (quad) {
		if (g->inCommand == CMD_QUAD) {
			g->inCommand = CMD_NONE;
		} else {
			g->inCommand = CMD_QUAD;
			g->inCommandCode = cb0 >> 24;
			memcpy(g->quad, v, sizeof g->quad);
			g->quadClut = clut;
		}
	}
	if (g->glr) glTriangle(g, v, gouraud, textured, blend, texMult, texMode, clut);
	else if (textured) triangleTextured(g, v, gouraud, blend, texMult, texMode, maskEval);
	else triangleUntextured(g, v, gouraud, blend, maskEval);
}

// Sprites

// The Fast mode's 8 texels of a sprite's row from u on, when they're side by side in VRAM (no flip, no
// wrap and the texture window keeping them in order): read at once as texel() reads them one by one.
ALWAYS bool spriteRow(struct Gpu* g, int texMode, uint8_t u, int uInc, uint8_t v, V16* out) {
#if defined(__aarch64__)
	if (!g->roughTime || uInc != 1 || u > 248 || ((u & g->window.xAnd) + 7) != ((u + 7) & g->window.xAnd)) return false;
	uint32_t uExt = (u & g->window.xAnd) + g->window.xAdd;
	uint32_t fx = (uExt >> (2 - texMode)) & 1023, fy = ((v & g->window.yAnd) + g->window.yAdd) & 511;
	if (fx > 1016) return false;
	const uint8_t* row = (const uint8_t*) &g->vram[fy * 1024 + fx];
	if (texMode == 2) {
		memcpy(out, row, 16);
	} else if (texMode == 1) {
		uint16_t t[8];
		for (int k = 0; k < 8; k++) t[k] = g->clut[row[(uExt & 1) + k]];
		memcpy(out, t, 16);
	} else {
		uint8x8_t bytes = vld1_u8(row);
		uint8x8x2_t nibbles = vzip_u8(vand_u8(bytes, vdup_n_u8(15)), vshr_n_u8(bytes, 4));
		static const uint8_t lanes[8] = { 0, 1, 2, 3, 4, 5, 6, 7 };
		uint8x8_t pick = vadd_u8(vld1_u8(lanes), vdup_n_u8((uint8_t) (uExt & 3)));
		uint8x8_t index = vshl_n_u8(vqtbl1_u8(vcombine_u8(nibbles.val[0], nibbles.val[1]), pick), 1);
		uint8x8x2_t pair = vzip_u8(index, vadd_u8(index, vdup_n_u8(1)));
		*out = (V16) vqtbl2q_u8(vld1q_u8_x2((const uint8_t*) g->clut), vcombine_u8(pair.val[0], pair.val[1]));
	}
	return true;
#else
	(void) g; (void) texMode; (void) u; (void) uInc; (void) v; (void) out;
	return false;
#endif
}

ALWAYS void drawSprite(struct Gpu* g, bool draw, int32_t x0, int32_t y0, int32_t w, int32_t h, uint8_t u0, uint8_t v0, uint32_t color,
                       bool flipX, bool flipY, bool textured, int blend, bool texMult, int texMode, bool maskEval) {
	int32_t r = color & 0xFF, gr = (color >> 8) & 0xFF, b = (color >> 16) & 0xFF;
	uint16_t fill = 0x8000 | (r >> 3) | (gr >> 3) << 5 | (b >> 3) << 10;
	int32_t xs = x0, xb = x0 + w, ys = y0, yb = y0 + h;
	uint8_t u = 0, v = 0;
	int uInc = 1, vInc = 1;
	if (textured) {
		u = u0;
		v = v0;
		if (flipX) { uInc = -1; u |= 1; }
		if (flipY) vInc = -1;
	}
	// An unflipped rectangle starting at an odd U reads each texel that starts a cache block (16, 8 or 4
	// texels, by depth) from the texel before it. psx-spx says a rectangle's U and width should be even,
	// and psxtest_gpu shows the effect.
	bool oddU = textured && !flipX && (u0 & 1);
	uint8_t block = texMode == 0 ? 15 : texMode == 1 ? 7 : 3;
	if (xs < g->clipX0) {
		if (textured) u += (g->clipX0 - xs) * uInc;
		xs = g->clipX0;
	}
	if (ys < g->clipY0) {
		if (textured) v += (g->clipY0 - ys) * vInc;
		ys = g->clipY0;
	}
	if (xb > g->clipX1 + 1) xb = g->clipX1 + 1;
	if (yb > g->clipY1 + 1) yb = g->clipY1 + 1;
	for (int32_t y = ys; y < yb; y++) {
		uint8_t ur = u;
		if (!lineSkip(g, y) && !(draw && ((g->drawParity >= 0 && (y & 1) != g->drawParity) || !hiresMine(g, y)))) {
			if (xb > xs) {
				int32_t t = xb - xs;
				if (blend >= 0 || maskEval) t += (((xb + 1) & ~1) - (xs & ~1)) >> 1;
				g->drawTime -= t;
			}
			int32_t x = xs;
			if (VECTOR_SPANS && draw && xb - x >= 8 && !oddU && !(textured && texOverlap(g, texMode, y, x, xb - x))) {
				uint16_t* dest = &g->vram[(y & 511) * 1024 + x];
				V16 c0 = (V16) {} + (uint16_t) r, c1 = (V16) {} + (uint16_t) gr, c2 = (V16) {} + (uint16_t) b;
				for (; x + 8 <= xb; x += 8, dest += 8) {
					V16 fore = (V16) {} + fill, active = ~(V16) {};
					if (textured) {
						if (!spriteRow(g, texMode, ur, uInc, v, &fore)) {
							for (int k = 0; k < 8; k++) fore[k] = texel(g, true, texMode, (uint8_t) (ur + k * uInc), v);
						}
						ur += 8 * uInc;
						active = (V16) (fore != 0);
						if (texMult) fore = modulate(fore, c0, c1, c2, (S16) {});
					}
					V16 bg;
					memcpy(&bg, dest, sizeof bg);
					bg = finish(g, fore, active, bg, blend, maskEval, textured);
					memcpy(dest, &bg, sizeof bg);
				}
			}
			for (; x < xb && (draw || (textured && !g->roughTime)); x++) {
				if (textured) {
					uint16_t t = texel(g, draw, texMode, oddU && !(ur & block) ? (uint8_t) (ur - 1) : ur, v);
					if (draw && t) {
						if (texMult) t = modTexel(g, t, r, gr, b, 3, 2);
						plot(g, blend, maskEval, true, x, y, t);
					}
					ur += uInc;
				} else {
					plot(g, blend, maskEval, false, x, y, fill);
				}
			}
		}
		if (textured) v += vInc;
	}
}

// A sprite in the high-resolution VRAM: each texel scale by scale pixels, as the native one draws it.
static void hiresSprite(struct Gpu* g, int32_t x0, int32_t y0, int32_t w, int32_t h, uint8_t u0, uint8_t v0, uint32_t color, bool flipX, bool flipY,
                        bool textured, int blend, bool texMult, int texMode, bool maskEval) {
	int32_t s = g->hiresScale, r = color & 0xFF, gr = (color >> 8) & 0xFF, b = (color >> 16) & 0xFF;
	uint16_t fill = 0x8000 | (r >> 3) | (gr >> 3) << 5 | (b >> 3) << 10;
	int uInc = flipX ? -1 : 1, vInc = flipY ? -1 : 1;
	uint8_t u = flipX ? u0 | 1 : u0;
	// The same odd U handling as drawSprite
	bool oddU = textured && !flipX && (u0 & 1);
	uint8_t block = texMode == 0 ? 15 : texMode == 1 ? 7 : 3;
	int32_t xs = x0 > g->clipX0 ? x0 : g->clipX0, xb = x0 + w < g->clipX1 + 1 ? x0 + w : g->clipX1 + 1;
	int32_t ys = y0 > g->clipY0 ? y0 : g->clipY0, yb = y0 + h < g->clipY1 + 1 ? y0 + h : g->clipY1 + 1;
	// Each native row's pixels once, then into its rows of the high-resolution VRAM
	uint16_t row[1024];
	for (int32_t ny = ys; ny < yb; ny++) {
		if (lineSkip(g, ny) || !hiresMine(g, ny)) continue;
		uint8_t tv = (uint8_t) (v0 + (ny - y0) * vInc);
		for (int32_t nx = xs; nx < xb; nx++) {
			uint16_t t = fill;
			if (textured) {
				uint8_t tu = (uint8_t) (u + (nx - x0) * uInc);
				t = texel(g, true, texMode, oddU && !(tu & block) ? (uint8_t) (tu - 1) : tu, tv);
				if (t && texMult) t = modTexel(g, t, r, gr, b, 3, 2);
			}
			row[nx - xs] = t;
		}
		for (int32_t y = ny * s; y < (ny + 1) * s; y++) {
			uint16_t* dest = &HIRES(g, xs * s, y);
			if (blend < 0 && !maskEval) {
				// (opaque: the pixels as they are, but a texture's 0)
				uint16_t set = g->maskSet, keep = textured ? 0xFFFF : 0x7FFF;
				for (int32_t nx = 0; nx < xb - xs; nx++, dest += s) {
					uint16_t t = row[nx];
					if (textured && !t) continue;
					t = (t & keep) | set;
					for (int32_t i = 0; i < s; i++) dest[i] = t;
				}
				continue;
			}
			for (int32_t nx = 0; nx < xb - xs; nx++, dest += s) {
				uint16_t t = row[nx];
				if (textured && !t) continue;
				for (int32_t i = 0; i < s; i++) plotAt(g, &dest[i], blend, maskEval, textured, t);
			}
		}
	}
}

// Each sprite variant a function of its own too: drawn (or only timed), flipped across and down,
// textured, blend (0-3, 4 none), texture blending, texture depth (0-2) and mask test.
typedef void SpriteVariant(struct Gpu*, int32_t, int32_t, int32_t, int32_t, uint8_t, uint8_t, uint32_t);
#define SPR_FN(d, fx, fy, tx, bi, tm, md, mk) \
	static __attribute__((noinline)) void spr##d##fx##fy##tx##bi##tm##md##mk(struct Gpu* g, int32_t x, int32_t y, int32_t w, int32_t h, uint8_t u, \
	                                                                         uint8_t v, uint32_t color) { \
		drawSprite(g, d, x, y, w, h, u, v, color, fx, fy, tx, (bi) == 4 ? -1 : (bi), tm, md, mk); \
	}
#define SPR_PTR(d, fx, fy, tx, bi, tm, md, mk) spr##d##fx##fy##tx##bi##tm##md##mk,
#define SPR_MK(X, d, fx, fy, tx, bi, tm, md) X(d, fx, fy, tx, bi, tm, md, 0) X(d, fx, fy, tx, bi, tm, md, 1)
#define SPR_MD(X, d, fx, fy, bi, tm) SPR_MK(X, d, fx, fy, 1, bi, tm, 0) SPR_MK(X, d, fx, fy, 1, bi, tm, 1) SPR_MK(X, d, fx, fy, 1, bi, tm, 2)
#define SPR_TM(X, d, fx, fy, bi) SPR_MD(X, d, fx, fy, bi, 0) SPR_MD(X, d, fx, fy, bi, 1)
#define SPR_BI(X, d, fx, fy) SPR_TM(X, d, fx, fy, 0) SPR_TM(X, d, fx, fy, 1) SPR_TM(X, d, fx, fy, 2) SPR_TM(X, d, fx, fy, 3) SPR_TM(X, d, fx, fy, 4)
#define SPR_FLIPS(X, d) SPR_BI(X, d, 0, 0) SPR_BI(X, d, 1, 0) SPR_BI(X, d, 0, 1) SPR_BI(X, d, 1, 1)
#define SPR_UBI(X, d) \
	SPR_MK(X, d, 0, 0, 0, 0, 0, 0) SPR_MK(X, d, 0, 0, 0, 1, 0, 0) SPR_MK(X, d, 0, 0, 0, 2, 0, 0) SPR_MK(X, d, 0, 0, 0, 3, 0, 0) \
	SPR_MK(X, d, 0, 0, 0, 4, 0, 0)
SPR_FLIPS(SPR_FN, 0) SPR_FLIPS(SPR_FN, 1)
SPR_UBI(SPR_FN, 0) SPR_UBI(SPR_FN, 1)
static SpriteVariant* const texturedSprites[] = { SPR_FLIPS(SPR_PTR, 0) SPR_FLIPS(SPR_PTR, 1) };
static SpriteVariant* const untexturedSprites[] = { SPR_UBI(SPR_PTR, 0) SPR_UBI(SPR_PTR, 1) };

static void spriteTextured(struct Gpu* g, int32_t x, int32_t y, int32_t w, int32_t h, uint8_t u, uint8_t v, uint32_t color, bool flipX, bool flipY,
                           int blend, bool texMult, int texMode, bool maskEval) {
	if (g->hiresPass) {
		hiresSprite(g, x, y, w, h, u, v, color, flipX, flipY, true, blend, texMult, texMode, maskEval);
		return;
	}
	int kind = ((g->drawPixels * 4 + flipX + flipY * 2) * 5 + (blend >= 0 && blend <= 3 ? blend : 4)) * 2 + texMult;
	int depth = texMode == 0 || texMode == 1 ? texMode : 2;
	texturedSprites[(kind * 3 + depth) * 2 + maskEval](g, x, y, w, h, u, v, color);
}

static void spriteUntextured(struct Gpu* g, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color, int blend, bool maskEval) {
	if (g->hiresPass) {
		hiresSprite(g, x, y, w, h, 0, 0, color, false, false, false, blend, false, 0, maskEval);
		return;
	}
	untexturedSprites[(g->drawPixels * 5 + (blend >= 0 && blend <= 3 ? blend : 4)) * 2 + maskEval](g, x, y, w, h, 0, 0, color);
}

static void commandSprite(struct Gpu* g, const uint32_t* cb, uint32_t cc) {
	int size = (cc >> 3) & 3;
	bool textured = cc & 4;
	int blend = cc & 2 ? (int) g->abr : -1;
	bool texMult = textured && !(cc & 1);
	int texMode = g->texMode < 2 ? g->texMode : 2;
	int32_t x, y, w, h;
	uint8_t u = 0, v = 0;
	uint32_t clut = 0;
	g->drawTime -= 16;
	uint32_t color = *cb & 0xFFFFFF;
	cb++;
	x = sx11(*cb & 0xFFFF);
	y = sx11(*cb >> 16);
	cb++;
	if (textured) {
		u = *cb & 0xFF;
		v = (*cb >> 8) & 0xFF;
		clut = (*cb >> 16) & 0xFFFF;
		updateClut(g, g->drawPixels, texMode, clut);
		cb++;
	}
	switch (size) {
	case 0: w = *cb & 0x3FF; h = (*cb >> 16) & 0x1FF; break;
	case 1: w = h = 1; break;
	case 2: w = h = 8; break;
	default: w = h = 16; break;
	}
	x = sx11(x + g->offX);
	y = sx11(y + g->offY);
	if (g->glr) {
		struct GlrState s = glState(g, blend, texMode, clut);
		glrSprite(g->glr, &s, x, y, w, h, u, v, color, g->spriteFlip & 0x1000, g->spriteFlip & 0x2000, textured, !texMult || color == 0x808080);
	} else if (textured) {
		if (color == 0x808080) texMult = false;
		spriteTextured(g, x, y, w, h, u, v, color, g->spriteFlip & 0x1000, g->spriteFlip & 0x2000, blend, texMult, texMode, g->maskEval);
	} else {
		spriteUntextured(g, x, y, w, h, color, blend, g->maskEval);
	}
}

// Lines

struct LinePoint { int32_t x, y; uint32_t r, g, b; };

// A line's pixel: in the high-resolution VRAM, a block of them.
static void linePlot(struct Gpu* g, int blend, bool maskEval, int32_t x, int32_t y, uint16_t pix) {
	int32_t n = g->hiresPass ? g->hiresScale : 1;
	if (g->hiresPass && !hiresMine(g, y)) return;
	for (int32_t j = 0; j < n; j++) {
		for (int32_t i = 0; i < n; i++) {
			uint16_t* dest = g->hiresPass ? &HIRES(g, x * n + i, y * n + j) : &g->vram[(y & 511) * 1024 + x];
			switch (blend) {
			case 0: maskEval ? plotAt(g, dest, 0, true, false, pix) : plotAt(g, dest, 0, false, false, pix); break;
			case 1: maskEval ? plotAt(g, dest, 1, true, false, pix) : plotAt(g, dest, 1, false, false, pix); break;
			case 2: maskEval ? plotAt(g, dest, 2, true, false, pix) : plotAt(g, dest, 2, false, false, pix); break;
			case 3: maskEval ? plotAt(g, dest, 3, true, false, pix) : plotAt(g, dest, 3, false, false, pix); break;
			default: maskEval ? plotAt(g, dest, -1, true, false, pix) : plotAt(g, dest, -1, false, false, pix); break;
			}
		}
	}
}

static void drawLine(struct Gpu* g, struct LinePoint* pts, bool gouraud, int blend, bool maskEval) {
	int32_t idx = abs(pts[1].x - pts[0].x), idy = abs(pts[1].y - pts[0].y);
	int32_t k = idx > idy ? idx : idy;
	if (idx >= 1024 || idy >= 512) return;
	if (pts[0].x >= pts[1].x && k) {
		struct LinePoint t = pts[1];
		pts[1] = pts[0];
		pts[0] = t;
	}
	g->drawTime -= k * 2;
	if (g->glr) {
		struct GlrState s = glState(g, blend, 0, 0);
		struct GlrVertex gv[2];
		for (int i = 0; i < 2; i++) gv[i] = (struct GlrVertex) { pts[i].x, pts[i].y, pts[i].r, pts[i].g, pts[i].b };
		glrLine(g->glr, &s, gv, g->dither);
		return;
	}
	if (!g->drawPixels) return;
	int64_t dxdk = 0, dydk = 0;
	int32_t drdk = 0, dgdk = 0, dbdk = 0;
	if (k) {
		int64_t dx = (int64_t) ((uint64_t) (int64_t) (pts[1].x - pts[0].x) << 32), dy = (int64_t) ((uint64_t) (int64_t) (pts[1].y - pts[0].y) << 32);
		if (dx < 0) dx -= k - 1;
		if (dx > 0) dx += k - 1;
		if (dy < 0) dy -= k - 1;
		if (dy > 0) dy += k - 1;
		dxdk = dx / k;
		dydk = dy / k;
		if (gouraud) {
			drdk = (int32_t) ((uint32_t) (pts[1].r - pts[0].r) << 12) / k;
			dgdk = (int32_t) ((uint32_t) (pts[1].g - pts[0].g) << 12) / k;
			dbdk = (int32_t) ((uint32_t) (pts[1].b - pts[0].b) << 12) / k;
		}
	}
	uint64_t cx = ((uint64_t) (uint32_t) pts[0].x << 32) | (1ull << 31);
	uint64_t cy = ((uint64_t) (uint32_t) pts[0].y << 32) | (1ull << 31);
	cx -= 1024;
	if (dydk < 0) cy -= 1024;
	uint32_t cr = 0, cg = 0, cbl = 0;
	if (gouraud) {
		cr = (pts[0].r << 12) | (1 << 11);
		cg = (pts[0].g << 12) | (1 << 11);
		cbl = (pts[0].b << 12) | (1 << 11);
	}
	for (int32_t i = 0; i <= k; i++) {
		int32_t x = (cx >> 32) & 2047, y = (cy >> 32) & 2047;
		if (!lineSkip(g, y)) {
			uint8_t r, gr, b;
			if (gouraud) {
				r = cr >> 12;
				gr = cg >> 12;
				b = cbl >> 12;
			} else {
				r = pts[0].r;
				gr = pts[0].g;
				b = pts[0].b;
			}
			uint16_t pix = 0x8000;
			if (g->dither) {
				pix |= g->ditherLut[y & 3][x & 3][r] | g->ditherLut[y & 3][x & 3][gr] << 5 | g->ditherLut[y & 3][x & 3][b] << 10;
			} else {
				pix |= (r >> 3) | (gr >> 3) << 5 | (b >> 3) << 10;
			}
			if (x >= g->clipX0 && x <= g->clipX1 && y >= g->clipY0 && y <= g->clipY1 && (g->drawParity < 0 || (y & 1) == g->drawParity) && hiresMine(g, y)) {
				linePlot(g, blend, maskEval, x, y, pix);
			}
		}
		cx += dxdk;
		cy += dydk;
		if (gouraud) {
			cr += drdk;
			cg += dgdk;
			cbl += dbdk;
		}
	}
}

static void commandLine(struct Gpu* g, const uint32_t* cb, uint32_t cc) {
	bool polyline = cc & 8, gouraud = cc & 0x10;
	int blend = cc & 2 ? (int) g->abr : -1;
	struct LinePoint pts[2];
	g->drawTime -= 16;
	if (polyline && g->inCommand == CMD_PLINE) {
		pts[0].x = g->lineLast.x;
		pts[0].y = g->lineLast.y;
		pts[0].r = g->lineLast.r;
		pts[0].g = g->lineLast.g;
		pts[0].b = g->lineLast.b;
	} else {
		pts[0].r = *cb & 0xFF;
		pts[0].g = (*cb >> 8) & 0xFF;
		pts[0].b = (*cb >> 16) & 0xFF;
		cb++;
		pts[0].x = sx11(*cb & 0xFFFF) + g->offX;
		pts[0].y = sx11(*cb >> 16) + g->offY;
		cb++;
	}
	if (gouraud) {
		pts[1].r = *cb & 0xFF;
		pts[1].g = (*cb >> 8) & 0xFF;
		pts[1].b = (*cb >> 16) & 0xFF;
		cb++;
	} else {
		pts[1].r = pts[0].r;
		pts[1].g = pts[0].g;
		pts[1].b = pts[0].b;
	}
	pts[1].x = sx11(*cb & 0xFFFF) + g->offX;
	pts[1].y = sx11(*cb >> 16) + g->offY;
	if (polyline) {
		g->lineLast.x = pts[1].x;
		g->lineLast.y = pts[1].y;
		g->lineLast.r = pts[1].r;
		g->lineLast.g = pts[1].g;
		g->lineLast.b = pts[1].b;
		if (g->inCommand != CMD_PLINE) {
			g->inCommand = CMD_PLINE;
			g->inCommandCode = cc;
		}
	}
	drawLine(g, pts, gouraud, blend, g->maskEval);
}

// Other commands

static void commandFill(struct Gpu* g, const uint32_t* cb) {
	int32_t r = cb[0] & 0xFF, gr = (cb[0] >> 8) & 0xFF, b = (cb[0] >> 16) & 0xFF;
	uint16_t value = (r >> 3) | (gr >> 3) << 5 | (b >> 3) << 10;
	int32_t dx = cb[1] & 0x3F0, dy = (cb[1] >> 16) & 0x3FF;
	int32_t w = ((cb[2] & 0x3FF) + 0xF) & ~0xF, h = (cb[2] >> 16) & 0x1FF;
	if (g->glr) {
		glrFill(g->glr, dx, dy, w, h, cb[0], glSkip(g));
		return;
	}
	if (g->hiresPass) {
		int32_t s = g->hiresScale, width = 1024 * s;
		int32_t x0 = dx * s, n = w * s > width ? width : w * s, first = x0 + n > width ? width - x0 : n;
		for (int32_t y = 0; y < h; y++) {
			int32_t yy = (y + dy) & 511;
			if (lineSkip(g, yy) || !hiresMine(g, yy)) continue;
			for (int32_t k = 0; k < s; k++) {
				uint16_t* row = &HIRES(g, 0, yy * s + k);
				for (int32_t x = 0; x < first; x++) row[x0 + x] = value;
				for (int32_t x = 0; x < n - first; x++) row[x] = value;
			}
		}
		return;
	}
	g->drawTime -= 46;
	for (int32_t y = 0; y < h; y++) {
		int32_t yy = (y + dy) & 511;
		if (lineSkip(g, yy)) continue;
		g->drawTime -= (w >> 3) + 9;
		if ((g->drawParity >= 0 && (yy & 1) != g->drawParity) || !hiresMine(g, yy)) continue;
		if (!g->drawPixels) continue;
		uint16_t* row = &g->vram[yy * 1024];
		if (dx + w <= 1024) {
			for (int32_t x = 0; x < w; x++) row[dx + x] = value;
		} else {
			for (int32_t x = 0; x < w; x++) row[(x + dx) & 1023] = value;
		}
	}
}

static void commandCopy(struct Gpu* g, const uint32_t* cb) {
	int32_t sx = cb[1] & 0x3FF, sy = (cb[1] >> 16) & 0x3FF, dx = cb[2] & 0x3FF, dy = (cb[2] >> 16) & 0x3FF;
	int32_t w = cb[3] & 0x3FF, h = (cb[3] >> 16) & 0x1FF;
	if (!w) w = 0x400;
	if (!h) h = 0x200;
	if (g->glr) {
		glrCopy(g->glr, sx, sy, dx, dy, w, h, g->maskSet != 0, g->maskEval != 0);
		return;
	}
	// A copy to the right within the same rows goes from right to left on the console, so the
	// pixels it moves come out whole instead of smeared; rows still go from top to bottom. (Each
	// 128-pixel run is read whole before it is written, so running the runs backwards is enough.)
	bool back = sy == dy && sx < dx && dx < sx + w;
	if (g->hiresPass) {
		// (by the first drawing thread: it reads rows the others write)
		if (g->hiresPart) return;
		int32_t s = g->hiresScale, width = 1024 * s;
		int32_t last = (w - 1) / 128 * 128 * s;
		for (int32_t y = 0; y < h * s; y++) {
			const uint16_t* from = &HIRES(g, 0, ((sy * s + y) % (512 * s)));
			uint16_t* to = &HIRES(g, 0, ((dy * s + y) % (512 * s)));
			for (int32_t k = 0; k < w * s; k += 128 * s) {
				int32_t x = back ? last - k : k;
				int32_t n = w * s - x < 128 * s ? w * s - x : 128 * s;
				uint16_t tmp[128 * 4];
				for (int32_t i = 0; i < n; i++) tmp[i] = from[(sx * s + x + i) % width];
				for (int32_t i = 0; i < n; i++) {
					uint16_t* d = &to[(dx * s + x + i) % width];
					if (!(*d & g->maskEval)) *d = tmp[i] | g->maskSet;
				}
			}
		}
		return;
	}
	invalidateTexCache(g);
	g->drawTime -= w * h * 2;
	int32_t last = (w - 1) / 128 * 128;
	for (int32_t y = 0; y < h && g->drawPixels && g->drawParity != 1 && !g->hiresPart; y++) {
		for (int32_t k = 0; k < w; k += 128) {
			int32_t x = back ? last - k : k;
			int32_t n = w - x < 128 ? w - x : 128;
			uint16_t tmp[128];
			for (int32_t i = 0; i < n; i++) tmp[i] = VRAM(g, x + i + sx, y + sy);
			for (int32_t i = 0; i < n; i++) {
				uint16_t* d = &VRAM(g, x + i + dx, y + dy);
				if (!(*d & g->maskEval)) *d = tmp[i] | g->maskSet;
			}
		}
	}
}

static void commandTransfer(struct Gpu* g, const uint32_t* cb, bool write) {
	g->rwX = cb[1] & 0x3FF;
	g->rwY = (cb[1] >> 16) & 0x3FF;
	g->rwW = cb[2] & 0x3FF;
	g->rwH = (cb[2] >> 16) & (write ? 0x1FF : 0x3FF);
	if (!g->rwW) g->rwW = 0x400;
	if (write) {
		if (!g->rwH) g->rwH = 0x200;
	} else if (g->rwH > 0x200) {
		g->rwH &= 0x1FF;
	}
	g->rwCurX = g->rwX;
	g->rwCurY = g->rwY;
	invalidateTexCache(g);
	if (g->rwW && g->rwH) g->inCommand = write ? CMD_FBWRITE : CMD_FBREAD;
}

// Command lengths in words, the FIFO room each needs, and whether it runs while the GPU is busy.
static void commandInfo(uint32_t cc, int* len, int* fifoLen, bool* ss) {
	*ss = false;
	*fifoLen = 1;
	if (cc >= 0x20 && cc < 0x40) {
		*len = 1 + 3 * (1 + ((cc & 4) >> 2) + ((cc & 0x10) >> 4)) - ((cc & 0x10) >> 4);
	} else if (cc >= 0x40 && cc < 0x60) {
		*len = 3 + ((cc & 0x10) >> 4);
	} else if (cc >= 0x60 && cc < 0x80) {
		*len = 2 + ((cc & 4) >> 2) + ((cc & 0x18) ? 0 : 1);
		*fifoLen = 2 | ((cc & 4) >> 2) | ((cc & 0x18) ? 0 : 1);
	} else if (cc >= 0x80 && cc < 0xA0) {
		*len = 4;
		*fifoLen = 2;
	} else if (cc >= 0xA0 && cc < 0xE0) {
		*len = 3;
		*fifoLen = 2;
	} else if (cc == 0x01 || cc == 0xE1 || cc == 0xE2 || cc == 0xE6) {
		*len = 1;
		*fifoLen = 2;
	} else if (cc == 0x02) {
		*len = 3;
		*fifoLen = 3;
	} else if (cc == 0x1F) {
		*len = 1;
	} else if (cc >= 0xE3 && cc <= 0xE5) {
		*len = 1;
		*ss = true;
	} else {
		*len = 1;
		*ss = true;
	}
}

static inline uint32_t fifoPeek(struct Gpu* g) {
	return g->fifo[g->fifoRead];
}

static inline uint32_t fifoPop(struct Gpu* g) {
	uint32_t v = g->fifo[g->fifoRead];
	g->fifoRead = (g->fifoRead + 1) & 31;
	g->fifoCount--;
	return v;
}

// The GPU's drawing thread: it draws what the emulation's thread runs through only for its time, in
// the same order, with a GPU of its own whose VRAM is the real one meanwhile.
enum { JOB_COMMAND, JOB_QUAD, JOB_POLYLINE, JOB_POLYLINE_END, JOB_VRAM_WRITE, JOB_LINE, JOB_GP1, JOBS = 4096, LINES = 576 };

struct GpuJob {
	uint8_t type, len;
	bool fieldReadout;
	uint32_t cc, displayMode, displayY;  // and the display as it was then, for interlaced line skipping
	uint32_t w[16];
	uint8_t pgxpCount;  // the GL renderer's: the polygon's precise vertices
	struct PgxpVertex pgxp[3];
	uint8_t owner;  // a line's: who draws it (LINE_*), the emulation taking it at a frame's end
	uint32_t after;  // upscaled with more drawing threads: the job all of them finish before this one starts
};

enum { LINE_FREE, LINE_EMULATION, LINE_DRAWING, LINE_DONE };

// One writer (the emulation) and one reader (the drawing thread): the indexes are atomic, and the lock
// and conditions are only for a side that has to sleep.
// In the Fast mode a second drawing thread (PSX_GPU_WORKERS=2) can take every other line: both run
// each job, the second starting a job only when the first has done the one before, and the other way
// round. It helps where drawing holds the emulation up and costs a little elsewhere.
// The drawing threads: one; two drawing every other line, neither starting a job before the other has
// finished the one before; or, upscaled, up to four, each drawing its share of the rows (by VRAM row)
// of both VRAMs, waiting only for the jobs whose rows a job reads or writes over (copies, which cross
// the shares, are the first's).
enum { DRAWERS = 4 };

struct Drawer {
	_Alignas(64) _Atomic unsigned head;  // jobs done (by the batch)
	_Atomic unsigned progress;  // jobs done, job by job, with more than one drawing thread or upscaled
	atomic_bool sleeping;
	pthread_t thread;
	struct GpuThread* t;
	int id;
};

struct GpuThread {
	pthread_mutex_t lock;
	pthread_cond_t work, done;
	atomic_bool syncing, quit;
	_Atomic unsigned syncMark;  // with syncing, the job the emulation waits for every drawing thread to pass
	_Alignas(64) _Atomic unsigned tail;  // jobs passed on
	unsigned queued;  // the emulation's: jobs queued, passed on by the batch
	unsigned seen;  // the emulation's: jobs it last saw done (they can only be more by now)
	int drawers;
	struct Drawer drawer[DRAWERS];
	// Auto (gpuWorkers 0): a second drawing thread made but sitting out (active 1); see chooseDrawers
	int made;
	_Atomic int active;
	bool autoDrawers, trying;
	int autoFrames, tryIn, tryGap;
	int64_t waited, busy, frameFrom, before;
	// Upscaled with more drawing threads, by tiles of VRAM (64 by 32): the jobs that last read them
	// (as textures, CLUTs or a copy's source), wrote them, and wrote them across the threads' shares
	// (copies); the textured polygon's tiles, for its quad's second triangle, and a VRAM write's
	uint32_t lastRead[256], lastWrite[256], lastCross[256];
	uint64_t quadReads[4], writeTiles[4];
	_Alignas(64) char pad;
	uint32_t* frame;
	uint16_t* hires;  // upscaled: the high-resolution VRAM and its pictures
	uint32_t* hiresFrame[2];
	uint32_t* lateFrame;  // not upscaled, shown a frame late: the second picture (the first is frame)
	// Shown a frame late: the picture this frame's lines go to, and the last frame's (the jobs it waits
	// for, its place and size), shown once they're done
	int lateBuffer;
	bool lateReady;
	unsigned lateMark;
	int lateX, lateW, lateH;
	uint32_t writes[16];  // VRAM write words not queued yet
	int writeCount;
	uint16_t writeFrom, writeRows;  // the VRAM rows the CPU-to-VRAM transfer writes
	uint16_t rowFrom[JOBS], rows[JOBS];  // the VRAM rows each job may write (rows 512: any)
	// The picture's lines as last drawn: each VRAM row written since its line was, the picture row
	// that read each VRAM row last and each picture row's line job; a line the same is kept
	uint64_t dirty[8];
	uint32_t marked;  // the rows marked dirty last, while no line was drawn since
	bool forget, pictureChanged;
	uint16_t reader[512];
	uint32_t lineWords[LINES][7];
	struct GpuJob jobs[JOBS];
	struct Gpu g;  // the first drawing thread's, then the others'
	struct Gpu* others[DRAWERS - 1];
};

// A spin loop's breath, so a thread sharing the core keeps its pace.
static inline void relax(void) {
#if defined(__x86_64__) || defined(__i386__)
	__builtin_ia32_pause();
#elif defined(__aarch64__)
	__asm__ volatile("yield");
#endif
}

// A wait for another thread: spun while that thread is likely running, then each turn handed to the
// system, so a thread waited for on the same core gets it. Spinning alone, the emulation and two
// drawing threads on two cores waited out a scheduler time slice at each job: frames of 17 s.
static inline void relaxFor(int* spins) {
	if (++*spins < 1024) {
		relax();
	} else {
		sched_yield();
	}
}

// The cores this process may run on, as Auto's second drawing thread wants one of its own beside the
// emulation's.
static int usableCores(void) {
#if defined(__linux__) && defined(CPU_COUNT)
	cpu_set_t set;
	if (sched_getaffinity(0, sizeof set, &set) == 0) return CPU_COUNT(&set);
#endif
	long const cores = sysconf(_SC_NPROCESSORS_ONLN);
	return cores > 0 ? (int) cores : 1;
}

// Jobs both drawing threads have done.
static unsigned consumed(struct GpuThread* t) {
	unsigned a = atomic_load(&t->drawer[0].head);
	for (int i = 1; i < t->drawers; i++) {
		unsigned b = atomic_load(&t->drawer[i].head);
		if ((int) (b - a) < 0) a = b;
	}
	return a;
}

static bool allPassed(struct GpuThread* t, unsigned mark) {
	// (one drawing thread not upscaled counts its jobs done a batch at a time)
	if (t->drawers == 1 && !t->g.hires) return (int) (atomic_load(&t->drawer[0].head) - mark) >= 0;
	for (int k = 0; k < t->drawers; k++) {
		if ((int) (atomic_load(&t->drawer[k].progress) - mark) < 0) return false;
	}
	return true;
}

static int64_t nowNs(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t) ts.tv_sec * 1000000000 + ts.tv_nsec;
}

// Until every drawing thread has done the jobs before mark: a short spin, then asleep until a drawing
// thread passes it.
static void waitFor(struct GpuThread* t, unsigned mark) {
	if (allPassed(t, mark)) return;
	int64_t from = nowNs();
	for (int spin = 0; spin < 4096; spin++) {
		if (allPassed(t, mark)) {
			t->waited += nowNs() - from;
			return;
		}
		relax();
	}
	atomic_store(&t->syncMark, mark);
	atomic_store(&t->syncing, true);
	pthread_mutex_lock(&t->lock);
	while (!allPassed(t, mark)) pthread_cond_wait(&t->done, &t->lock);
	pthread_mutex_unlock(&t->lock);
	atomic_store(&t->syncing, false);
	t->waited += nowNs() - from;
}

static bool anySleeping(struct GpuThread* t) {
	for (int i = 0; i < t->drawers; i++) {
		if (atomic_load(&t->drawer[i].sleeping)) return true;
	}
	return false;
}

static void wake(struct GpuThread* t) {
	if (anySleeping(t)) {
		pthread_mutex_lock(&t->lock);
		pthread_cond_broadcast(&t->work);
		pthread_mutex_unlock(&t->lock);
	}
}

// The next job's place in the ring, once there's room; publish passes it on.
static void passOn(struct GpuThread* t) {
	unsigned tail = t->queued;
	atomic_store(&t->tail, tail);
	// A sleeping drawing thread is woken for a batch, not each job
	if (tail - t->seen >= 64) {
		t->seen = consumed(t);
		if (tail - t->seen >= 64) wake(t);
	}
}

static struct GpuJob* reserve(struct GpuThread* t) {
	unsigned tail = t->queued;
	if (tail - t->seen == JOBS) {
		passOn(t);
		int64_t from = nowNs();
		while (tail - t->seen == JOBS) {
			t->seen = consumed(t);
			if (tail - t->seen == JOBS) sched_yield();
		}
		t->waited += nowNs() - from;
	}
	return &t->jobs[tail % JOBS];
}

static void markRows(uint64_t* rows, uint32_t from, uint32_t count);

static void publish(struct GpuThread* t) {
	unsigned q = t->queued % JOBS;
	uint32_t area = t->rowFrom[q] | (uint32_t) t->rows[q] << 16;
	if (t->rows[q] && area != t->marked) {
		markRows(t->dirty, t->rowFrom[q], t->rows[q]);
		t->marked = area;
	}
	if (++t->queued % 8 == 0) passOn(t);
}

static void flushWrites(struct Psx* p) {
	struct GpuThread* t = p->gpuThread;
	if (!t->writeCount) return;
	struct GpuJob* j = reserve(t);
	j->type = JOB_VRAM_WRITE;
	j->len = (uint8_t) t->writeCount;
	j->fieldReadout = false;
	j->cc = j->displayMode = j->displayY = 0;
	memcpy(j->w, t->writes, (size_t) t->writeCount * 4);
	t->rowFrom[t->queued % JOBS] = t->writeFrom;
	t->rows[t->queued % JOBS] = t->writeRows ? t->writeRows : 512;
	t->writeCount = 0;
	publish(t);
}

static void glJob(struct Psx* p, int type, const uint32_t* w, int len, uint32_t cc);

// The VRAM rows a job may write: a primitive's are the drawing area's, a fill's, copy's or transfer's
// its rectangle's (wrapping), and anything else's none.
static void jobRows(struct Psx* p, int type, const uint32_t* w, uint32_t cc, uint16_t* from, uint16_t* rows) {
	const struct Gpu* g = &p->gpu;
	struct GpuThread* t = p->gpuThread;
	*from = 0;
	*rows = 0;
	bool primitive = type == JOB_QUAD || type == JOB_POLYLINE || (type == JOB_COMMAND && cc >= 0x20 && cc < 0x80);
	if (primitive) {
		*rows = 512;
		if (g->clipY0 <= g->clipY1 && g->clipY1 < 512) {
			*from = (uint16_t) g->clipY0;
			*rows = (uint16_t) (g->clipY1 - g->clipY0 + 1);
		}
	} else if (type == JOB_COMMAND && (cc == 0x02 || (cc >= 0x80 && cc < 0xC0))) {
		uint32_t at = cc == 0x02 ? w[1] : cc < 0xA0 ? w[2] : w[1], size = cc == 0x02 ? w[2] : cc < 0xA0 ? w[3] : w[2];
		uint32_t h = size >> 16 & 0x1FF ? (size >> 16 & 0x1FF) + 1 : 512;
		*from = (uint16_t) ((at >> 16) & 0x1FF);
		*rows = (uint16_t) (h > 512 ? 512 : h);
		if (cc >= 0xA0) {
			t->writeFrom = *from;
			t->writeRows = *rows;
		}
	} else if (type != JOB_COMMAND && type != JOB_POLYLINE_END && type != JOB_GP1 && type != JOB_LINE) {
		*rows = 512;
	}
}

// A flip to the other buffer: whether the one now shown was drawn whole, and whether the next is
// skipped (once a frame at most).
static void decideSkip(struct Psx* p) {
	if (p->skipDecided == p->frames + 1) return;
	p->skipDecided = p->frames + 1;
	p->shownDrawn = !p->skippedAny;
	p->skippedAny = false;
	p->skipRun = p->skipActive ? p->skipRun + 1 : 0;
	p->skipActive = p->frameSkip < 0 ? p->skipAdvice && p->skipRun < 3 : p->skipRun < p->frameSkip;
}

// A drawing left out while skipping: one whose drawing area starts outside the buffer shown (or
// any, interlaced, where games draw into the one shown).
static bool skipDrawing(struct Psx* p) {
	const struct Gpu* g = &p->gpu;
	if (!(g->displayMode & 0x20)) {
		static const uint32_t widths[4] = { 256, 320, 512, 640 };
		uint32_t w = (g->displayMode & 0x40) ? 368 : widths[g->displayMode & 3], h = g->vEnd - g->vStart;
		if (g->displayMode & 0x10) w = w * 3 / 2;
		if ((uint32_t) (g->clipX0 - g->displayX) < w && (uint32_t) (g->clipY0 - g->displayY) < h) return false;
	}
	p->skippedAny = true;
	return true;
}

// A VRAM rectangle's tiles (64 by 32; wrapping as VRAM does) added to a set of 256.
static void rectTiles(uint64_t* m, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
	if (!w || !h) return;
	uint32_t c0 = (x & 1023) >> 6, c1 = w >= 1024 ? c0 + 15 : ((x & 1023) + w - 1) >> 6;
	uint32_t b0 = (y & 511) >> 5, b1 = h >= 512 ? b0 + 15 : ((y & 511) + h - 1) >> 5;
	for (uint32_t b = b0; b <= b1; b++) {
		for (uint32_t c = c0; c <= c1; c++) {
			uint32_t t = (b & 15) * 16 + (c & 15);
			m[t >> 6] |= 1ull << (t & 63);
		}
	}
}

// A texture page's tiles and its CLUT's.
static void textureTiles(uint64_t* m, uint32_t tpage, uint32_t clut) {
	uint32_t mode = (tpage >> 7) & 3;
	rectTiles(m, (tpage & 0xF) * 64, (tpage & 0x10) * 16, 64u << (mode < 2 ? mode : 2), 256);
	if (mode < 2) rectTiles(m, (clut & 0x3F) * 16, (clut >> 6) & 0x1FF, mode ? 256 : 16, 1);
}

// What a job waits for, upscaled with more drawing threads: the last writes of the tiles it reads,
// the last reads and copies of the tiles it writes, and for a copy every write of its tiles.
static void jobAfter(struct Psx* p, struct GpuThread* t, struct GpuJob* j, int type, const uint32_t* w, uint32_t cc) {
	const struct Gpu* g = &p->gpu;
	uint32_t i = t->queued, after = i - JOBS;
	uint64_t reads[4] = { 0 }, writes[4] = { 0 };
	bool copy = type == JOB_COMMAND && cc >= 0x80 && cc < 0xA0;
	bool primitive = type == JOB_QUAD || type == JOB_POLYLINE || (type == JOB_COMMAND && cc >= 0x20 && cc < 0x80);
	if (type == JOB_QUAD) {
		memcpy(reads, t->quadReads, sizeof reads);
	} else if (copy) {
		uint32_t cw = w[3] & 0x3FF ? w[3] & 0x3FF : 1024, ch = (w[3] >> 16) & 0x1FF ? (w[3] >> 16) & 0x1FF : 512;
		rectTiles(reads, w[1], w[1] >> 16, cw, ch);
		rectTiles(writes, w[2], w[2] >> 16, cw, ch);
	} else if (type == JOB_COMMAND && cc >= 0x20 && cc < 0x40) {
		if (cc & 4) textureTiles(reads, w[(cc & 0x10) ? 5 : 4] >> 16, w[2] >> 16);
		memcpy(t->quadReads, reads, sizeof reads);
	} else if (type == JOB_COMMAND && (cc & 4) && cc >= 0x60 && cc < 0x80) {
		textureTiles(reads, (g->texPageX >> 6) | (g->texPageY >> 4) | (g->texMode < 3 ? g->texMode : 2) << 7, w[2] >> 16);
	} else if (type == JOB_COMMAND && cc == 0x02) {
		rectTiles(writes, w[1] & 0x3F0, w[1] >> 16, ((w[2] & 0x3FF) + 15) & ~15u, (w[2] >> 16) & 0x1FF);
	} else if (type == JOB_COMMAND && cc >= 0xA0 && cc < 0xC0) {
		memset(t->writeTiles, 0, sizeof t->writeTiles);
		rectTiles(t->writeTiles, w[1], w[1] >> 16, w[2] & 0x3FF ? w[2] & 0x3FF : 1024, (w[2] >> 16) & 0x1FF ? (w[2] >> 16) & 0x1FF : 512);
	} else if (type == JOB_VRAM_WRITE) {
		memcpy(writes, t->writeTiles, sizeof writes);
	}
	if (primitive && g->clipX0 <= g->clipX1 && g->clipY0 <= g->clipY1) {
		rectTiles(writes, (uint32_t) g->clipX0, (uint32_t) g->clipY0, (uint32_t) (g->clipX1 - g->clipX0 + 1), (uint32_t) (g->clipY1 - g->clipY0 + 1));
	}
	for (int k = 0; k < 4; k++) {
		for (uint64_t r = reads[k] | writes[k]; r; r &= r - 1) {
			int b = k * 64 + __builtin_ctzll(r);
			uint32_t c[4] = { after, after, after, after };
			if (reads[k] >> (b & 63) & 1) c[0] = t->lastWrite[b];
			if (writes[k] >> (b & 63) & 1) {
				c[1] = t->lastRead[b];
				c[2] = t->lastCross[b];
				if (copy) c[3] = t->lastWrite[b];
			}
			for (int n = 0; n < 4; n++) {
				if ((int) (c[n] - after) > 0) after = c[n];
			}
		}
	}
	for (int k = 0; k < 4; k++) {
		for (uint64_t r = reads[k]; r; r &= r - 1) t->lastRead[k * 64 + __builtin_ctzll(r)] = i;
		for (uint64_t r = writes[k]; r; r &= r - 1) {
			int b = k * 64 + __builtin_ctzll(r);
			t->lastWrite[b] = i;
			if (copy) t->lastCross[b] = i;
		}
	}
	j->after = after;
}

static void queueJob(struct Psx* p, int type, const uint32_t* w, int len, uint32_t cc) {
	if (p->skipActive || p->skipPrimitive) {
		if (type == JOB_COMMAND) p->skipPrimitive = p->skipActive && cc >= 0x20 && cc < 0x80 && skipDrawing(p);
		if (p->skipPrimitive && (type == JOB_COMMAND || type == JOB_QUAD || type == JOB_POLYLINE || type == JOB_POLYLINE_END)) {
			p->gpu.pgxpCount = 0;
			return;
		}
	}
	if (p->gpuGl) glJob(p, type, w, len, cc);
	struct GpuThread* t = p->gpuThread;
	if (!t) return;
	// In GPU only, commands that draw into VRAM (primitives, fills, copies) go to the GPU renderer alone.
	// The CPU's writes and the commands that only set state still go to both.
	bool const draws = type == JOB_QUAD || type == JOB_POLYLINE || type == JOB_POLYLINE_END ||
	                   (type == JOB_COMMAND && (cc == 0x02 || (cc >= 0x20 && cc < 0xA0)));
	if (draws && p->gpuOnly && p->gpuGl && !t->g.hires) {
		p->vramStale = true;
		++p->vramLeftOut;
		return;
	}
	if (type == JOB_VRAM_WRITE) {
		t->writes[t->writeCount++] = w[0];
		if (t->writeCount == 16) flushWrites(p);
		return;
	}
	flushWrites(p);
	struct GpuJob* j = reserve(t);
	j->type = (uint8_t) type;
	j->len = (uint8_t) len;
	j->fieldReadout = p->gpu.fieldReadout;
	j->cc = cc;
	j->displayMode = p->gpu.displayMode;
	j->displayY = p->gpu.displayY;
	j->owner = LINE_FREE;
	memcpy(j->w, w, (size_t) len * 4);
	jobRows(p, type, w, cc, &t->rowFrom[t->queued % JOBS], &t->rows[t->queued % JOBS]);
	if (t->drawers > 1 && t->g.hires) jobAfter(p, t, j, type, w, cc);
	publish(t);
}

static void markRows(uint64_t* rows, uint32_t from, uint32_t count) {
	for (uint32_t y = from, end = from + count; y < end;) {
		uint32_t r = y & 511, n = 64 - (r & 63);
		if (n > end - y) n = end - y;
		rows[r >> 6] |= (n == 64 ? ~0ull : ((1ull << n) - 1)) << (r & 63);
		y += n;
	}
}

static void linePixels565(uint16_t* dest, const uint16_t* src, int32_t xs, int32_t xe, int32_t dmw, int32_t fbx, bool mode24);
static void outputPixels(uint32_t* restrict dest, const uint16_t* restrict src, int32_t n);
static void outputPixels565(uint16_t* restrict dest, const uint16_t* restrict src, int32_t n);
static void linePixels(uint32_t* dest, const uint16_t* src, int32_t xs, int32_t xe, int32_t dmw, int32_t fbx, bool mode24);

// A picture line upscaled: its lines from the high-resolution VRAM (a 24-bit one's from the native
// VRAM, each pixel scale times).
static void hiresLine(struct GpuThread* t, const uint32_t* w) {
	const struct Gpu* g = &t->g;
	int32_t s = g->hiresScale, width = 1024 * s, xs = (int32_t) w[2] * s, xe = (int32_t) w[3] * s, dmw = (int32_t) w[4] * s;
	uint32_t line = w[0] / FB_WIDTH, offset = w[0] % FB_WIDTH;
	bool mode24 = w[6] & 1, p565 = w[6] & 2;
	uint32_t native[FB_WIDTH];
	uint16_t native565[FB_WIDTH];
	if (mode24 && p565) linePixels565(native565, &g->vram[w[1] * 1024], (int32_t) w[2], (int32_t) w[3], (int32_t) w[4], (int32_t) w[5], true);
	else if (mode24) linePixels(native, &g->vram[w[1] * 1024], (int32_t) w[2], (int32_t) w[3], (int32_t) w[4], (int32_t) w[5], true);
	int32_t sx = (int32_t) (w[5] >> 1) * s, n = xe - xs;
	uint32_t* frame = t->hiresFrame[w[6] >> 2 & 1];
	for (int32_t k = 0; k < s; k++) {
		size_t at = (size_t) (line * s + k) * FB_WIDTH * s + offset * s;
		uint32_t* d32 = frame + at;
		uint16_t* d16 = (uint16_t*) frame + at;
		if (mode24) {
			// (the first row made, the others copies of it)
			if (k) memcpy(p565 ? (void*) d16 : (void*) d32, p565 ? (void*) (d16 - FB_WIDTH * s) : (void*) (d32 - FB_WIDTH * s), (size_t) dmw * (p565 ? 2 : 4));
			for (int32_t x = 0; !k && x < dmw / s; x++) {
				for (int32_t i = 0; i < s; i++) {
					if (p565) d16[x * s + i] = native565[x];
					else d32[x * s + i] = native[x];
				}
			}
			continue;
		}
		const uint16_t* src = &g->hires[(size_t) (w[1] * s + k) * width];
		if (p565) {
			memset(d16, 0, (size_t) xs * 2);
			memset(d16 + xe, 0, (size_t) (dmw - xe) * 2);
		} else {
			memset(d32, 0, (size_t) xs * 4);
			memset(d32 + xe, 0, (size_t) (dmw - xe) * 4);
		}
		if (sx + n <= width) {
			if (p565) outputPixels565(d16 + xs, src + sx, n);
			else outputPixels(d32 + xs, src + sx, n);
		} else {
			for (int32_t x = 0; x < n; x++) {
				if (p565) outputPixels565(d16 + xs + x, src + (sx + x) % width, 1);
				else outputPixels(d32 + xs + x, src + (sx + x) % width, 1);
			}
		}
	}
}

static void pictureLine(struct GpuThread* t, const uint32_t* w) {
	uint32_t* frame = (w[6] & 4) && t->lateFrame ? t->lateFrame : t->frame;
	if (t->g.hires) hiresLine(t, w);
	else if (w[6] & 2) linePixels565((uint16_t*) frame + w[0], &t->g.vram[w[1] * 1024], (int32_t) w[2], (int32_t) w[3], (int32_t) w[4], (int32_t) w[5], w[6] & 1);
	else linePixels(frame + w[0], &t->g.vram[w[1] * 1024], (int32_t) w[2], (int32_t) w[3], (int32_t) w[4], (int32_t) w[5], w[6] & 1);
}

// At a frame's end: the picture's lines still waiting, drawn here when no job before them may write
// their VRAM row (the drawing thread waits at a line taken here until it's done). False when one has
// to wait for the drawing.
static bool pictureLines(struct Psx* p) {
	struct GpuThread* t = p->gpuThread;
	if (!t || t->drawers > 1) return false;
	flushWrites(p);
	passOn(t);
	unsigned tail = t->queued, head = consumed(t);
	if (head == tail) return true;
	wake(t);
	uint64_t rows[8] = { 0 };
	for (unsigned i = head; i != tail; i++) {
		struct GpuJob* j = &t->jobs[i % JOBS];
		if (j->type != JOB_LINE) {
			markRows(rows, t->rowFrom[i % JOBS], t->rows[i % JOBS]);
			continue;
		}
		uint32_t y = j->w[1] & 511;
		if (rows[y >> 6] >> (y & 63) & 1) return false;
		uint8_t free = LINE_FREE;
		if (!__atomic_compare_exchange_n(&j->owner, &free, LINE_EMULATION, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			int spins = 0;
			while (__atomic_load_n(&j->owner, __ATOMIC_ACQUIRE) != LINE_DONE) relaxFor(&spins);
			continue;
		}
		pictureLine(t, j->w);
		__atomic_store_n(&j->owner, LINE_DONE, __ATOMIC_RELEASE);
	}
	return true;
}

// Everything queued is drawn.
void gpuSync(struct Psx* p) {
	struct GpuThread* t = p->gpuThread;
	if (!t) return;
	flushWrites(p);
	passOn(t);
	unsigned tail = t->queued;
	if (consumed(t) == tail) return;
	wake(t);
	// A wait at a frame's end is mostly short: spinning for it beats waking up again
	int64_t from = nowNs();
	for (int spin = 1; consumed(t) != tail; spin++) {
		relax();
		if (spin % 256) continue;
		if (nowNs() - from > 200000) break;
	}
	if (consumed(t) != tail) {
		atomic_store(&t->syncMark, tail);
		atomic_store(&t->syncing, true);
		pthread_mutex_lock(&t->lock);
		while (consumed(t) != tail) pthread_cond_wait(&t->done, &t->lock);
		pthread_mutex_unlock(&t->lock);
		atomic_store(&t->syncing, false);
	}
	t->waited += nowNs() - from;
}

static void gpuTakeState(struct Gpu* to, const struct Gpu* from);

static void readVramBack(struct Glr* glr, void* vram) {
	glrReadVram(glr, vram);
}


struct RectRead {
	uint16_t* vram;
	int x, y, w, h;
};

static void readRectBack(struct Glr* glr, void* arg) {
	struct RectRead* r = arg;
	glrReadVramRect(glr, r->vram, r->x, r->y, r->w, r->h);
}

// Returns VRAM for a CPU read (a transfer from VRAM). In GPU only, just the transfer's rectangle is read
// back from the GPU renderer, once unless more was drawn since, and the rest is left out of date.
static const uint16_t* vramForRead(struct Psx* p) {
	struct GpuThread* t = p->gpuThread;
	struct Gpu* g = &p->gpu;
	if (!t || !p->gpuGl || !p->gpuOnly || !p->vramStale) return gpuVram(p);
	// Sync so the drawing thread's VRAM has all the CPU's writes so far, whether the rectangle is read back
	// or not
	gpuSync(p);
	unsigned const key[5] = { g->rwX, g->rwY, g->rwW, g->rwH, p->vramLeftOut };
	if (memcmp(key, p->rectRead, sizeof key)) {
		int64_t const from = nowNs();
		// With an odd number of pixels, the last word's second pixel is past the end, so read it back too
		int const w = (int) g->rwW + ((g->rwW * g->rwH) & 1);
		struct RectRead r = { t->g.vram, (int) g->rwX, (int) g->rwY, w < 1024 ? w : 1024, (int) g->rwH };
		gpuGlRun(p, readRectBack, &r);
		memcpy(p->rectRead, key, sizeof key);
		++p->vramRectReads;
		p->readNs += nowNs() - from;
	}
	return t->g.vram;
}

const uint16_t* gpuVram(struct Psx* p) {
	gpuSync(p);
	struct GpuThread* t = p->gpuThread;
	// In GPU only, once the drawing thread has left out some drawing, read VRAM back from the GPU renderer
	// at 1x. The drawing thread also gets the GPU's current state (all commands done), since it may draw
	// again.
	if (t && p->vramStale) {
		int64_t const from = nowNs();
		if (p->gpuGl) gpuGlRun(p, readVramBack, t->g.vram);
		gpuTakeState(&t->g, &p->gpu);
		for (int i = 0; i < t->drawers - 1; i++) gpuTakeState(t->others[i], &p->gpu);
		t->forget = true;
		p->vramStale = false;
		++p->vramReadBacks;
		p->readNs += nowNs() - from;
	}
	return t ? t->g.vram : p->gpu.vram;
}

void gpuSetGpuOnly(struct Psx* p, bool on) {
	// When turned off, the drawing thread carries on from VRAM as the GPU renderer drew it
	if (!on) gpuVram(p);
	p->gpuOnly = on;
	p->windowFrames = 0;
	p->readNs = 0;
}

// The GL renderer's side: a GPU of its own taking the same commands, its drawing going to GL. Its
// VRAM only gets the CPU's writes, which go to GL whole. With a thread of its own, the commands go to
// it through a ring (one writer, one reader), and calls to the renderer (glrX) run there too.
enum { JOB_FRAME = 16, JOB_CALL, GL_JOBS = 4096 };

struct GpuGl {
	struct Gpu g;
	bool reload;  // a state was loaded: all of VRAM goes up again before the next job
	bool uploading;
	int32_t ux, uy, uw, uh;
	bool umask;  // the transfer's mask test
	uint32_t writes[16];  // VRAM write words not passed on yet
	int writeCount;
	struct GfxHost host;
	bool threaded;
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t work, done;
	_Atomic unsigned head, tail;  // jobs done, jobs queued
	atomic_bool sleeping, waiting, quit;
	struct GpuJob jobs[GL_JOBS];
};

// Uploads a transfer that's still going (or was cut short) as far as it has got: its whole lines, then
// the words of the line it's on. The rest of its rectangle on this thread only holds earlier transfers'
// words, not what was drawn or filled since, so it isn't uploaded.
static void glUploadSoFar(struct GpuGl* gl) {
	struct Gpu* g = &gl->g;
	int32_t rows = (int32_t) g->rwCurY - gl->uy, cols = (int32_t) g->rwCurX - gl->ux;
	if (rows > 0) glrUpload(g->glr, g->vram, gl->ux, gl->uy, gl->uw, rows, gl->umask);
	if (cols > 0 && rows < gl->uh) glrUpload(g->glr, g->vram, gl->ux, gl->uy + rows, cols, 1, gl->umask);
}

static void glUploadDone(struct GpuGl* gl) {
	if (!gl->uploading) return;
	gl->uploading = false;
	if (gl->g.inCommand == CMD_FBWRITE) {
		glUploadSoFar(gl);
		return;
	}
	glrUploaded(gl->g.glr, gl->g.vram, gl->ux, gl->uy, gl->uw, gl->uh, gl->umask);
}

static void executeDraw(struct Gpu* g, const uint32_t* cb, uint32_t cc);
static void vramWrite(struct Gpu* g, uint32_t data, bool write);
static void softResetGpu(struct Gpu* g);

struct GlCall {
	void (*fn)(struct Glr*, void*);
	void* arg;
};

static void glRunJob(struct GpuGl* gl, const struct GpuJob* j) {
	struct Gpu* g = &gl->g;
	const uint32_t* w = j->w;
	uint32_t cc = j->cc;
	g->displayMode = j->displayMode;
	g->displayY = j->displayY;
	g->fieldReadout = j->fieldReadout;
	g->pgxpCount = j->pgxpCount;
	memcpy(g->pgxp, j->pgxp, sizeof g->pgxp);
	switch (j->type) {
	case JOB_COMMAND:
		glUploadDone(gl);
		executeDraw(g, w, cc);
		if (cc >= 0xA0 && cc < 0xC0 && g->inCommand == CMD_FBWRITE) {
			gl->uploading = true;
			gl->ux = (int32_t) g->rwX;
			gl->uy = (int32_t) g->rwY;
			gl->uw = (int32_t) g->rwW;
			gl->uh = (int32_t) g->rwH;
			gl->umask = g->maskEval != 0;
		}
		break;
	case JOB_QUAD: commandPolygon(g, w, cc); break;
	case JOB_POLYLINE: commandLine(g, w, cc); break;
	case JOB_POLYLINE_END: g->inCommand = CMD_NONE; break;
	case JOB_VRAM_WRITE: {
		// Write the words here without the mask test. The test is done as they're uploaded, against what
		// the GPU renderer drew, because this thread's VRAM only has what the CPU wrote.
		uint16_t const maskEval = g->maskEval;
		g->maskEval = 0;
		for (int i = 0; i < j->len; i++) {
			vramWrite(g, w[i], true);
			if (g->inCommand != CMD_FBWRITE) glUploadDone(gl);
		}
		g->maskEval = maskEval;
		break;
	}
	case JOB_GP1:
		glUploadDone(gl);
		if (cc == 0x00) softResetGpu(g);
		else if (cc == 0x01) g->inCommand = CMD_NONE;
		else g->texDisableAllowChange = w[0] & 1;
		break;
	case JOB_FRAME:
		// Upload a transfer that's still going as far as it has got. It goes up whole when it ends.
		if (gl->uploading) glUploadSoFar(gl);
		glrPicture(g->glr, (int32_t) w[0], (int32_t) w[1], (int32_t) w[2], (int32_t) w[3], w[4], w[5]);
		if (gl->host.frame) gl->host.frame(gl->host.user, glrDevice(g->glr), g->glr);
		break;
	case JOB_CALL: {
		struct GlCall c;
		memcpy(&c, w, sizeof c);
		c.fn(g->glr, c.arg);
		break;
	}
	}
}

static void* glThread(void* arg) {
	struct GpuGl* gl = arg;
	for (;;) {
		unsigned head = atomic_load(&gl->head);
		for (int spin = 0; spin < 2000 && head == atomic_load(&gl->tail) && !atomic_load(&gl->quit); spin++) relax();
		if (head == atomic_load(&gl->tail)) {
			pthread_mutex_lock(&gl->lock);
			atomic_store(&gl->sleeping, true);
			while (head == atomic_load(&gl->tail) && !atomic_load(&gl->quit)) pthread_cond_wait(&gl->work, &gl->lock);
			atomic_store(&gl->sleeping, false);
			pthread_mutex_unlock(&gl->lock);
		}
		if (head == atomic_load(&gl->tail)) break;
		glRunJob(gl, &gl->jobs[head % GL_JOBS]);
		atomic_store(&gl->head, head + 1);
		if (atomic_load(&gl->waiting)) {
			pthread_mutex_lock(&gl->lock);
			pthread_cond_signal(&gl->done);
			pthread_mutex_unlock(&gl->lock);
		}
	}
	return NULL;
}

static void glWake(struct GpuGl* gl) {
	if (atomic_load(&gl->sleeping)) {
		pthread_mutex_lock(&gl->lock);
		pthread_cond_signal(&gl->work);
		pthread_mutex_unlock(&gl->lock);
	}
}

// Everything queued is done.
static void glWait(struct GpuGl* gl) {
	if (!gl->threaded) return;
	unsigned tail = atomic_load(&gl->tail);
	if (atomic_load(&gl->head) == tail) return;
	glWake(gl);
	for (int spin = 0; spin < 2000 && atomic_load(&gl->head) != tail; spin++) relax();
	if (atomic_load(&gl->head) == tail) return;
	pthread_mutex_lock(&gl->lock);
	atomic_store(&gl->waiting, true);
	while (atomic_load(&gl->head) != tail) pthread_cond_wait(&gl->done, &gl->lock);
	atomic_store(&gl->waiting, false);
	pthread_mutex_unlock(&gl->lock);
}

static void glUploadAll(struct Glr* glr, void* arg);

static void glPublish(struct GpuGl* gl, const struct GpuJob* j) {
	if (gl->reload) {
		gl->reload = false;
		struct GpuJob c = { JOB_CALL, 0, false, 0, 0, 0, { 0 } };
		struct GlCall call = { glUploadAll, gl->g.vram };
		memcpy(c.w, &call, sizeof call);
		glPublish(gl, &c);
	}
	if (!gl->threaded) {
		// On the emulation's thread other contexts may take turns, so make the device current first
		if (gl->host.use && gl->g.glr) gl->host.use(gl->host.user, glrDevice(gl->g.glr));
		glRunJob(gl, j);
		return;
	}
	unsigned tail = atomic_load(&gl->tail);
	while (tail - atomic_load(&gl->head) == GL_JOBS) {
		glWake(gl);
		sched_yield();
	}
	gl->jobs[tail % GL_JOBS] = *j;
	atomic_store(&gl->tail, tail + 1);
	// The thread is woken for a batch, not each job
	if (tail + 1 - atomic_load(&gl->head) >= 64) glWake(gl);
}

static void glFlushWrites(struct GpuGl* gl) {
	if (!gl->writeCount) return;
	struct GpuJob j = { JOB_VRAM_WRITE, (uint8_t) gl->writeCount, false, 0, gl->g.displayMode, gl->g.displayY, { 0 } };
	memcpy(j.w, gl->writes, (size_t) gl->writeCount * 4);
	gl->writeCount = 0;
	glPublish(gl, &j);
}

static void glJob(struct Psx* p, int type, const uint32_t* w, int len, uint32_t cc) {
	struct GpuGl* gl = p->gpuGl;
	if (type == JOB_VRAM_WRITE) {
		gl->writes[gl->writeCount++] = w[0];
		if (gl->writeCount == 16) glFlushWrites(gl);
		return;
	}
	glFlushWrites(gl);
	struct GpuJob j = { (uint8_t) type, (uint8_t) len, p->gpu.fieldReadout, cc, p->gpu.displayMode, p->gpu.displayY, { 0 } };
	memcpy(j.w, w, (size_t) len * 4);
	if (type == JOB_COMMAND || type == JOB_QUAD) {
		j.pgxpCount = (uint8_t) p->gpu.pgxpCount;
		memcpy(j.pgxp, p->gpu.pgxp, sizeof j.pgxp);
		p->gpu.pgxpCount = 0;
	}
	glPublish(gl, &j);
}

void gpuGlPost(struct Psx* p, void (*fn)(struct Glr*, void*), void* arg) {
	struct GpuGl* gl = p->gpuGl;
	if (!gl) return;
	glFlushWrites(gl);
	struct GpuJob j = { JOB_CALL, 0, false, 0, 0, 0, { 0 } };
	struct GlCall c = { fn, arg };
	memcpy(j.w, &c, sizeof c);
	glPublish(gl, &j);
}

void gpuGlRun(struct Psx* p, void (*fn)(struct Glr*, void*), void* arg) {
	gpuGlPost(p, fn, arg);
	if (p->gpuGl) glWait(p->gpuGl);
}

struct GlSetup {
	struct GpuGl* gl;
	int scale;
	char* error;
	size_t errorSize;
};

// Makes the host's device and the renderer on it. Runs where the renderer runs.
static void glSetup(struct Glr* unused, void* arg) {
	struct GlSetup* s = arg;
	struct GfxHost* host = &s->gl->host;
	struct Gpu* g = &s->gl->g;
	GfxDevice* device = host->make(host->user, s->error, s->errorSize);
	g->glr = device ? glrCreate(device, s->scale, s->error, s->errorSize) : NULL;
	if (g->glr) glrUpload(g->glr, g->vram, 0, 0, 1024, 512, false);
	else if (device) host->drop(host->user, device);
}

static void glTeardown(struct Glr* glr, void* arg) {
	struct GfxHost* host = arg;
	GfxDevice* device = glrDevice(glr);
	glrDestroy(glr);
	host->drop(host->user, device);
}

bool gpuGlStart(struct Psx* p, const struct GfxHost* host, int scale, bool threaded, char* error, size_t errorSize) {
	gpuGlStop(p);
	struct GpuGl* gl = calloc(1, sizeof *gl);
	if (!gl) return false;
	const uint16_t* vram = gpuVram(p);
	memcpy(&gl->g, &p->gpu, sizeof gl->g);
	gl->g.vram = gl->g.vramStore;
	memcpy(gl->g.vram, vram, sizeof gl->g.vramStore);
	gl->g.drawPixels = true;
	gl->g.drawParity = -1;
	gl->g.glr = NULL;
	gl->host = *host;
	p->gpuGl = gl;
	if (threaded) {
		pthread_mutex_init(&gl->lock, NULL);
		pthread_cond_init(&gl->work, NULL);
		pthread_cond_init(&gl->done, NULL);
		gl->threaded = pthread_create(&gl->thread, NULL, glThread, gl) == 0;
	}
	struct GlSetup setup = { gl, scale, error, errorSize };
	gpuGlRun(p, glSetup, &setup);
	if (!gl->g.glr) {
		gpuGlStop(p);
		return false;
	}
	return true;
}

void gpuGlStop(struct Psx* p) {
	struct GpuGl* gl = p->gpuGl;
	if (!gl) return;
	// Read VRAM back as the GPU renderer drew it, so the software renderer can carry on from there
	if (p->vramStale) gpuVram(p);
	if (gl->g.glr) gpuGlRun(p, glTeardown, &gl->host);
	if (gl->threaded) {
		pthread_mutex_lock(&gl->lock);
		atomic_store(&gl->quit, true);
		pthread_cond_signal(&gl->work);
		pthread_mutex_unlock(&gl->lock);
		pthread_join(gl->thread, NULL);
		pthread_mutex_destroy(&gl->lock);
		pthread_cond_destroy(&gl->work);
		pthread_cond_destroy(&gl->done);
	}
	free(gl);
	p->gpuGl = NULL;
}

struct Glr* gpuGlFrame(struct Psx* p) {
	struct GpuGl* gl = p->gpuGl;
	if (!gl) return NULL;
	const struct Gpu* g = &p->gpu;
	static const int32_t widths[4] = { 256, 320, 512, 640 };
	int32_t width = (g->displayMode & 0x40) ? 368 : widths[g->displayMode & 3];
	int32_t height = (int32_t) g->vEnd - (int32_t) g->vStart;
	if (height <= 0 || height > (p->pal ? 288 : 240)) height = p->pal ? 256 : 240;
	int interlace = (g->displayMode & 0x24) == 0x24;
	height <<= interlace;
	// The line and pixel offsets cut the picture's edges
	int32_t top = p->cropLines[0] << interlace, cut = top + (p->cropLines[1] << interlace), left = p->cropDots[0], across = left + p->cropDots[1];
	if (cut < height) height -= cut; else top = 0;
	if (across < width) width -= across; else left = 0;
	if (g->displayMode & 0x10) left = left * 3 / 2;
	uint32_t w[6] = { (g->displayX + (uint32_t) left) & 1023, (g->displayY + (uint32_t) top) & 511, (uint32_t) width, (uint32_t) height, (g->displayMode & 0x10) != 0, g->displayOff };
	glJob(p, JOB_FRAME, w, 6, 0);
	glWait(gl);
	return gl->g.glr;
}

static void executeDraw(struct Gpu* g, const uint32_t* cb, uint32_t cc) {
	if (cc >= 0x20 && cc < 0x40) {
		if (cc & 4) setTpage(g, cb[4 + ((cc >> 4) & 1)] >> 16);
		commandPolygon(g, cb, cc);
	} else if (cc >= 0x40 && cc < 0x60) {
		commandLine(g, cb, cc);
	} else if (cc >= 0x60 && cc < 0x80) {
		commandSprite(g, cb, cc);
	} else if (cc >= 0x80 && cc < 0xA0) {
		commandCopy(g, cb);
	} else if (cc >= 0xA0 && cc < 0xC0) {
		commandTransfer(g, cb, true);
	} else if (cc >= 0xC0 && cc < 0xE0) {
		commandTransfer(g, cb, false);
	} else {
		switch (cc) {
		case 0x01: invalidateCache(g); break;
		case 0x02: commandFill(g, cb); break;
		case 0xE1:
			setTpage(g, cb[0]);
			g->spriteFlip = cb[0] & 0x3000;
			g->dither = (cb[0] >> 9) & 1;
			g->drawDisplayed = (cb[0] >> 10) & 1;
			break;
		case 0xE2:
			g->tww = cb[0] & 0x1F;
			g->twh = (cb[0] >> 5) & 0x1F;
			g->twx = (cb[0] >> 10) & 0x1F;
			g->twy = (cb[0] >> 15) & 0x1F;
			recalcWindow(g);
			break;
		case 0xE3:
			g->clipX0 = cb[0] & 1023;
			g->clipY0 = (cb[0] >> 10) & 1023;
			break;
		case 0xE4:
			g->clipX1 = cb[0] & 1023;
			g->clipY1 = (cb[0] >> 10) & 1023;
			break;
		case 0xE5:
			g->offX = sx11(cb[0] & 2047);
			g->offY = sx11((cb[0] >> 11) & 2047);
			break;
		case 0xE6:
			g->maskSet = cb[0] & 1 ? 0x8000 : 0;
			g->maskEval = cb[0] & 2 ? 0x8000 : 0;
			break;
		}
	}
}

// PGXP: a polygon command's precise vertices (or a quad's last, rest), from the shadows of the RAM
// words it came from (Beetle PSX's PGXP_GetVertex), for the GL renderer.
static void pgxpVertices(struct Psx* p, const uint32_t* cb, const uint32_t* addr, int len, uint32_t cc, bool rest) {
	struct Gpu* g = &p->gpu;
	g->pgxpCount = 0;
	if (!p->gpuGl || !PGXP_enabled()) return;
	static PGXP_value none;
	for (int k = 0; k < len && k < 16; k++) PGXP_WriteCB(addr[k] != ~0u ? ReadMem(addr[k]) : &none, (uint32_t) k);
	bool gouraud = cc & 0x10, textured = cc & 4;
	int at = 0;
	for (int i = rest ? 2 : 0; i < 3; i++) {
		if (i == 0 || gouraud) at++;
		const PGXP_value* shadow = PGXP_ReadCB((uint32_t) at);
		bool precise = (shadow->flags & VALID_01) == VALID_01 && shadow->value == cb[at];
		OGLVertex o = { 0 };
		PGXP_GetVertex((uint32_t) at, &cb[at], &o, g->offX, g->offY);
		// (from the vertex cache, a position that isn't the integer one)
		float ix = (float) (sx11((uint32_t) (int32_t) (int16_t) (cb[at] & 0xFFFF)) + g->offX);
		float iy = (float) (sx11((uint32_t) (int32_t) (int16_t) (cb[at] >> 16)) + g->offY);
		precise |= o.x != ix || o.y != iy;
		// More than a pixel from the position the game sent, it belongs to something else
		if (fabsf(o.x - ix) > 1.0f || fabsf(o.y - iy) > 1.0f) precise = false;
		g->pgxp[g->pgxpCount++] = (struct PgxpVertex) { o.x, o.y, o.w, precise, o.valid_w != 0 };
		at += textured ? 2 : 1;
	}
}

static void execute(struct Psx* p, const uint32_t* cb, const uint32_t* addr, int len, uint32_t cc) {
	struct Gpu* g = &p->gpu;
	if (cc >= 0xA0 && cc < 0xC0 && p->logGpu) {
		fprintf(stderr, "gpu vram write %08x %08x %08x frame %u at %lld\n", cb[0], cb[1], cb[2], p->frames, (long long) (p->cycles - p->frameStart));
	}
	// The interrupt is a line. It's only raised if it isn't up already, and it stays up until GP1(02h) or
	// a reset lowers it.
	if (cc == 0x1F) {
		if (!g->irq) psxIrq(p, IRQ_GPU);
		g->irq = true;
		return;
	}
	executeDraw(g, cb, cc);
	if (cc >= 0x20 && cc < 0x40) pgxpVertices(p, cb, addr, len, cc, false);
	queueJob(p, JOB_COMMAND, cb, len, cc);
}

// A word of a CPU-to-VRAM transfer.
// A native pixel written into the high-resolution VRAM, all of its block.
static void hiresBlock(struct Gpu* g, uint32_t x, uint32_t y, uint16_t value) {
	int32_t s = g->hiresScale;
	if (!hiresMine(g, (int32_t) y)) return;
	for (int32_t j = 0; j < s; j++) {
		for (int32_t i = 0; i < s; i++) {
			uint16_t* d = &HIRES(g, x * s + i, y * s + j);
			if (!(*d & g->maskEval)) *d = value | g->maskSet;
		}
	}
}

// One pixel of a VRAM write; false when it was the transfer's last.
static inline bool vramPut(struct Gpu* g, uint16_t v, bool write) {
	uint16_t* d = &VRAM(g, g->rwCurX, g->rwCurY);
	if (write && g->hires) hiresBlock(g, g->rwCurX & 1023, g->rwCurY & 511, v);
	if (write && g->drawPixels && hiresMine(g, (int32_t) g->rwCurY) && !(*d & g->maskEval)) *d = v | g->maskSet;
	g->rwCurX++;
	if (g->rwCurX == g->rwX + g->rwW) {
		g->rwCurX = g->rwX;
		g->rwCurY++;
		if (g->rwCurY == g->rwY + g->rwH) {
			g->inCommand = CMD_NONE;
			return false;
		}
	}
	return true;
}

static void vramWrite(struct Gpu* g, uint32_t data, bool write) {
	if (vramPut(g, (uint16_t) data, write)) vramPut(g, (uint16_t) (data >> 16), write);
}

// n words of a VRAM write, as vramWrite does each: a row's pixels at a time up to the transfer's last
// row, whose end (with whatever follows it) goes the pixel-at-a-time way.
static void vramWriteWords(struct Gpu* g, const uint32_t* w, uint32_t n, bool write) {
#define HALF(k) ((uint16_t) (w[(k) >> 1] >> ((k) & 1) * 16))
	uint32_t k = 0, total = 2 * n;
	if (!(write && g->hires) && g->rwW && g->rwH) {
		while (k < total) {
			uint32_t rowLeft = g->rwX + g->rwW - g->rwCurX, count = total - k;
			if (count >= rowLeft) {
				if (g->rwCurY + 1 == g->rwY + g->rwH) break;
				count = rowLeft;
			}
			if (write && g->drawPixels && hiresMine(g, (int32_t) g->rwCurY)) {
				uint16_t* row = &g->vram[(g->rwCurY & 511) * 1024];
				uint32_t x = g->rwCurX & 1023;
				uint16_t const maskEval = g->maskEval, maskSet = g->maskSet;
				if (!maskEval && x + count <= 1024) {
					for (uint32_t i = 0; i < count; i++) row[x + i] = HALF(k + i) | maskSet;
				} else {
					for (uint32_t i = 0; i < count; i++) {
						uint16_t* d = &row[(x + i) & 1023];
						if (!(*d & maskEval)) *d = HALF(k + i) | maskSet;
					}
				}
			}
			k += count;
			g->rwCurX += count;
			if (g->rwCurX == g->rwX + g->rwW) {
				g->rwCurX = g->rwX;
				g->rwCurY++;
			}
		}
	}
	while (k < total) {
		bool more = vramPut(g, HALF(k), write);
		k++;
		if (!more) {
			k += k & 1;
			break;
		}
	}
	for (uint32_t i = k / 2; i < n; i++) vramWrite(g, w[i], write);
#undef HALF
}

static void processFifo(struct Psx* p) {
	struct Gpu* g = &p->gpu;
	while (g->fifoCount) {
		switch (g->inCommand) {
		case CMD_FBREAD:
			return;
		case CMD_FBWRITE: {
			uint32_t data = fifoPop(g);
			vramWrite(g, data, true);
			queueJob(p, JOB_VRAM_WRITE, &data, 1, 0);
			continue;
		}
		case CMD_QUAD: {
			if (g->drawTime < 0) return;
			uint32_t cc = g->inCommandCode;
			int vl = 1 + ((cc & 4) ? 1 : 0) + ((cc & 0x10) ? 1 : 0);
			if (g->fifoCount < vl) return;
			uint32_t cb[3], addr[3];
			for (int i = 0; i < vl; i++) {
				addr[i] = g->fifoAddr[g->fifoRead];
				cb[i] = fifoPop(g);
			}
			commandPolygon(g, cb, cc);
			pgxpVertices(p, cb, addr, vl, cc, true);
			queueJob(p, JOB_QUAD, cb, vl, cc);
			continue;
		}
		case CMD_PLINE: {
			if (g->drawTime < 0) return;
			uint32_t cc = g->inCommandCode;
			int vl = 1 + ((cc & 0x10) ? 1 : 0);
			if ((fifoPeek(g) & 0xF000F000) == 0x50005000) {
				fifoPop(g);
				g->inCommand = CMD_NONE;
				queueJob(p, JOB_POLYLINE_END, NULL, 0, 0);
				continue;
			}
			if (g->fifoCount < vl) return;
			uint32_t cb[2];
			for (int i = 0; i < vl; i++) cb[i] = fifoPop(g);
			commandLine(g, cb, cc);
			queueJob(p, JOB_POLYLINE, cb, vl, cc);
			continue;
		}
		}
		uint32_t cc = fifoPeek(g) >> 24;
		int len, fifoLen;
		bool ss;
		commandInfo(cc, &len, &fifoLen, &ss);
		if (g->drawTime < 0 && !ss) return;
		if (g->fifoCount < len) return;
		uint32_t cb[16], addr[16];
		for (int i = 0; i < len; i++) {
			addr[i] = g->fifoAddr[g->fifoRead];
			cb[i] = fifoPop(g);
		}
		if (!ss) g->drawTime -= 2;
		execute(p, cb, addr, len, cc);
	}
}

// GP0 words go through the FIFO; a word that finds it full is lost (Mednafen's WriteCB).
void gpuGp0(struct Psx* p, uint32_t word) {
	struct Gpu* g = &p->gpu;
	if (g->fifoCount >= 16) {
		int len, fifoLen;
		bool ss;
		commandInfo(fifoPeek(g) >> 24, &len, &fifoLen, &ss);
		if (g->inCommand != CMD_NONE || g->fifoCount - 16 >= fifoLen) {
			return;
		}
	}
	g->fifo[(g->fifoRead + g->fifoCount) & 31] = word;
	g->fifoAddr[(g->fifoRead + g->fifoCount) & 31] = p->gp0Address;
	g->fifoCount++;
	processFifo(p);
}

// Without the pixels (another thread draws): k words of a VRAM write, of the most it has left.
static uint32_t vramSkip(struct Gpu* g, uint32_t k) {
	uint32_t total = g->rwW * g->rwH, pos = (g->rwCurY - g->rwY) * g->rwW + (g->rwCurX - g->rwX);
	uint32_t left = (total - pos + 1) / 2;
	if (k >= left) {
		g->rwCurX = g->rwX;
		g->rwCurY = g->rwY + g->rwH;
		g->inCommand = CMD_NONE;
		return left;
	}
	pos += 2 * k;
	g->rwCurX = g->rwX + pos % g->rwW;
	g->rwCurY = g->rwY + pos / g->rwW;
	return k;
}

// queueJob's VRAM writes, n words at once.
static void queueWrites(struct Psx* p, const uint32_t* w, uint32_t n) {
	for (uint32_t i = 0; p->gpuGl && i < n; i++) glJob(p, JOB_VRAM_WRITE, &w[i], 1, 0);
	struct GpuThread* t = p->gpuThread;
	while (t && n) {
		uint32_t m = 16 - (uint32_t) t->writeCount;
		if (m > n) m = n;
		memcpy(&t->writes[t->writeCount], w, m * 4);
		t->writeCount += (int) m;
		w += m;
		n -= m;
		if (t->writeCount == 16) flushWrites(p);
	}
}

// A DMA list node's words for GP0: what gpuGp0 does with each, the commands taken straight from the
// node while the FIFO is empty (either way each runs as its last word arrives). The Fast mode runs
// them without waiting for drawing time; the list waits for it before its next node instead.
void gpuGp0Words(struct Psx* p, const uint32_t* w, uint32_t n) {
	struct Gpu* g = &p->gpu;
	bool wait = p->mode != MODE_FAST;
	uint32_t i = 0, base = p->gp0Address, addr[16];
	while (i < n && !g->fifoCount) {
		if (g->inCommand == CMD_FBWRITE && !g->drawPixels) {
			uint32_t k = vramSkip(g, n - i);
			queueWrites(p, &w[i], k);
			i += k;
			continue;
		}
		if (g->inCommand == CMD_FBWRITE) {
			vramWrite(g, w[i], true);
			queueJob(p, JOB_VRAM_WRITE, &w[i], 1, 0);
			i++;
			continue;
		}
		if (g->inCommand == CMD_QUAD) {
			uint32_t cc = g->inCommandCode;
			uint32_t vl = 1 + ((cc & 4) ? 1 : 0) + ((cc & 0x10) ? 1 : 0);
			if ((wait && g->drawTime < 0) || vl > n - i) break;
			commandPolygon(g, w + i, cc);
			for (uint32_t k = 0; k < vl; k++) addr[k] = base == ~0u ? ~0u : base + (i + k) * 4;
			pgxpVertices(p, w + i, addr, (int) vl, cc, true);
			queueJob(p, JOB_QUAD, w + i, (int) vl, cc);
			i += vl;
			continue;
		}
		if (g->inCommand != CMD_NONE) break;
		uint32_t cc = w[i] >> 24;
		int len, fifoLen;
		bool ss;
		commandInfo(cc, &len, &fifoLen, &ss);
		if ((wait && g->drawTime < 0 && !ss) || (uint32_t) len > n - i) break;
		if (!ss) g->drawTime -= 2;
		for (int k = 0; k < len && k < 16; k++) addr[k] = base == ~0u ? ~0u : base + (i + (uint32_t) k) * 4;
		execute(p, w + i, addr, len, cc);
		i += (uint32_t) len;
	}
	for (; i < n; i++) {
		p->gp0Address = base == ~0u ? ~0u : base + i * 4;
		gpuGp0(p, w[i]);
	}
	p->gp0Address = base;
}

static bool fifoReady(struct Gpu* g) {
	if (g->inCommand & (CMD_PLINE | CMD_QUAD)) return false;
	if (g->fifoCount == 0) return true;
	if (g->inCommand & (CMD_FBREAD | CMD_FBWRITE)) return false;
	uint32_t cc = fifoPeek(g) >> 24;
	// An idle GPU accepts the words of a rectangle, a copy or a transfer as they come (psxtest_gpu)
	if (g->drawTime >= 0 && cc >= 0x60 && cc < 0xE0) return true;
	int len, fifoLen;
	bool ss;
	commandInfo(cc, &len, &fifoLen, &ss);
	return g->fifoCount < fifoLen;
}

bool gpuDmaCanWrite(struct Psx* p) {
	return fifoReady(&p->gpu);
}

static void softResetGpu(struct Gpu* g) {
	g->irq = false;
	invalidateCache(g);
	g->dmaControl = 0;
	if (g->drawTime < 0) g->drawTime = 0;
	g->fifoCount = g->fifoRead = 0;
	g->readBufferEx = 0;
	g->inCommand = CMD_NONE;
	g->displayOff = true;
	g->displayX = g->displayY = 0;
	g->displayMode = 0;
	g->hStart = 0x200;
	g->hEnd = 0xC00;
	g->vStart = 0x10;
	g->vEnd = 0x100;
	g->texPageX = g->texPageY = 0;
	g->spriteFlip = 0;
	g->abr = g->texMode = 0;
	g->dither = g->drawDisplayed = false;
	g->tww = g->twh = g->twx = g->twy = 0;
	recalcWindow(g);
	g->clipX0 = g->clipY0 = g->clipX1 = g->clipY1 = 0;
	g->offX = g->offY = 0;
	g->maskSet = g->maskEval = 0;
	g->texDisable = g->texDisableAllowChange = false;
}

static void softReset(struct Psx* p) {
	softResetGpu(&p->gpu);
	uint32_t v = 0;
	queueJob(p, JOB_GP1, &v, 1, 0x00);
}

static void runJob(struct GpuThread* t, int id, const struct GpuJob* j);

static void drawLoop(struct GpuThread* t, int id) {
	_Atomic unsigned* mine = &t->drawer[id].head;
	_Atomic unsigned* progress = &t->drawer[id].progress;
	atomic_bool* sleeping = &t->drawer[id].sleeping;
	for (;;) {
		// (sitting out, Auto, until the emulation lets it in again)
		if (id >= atomic_load(&t->active)) {
			pthread_mutex_lock(&t->lock);
			while (id >= atomic_load(&t->active) && !atomic_load(&t->quit)) pthread_cond_wait(&t->work, &t->lock);
			pthread_mutex_unlock(&t->lock);
			if (atomic_load(&t->quit)) break;
			continue;
		}
		unsigned head = atomic_load(mine), tail = atomic_load(&t->tail);
		for (int spin = 0; spin < 2000 && head == tail; spin++) tail = atomic_load(&t->tail);
		if (head == tail) {
			pthread_mutex_lock(&t->lock);
			atomic_store(sleeping, true);
			while (atomic_load(&t->tail) == head && !atomic_load(&t->quit)) pthread_cond_wait(&t->work, &t->lock);
			atomic_store(sleeping, false);
			pthread_mutex_unlock(&t->lock);
			if (atomic_load(&t->tail) == head) break;
			continue;
		}
		if (id >= atomic_load(&t->active)) continue;
		for (unsigned i = head; i != tail; i++) {
			const struct GpuJob* j = &t->jobs[i % JOBS];
			uint32_t done = t->g.hires ? j->after + 1 : i;
			for (int k = 0; k < t->drawers; k++) {
				int spins = 0;
				while (k != id && (int) (atomic_load(&t->drawer[k].progress) - done) < 0) {
					if (atomic_load(&t->drawer[k].sleeping)) wake(t);
					relaxFor(&spins);
				}
			}
			runJob(t, id, j);
			if (t->drawers > 1 || t->g.hires) {
				atomic_store(progress, i + 1);
				if (atomic_load(&t->syncing) && (int) (i + 1 - atomic_load(&t->syncMark)) >= 0) {
					pthread_mutex_lock(&t->lock);
					pthread_cond_broadcast(&t->done);
					pthread_mutex_unlock(&t->lock);
				}
			}
		}
		atomic_store(mine, tail);
		if (atomic_load(&t->syncing)) {
			pthread_mutex_lock(&t->lock);
			pthread_cond_broadcast(&t->done);
			pthread_mutex_unlock(&t->lock);
		}
	}
}

static void* drawThread(void* arg) {
	struct Drawer* d = arg;
	drawLoop(d->t, d->id);
	return NULL;
}

// A GPU that only takes drawing's time (the drawing thread's partner) keeps the CLUT's and texture
// cache's tags alone (updateClut and texel without draw): it gets their contents from the one that draws.
static void takeCaches(struct Gpu* to, const struct Gpu* from) {
	memcpy(to->clut, from->clut, sizeof to->clut);
	for (int i = 0; i < 256; i++) memcpy(to->texCache[i].data, from->texCache[i].data, sizeof to->texCache[i].data);
}

void gpuFree(struct Psx* p) {
	struct GpuThread* t = p->gpuThread;
	if (!t) return;
	gpuSync(p);
	pthread_mutex_lock(&t->lock);
	atomic_store(&t->quit, true);
	pthread_cond_broadcast(&t->work);
	pthread_mutex_unlock(&t->lock);
	for (int i = 0; i < t->made; i++) pthread_join(t->drawer[i].thread, NULL);
	for (int i = 0; i < t->made - 1; i++) free(t->others[i]);
	memcpy(p->gpu.vramStore, t->g.vram, sizeof p->gpu.vramStore);
	takeCaches(&p->gpu, &t->g);
	pthread_mutex_destroy(&t->lock);
	pthread_cond_destroy(&t->work);
	pthread_cond_destroy(&t->done);
	free(t->hires);
	free(t->hiresFrame[0]);
	free(t->hiresFrame[1]);
	free(t->lateFrame);
	free(t);
	p->gpuThread = NULL;
	p->gpu.drawPixels = true;
}

static void hiresFromNative(struct Gpu* g);

// The drawing thread, unless PSX_GPU_THREAD=0, starting from the GPU as it is.
static void startDrawThread(struct Psx* p) {
	const char* env = getenv("PSX_GPU_THREAD");
	if (!p->gpuThread && (!env || strcmp(env, "0"))) {
		void* m;
		struct GpuThread* t = posix_memalign(&m, _Alignof(struct GpuThread), sizeof *t) ? NULL : memset(m, 0, sizeof *t);
		if (t) {
			pthread_mutex_init(&t->lock, NULL);
			pthread_cond_init(&t->work, NULL);
			pthread_cond_init(&t->done, NULL);
			t->drawer[0] = (struct Drawer) { .t = t, .id = 0 };
			atomic_store(&t->active, DRAWERS);
			if (pthread_create(&t->drawer[0].thread, NULL, drawThread, &t->drawer[0]) == 0) {
				p->gpuThread = t;
				t->drawers = t->made = 1;
				// Upscaled, a drawing thread a core but one (PSX_GPU_DRAWERS), else two with PSX_GPU_WORKERS=2
				// (or with 0, Auto, two, the second sitting out at first)
				t->autoDrawers = p->gpu.roughTime && p->gpuWorkers == 0 && p->softScale <= 1 && usableCores() >= 3;
				int want = p->gpu.roughTime && (p->gpuWorkers == 2 || t->autoDrawers) ? 2 : 1;
				if (p->softScale > 1) {
					long cores = sysconf(_SC_NPROCESSORS_ONLN);
					want = getenv("PSX_GPU_DRAWERS") ? atoi(getenv("PSX_GPU_DRAWERS")) : cores > 1 ? (int) cores - 1 : 1;
					if (want < 1) want = 1;
					if (want > DRAWERS) want = DRAWERS;
				}
				while (t->drawers < want) {
					int i = t->drawers;
					t->others[i - 1] = calloc(1, sizeof *t->others[i - 1]);
					t->drawer[i] = (struct Drawer) { .t = t, .id = i };
					if (!t->others[i - 1] || pthread_create(&t->drawer[i].thread, NULL, drawThread, &t->drawer[i]) != 0) {
						free(t->others[i - 1]);
						break;
					}
					t->drawers = ++t->made;
				}
				if (t->made < 2) t->autoDrawers = false;
				if (t->autoDrawers) {
					t->drawers = 1;
					t->tryGap = 4;
				}
				atomic_store(&t->active, t->drawers);
			} else {
				pthread_mutex_destroy(&t->lock);
				pthread_cond_destroy(&t->work);
				pthread_cond_destroy(&t->done);
				free(t);
			}
		}
	}
	struct GpuThread* t = p->gpuThread;
	p->gpu.drawPixels = !t;
	if (t) {
		gpuSync(p);
		t->g = p->gpu;
		t->g.vram = t->g.vramStore;
		t->g.drawPixels = true;
		t->frame = p->gpu.frame;
		t->forget = true;
		int s = p->softScale;
		if (s > 1 && s <= 4) {
			if (!t->hires) t->hires = malloc((size_t) 1024 * 512 * s * s * sizeof *t->hires);
			if (!t->hiresFrame[0]) t->hiresFrame[0] = calloc((size_t) FB_WIDTH * 576 * s * s, sizeof *t->hiresFrame[0]);
			t->lateBuffer = 0;
			t->lateReady = false;
			if (t->hires && t->hiresFrame[0]) {
				t->g.hires = t->hires;
				t->g.hiresScale = s;
				t->g.hiresParts = t->drawers;
				hiresFromNative(&t->g);
			}
		}
		// The others: every other line, or (upscaled) their share of the high-resolution VRAM only
		if (t->drawers == 2 && !t->g.hires) t->g.drawParity = 0;
		for (int b = 0; b < 256; b++) t->lastRead[b] = t->lastWrite[b] = t->lastCross[b] = t->queued - JOBS;
		for (int i = 1; i < t->drawers; i++) {
			struct Gpu* o = t->others[i - 1];
			*o = t->g;
			if (o->hires) {
				o->hiresPart = i;
			} else {
				o->drawParity = 1;
			}
		}
	}
}

void gpuReset(struct Psx* p) {
	struct Gpu* g = &p->gpu;
	ditherRowsMake();
	for (int y = 0; y < 4; y++) {
		for (int x = 0; x < 4; x++) {
			for (int v = 0; v < 512; v++) {
				int value = (v + ditherTable[y][x]) >> 3;
				g->ditherLut[y][x][v] = value < 0 ? 0 : value > 0x1F ? 0x1F : value;
			}
		}
	}
	g->clockRatio = p->pal ? 102948 : 103896;
	g->vram = g->vramStore;
	g->drawParity = -1;
	memset(g->vram, 0, sizeof g->vramStore);
	memset(g->clut, 0, sizeof g->clut);
	g->clutTag = ~0u;
	memset(g->texCache, 0xFF, sizeof g->texCache);
	g->readBuffer = g->readBufferEx = 0;
	g->rwX = g->rwY = g->rwW = g->rwH = g->rwCurX = g->rwCurY = 0;
	g->curYOffset = g->curLineY = 0;
	g->inVblank = true;
	g->linesPerField = 263;
	g->scanline = 0;
	g->field = g->fieldReadout = false;
	g->phaseChange = false;
	g->dotCounter = 0;
	g->clockCounter = 0;
	g->lineCounter = 3412 - 200;
	g->linePhase = 0;
	g->drawTime = 0;
	g->last = p->cycles;
	g->skip = false;
	softReset(p);
	g->hStart = g->hEnd = g->vStart = g->vEnd = 0;
	timersVblank(p, true);
	g->frameW = 320;
	g->frameH = 240;
	g->roughTime = p->mode != MODE_EXACT;
	startDrawThread(p);
}

void gpuWrite(struct Psx* p, uint32_t address, uint32_t v) {
	struct Gpu* g = &p->gpu;
	gpuRun(p);
	if (!(address & 4)) {
		gpuGp0(p, v);
		return;
	}
	uint32_t command = v >> 24;
	v &= 0xFFFFFF;
	g->nextAt = 0;
	switch (command) {
	case 0x00: softReset(p); break;
	case 0x01:
		if (g->drawTime < 0) g->drawTime = 0;
		g->fifoCount = g->fifoRead = 0;
		g->inCommand = CMD_NONE;
		queueJob(p, JOB_GP1, &v, 1, command);
		break;
	case 0x02: g->irq = false; break;
	case 0x03: g->displayOff = v & 1; break;
	case 0x04: g->dmaControl = v & 3; break;
	case 0x05:
		if (p->frameSkip && ((v & 0x3FE) != g->displayX || ((v >> 10) & 0x1FF) != g->displayY)) decideSkip(p);
		g->displayX = v & 0x3FE;
		g->displayY = (v >> 10) & 0x1FF;
		break;
	case 0x06:
		g->hStart = v & 0xFFF;
		g->hEnd = (v >> 12) & 0xFFF;
		break;
	case 0x07:
		g->vStart = v & 0x3FF;
		g->vEnd = (v >> 10) & 0x3FF;
		// A PAL game's lines centred in an NTSC field, ending before its last line
		if (g->forceNtsc && g->vEnd > 256) {
			int32_t height = (int32_t) g->vEnd - (int32_t) g->vStart;
			if (height > 250) height = 250;
			g->vStart = (uint32_t) (136 - height / 2);
			g->vEnd = g->vStart + (uint32_t) height;
		}
		break;
	case 0x08: g->displayMode = v & (g->forceNtsc ? 0xF7 : 0xFF); break;
	case 0x09:
		g->texDisableAllowChange = v & 1;
		queueJob(p, JOB_GP1, &v, 1, command);
		break;
	case 0x10:
		switch (v & 0xF) {
		case 2:
			g->readBufferEx = (g->readBufferEx & 0xFFF00000) | g->tww | g->twh << 5 | g->twx << 10 | g->twy << 15;
			g->readBuffer = g->readBufferEx;
			break;
		case 3:
			g->readBufferEx = (g->readBufferEx & 0xFFF00000) | (uint32_t) g->clipY0 << 10 | (uint32_t) g->clipX0;
			g->readBuffer = g->readBufferEx;
			break;
		case 4:
			g->readBufferEx = (g->readBufferEx & 0xFFF00000) | (uint32_t) g->clipY1 << 10 | (uint32_t) g->clipX1;
			g->readBuffer = g->readBufferEx;
			break;
		case 5:
			g->readBufferEx = (g->readBufferEx & 0xFFC00000) | ((uint32_t) g->offX & 2047) | ((uint32_t) g->offY & 2047) << 11;
			g->readBuffer = g->readBufferEx;
			break;
		case 7: g->readBuffer = g->readBufferEx = 2; break;
		case 8: g->readBuffer = g->readBufferEx = 0; break;
		}
		break;
	}
}

static uint32_t readData(struct Psx* p) {
	struct Gpu* g = &p->gpu;
	if (g->inCommand == CMD_FBREAD) {
		const uint16_t* vram = vramForRead(p);
		g->readBufferEx = 0;
		for (int i = 0; i < 2; i++) {
			g->readBufferEx |= (uint32_t) vram[(g->rwCurY & 511) * 1024 + (g->rwCurX & 1023)] << (i * 16);
			g->rwCurX++;
			if (g->rwCurX == g->rwX + g->rwW) {
				if (g->rwCurY + 1 == g->rwY + g->rwH) {
					g->inCommand = CMD_NONE;
				} else {
					g->rwCurY++;
					g->rwCurX = g->rwX;
				}
			}
		}
		return g->readBufferEx;
	}
	return g->readBuffer;
}

// The Fast mode: a read of GPUSTAT (which 0, the GPU idle) or of timer 1 counting lines (1) by an
// instruction that read it shortly before with every register the same and no event between is a
// loop waiting (perhaps through two or more calls): it sees nothing change before the next line edge
// or event, so the time goes on to just before it. Only one instruction a loop skips at: a read
// right after it (which hardware would see the same) doesn't.
void gpuPollSkip(struct Psx* p, int which) {
	struct Gpu* g = &p->gpu;
	// (the address, time and events rule most reads out before the registers are compared)
	bool loop = false;
	for (int i = 0; i < 4 && !loop; i++) {
		const struct Poll* o = &p->poll[which][i];
		loop = o->pc == p->cpu.pc && p->cycles - o->at < 1024 && o->events == p->eventCount &&
		       !memcmp(o->regs, p->cpu.r, sizeof o->regs);
	}
	if (loop && p->cycles - p->skipAt < 1024 && p->cpu.pc != p->skipPc) loop = false;
	if (loop && (which || (g->drawTime >= 256 && !g->fifoCount && g->inCommand == CMD_NONE)) && !(p->timer[0].mode & 0x100)) {
		int64_t to = g->edgeAt < p->nextEvent ? g->edgeAt : p->nextEvent - 1;
		if (to > p->cycles) {
			p->cycles = to;
			p->skipPc = p->cpu.pc;
			p->skipAt = to;
		}
	}
	struct Poll* n = &p->poll[which][p->pollNext[which]++ & 3];
	n->pc = p->cpu.pc;
	n->events = p->eventCount;
	n->at = p->cycles;
	n->hash = 0;
	memcpy(n->regs, p->cpu.r, sizeof n->regs);
}

uint32_t gpuRead(struct Psx* p, uint32_t address) {
	struct Gpu* g = &p->gpu;
	if (!(address & 4)) {
		gpuRun(p);
		return readData(p);
	}
	if (p->mode == MODE_FAST) gpuPollSkip(p, 0);
	gpuPoll(p);
	uint32_t v = (((g->displayMode << 1) & 0x7F) | ((g->displayMode >> 6) & 1)) << 16;
	v |= (g->displayMode & 0x80) << 7;
	v |= g->dmaControl << 29;
	v |= (g->curLineY & 1) << 31;
	v |= (uint32_t) !g->field << 13;
	v |= (uint32_t) g->irq << 24;
	v |= (uint32_t) g->displayOff << 23;
	if (g->inCommand == CMD_NONE && g->drawTime >= 0 && g->fifoCount == 0) v |= 1 << 26;
	if (g->inCommand == CMD_FBREAD) v |= 1 << 27;
	v |= (uint32_t) fifoReady(g) << 28;
	// The DMA request bit depends on the direction: off, FIFO not full, ready for a block (bit 28), or
	// VRAM ready to read (bit 27)
	switch (g->dmaControl) {
	case 1: v |= (uint32_t) (g->fifoCount < 16) << 25; break;
	case 2: v |= (v >> 3) & (1 << 25); break;
	case 3: v |= (v >> 2) & (1 << 25); break;
	}
	v |= g->texPageX >> 6;
	v |= g->texPageY >> 4;
	v |= g->abr << 5;
	v |= g->texMode << 7;
	v |= (uint32_t) g->dither << 9;
	v |= (uint32_t) g->drawDisplayed << 10;
	if (g->maskSet) v |= 1 << 11;
	if (g->maskEval) v |= 1 << 12;
	v |= (uint32_t) g->texDisable << 15;
	return v;
}

// 15-bit pixels to the frame's.
static void outputPixels(uint32_t* restrict dest, const uint16_t* restrict src, int32_t n) {
	for (int32_t x = 0; x < n; x++) {
		uint32_t v = src[x];
		dest[x] = (v & 0x1F) << 19 | (v & 0x3E0) << 6 | (v & 0x7C00) >> 7;
	}
}

// 15-bit pixels to RGB565 (green's 5 bits widened to 6).
static void outputPixels565(uint16_t* restrict dest, const uint16_t* restrict src, int32_t n) {
	for (int32_t x = 0; x < n; x++) {
		uint32_t v = src[x], green = v >> 5 & 0x1F;
		dest[x] = (uint16_t) ((v & 0x1F) << 11 | green << 6 | (green >> 4) << 5 | (v >> 10 & 0x1F));
	}
}

// A line of the picture from VRAM's line src, as RGB565.
static void linePixels565(uint16_t* dest, const uint16_t* src, int32_t xs, int32_t xe, int32_t dmw, int32_t fbx, bool mode24) {
	for (int32_t x = 0; x < xs; x++) dest[x] = 0;
	if (mode24) {
		// (fbx is the byte the pixel starts at: its three bytes are red, green and blue)
		const uint8_t* b = (const uint8_t*) src;
		for (int32_t x = xs; x < xe; x++) {
			dest[x] = (uint16_t) ((b[fbx] & 0xF8) << 8 | (b[fbx + 1] & 0xFC) << 3 | b[fbx + 2] >> 3);
			fbx = (fbx + 3) & 0x7FF;
		}
	} else if ((fbx >> 1) + (xe - xs) <= 1024) {
		outputPixels565(dest + xs, src + (fbx >> 1), xe - xs);
	} else {
		for (int32_t x = xs; x < xe; x++) {
			outputPixels565(dest + x, src + (fbx >> 1), 1);
			fbx = (fbx + 2) & 0x7FF;
		}
	}
	for (int32_t x = xe; x < dmw; x++) dest[x] = 0;
}

// A line of the picture from VRAM's line src.
static void linePixels(uint32_t* dest, const uint16_t* src, int32_t xs, int32_t xe, int32_t dmw, int32_t fbx, bool mode24) {
	for (int32_t x = 0; x < xs; x++) dest[x] = 0;
	if (mode24) {
		const uint8_t* b = (const uint8_t*) src;
		for (int32_t x = xs; x < xe; x++) {
			dest[x] = (uint32_t) b[fbx] << 16 | (uint32_t) b[fbx + 1] << 8 | b[fbx + 2];
			fbx = (fbx + 3) & 0x7FF;
		}
	} else if ((fbx >> 1) + (xe - xs) <= 1024) {
		outputPixels(dest + xs, src + (fbx >> 1), xe - xs);
	} else {
		for (int32_t x = xs; x < xe; x++) {
			uint32_t s = src[fbx >> 1];
			dest[x] = (s & 0x1F) << 19 | (s & 0x3E0) << 6 | (s & 0x7C00) >> 7;
			fbx = (fbx + 2) & 0x7FF;
		}
	}
	for (int32_t x = xe; x < dmw; x++) dest[x] = 0;
}

// Whether the picture's row still has the line: its VRAM row unwritten since this row read it last,
// with the same job. Otherwise the line is drawn anew.
static bool lineKept(struct GpuThread* t, uint32_t row, const uint32_t* w) {
	uint32_t y = w[1] & 511;
	if (t->forget) {
		memset(t->reader, 0xFF, sizeof t->reader);
		memset(t->lineWords, 0xFF, sizeof t->lineWords);
		t->forget = false;
	}
	if (row >= LINES) return false;
	if (!(t->dirty[y >> 6] >> (y & 63) & 1) && t->reader[y] == row && !memcmp(t->lineWords[row], w, sizeof t->lineWords[row])) return true;
	t->dirty[y >> 6] &= ~(1ull << (y & 63));
	t->marked = 0;
	t->reader[y] = (uint16_t) row;
	memcpy(t->lineWords[row], w, sizeof t->lineWords[row]);
	t->pictureChanged = true;
	return false;
}

static void outputLine(struct Psx* p) {
	struct Gpu* g = &p->gpu;
	uint32_t dmc = (g->displayMode & 0x40) ? 4 : (g->displayMode & 3);
	int32_t dmw = HVIS_MAX / dotRatios[dmc], dmpa = HVIS_OFFS / dotRatios[dmc];
	unsigned first = p->pal ? 20 : 16, count = p->pal ? 288 : 240;
	if (g->scanline < first || g->scanline >= first + count || g->skip) return;
	// (the Fast mode shows 240-line interlace as its 240 lines: both fields read the same VRAM rows)
	bool interlace = (g->displayMode & 0x20) && !(p->mode == MODE_FAST && !(g->displayMode & 4));
	int32_t line = ((g->scanline - first) << interlace) + (interlace && g->field);
	uint32_t offset = (uint32_t) (line * FB_WIDTH + (DRXBO - dmpa));
	int32_t fbx = g->displayX * 2, xs = g->hStart, xe = g->hEnd;
	if (xe < xs) xe = xs;
	uint32_t hmc = p->pal ? 560 : 520;
	xs = xs / dotRatios[dmc] - hmc / dotRatios[dmc] + 7;
	xe = xe / dotRatios[dmc] - hmc / dotRatios[dmc] + 7;
	if (xs < 0) {
		fbx -= xs * ((g->displayMode & 0x10) ? 3 : 2);
		fbx &= 0x7FF;
		xs = 0;
	}
	if (xe > dmw) xe = dmw;
	if (g->inVblank || g->displayOff) xs = xe = 0;
	g->lineWidth[line] = g->lineWidth[line ^ (interlace && g->progressive)] = dmw - dmpa * 2;
	bool mode24 = g->displayMode & 0x10;
	// The GL renderer's picture is the one shown: the software one isn't made, unless asked for. Made
	// progressive, 480i shows the other field's line too. Exact keeps hardware field
	// writes, so duplicate the current field instead of weaving in stale VRAM rows.
	for (int other = 0; other <= (interlace && g->progressive); other++) {
		uint32_t at = other ? (uint32_t) ((line ^ 1) * FB_WIDTH + (DRXBO - dmpa)) : offset;
		uint32_t y = other && p->mode != MODE_EXACT ? (g->curLineY - g->fieldReadout + !g->fieldReadout) & 0x1FF : g->curLineY;
		struct GpuThread* t = p->gpuThread;
		if (p->pictureOff || (p->gpuGl && (!p->softPicture || p->gpuOnly))) {
			if (t) {
				t->forget = true;
				t->lateReady = false;
			}
		} else if (t) {
			uint32_t w[7] = { at, y, (uint32_t) xs, (uint32_t) xe, (uint32_t) dmw, (uint32_t) fbx, mode24 | p->picture565 << 1 | t->lateBuffer << 2 };
			// (a frame late, each line drawn: the other picture doesn't have it)
			if ((p->pictureLate && t->g.hires) || (p->pictureLateAll && t->lateFrame) || !lineKept(t, at / FB_WIDTH, w)) queueJob(p, JOB_LINE, w, 7, 0);
		} else if (p->picture565) {
			linePixels565((uint16_t*) g->frame + at, &g->vram[y * 1024], xs, xe, dmw, fbx, mode24);
		} else {
			linePixels(g->frame + at, &g->vram[y * 1024], xs, xe, dmw, fbx, mode24);
		}
	}
	g->frameX = DRXBO;
	g->frameW = dmw - dmpa * 2;
	g->frameH = count << interlace;
}

// Whether a timer's IRQ depends on each line's edges (timer 0 or 1 clocked or gated by them).
static bool linesWatched(struct Psx* p) {
	for (int i = 0; i < 2; i++) {
		uint32_t mode = p->timer[i].mode;
		if ((mode & 0x30) && (mode & 0x101)) return true;
	}
	return false;
}

static __attribute__((noinline)) void runLines(struct Psx* p, int64_t sys);

static bool betweenEdges(struct Psx* p) {
	const struct Gpu* g = &p->gpu;
	return p->cycles < g->edgeAt && g->nextAt && !g->fifoCount && !(g->inCommand & (CMD_QUAD | CMD_PLINE)) &&
	       !(p->timer[0].mode & 0x100);
}

void gpuRun(struct Psx* p) {
	struct Gpu* g = &p->gpu;
	int64_t sys = p->cycles - g->last;
	if (sys <= 0) {
		return;
	}
	g->last = p->cycles;
	g->drawTime += (int32_t) (sys > 1000000 ? 1000000 : sys) << 1;
	if (g->drawTime > 256) g->drawTime = 256;
	// Before the next line edge, with nothing waiting in the FIFO and timer 0 not counting dots, only
	// the clocks move on, and the cycle to run at is the one asked for last time
	if (betweenEdges(p)) {
		g->clockCounter += (uint64_t) sys * g->clockRatio;
		int32_t clocks = (int32_t) (g->clockCounter >> 16);
		g->clockCounter -= (uint64_t) clocks << 16;
		g->lineCounter -= clocks;
		g->dotCounter += clocks;
		g->dotCounter -= g->dotCounter / dotRatios[g->displayMode & 3] * dotRatios[g->displayMode & 3];
		g->edgeClock = (int64_t) g->clockCounter;
		g->edgeLine = g->lineCounter;
		psxSchedule(p, g->nextAt);
		return;
	}
	runLines(p, sys);
}

// A register read between line edges with the drawing time full: the next gpuRun counts the time
// since the last one in one step, as it would have in several
void gpuPoll(struct Psx* p) {
	if (p->gpu.drawTime >= 256 && betweenEdges(p)) {
		psxSchedule(p, p->gpu.nextAt);
		return;
	}
	gpuRun(p);
}

static void runLines(struct Psx* p, int64_t sys) {
	struct Gpu* g = &p->gpu;
	processFifo(p);
	g->clockCounter += (uint64_t) sys * g->clockRatio;
	int32_t clocks = (int32_t) (g->clockCounter >> 16);
	g->clockCounter -= (uint64_t) clocks << 16;
	bool edge = (int64_t) g->clockCounter != g->edgeClock + (int64_t) sys * g->clockRatio - ((int64_t) clocks << 16) ||
	            g->lineCounter != g->edgeLine || g->clockRatio != g->edgeRatio;
	while (clocks > 0) {
		int32_t chunk = clocks;
		if ((uint32_t) chunk > g->lineCounter) chunk = g->lineCounter;
		clocks -= chunk;
		g->lineCounter -= chunk;
		g->dotCounter += chunk;
		uint32_t dots = g->dotCounter / dotRatios[g->displayMode & 3];
		g->dotCounter -= dots * dotRatios[g->displayMode & 3];
		timersDots(p, dots);
		if (g->lineCounter) continue;
		edge = true;
		g->linePhase = (g->linePhase + 1) & 1;
		if (g->linePhase) {
			timersHretrace(p, true);
			g->lineCounter = 200;
			timersHblank(p);
			continue;
		}
		timersHretrace(p, false);
		g->lineCounter = g->displayMode & 8 ? 3405 - 200 : 3412 + g->phaseChange - 200;
		g->scanline = (g->scanline + 1) % g->linesPerField;
		// A Justifier aimed at this line: the light pen IRQ when the beam reaches its dot
		if ((int) g->scanline == p->lightpenLine) {
			int64_t start = p->cycles - ((((int64_t) clocks) << 16) + (int64_t) g->clockCounter) / g->clockRatio;
			p->lightpenAt = start + (((int64_t) p->lightpenClocks) << 16) / g->clockRatio;
			if (p->lightpenAt <= p->cycles) p->lightpenAt = p->cycles + 1;
			psxSchedule(p, p->lightpenAt);
		}
		g->phaseChange = !g->phaseChange;
		if (g->scanline == g->linesPerField - 1) {
			g->field = g->displayMode & 0x20 ? !g->field : false;
		}
		if (g->scanline == 0) {
			if (g->displayMode & 0x20) {
				g->skip = false;
				g->linesPerField = (g->displayMode & 8 ? 313 : 263) - g->field;
			} else {
				g->field = false;
				g->linesPerField = g->displayMode & 8 ? 314 : 263;
			}
		}
		if (g->scanline == g->vEnd && !g->inVblank) {
			g->inVblank = true;
			g->curYOffset = 0;
			g->fieldReadout = (g->displayMode & 0x24) == 0x24 ? !g->field : false;
			psxIrq(p, IRQ_VBLANK);
			g->frameDone = true;
		}
		if (g->scanline == g->vStart && g->inVblank) {
			g->inVblank = false;
		}
		timersVblank(p, g->inVblank);
		if ((g->displayMode & 0x24) == 0x24) {
			g->curLineY = (g->displayY + (g->curYOffset << 1) + (g->inVblank ? 0 : g->fieldReadout)) & 0x1FF;
		} else {
			g->curLineY = (g->displayY + g->curYOffset) & 0x1FF;
		}
		outputLine(p);
		if (!g->inVblank) {
			g->curYOffset = (g->curYOffset + 1) & 0x1FF;
		}
	}
	// Mednafen wakes the GPU every 128 cycles at most; that's only needed while commands wait for drawing
	// time or timer 0 counts dots. Otherwise the next line edge is the next thing that happens.
	// Between line edges, the next one stays at the same cycle
	if (edge) {
		g->edgeAt = p->cycles + ((((int64_t) g->lineCounter) << 16) - (int64_t) g->clockCounter + g->clockRatio - 1) / g->clockRatio;
	}
	g->edgeClock = (int64_t) g->clockCounter;
	g->edgeLine = g->lineCounter;
	g->edgeRatio = g->clockRatio;
	int64_t next = g->edgeAt - p->cycles;
	if (p->mode != MODE_EXACT && !linesWatched(p)) {
		// The Fast and Balanced modes wake for the next line where something happens (vblank, the field); the lines
		// before it are caught up then, or when the CPU looks
		int32_t lines = (int32_t) g->linesPerField;
		uint32_t targets[4] = { g->vEnd, g->vStart, 0, p->lightpenLine >= 0 ? (uint32_t) p->lightpenLine : g->vEnd };
		for (int i = 0; i < 4; i++) {
			int32_t d = (int32_t) targets[i] - (int32_t) g->scanline;
			if (d <= 0) d += (int32_t) g->linesPerField;
			if (d > 0 && d < lines) lines = d;
		}
		uint32_t mode = (g->displayMode & 8) | g->clockRatio << 4;
		if (mode != g->lineCyclesMode) {
			g->lineCyclesMode = mode;
			g->lineCycles = ((int64_t) (g->displayMode & 8 ? 3405 : 3413) << 16) / g->clockRatio;
		}
		next += (lines - 1) * g->lineCycles;
	}
	g->nextAt = p->cycles + next;
	if (p->timer[0].mode & 0x100) {
		if (next > 128) next = 128;
	} else if (g->drawTime < 0 && (g->fifoCount || (g->inCommand & (CMD_QUAD | CMD_PLINE)))) {
		int64_t ready = (1 - (int64_t) g->drawTime) / 2;
		if (next > ready) next = ready;
	}
	if (next < 1) next = 1;
	if (p->cycles + next != g->nextAt) g->nextAt = 0;
	psxSchedule(p, p->cycles + next);
}

int gpuPictureScale(struct Psx* p) {
	return p->gpuThread && p->gpuThread->g.hires && !p->gpuGl ? p->gpuThread->g.hiresScale : 1;
}

// A frame late: the last frame's picture once its jobs are done, this frame's lines drawn into the
// other one meanwhile. Coming to it (or after a frame without a picture), this frame's, shown again
// next frame. Which of the two pictures to show.
static int latePicture(struct Psx* p, int* x, int* width, int* height) {
	struct GpuThread* t = p->gpuThread;
	const struct Gpu* g = &p->gpu;
	int shown = t->lateBuffer;
	if (t->lateReady) {
		flushWrites(p);
		passOn(t);
		wake(t);
		waitFor(t, t->lateMark);
		shown ^= 1;
		*x = t->lateX;
		*width = t->lateW;
		*height = t->lateH;
	} else {
		gpuSync(p);
	}
	t->lateMark = t->queued;
	t->lateX = g->frameX;
	t->lateW = g->frameW;
	t->lateH = g->frameH;
	t->lateReady = true;
	t->lateBuffer ^= 1;
	return shown;
}

// Auto: the second drawing thread in (every other line, as the first's partner) or out, with
// everything drawn first.
static void setDrawers(struct Psx* p, int n) {
	struct GpuThread* t = p->gpuThread;
	gpuSync(p);
	if (n == 2) {
		struct Gpu* o = t->others[0];
		*o = t->g;
		t->g.drawParity = 0;
		o->drawParity = 1;
		atomic_store(&t->drawer[1].head, t->queued);
		atomic_store(&t->drawer[1].progress, t->queued);
		atomic_store(&t->drawer[0].progress, t->queued);
	} else {
		t->g.drawParity = -1;
	}
	t->drawers = n;
	atomic_store(&t->active, n);
	pthread_mutex_lock(&t->lock);
	pthread_cond_broadcast(&t->work);
	pthread_mutex_unlock(&t->lock);
}

// The emulation's start of a frame, for Auto's time each frame takes (to its picture).
void gpuFrameStarts(struct Psx* p) {
	struct GpuThread* t = p->gpuThread;
	if (t && t->autoDrawers) t->frameFrom = nowNs();
	// With auto GPU only, check every 120 frames and give up if reading VRAM back took more than 1 ms a
	// frame
	if (p->gpuOnly && p->gpuOnlyAuto && ++p->windowFrames >= 120) {
		bool const often = p->readNs > 120 * 1000000LL;
		p->windowFrames = 0;
		p->readNs = 0;
		if (often) {
			gpuSetGpuOnly(p, false);
			p->gpuOnlyGaveUp = true;
		}
	}
}

// Auto, every 32 pictures: the other number of drawing threads tried for 32 pictures (one to two only
// when the emulation waited for the drawing a tenth of its time), kept if the emulation took a
// twentieth less time a frame with it; tried again after 4, 8, ... up to 64 such stretches. A try
// that makes a picture four times as slow ends there.
static void chooseDrawers(struct Psx* p) {
	struct GpuThread* t = p->gpuThread;
	int64_t const frame = nowNs() - t->frameFrom;
	t->busy += frame;
	bool const hopeless = t->trying && t->before > 0 && frame > 4 * t->before + 4000000;
	if (++t->autoFrames < 32 && !hopeless) return;
	int64_t each = t->busy / t->autoFrames;
	bool waits = t->waited * 10 > t->busy;
	t->autoFrames = 0;
	if (t->trying) {
		t->trying = false;
		if (each * 20 < t->before * 19) {
			t->tryGap = 4;
		} else {
			setDrawers(p, 3 - t->drawers);
			if (t->tryGap < 64) t->tryGap *= 2;
		}
		t->tryIn = t->tryGap;
	} else if (--t->tryIn <= 0 && (t->drawers == 2 || waits)) {
		t->before = each;
		setDrawers(p, 3 - t->drawers);
		t->trying = true;
	}
	t->busy = t->waited = 0;
}

const void* gpuPicture(struct Psx* p, int* width, int* height, int* pitch) {
	struct Gpu* g = &p->gpu;
	struct GpuThread* t = p->gpuThread;
	int s = gpuPictureScale(p);
	// (not for 480i drawn a field at a time: each picture has every other line)
	bool interlace = (g->displayMode & 0x20) && !(p->mode == MODE_FAST && !(g->displayMode & 4)) && !g->progressive;
	if (s > 1 && p->pictureLate && !interlace && !t->hiresFrame[1]) t->hiresFrame[1] = calloc((size_t) FB_WIDTH * 576 * s * s, sizeof *t->hiresFrame[1]);
	if (s > 1) {
		int x = g->frameX, w = g->frameW, h = g->frameH;
		uint32_t* frame;
		if (p->pictureLate && !interlace && t->hiresFrame[1]) {
			frame = t->hiresFrame[latePicture(p, &x, &w, &h)];
		} else {
			if (!pictureLines(p)) gpuSync(p);
			frame = t->hiresFrame[t->lateBuffer];
			if (t->lateReady) t->forget = true;
			t->lateReady = false;
		}
		*width = w * s;
		*height = h * s;
		*pitch = FB_WIDTH * s * (p->picture565 ? 2 : 4);
		if (p->picture565) return (const uint16_t*) frame + x * s;
		return frame + x * s;
	}
	// (not upscaled, a frame late as well, when that's asked for)
	bool late = t && p->pictureLateAll && !interlace && !p->gpuGl;
	if (late && !t->lateFrame) t->lateFrame = calloc(sizeof g->frame / sizeof *g->frame, sizeof *t->lateFrame);
	int x = g->frameX, w = g->frameW, h = g->frameH;
	const uint32_t* frame = g->frame;
	if (late && t->lateFrame) {
		if (latePicture(p, &x, &w, &h)) frame = t->lateFrame;
	} else {
		if (p->gpuGl || !pictureLines(p)) gpuSync(p);
		if (t && t->lateBuffer && t->lateFrame) frame = t->lateFrame;
		if (t && t->lateReady) t->forget = true;
		if (t) t->lateReady = false;
	}
	if (t && t->autoDrawers && !p->gpuGl) chooseDrawers(p);
	*width = w;
	*height = h;
	if (p->picture565) {
		*pitch = FB_WIDTH * 2;
		return (const uint16_t*) frame + x;
	}
	*pitch = FB_WIDTH * 4;
	return frame + x;
}

// Whether a line of the picture was drawn anew since the last time this was asked.
bool gpuPictureChanged(struct Psx* p) {
	struct GpuThread* t = p->gpuThread;
	if (!t || p->gpuGl || (p->pictureLate && t->g.hires) || (p->pictureLateAll && t->lateFrame)) return true;
	bool changed = t->pictureChanged;
	t->pictureChanged = false;
	return changed;
}

// The picture was drawn on: each line is drawn anew.
void gpuPictureForget(struct Psx* p) {
	if (p->gpuThread) p->gpuThread->forget = true;
}

void gpuDisplayArea(struct Psx* p, int* x, int* y, int* width, int* height) {
	const struct Gpu* g = &p->gpu;
	uint32_t dmc = (g->displayMode & 0x40) ? 4 : (g->displayMode & 3);
	int32_t dmpa = HVIS_OFFS / dotRatios[dmc], hmc = p->pal ? 560 : 520, first = p->pal ? 20 : 16;
	bool interlace = (g->displayMode & 0x20) && !(p->mode == MODE_FAST && !(g->displayMode & 4));
	int32_t x0 = (int32_t) g->hStart / dotRatios[dmc] - hmc / dotRatios[dmc] + 7 - dmpa;
	int32_t x1 = (int32_t) g->hEnd / dotRatios[dmc] - hmc / dotRatios[dmc] + 7 - dmpa;
	int32_t y0 = ((int32_t) g->vStart - first) << interlace, y1 = ((int32_t) g->vEnd - first) << interlace;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > g->frameW) x1 = g->frameW;
	if (y1 > g->frameH) y1 = g->frameH;
	if (x1 <= x0 || y1 <= y0) {
		x0 = y0 = 0;
		x1 = g->frameW;
		y1 = g->frameH;
	}
	*x = x0;
	*y = y0;
	*width = x1 - x0;
	*height = y1 - y0;
}

int gpuDisplay(struct Psx* p, uint32_t* out, int* width, int* height) {
	struct Gpu* g = &p->gpu;
	gpuSync(p);
	*width = g->frameW;
	*height = g->frameH;
	for (int y = 0; y < g->frameH; y++) {
		memcpy(out + y * g->frameW, g->frame + y * FB_WIDTH + g->frameX, g->frameW * 4);
	}
	return 0;
}

// A drawing into the high-resolution VRAM, before the native one from the same state: what the
// drawing changes of the GPU's state is put back, and its textures are read without the cache.
static void hiresRun(struct Gpu* g, const struct GpuJob* j) {
	int inCommand = g->inCommand;
	uint32_t code = g->inCommandCode, quadClut = g->quadClut;
	struct GpuVertex quad[3], lineLast = g->lineLast;
	memcpy(quad, g->quad, sizeof quad);
	bool roughTime = g->roughTime, drawPixels = g->drawPixels, progressive = g->progressive;
	g->hiresPass = g->roughTime = g->drawPixels = true;
	// This pass uses the fast timing path, but Exact's displayed field must still
	// be protected in high-resolution VRAM, just as it is in native VRAM.
	if (!roughTime) g->progressive = false;
	if (j->type == JOB_COMMAND) executeDraw(g, j->w, j->cc);
	else if (j->type == JOB_QUAD) commandPolygon(g, j->w, j->cc);
	else commandLine(g, j->w, j->cc);
	g->hiresPass = false;
	g->roughTime = roughTime;
	g->drawPixels = drawPixels;
	g->progressive = progressive;
	g->inCommand = inCommand;
	g->inCommandCode = code;
	g->quadClut = quadClut;
	g->lineLast = lineLast;
	memcpy(g->quad, quad, sizeof quad);
}

// The high-resolution VRAM made from the native one (each pixel a block).
static void hiresFromNative(struct Gpu* g) {
	int32_t s = g->hiresScale;
	for (int32_t y = 0; y < 512 * s; y++) {
		for (int32_t x = 0; x < 1024 * s; x++) HIRES(g, x, y) = g->vram[(y / s) * 1024 + x / s];
	}
}

static void runJob(struct GpuThread* t, int id, const struct GpuJob* j) {
	struct Gpu* g = id ? t->others[id - 1] : &t->g;
	g->displayMode = j->displayMode;
	g->displayY = j->displayY;
	g->fieldReadout = j->fieldReadout;
	const uint32_t* w = j->w;
	if (g->hires && (j->type == JOB_QUAD || j->type == JOB_POLYLINE || (j->type == JOB_COMMAND && (j->cc == 0x02 || (j->cc >= 0x20 && j->cc < 0xA0))))) {
		hiresRun(g, j);
	}
	switch (j->type) {
	case JOB_COMMAND: executeDraw(g, w, j->cc); break;
	case JOB_QUAD: commandPolygon(g, w, j->cc); break;
	case JOB_POLYLINE: commandLine(g, w, j->cc); break;
	case JOB_POLYLINE_END: g->inCommand = CMD_NONE; break;
	case JOB_VRAM_WRITE:
		vramWriteWords(g, w, j->len, id == 0 || g->hires);
		break;
	case JOB_LINE: {
		// (upscaled with more drawing threads, each makes the lines of its rows)
		if (g->hires && t->drawers > 1) {
			if (hiresMine(g, (int32_t) w[1])) hiresLine(t, w);
			break;
		}
		if (id) break;
		uint8_t free = LINE_FREE, *owner = (uint8_t*) &j->owner;
		if (__atomic_compare_exchange_n(owner, &free, LINE_DRAWING, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			pictureLine(t, w);
			__atomic_store_n(owner, LINE_DONE, __ATOMIC_RELEASE);
		} else {
			int spins = 0;
			while (__atomic_load_n(owner, __ATOMIC_ACQUIRE) != LINE_DONE) relaxFor(&spins);
		}
		break;
	}
	case JOB_GP1:
		if (j->cc == 0x00) softResetGpu(g);
		else if (j->cc == 0x01) g->inCommand = CMD_NONE;
		else g->texDisableAllowChange = w[0] & 1;
		break;
	}
}

static void glUploadAll(struct Glr* glr, void* arg) {
	glrUpload(glr, arg, 0, 0, 1024, 512, false);
}

#define GPU_STATE offsetof(struct Gpu, clut)
#define GPU_STATE_SIZE (offsetof(struct Gpu, ditherLut) - GPU_STATE)

// Puts another GPU that draws for this one (with its own VRAM, drawn lines and renderer) into this one's
// current state. gpuPartner copies the VRAM as well.
static void gpuTakeState(struct Gpu* to, const struct Gpu* from) {
	bool drawPixels = to->drawPixels;
	int8_t drawParity = to->drawParity;
	struct Glr* glr = to->glr;
	memcpy((char*) to + GPU_STATE, (const char*) from + GPU_STATE, GPU_STATE_SIZE);
	to->drawPixels = drawPixels;
	to->drawParity = drawParity;
	to->glr = glr;
}

static void gpuPartner(struct Gpu* to, const struct Gpu* from) {
	gpuTakeState(to, from);
	memcpy(to->vram, from->vram, sizeof to->vramStore);
}

// A vertex a state gave (a quad's first triangle, a polyline's last point): its position within what
// a vertex and the drawing offset add up to, its colour and texel 8 bits each, and PGXP's precise
// position only within a pixel of it, as pgxpVertices keeps one.
static void vertexLoaded(struct GpuVertex* v) {
	STATE_BOOLS(&v->precise, &v->validW);
	v->x = (int32_t) stateClamp(v->x, -2048, 2047);
	v->y = (int32_t) stateClamp(v->y, -2048, 2047);
	v->u &= 0xFF;
	v->v &= 0xFF;
	v->r &= 0xFF;
	v->g &= 0xFF;
	v->b &= 0xFF;
	if (fabsf(v->px - (float) v->x) > 1.0f || fabsf(v->py - (float) v->y) > 1.0f) v->precise = false;
}

// After a state is put back (the CPU's cycle count already checked), before the drawing threads and
// the GL renderer take it: each register to the bits its command keeps (the drawing area bounds every
// pixel drawn, the display's start the rows and columns read out); the FIFO's place and count within
// its 32 words; a command in progress one there is, with its code, and a transfer's rectangle and
// position within VRAM and each other (vramSkip divides by its width). The line timing: the clock
// ratio one of the two, a field's lines as many as a field has (scanline divides by it), the line's
// counters within a line, and the cycles of the next line edge and the next wake no further ahead
// than a field (else the GPU would wait for them however far off). The drawing time within what
// commands can take from it, and the cycle the GPU ran to not after the CPU's and less than 2^30
// cycles before it, so the clocks between stay within 32 bits.
static __attribute__((cold)) void gpuLoaded(struct Psx* p) {
	struct Gpu* g = &p->gpu;
	STATE_BOOLS(&g->dither, &g->drawDisplayed, &g->texDisable, &g->texDisableAllowChange, &g->irq, &g->displayOff,
	            &g->phaseChange, &g->inVblank, &g->field, &g->fieldReadout, &g->skip, &g->frameDone);
	g->dmaControl &= 3;
	g->clipX0 &= 1023;
	g->clipY0 &= 1023;
	g->clipX1 &= 1023;
	g->clipY1 &= 1023;
	g->offX = sx11((uint32_t) g->offX & 2047);
	g->offY = sx11((uint32_t) g->offY & 2047);
	g->maskSet &= 0x8000;
	g->maskEval &= 0x8000;
	g->tww &= 0x1F;
	g->twh &= 0x1F;
	g->twx &= 0x1F;
	g->twy &= 0x1F;
	g->texPageX &= 0x3C0;
	g->texPageY &= 0x100;
	g->spriteFlip &= 0x3000;
	g->abr &= 3;
	g->texMode &= 3;
	recalcWindow(g);
	g->fifoRead &= 31;
	g->fifoCount = (int) stateClamp(g->fifoCount, 0, 32);
	g->inCommandCode &= 0xFF;
	if ((g->inCommand == CMD_QUAD && (g->inCommandCode & 0xE8) != 0x28) || (g->inCommand == CMD_PLINE && (g->inCommandCode & 0xE8) != 0x48) ||
	    (g->inCommand != CMD_NONE && g->inCommand != CMD_FBWRITE && g->inCommand != CMD_FBREAD && g->inCommand != CMD_QUAD && g->inCommand != CMD_PLINE)) {
		g->inCommand = CMD_NONE;
	}
	for (int i = 0; i < 3; i++) vertexLoaded(&g->quad[i]);
	vertexLoaded(&g->lineLast);
	g->quadClut &= 0xFFFF;
	g->rwX &= 0x3FF;
	g->rwY &= 0x3FF;
	if (g->rwW > 0x400) g->rwW = 0x400;
	if (g->rwH > 0x200) g->rwH = 0x200;
	if ((g->inCommand == CMD_FBWRITE || g->inCommand == CMD_FBREAD) &&
	    (!g->rwW || !g->rwH || g->rwCurX - g->rwX >= g->rwW || g->rwCurY - g->rwY >= g->rwH)) {
		g->inCommand = CMD_NONE;
	}
	g->displayX &= 0x3FE;
	g->displayY &= 0x1FF;
	g->hStart &= 0xFFF;
	g->hEnd &= 0xFFF;
	g->displayMode &= 0xFF;
	g->curYOffset &= 0x1FF;
	g->curLineY &= 0x1FF;
	if (g->clockRatio != 102948 && g->clockRatio != 103896) g->clockRatio = p->pal ? 102948 : 103896;
	g->clockCounter &= 0xFFFF;
	g->edgeClock &= 0xFFFF;
	if (g->lineCyclesMode >> 4) {
		g->lineCycles = ((int64_t) (g->lineCyclesMode & 8 ? 3405 : 3413) << 16) / (g->lineCyclesMode >> 4);
	} else {
		g->lineCyclesMode = 0;
		g->lineCycles = 0;
	}
	g->linesPerField = (uint32_t) stateClamp(g->linesPerField, 262, 314);
	g->scanline %= g->linesPerField;
	if (g->dotCounter >= 10) g->dotCounter = 0;
	if (g->lineCounter > 3413) g->lineCounter = 3413;
	g->linePhase &= 1;
	stateCycle(&g->edgeAt, p->cycles, 1 << 22);
	stateCycle(&g->nextAt, p->cycles, 1 << 22);
	g->drawTime = (int32_t) stateClamp(g->drawTime, INT32_MIN / 2, 256);
	g->last = stateClamp(g->last, p->cycles - ((int64_t) 1 << 30), p->cycles);
}

// The GPU and VRAM. Loaded, the drawing thread's and the GL renderer's GPUs start again from them.
void gpuState(struct Psx* p, struct SaveState* s) {
	struct Gpu* g = &p->gpu;
	struct GpuThread* t = p->gpuThread;
	struct GpuGl* gl = p->gpuGl;
	if (gl) {
		glFlushWrites(gl);
		glWait(gl);
	}
	// VRAM is only read back when saving, not when just working out the size
	stateBytes(s, s->load || !s->data ? g->vramStore : (uint16_t*) gpuVram(p), sizeof g->vramStore);
	// (and the palette and texels the drawing thread has: a state loaded hands them back to it)
	if (t && s->data && !s->load) takeCaches(g, &t->g);
	bool drawPixels = g->drawPixels, roughTime = g->roughTime;
	int8_t drawParity = g->drawParity;
	struct Glr* glr = g->glr;
	stateBytes(s, (char*) g + GPU_STATE, GPU_STATE_SIZE);
	if (!s->load || !s->data) return;
	g->vram = g->vramStore;
	g->drawPixels = drawPixels;
	g->roughTime = roughTime;
	g->drawParity = drawParity;
	g->glr = glr;
	p->vramStale = false;
	gpuLoaded(p);
	if (t) {
		gpuSync(p);
		t->forget = true;
		gpuPartner(&t->g, g);
		if (t->g.hires) hiresFromNative(&t->g);
		for (int i = 0; i < t->drawers - 1; i++) gpuPartner(t->others[i], g);
	}
	if (gl) {
		gpuPartner(&gl->g, g);
		gl->uploading = false;
		gl->reload = true;
	}
}
