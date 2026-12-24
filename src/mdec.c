/* arqPSX: Mednafen's mdec.cpp converted to C (plain IDCT, no save states yet). */
/******************************************************************************/
/* Mednafen Sony PS1 Emulation Module                                         */
/******************************************************************************/
/* mdec.cpp:
**  Copyright (C) 2011-2016 Mednafen Team
**
** This program is free software; you can redistribute it and/or
** modify it under the terms of the GNU General Public License
** as published by the Free Software Foundation; either version 2
** of the License, or (at your option) any later version.
**
** This program is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
**
** You should have received a copy of the GNU General Public License
** along with this program; if not, write to the Free Software Foundation, Inc.,
** 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
*/

#if defined(__GNUC__) && !defined(__clang__)
 #pragma GCC optimize ("unroll-loops")
#endif

/*
 MDEC_READ_FIFO(tfr) vs InCounter vs MDEC_DMACanRead() is a bit fragile right now.  Actually, the entire horrible state machine monstrosity is fragile.

 TODO: OutFIFOReady, so <16bpp works right.

 TODO CODE:

  bool InFIFOReady;

  if(InFIFO.CanWrite())
  {
   InFIFO.Write(V);

   if(InCommand)
   {
    if(InCounter != 0xFFFF)
    {
     InCounter--;

     // This condition when InFIFO.CanWrite() != 0 is a bit buggy on real hardware, decoding loop *seems* to be reading too
     // much and pulling garbage from the FIFO.
     if(InCounter == 0xFFFF)	
      InFIFOReady = true;
    }

    if(InFIFO.CanWrite() == 0)
     InFIFOReady = true;
   }
  }
*/

// Good test-case games:
//	A Japanese fantasy strategy RPG (bad disc?)
//	A 1997 RPG's intro movie.
//	GameShark Version 4.0 intro movie; (clever) abuse of DMA channel 0.
//	A 1996 port of a city-building simulation, its startup.


#include <string.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include "psx.h"

#define INLINE inline
#define NO_INLINE __attribute__((noinline))
#define MDFN_LIKELY(x) __builtin_expect(!!(x), 1)
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MDAP(p) (&(p)[0][0])

struct Fifo { uint32_t data[0x20]; unsigned read, count; };
static void fifoFlush(struct Fifo* f) { f->read = f->count = 0; }
static void fifoWrite(struct Fifo* f, uint32_t v) { f->data[(f->read + f->count) & 0x1F] = v; f->count++; }
static uint32_t fifoRead(struct Fifo* f) { uint32_t v = f->data[f->read]; f->read = (f->read + 1) & 0x1F; f->count--; return v; }
static inline int16_t sign_10_to_s16(uint16_t v) { return (int16_t) (v << 6) >> 6; }
static inline int32_t sign_x_to_s32(int bits, uint32_t v) { return (int32_t) (v << (32 - bits)) >> (32 - bits); }

static int32_t ClockCounter;
static unsigned MDRPhase;
static struct Fifo InFIFO;
static struct Fifo OutFIFO;

static int8_t block_y[8][8];
static int8_t block_cb[8][8];	// [y >> 1][x >> 1]
static int8_t block_cr[8][8];	// [y >> 1][x >> 1]

static uint32_t Control;
static uint32_t Command;
static bool InCommand;

static uint8_t QMatrix[2][64];
static uint32_t QMIndex;

static int16_t IDCTMatrix[64];
static uint32_t IDCTMIndex;

static uint8_t QScale;

static int16_t Coeff[64];
static uint32_t CoeffIndex;
static uint32_t DecodeWB;

static union
{
 uint32_t pix32[48];
 uint16_t pix16[96];
 uint8_t   pix8[192];
} PixelBuffer;
static uint32_t PixelBufferReadOffset;
static uint32_t PixelBufferCount32;

static uint16_t InCounter;

static uint8_t RAMOffsetY;
static uint8_t RAMOffsetCounter;
static uint8_t RAMOffsetWWS;

static const uint8_t ZigZag[64] =
{
 0x00, 0x08, 0x01, 0x02, 0x09, 0x10, 0x18, 0x11, 
 0x0a, 0x03, 0x04, 0x0b, 0x12, 0x19, 0x20, 0x28, 
 0x21, 0x1a, 0x13, 0x0c, 0x05, 0x06, 0x0d, 0x14, 
 0x1b, 0x22, 0x29, 0x30, 0x38, 0x31, 0x2a, 0x23, 
 0x1c, 0x15, 0x0e, 0x07, 0x0f, 0x16, 0x1d, 0x24, 
 0x2b, 0x32, 0x39, 0x3a, 0x33, 0x2c, 0x25, 0x1e, 
 0x17, 0x1f, 0x26, 0x2d, 0x34, 0x3b, 0x3c, 0x35, 
 0x2e, 0x27, 0x2f, 0x36, 0x3d, 0x3e, 0x37, 0x3f, 
};

void MDEC_Power(void)
{
 ClockCounter = 0;
 MDRPhase = 0;

 fifoFlush(&InFIFO);
 fifoFlush(&OutFIFO);

 memset(block_y, 0, sizeof(block_y));
 memset(block_cb, 0, sizeof(block_cb));
 memset(block_cr, 0, sizeof(block_cr));

 Control = 0;
 Command = 0;
 InCommand = false;

 memset(QMatrix, 0, sizeof(QMatrix));
 QMIndex = 0;

 memset(IDCTMatrix, 0, sizeof(IDCTMatrix));
 IDCTMIndex = 0;

 QScale = 0;

 memset(Coeff, 0, sizeof(Coeff));
 CoeffIndex = 0;
 DecodeWB = 0;

 memset(PixelBuffer.pix32, 0, sizeof(PixelBuffer.pix32));
 PixelBufferReadOffset = 0;
 PixelBufferCount32 = 0;

 InCounter = 0;

 RAMOffsetY = 0;
 RAMOffsetCounter = 0;
 RAMOffsetWWS = 0;
}


static INLINE int8_t Mask9ClampS8(int32_t v)
{
 v = sign_x_to_s32(9, v);

 if(v < -128)
  v = -128;

 if(v > 127)
  v = 127;

 return v;
}

////////////////////////
//
//

static INLINE void IDCT_1D_Multi16(int16_t *in_coeff, int16_t *out_coeff)
{
 for(unsigned col = 0; col < 8; col++)
 {
  uint64_t row[2];
  memcpy(row, &in_coeff[col * 8], sizeof row);
  if(!(row[0] | row[1]))
  {
   for(unsigned x = 0; x < 8; x++)
    out_coeff[(x * 8) + col] = 0;
   continue;
  }
  for(unsigned x = 0; x < 8; x++)
  {
   int32_t sum = 0;
   for(unsigned u = 0; u < 8; u++)
    sum += (in_coeff[(col * 8) + u] * IDCTMatrix[(x * 8) + u]);
   out_coeff[(x * 8) + col] = (sum + 0x4000) >> 15;
  }
 }
}

static INLINE void IDCT_1D_Multi8(int16_t *in_coeff, int8_t *out_coeff)
{
 for(unsigned col = 0; col < 8; col++)
 {
  for(unsigned x = 0; x < 8; x++)
  {
   int32_t sum = 0;
   for(unsigned u = 0; u < 8; u++)
    sum += (in_coeff[(col * 8) + u] * IDCTMatrix[(x * 8) + u]);
   out_coeff[(col * 8) + x] = Mask9ClampS8((sum + 0x4000) >> 15);
  }
 }
}

#if defined(__aarch64__)
// On 64-bit ARM a row's 8 sums at once: the matrix kept as columns (IDCTCols[u] lane x is
// IDCTMatrix[x * 8 + u]), made again whenever IDCTMatrix differs from the copy it came from. The
// same integer arithmetic as IDCT_1D_Multi16 and IDCT_1D_Multi8 (wrapping 32-bit sums, the 16-bit
// truncation between the passes, the 9-bit clamp), so the same results.
static int16x8_t IDCTCols[8];
static int16_t IDCTColsFrom[64];
static bool IDCTColsMade;

#define IDCT_SUM(row, lo, hi) \
 lo = vmull_laneq_s16(vget_low_s16(IDCTCols[0]), row, 0); hi = vmull_high_laneq_s16(IDCTCols[0], row, 0); \
 lo = vmlal_laneq_s16(lo, vget_low_s16(IDCTCols[1]), row, 1); hi = vmlal_high_laneq_s16(hi, IDCTCols[1], row, 1); \
 lo = vmlal_laneq_s16(lo, vget_low_s16(IDCTCols[2]), row, 2); hi = vmlal_high_laneq_s16(hi, IDCTCols[2], row, 2); \
 lo = vmlal_laneq_s16(lo, vget_low_s16(IDCTCols[3]), row, 3); hi = vmlal_high_laneq_s16(hi, IDCTCols[3], row, 3); \
 lo = vmlal_laneq_s16(lo, vget_low_s16(IDCTCols[4]), row, 4); hi = vmlal_high_laneq_s16(hi, IDCTCols[4], row, 4); \
 lo = vmlal_laneq_s16(lo, vget_low_s16(IDCTCols[5]), row, 5); hi = vmlal_high_laneq_s16(hi, IDCTCols[5], row, 5); \
 lo = vmlal_laneq_s16(lo, vget_low_s16(IDCTCols[6]), row, 6); hi = vmlal_high_laneq_s16(hi, IDCTCols[6], row, 6); \
 lo = vmlal_laneq_s16(lo, vget_low_s16(IDCTCols[7]), row, 7); hi = vmlal_high_laneq_s16(hi, IDCTCols[7], row, 7); \
 lo = vaddq_s32(lo, vdupq_n_s32(0x4000)); hi = vaddq_s32(hi, vdupq_n_s32(0x4000));

static NO_INLINE void IDCT(int16_t *in_coeff, int8_t *out_coeff)
{
 int16_t tmpbuf[64];

 if(!IDCTColsMade || memcmp(IDCTColsFrom, IDCTMatrix, sizeof IDCTColsFrom))
 {
  int16_t cols[64];
  memcpy(IDCTColsFrom, IDCTMatrix, sizeof IDCTColsFrom);
  for(unsigned u = 0; u < 8; u++)
   for(unsigned x = 0; x < 8; x++)
    cols[(u * 8) + x] = IDCTMatrix[(x * 8) + u];
  for(unsigned u = 0; u < 8; u++)
   IDCTCols[u] = vld1q_s16(&cols[u * 8]);
  IDCTColsMade = true;
 }

 // (the first pass's rows go out as the second pass's columns)
 for(unsigned col = 0; col < 8; col++)
 {
  int16x8_t row = vld1q_s16(&in_coeff[col * 8]);
  int16_t r[8];
  if(!vmaxvq_u16(vreinterpretq_u16_s16(row)))
   memset(r, 0, sizeof r);
  else
  {
   int32x4_t lo, hi;
   IDCT_SUM(row, lo, hi)
   vst1q_s16(r, vcombine_s16(vmovn_s32(vshrq_n_s32(lo, 15)), vmovn_s32(vshrq_n_s32(hi, 15))));
  }
  for(unsigned x = 0; x < 8; x++)
   tmpbuf[(x * 8) + col] = r[x];
 }

 for(unsigned col = 0; col < 8; col++)
 {
  int16x8_t row = vld1q_s16(&tmpbuf[col * 8]);
  int32x4_t lo, hi;
  IDCT_SUM(row, lo, hi)
  // (>> 15, the low 9 bits sign-extended, clamped to -128 to 127)
  lo = vshrq_n_s32(vshlq_n_s32(vshrq_n_s32(lo, 15), 23), 23);
  hi = vshrq_n_s32(vshlq_n_s32(vshrq_n_s32(hi, 15), 23), 23);
  int16x8_t v = vcombine_s16(vmovn_s32(lo), vmovn_s32(hi));
  vst1_s8(&out_coeff[col * 8], vqmovn_s16(v));
 }
}
#undef IDCT_SUM
#else
static NO_INLINE void IDCT(int16_t *in_coeff, int8_t *out_coeff)
{
 int16_t tmpbuf[64];

 IDCT_1D_Multi16(in_coeff, tmpbuf);
 IDCT_1D_Multi8(tmpbuf, out_coeff);
}
#endif
//
//
///////////////////////

static INLINE void YCbCr_to_RGB(const int8_t y, const int8_t cb, const int8_t cr, int *r, int *g, int *b)
{
 //
 // The formula for green is still a bit off(precision/rounding issues when both cb and cr are non-zero).
 //

 *r = Mask9ClampS8(y + (((359 * cr) + 0x80) >> 8));
 //g = Mask9ClampS8(y + (((-88 * cb) + (-183 * cr) + 0x80) >> 8));
 *g = Mask9ClampS8(y + ((((-88 * cb) &~ 0x1F) + ((-183 * cr) &~ 0x07) + 0x80) >> 8));
 *b = Mask9ClampS8(y + (((454 * cb) + 0x80) >> 8));

 *r ^= 0x80;
 *g ^= 0x80;
 *b ^= 0x80;
}

// YCbCr_to_RGB for a row of 8 pixels at once (before its ^ 0x80): cb and cr are the row's 4 of each.
typedef int32_t I32x8 __attribute__((vector_size(32)));

static INLINE void Mask9ClampS8x8(I32x8* out, I32x8 v)
{
 v = (v << 23) >> 23;
 I32x8 lo = v < -128, hi = v > 127;
 v = (v & ~lo) | (-128 & lo);
 *out = (v & ~hi) | (127 & hi);
}

static INLINE void YCbCr_to_RGBx8(const int8_t* y, const int8_t* cb, const int8_t* cr, I32x8* r, I32x8* g, I32x8* b)
{
 I32x8 vy = { y[0], y[1], y[2], y[3], y[4], y[5], y[6], y[7] };
 I32x8 vcb = { cb[0], cb[0], cb[1], cb[1], cb[2], cb[2], cb[3], cb[3] };
 I32x8 vcr = { cr[0], cr[0], cr[1], cr[1], cr[2], cr[2], cr[3], cr[3] };

 Mask9ClampS8x8(r, vy + (((359 * vcr) + 0x80) >> 8));
 Mask9ClampS8x8(g, vy + ((((-88 * vcb) &~ 0x1F) + ((-183 * vcr) &~ 0x07) + 0x80) >> 8));
 Mask9ClampS8x8(b, vy + (((454 * vcb) + 0x80) >> 8));
}

#if defined(__aarch64__)
// YCbCr_to_RGBx8 with NEON: a row's 8 colours as bytes (before their ^ 0x80), the same arithmetic.
static INLINE void YCbCr_to_RGB_NEON(const int8_t* y, const int8_t* cb, const int8_t* cr, int8x8_t* r, int8x8_t* g, int8x8_t* b)
{
 int16x8_t vy = vmovl_s8(vld1_s8(y));
 int32_t cb32, cr32;
 memcpy(&cb32, cb, 4);
 memcpy(&cr32, cr, 4);
 int8x8_t cb4 = vreinterpret_s8_s32(vdup_n_s32(cb32)), cr4 = vreinterpret_s8_s32(vdup_n_s32(cr32));
 int16x8_t vcb = vmovl_s8(vzip1_s8(cb4, cb4)), vcr = vmovl_s8(vzip1_s8(cr4, cr4));
 int32x4_t ylo = vmovl_s16(vget_low_s16(vy)), yhi = vmovl_high_s16(vy);
 int32x4_t round = vdupq_n_s32(0x80);
#define CLAMP9(v) vshrq_n_s32(vshlq_n_s32((v), 23), 23)
#define TERM(lo, hi, expr_lo, expr_hi) int32x4_t lo = (expr_lo), hi = (expr_hi);
 TERM(rl, rh, vmlal_n_s16(round, vget_low_s16(vcr), 359), vmlal_high_n_s16(round, vcr, 359))
 TERM(bl, bh, vmlal_n_s16(round, vget_low_s16(vcb), 454), vmlal_high_n_s16(round, vcb, 454))
 int32x4_t gbl = vandq_s32(vmull_n_s16(vget_low_s16(vcb), -88), vdupq_n_s32(~0x1F)), gbh = vandq_s32(vmull_high_n_s16(vcb, -88), vdupq_n_s32(~0x1F));
 int32x4_t grl = vandq_s32(vmull_n_s16(vget_low_s16(vcr), -183), vdupq_n_s32(~0x07)), grh = vandq_s32(vmull_high_n_s16(vcr, -183), vdupq_n_s32(~0x07));
 int32x4_t gl = vaddq_s32(vaddq_s32(gbl, grl), round), gh = vaddq_s32(vaddq_s32(gbh, grh), round);
 rl = CLAMP9(vaddq_s32(ylo, vshrq_n_s32(rl, 8))); rh = CLAMP9(vaddq_s32(yhi, vshrq_n_s32(rh, 8)));
 gl = CLAMP9(vaddq_s32(ylo, vshrq_n_s32(gl, 8))); gh = CLAMP9(vaddq_s32(yhi, vshrq_n_s32(gh, 8)));
 bl = CLAMP9(vaddq_s32(ylo, vshrq_n_s32(bl, 8))); bh = CLAMP9(vaddq_s32(yhi, vshrq_n_s32(bh, 8)));
 // (within -256 to 255 now: narrowed to 16 bits exactly, then clamped to -128 to 127)
 *r = vqmovn_s16(vcombine_s16(vmovn_s32(rl), vmovn_s32(rh)));
 *g = vqmovn_s16(vcombine_s16(vmovn_s32(gl), vmovn_s32(gh)));
 *b = vqmovn_s16(vcombine_s16(vmovn_s32(bl), vmovn_s32(bh)));
#undef TERM
#undef CLAMP9
}
#endif

static INLINE uint16_t RGB_to_RGB555(uint8_t r, uint8_t g, uint8_t b)
{
 r = (r + 4) >> 3;
 g = (g + 4) >> 3;
 b = (b + 4) >> 3;

 if(r > 0x1F)
  r = 0x1F;

 if(g > 0x1F)
  g = 0x1F;

 if(b > 0x1F)
  b = 0x1F;

 return((r << 0) | (g << 5) | (b << 10));
}

static void EncodeImage(const unsigned ybn)
{
 //printf("ENCODE, %d\n", (Command & 0x08000000) ? 256 : 384);

 PixelBufferCount32 = 0;

 switch((Command >> 27) & 0x3)
 {
  case 0:	// 4bpp
  {
   const uint8_t us_xor = (Command & (1U << 26)) ? 0x00 : 0x88;
   uint8_t* pix_out = PixelBuffer.pix8;

   for(int y = 0; y < 8; y++)
   {
    for(int x = 0; x < 8; x += 2)
    {
     uint8_t p0 = MIN(127, block_y[y][x + 0] + 8);
     uint8_t p1 = MIN(127, block_y[y][x + 1] + 8);

     *pix_out = ((p0 >> 4) | (p1 & 0xF0)) ^ us_xor;
     pix_out++;
    }
   }
   PixelBufferCount32 = 8;
  }
  break;


  case 1:	// 8bpp
  {
   const uint8_t us_xor = (Command & (1U << 26)) ? 0x00 : 0x80;
   uint8_t* pix_out = PixelBuffer.pix8;

   for(int y = 0; y < 8; y++)
   {
    for(int x = 0; x < 8; x++)
    {
     *pix_out = (uint8_t)block_y[y][x] ^ us_xor;
     pix_out++;
    }
   }
   PixelBufferCount32 = 16;
  }
  break;

  case 2:	// 24bpp
  {
   const uint8_t rgb_xor = (Command & (1U << 26)) ? 0x80 : 0x00;
   uint8_t* pix_out = PixelBuffer.pix8;

   for(int y = 0; y < 8; y++)
   {
    const int8_t* by = &block_y[y][0];
    const int8_t* cb = &block_cb[(y >> 1) | ((ybn & 2) << 1)][(ybn & 1) << 2];
    const int8_t* cr = &block_cr[(y >> 1) | ((ybn & 2) << 1)][(ybn & 1) << 2];
    
#if defined(__aarch64__)
    int8x8_t r, g, b;
    YCbCr_to_RGB_NEON(by, cb, cr, &r, &g, &b);
    uint8x8_t flip = vdup_n_u8(0x80 ^ rgb_xor);
    uint8x8x3_t rgb = { { veor_u8(vreinterpret_u8_s8(r), flip), veor_u8(vreinterpret_u8_s8(g), flip), veor_u8(vreinterpret_u8_s8(b), flip) } };
    vst3_u8(pix_out, rgb);
    pix_out += 24;
#else
    I32x8 r, g, b;

    YCbCr_to_RGBx8(by, cb, cr, &r, &g, &b);

    for(int x = 0; x < 8; x++)
    {
     pix_out[0] = (r[x] ^ 0x80) ^ rgb_xor;
     pix_out[1] = (g[x] ^ 0x80) ^ rgb_xor;
     pix_out[2] = (b[x] ^ 0x80) ^ rgb_xor;
     pix_out += 3;
    }
#endif
   }
   PixelBufferCount32 = 48;
  }
  break;

  case 3:	// 16bpp
  {
   uint16_t pixel_xor = ((Command & 0x02000000) ? 0x8000 : 0x0000) | ((Command & (1U << 26)) ? 0x4210 : 0x0000);
   uint16_t* pix_out = PixelBuffer.pix16;

   for(int y = 0; y < 8; y++)
   {
    const int8_t* by = &block_y[y][0];
    const int8_t* cb = &block_cb[(y >> 1) | ((ybn & 2) << 1)][(ybn & 1) << 2];
    const int8_t* cr = &block_cr[(y >> 1) | ((ybn & 2) << 1)][(ybn & 1) << 2];

#if defined(__aarch64__)
    int8x8_t r, g, b;
    YCbCr_to_RGB_NEON(by, cb, cr, &r, &g, &b);
    uint8x8_t flip = vdup_n_u8(0x80);
    uint16x8_t top = vdupq_n_u16(0x1F), four = vdupq_n_u16(4);
    uint16x8_t r5 = vminq_u16(vshrq_n_u16(vaddw_u8(four, veor_u8(vreinterpret_u8_s8(r), flip)), 3), top);
    uint16x8_t g5 = vminq_u16(vshrq_n_u16(vaddw_u8(four, veor_u8(vreinterpret_u8_s8(g), flip)), 3), top);
    uint16x8_t b5 = vminq_u16(vshrq_n_u16(vaddw_u8(four, veor_u8(vreinterpret_u8_s8(b), flip)), 3), top);
    uint16x8_t c = vorrq_u16(vorrq_u16(r5, vshlq_n_u16(g5, 5)), vshlq_n_u16(b5, 10));
    vst1q_u16(pix_out, veorq_u16(c, vdupq_n_u16(pixel_xor)));
    pix_out += 8;
#else
    I32x8 r, g, b;

    YCbCr_to_RGBx8(by, cb, cr, &r, &g, &b);
    r = (((r ^ 0x80) & 0xFF) + 4) >> 3;
    g = (((g ^ 0x80) & 0xFF) + 4) >> 3;
    b = (((b ^ 0x80) & 0xFF) + 4) >> 3;
    I32x8 rh = r > 0x1F, gh = g > 0x1F, bh = b > 0x1F;
    I32x8 c = ((r & ~rh) | (0x1F & rh)) | ((g & ~gh) | (0x1F & gh)) << 5 | ((b & ~bh) | (0x1F & bh)) << 10;

    for(int x = 0; x < 8; x++)
    {
     *pix_out = pixel_xor ^ (uint16_t)c[x];
     pix_out++;
    }
#endif
   }
   PixelBufferCount32 = 32;
  }
  break;

 }
}

static INLINE void WriteImageData(uint16_t V, int32_t* eat_cycles)
{
 const uint32_t qmw = (bool)(DecodeWB < 2);

  //printf("MDEC DMA SubWrite: %04x, %d\n", V, CoeffIndex);

  if(!CoeffIndex)
  {
   if(V == 0xFE00)
   {
    //printf("FE00 @ %u\n", DecodeWB);
    return;
   }

   memset(Coeff, 0, sizeof Coeff);
   QScale = V >> 10;

   {
    int q = QMatrix[qmw][0];	// No QScale here!
    int ci = sign_10_to_s16(V & 0x3FF);
    int tmp;

    if(q != 0)
     tmp = (int32_t)((uint32_t)(ci * q) << 4) + (ci ? ((ci < 0) ? 8 : -8) : 0);
    else
     tmp = (uint32_t)(ci * 2) << 4;

    // Not sure if it should be 0x3FFF or 0x3FF0 or maybe 0x3FF8?
    Coeff[ZigZag[0]] = MIN(0x3FFF, MAX(-0x4000, tmp));
    CoeffIndex++;
   }
  }
  else
  {
   if(V == 0xFE00)
   {
    CoeffIndex = 64;
   }
   else
   {
    uint32_t rlcount = V >> 10;

    CoeffIndex = CoeffIndex + rlcount < 64 ? CoeffIndex + rlcount : 64;

    if(CoeffIndex < 64)
    {
     int q = QScale * QMatrix[qmw][CoeffIndex];
     int ci = sign_10_to_s16(V & 0x3FF);
     int tmp;

     if(q != 0)
      tmp = (int32_t)((uint32_t)((ci * q) >> 3) << 4) + (ci ? ((ci < 0) ? 8 : -8) : 0);
     else
      tmp = (uint32_t)(ci * 2) << 4;

     // Not sure if it should be 0x3FFF or 0x3FF0 or maybe 0x3FF8?
     Coeff[ZigZag[CoeffIndex]] = MIN(0x3FFF, MAX(-0x4000, tmp));
     CoeffIndex++;
    }
   }
  }

  if(CoeffIndex == 64)
  {
   CoeffIndex = 0;

   //printf("Block %d finished\n", DecodeWB);

   switch(DecodeWB)
   {
    case 0: IDCT(Coeff, MDAP(block_cr)); break;
    case 1: IDCT(Coeff, MDAP(block_cb)); break;
    case 2: IDCT(Coeff, MDAP(block_y)); break;
    case 3: IDCT(Coeff, MDAP(block_y)); break;
    case 4: IDCT(Coeff, MDAP(block_y)); break;
    case 5: IDCT(Coeff, MDAP(block_y)); break;
   }   

   // Timing in the PS1 MDEC is complex due to (apparent) pipelining, but the average when decoding a large number of blocks is
   // about 512.
   *eat_cycles += 512;

   if(DecodeWB >= 2)
   {
    EncodeImage((DecodeWB + 4) % 6);
   }

   DecodeWB++;
   if(DecodeWB == (((Command >> 27) & 2) ? 6 : 3))
   {
    DecodeWB = ((Command >> 27) & 2) ? 0 : 2;
   }
  }
}


//
//
//
// (the counter before MDEC_Run's waits, and after them below: a phase is an even number under twice
// their count)
enum { MDR_COUNTER_BEFORE = __COUNTER__ };
#define MDEC_WAIT_COND(n)  { case __COUNTER__: if(!(n)) { MDRPhase = __COUNTER__ - MDRPhaseBias - 1; return; } }

#define MDEC_WRITE_FIFO(n) { MDEC_WAIT_COND((0x20 - OutFIFO.count)); fifoWrite(&OutFIFO, n);  }
#define MDEC_READ_FIFO(n)  { MDEC_WAIT_COND(InFIFO.count); n = fifoRead(&InFIFO); }
#define MDEC_EAT_CLOCKS(n) { ClockCounter -= (n); MDEC_WAIT_COND(ClockCounter > 0); }

void MDEC_Run(int32_t clocks)
{
 static const unsigned MDRPhaseBias = __COUNTER__ + 1;

 //MDFN_DispMessage("%u", OutFIFO.count);

 ClockCounter += clocks;

 if(ClockCounter > 128)
 {
  //if(MDRPhase != 0)
  // printf("SNORT: %d\n", ClockCounter);
  ClockCounter = 128;
 }

 switch(MDRPhase + MDRPhaseBias)
 {
  for(;;)
  {
   InCommand = false;
   MDEC_READ_FIFO(Command);	// This must be the first MDEC_* macro used!
   InCommand = true;
   MDEC_EAT_CLOCKS(1);

   //printf("****************** Command: %08x, %02x\n", Command, Command >> 29);

   //
   //
   //
   if(((Command >> 29) & 0x7) == 1)
   {
    InCounter = Command & 0xFFFF;
    fifoFlush(&OutFIFO);
    //OutBuffer.Flush();

    PixelBufferCount32 = 0;
    CoeffIndex = 0;

    if((Command >> 27) & 2)
     DecodeWB = 0;
    else
     DecodeWB = 2;

    switch((Command >> 27) & 0x3)
    {
     case 0:
     case 1: RAMOffsetWWS = 0; break;
     case 2: RAMOffsetWWS = 6; break;
     case 3: RAMOffsetWWS = 4; break;
    }
    RAMOffsetY = 0;
    RAMOffsetCounter = RAMOffsetWWS;

    InCounter--;
    do
    {
     uint32_t tfr;
     int32_t need_eat; // = 0;

     MDEC_READ_FIFO(tfr);
     InCounter--;

//     printf("KA: %04x %08x\n", InCounter, tfr);

     need_eat = 0;
     PixelBufferCount32 = 0;
     WriteImageData(tfr, &need_eat);
     WriteImageData(tfr >> 16, &need_eat);

     MDEC_EAT_CLOCKS(need_eat);

     PixelBufferReadOffset = 0;
     while(PixelBufferReadOffset < PixelBufferCount32)
     {
      MDEC_WRITE_FIFO((PixelBuffer.pix32[PixelBufferReadOffset++]));
     }
    } while(InCounter != 0xFFFF);
   }
   //
   //
   //
   else if(((Command >> 29) & 0x7) == 2)
   {
    QMIndex = 0;
    InCounter = 0x10 + ((Command & 0x1) ? 0x10 : 0x00);

    InCounter--;
    do
    {
	uint32_t tfr;
    
	MDEC_READ_FIFO(tfr);
	InCounter--;

	//printf("KA: %04x %08x\n", InCounter, tfr);

	for(int i = 0; i < 4; i++)
	{
         QMatrix[QMIndex >> 6][QMIndex & 0x3F] = (uint8_t)tfr;
	 QMIndex = (QMIndex + 1) & 0x7F;
	 tfr >>= 8;
	}
    } while(InCounter != 0xFFFF);
   }
   //
   //
   //
   else if(((Command >> 29) & 0x7) == 3)
   {
    IDCTMIndex = 0;
    InCounter = 0x20;

    InCounter--;
    do
    {
     uint32_t tfr;

     MDEC_READ_FIFO(tfr);
     InCounter--;

     for(unsigned i = 0; i < 2; i++)
     {
      IDCTMatrix[((IDCTMIndex & 0x7) << 3) | ((IDCTMIndex >> 3) & 0x7)] = (int16_t)(tfr & 0xFFFF) >> 3;
      IDCTMIndex = (IDCTMIndex + 1) & 0x3F;

      tfr >>= 16;
     }
    } while(InCounter != 0xFFFF);
   }
   else
   {
    InCounter = Command & 0xFFFF;
   }
  } // end for(;;)
 }
}

// MDEC_Run's waits: 7 (reading the command, its clock, a word to decode, its clocks, writing a word
// out, a word of the quantization tables, of the IDCT's), the fifth the write's.
enum { MDR_PHASES = (__COUNTER__ - MDR_COUNTER_BEFORE - 2) / 2, MDR_WRITE_PHASE = 4 * 2 };
_Static_assert(MDR_PHASES == 7, "MDR_WRITE_PHASE is the fifth of MDEC_Run's waits");

void MDEC_DMAWrite(uint32_t V)
{
 if((0x20 - InFIFO.count))
 {
  fifoWrite(&InFIFO, V);
  MDEC_Run(0);
 }
 else
 {
  ;
 }
}

static uint32_t DMAReadWord(uint32_t* offs, bool run)
{
 uint32_t V = 0;

 *offs = 0;

 if(MDFN_LIKELY(OutFIFO.count))
 {
  V = fifoRead(&OutFIFO);

  *offs = (RAMOffsetY & 0x7) * RAMOffsetWWS;

  if(RAMOffsetY & 0x08)
  {
   *offs = (*offs - RAMOffsetWWS*7);
  }

  RAMOffsetCounter--;
  if(!RAMOffsetCounter)
  {
   RAMOffsetCounter = RAMOffsetWWS;
   RAMOffsetY++;
  }

  if(run)
   MDEC_Run(0);
 }
 else
 {
  ;
 }

 return(V);
}

uint32_t MDEC_DMARead(uint32_t* offs)
{
 return DMAReadWord(offs, true);
}

bool MDEC_DMACanWrite(void)
{
 return(((0x20 - InFIFO.count) >= 0x20) && (Control & (1U << 30)) && InCommand && InCounter != 0xFFFF);
}

bool MDEC_DMACanRead(void)
{
 return((OutFIFO.count >= 0x20) && (Control & (1U << 29)));
}

void MDEC_Write(const int64_t timestamp, uint32_t A, uint32_t V)
{
 //PSX_WARNING("[MDEC] Write: 0x%08x 0x%08x, %d  --- %u %u", A, V, timestamp, InFIFO.count, OutFIFO.count);
 if(A & 4)
 {
  if(V & 0x80000000) // Reset?
  {
   MDRPhase = 0;
   InCounter = 0;
   Command = 0;
   InCommand = false;

   PixelBufferCount32 = 0;
   ClockCounter = 0;
   QMIndex = 0;
   IDCTMIndex = 0;

   QScale = 0;

   memset(Coeff, 0, sizeof(Coeff));
   CoeffIndex = 0;
   DecodeWB = 0;

   fifoFlush(&InFIFO);
   fifoFlush(&OutFIFO);
  }
  Control = V & 0x7FFFFFFF;
 }
 else
 {
  if((0x20 - InFIFO.count))
  {
   fifoWrite(&InFIFO, V);

   if(!InCommand)
   {
    if(ClockCounter < 1)
     ClockCounter = 1;
   }
   MDEC_Run(0);
  }
  else
  {
   ;
  }
 }
}

uint32_t MDEC_Read(const int64_t timestamp, uint32_t A)
{
 uint32_t ret = 0;

 if(A & 4)
 {
  ret = 0;

  ret |= (OutFIFO.count == 0) << 31;
  ret |= ((0x20 - InFIFO.count) == 0) << 30;
  ret |= InCommand << 29;

  ret |= MDEC_DMACanWrite() << 28;
  ret |= MDEC_DMACanRead() << 27;

  ret |= ((Command >> 25) & 0xF) << 23;

  ret |= ((DecodeWB + 4) % 6) << 16;

  ret |= InCounter & 0xFFFF;
 }
 else
 {
  if(OutFIFO.count)
   ret = fifoRead(&OutFIFO);
 }

 //PSX_WARNING("[MDEC] Read: 0x%08x 0x%08x -- %d %d", A, ret, InputBuffer.CanRead(), InCounter);

 return(ret);
}


// arqPSX's side: the MDEC runs on the CPU's clock, in 128-cycle steps as Mednafen's DMA update drives
// it; the DMA channels move words between steps (dma.c).

static int64_t mdecLast;

void mdecReset(struct Psx* p) {
 MDEC_Power();
 mdecLast = p->cycles;
}

// Runs the MDEC up to the CPU's cycle; step() moves DMA words after each step. The Fast and Balanced
// modes' CPU outruns the console's, so their MDEC decodes twice as fast to stay as far ahead of it.
void mdecClock(struct Psx* p, void (*step)(struct Psx*)) {
 int64_t elapsed = p->cycles - mdecLast;
 mdecLast = p->cycles;
 if (elapsed > 1 << 20) elapsed = 1 << 20;
 // Waiting for a command with none in, the MDEC only fills its clock counter: one call does that as well as many
 if (!step && !InCommand && !InFIFO.count) {
  if (elapsed > 0) MDEC_Run((int32_t) elapsed);
  return;
 }
 while (elapsed > 0) {
  int32_t chunk = elapsed > 128 ? 128 : (int32_t) elapsed;
  MDEC_Run(p->mode == MODE_EXACT ? chunk : chunk * 2);
  elapsed -= chunk;
  if (step) step(p);
 }
}

bool mdecBusy(struct Psx* p) {
 return InCommand || InFIFO.count || OutFIFO.count;
}

uint32_t mdecRead(struct Psx* p, uint32_t address) {
 mdecClock(p, NULL);
 return MDEC_Read(p->cycles, address);
}

void mdecWrite(struct Psx* p, uint32_t address, uint32_t value) {
 mdecClock(p, NULL);
 MDEC_Write(p->cycles, address, value);
 psxSchedule(p, p->cycles + 128);
}

void mdecDmaWrite(struct Psx* p, uint32_t value) {
 MDEC_DMAWrite(value);
}

uint32_t mdecDmaRead(struct Psx* p, uint32_t* offset) {
 return MDEC_DMARead(offset);
}

// The Fast mode's words in and out without the MDEC running for each; mdecKick runs it after.
void mdecDmaWriteOnly(struct Psx* p, uint32_t value) {
 fifoWrite(&InFIFO, value);
}

// The words mdecCanWrite would let in one after another now (the MDEC not running between them).
uint32_t mdecWriteRoom(struct Psx* p) {
 if(!((Control & (1U << 30)) && InCommand && InCounter != 0xFFFF))
  return 0;
 uint32_t limit = (uint32_t)InCounter + 1 < 0x20 ? (uint32_t)InCounter + 1 : 0x20;
 return InFIFO.count < limit ? limit - InFIFO.count : 0;
}

// The words mdecCanRead would let out one after another now, and n of them read without the MDEC running.
uint32_t mdecReadRoom(struct Psx* p) {
 return (Control & (1U << 29)) ? OutFIFO.count : 0;
}

void mdecDmaReadMany(struct Psx* p, uint32_t* words, uint32_t* offsets, uint32_t n) {
 for(uint32_t i = 0; i < n; i++)
  words[i] = DMAReadWord(&offsets[i], false);
}

void mdecKick(struct Psx* p) {
 MDEC_Run(0);
}

// MDEC_DMACanWrite/CanRead a word at a time: in only while a command still takes words.
bool mdecCanWrite(struct Psx* p) {
 return (Control & (1U << 30)) && InCommand && InCounter != 0xFFFF && InFIFO.count < 0x20 && InFIFO.count <= InCounter;
}

bool mdecCanRead(struct Psx* p) {
 return (Control & (1U << 29)) && OutFIFO.count > 0;
}

// After a state is put back (the CPU's cycle count already checked): the tables' and the block's
// places within them, the FIFOs' within their 32 words, the block being decoded one of the six,
// the pixels made no more than the buffer's 48 words, MDEC_Run's phase one of its waits (else it
// never runs again), and, waiting to write a word out, one still to write (else the word past the
// buffer is written). The words a DMA read moves on by one of the three a format has; the clock
// within what MDEC_Run takes from it and the cycle it ran to not after the CPU's.
static __attribute__((cold)) void mdecLoaded(struct Psx* p)
{
 QMIndex &= 0x7F;
 IDCTMIndex &= 0x3F;
 if(CoeffIndex > 63)
  CoeffIndex = 0;
 if(DecodeWB > 5)
  DecodeWB = 0;
 InFIFO.read &= 0x1F;
 OutFIFO.read &= 0x1F;
 if(InFIFO.count > 0x20)
  InFIFO.count = 0x20;
 if(OutFIFO.count > 0x20)
  OutFIFO.count = 0x20;
 if(PixelBufferCount32 > 48)
  PixelBufferCount32 = 48;
 if(PixelBufferReadOffset > 48)
  PixelBufferReadOffset = 48;
 if((MDRPhase & 1) || MDRPhase >= 2 * MDR_PHASES)
  MDRPhase = 0;
 if(MDRPhase == MDR_WRITE_PHASE && PixelBufferReadOffset >= PixelBufferCount32)
  MDRPhase = 0;
 if(RAMOffsetWWS != 0 && RAMOffsetWWS != 4 && RAMOffsetWWS != 6)
  RAMOffsetWWS = 0;
 ClockCounter = (int32_t)stateClamp(ClockCounter, -0x10000, 128);
 stateCycle(&mdecLast, p->cycles, 0);
 STATE_BOOLS(&InCommand);
}

void mdecState(struct Psx* p, struct SaveState* s) {
 STATE(s, ClockCounter);
 STATE(s, MDRPhase);
 STATE(s, InFIFO);
 STATE(s, OutFIFO);
 STATE(s, block_y);
 STATE(s, block_cb);
 STATE(s, block_cr);
 STATE(s, Control);
 STATE(s, Command);
 STATE(s, InCommand);
 STATE(s, QMatrix);
 STATE(s, QMIndex);
 STATE(s, IDCTMatrix);
 STATE(s, IDCTMIndex);
 STATE(s, QScale);
 STATE(s, Coeff);
 STATE(s, CoeffIndex);
 STATE(s, DecodeWB);
 STATE(s, PixelBuffer);
 STATE(s, PixelBufferReadOffset);
 STATE(s, PixelBufferCount32);
 STATE(s, InCounter);
 STATE(s, RAMOffsetY);
 STATE(s, RAMOffsetCounter);
 STATE(s, RAMOffsetWWS);
 STATE(s, mdecLast);
 if(s->load && s->data)
  mdecLoaded(p);
 // (a block's coefficients past CoeffIndex are 0, which an older state may not have)
 if(s->load && s->data && CoeffIndex)
  for(unsigned i = CoeffIndex; i < 64; i++)
   Coeff[ZigZag[i]] = 0;
}
