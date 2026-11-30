/**
 * Looking Glass
 * Copyright © 2017-2026 The Looking Glass Authors
 * https://looking-glass.io
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 2 of the License, or (at your option)
 * any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc., 59
 * Temple Place, Suite 330, Boston, MA 02111-1307 USA
 */

#ifndef _H_LG_I_CURSOR_
#define _H_LG_I_CURSOR_

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "interface/displayserver.h"

/* Decoded, scaled and rotated cursor image. Pixels are 32-bit premultiplied
 * ARGB, which is the representation used by both Xcursor and wl_shm. */
typedef struct LG_CursorBitmap
{
  int        width;
  int        height;
  int        hotspotX;
  int        hotspotY;
  uint32_t * pixels;
}
LG_CursorBitmap;

static inline void lg_cursorBitmapFree(LG_CursorBitmap * bitmap)
{
  free(bitmap->pixels);
  bitmap->pixels = NULL;
  bitmap->width  = 0;
  bitmap->height = 0;
}

static inline int lg_cursorDecodedHeight(const LG_DSCursorImage * image)
{
  return image->type == LG_DS_CURSOR_MONOCHROME ?
    image->height / 2 : image->height;
}

static inline bool lg_cursorMaskedXor(const LG_DSCursorImage * image,
    int x, int y, uint32_t * rgb)
{
  if (x < 0 || x >= image->width || y < 0 || y >= image->height)
    return false;

  uint32_t pixel;
  memcpy(&pixel, image->data + (size_t)y * (size_t)image->pitch +
      (size_t)x * sizeof(pixel), sizeof(pixel));

  if (pixel >> 24 == 0)
    return false;

  const uint32_t value = pixel & 0x00FFFFFFU;
  if (!value)
    return false;

  if (rgb)
    *rgb = value;
  return true;
}

static inline uint32_t lg_cursorRawPixel(const LG_DSCursorImage * image,
    int x, int y)
{
  const uint8_t * row =
    image->data + (size_t)y * (size_t)image->pitch;

  switch (image->type)
  {
    case LG_DS_CURSOR_COLOR:
    {
      uint32_t pixel;
      memcpy(&pixel, row + (size_t)x * sizeof(pixel), sizeof(pixel));
      return pixel;
    }

    case LG_DS_CURSOR_MASKED_COLOR:
    {
      uint32_t pixel;
      memcpy(&pixel, row + (size_t)x * sizeof(pixel), sizeof(pixel));

      /* The alpha byte is an XOR mask, not opacity: zero means the RGB
       * value replaces the destination, non-zero means the destination is
       * inverted. A native cursor cannot invert the framebuffer behind it.
       *
       * Draw the XOR core in the inverse of the XOR colour. For the common
       * white XOR mask this produces a black cursor, which is visible over
       * the light backgrounds where an I-beam is normally used.
       *
       * If an XOR pixel has no opaque neighbours, add a one pixel halo in
       * the original XOR colour. That keeps the cursor visible on dark
       * backgrounds too (where the inverted result would have been white)
       * without turning the transparent part of the cursor into a black
       * rectangle. */
      if (pixel >> 24 == 0)
        return (pixel & 0x00FFFFFFU) | 0xFF000000U;

      const uint32_t value = pixel & 0x00FFFFFFU;
      if (!value)
      {
        static const int offsets[][2] =
        {
          { -1,  0 }, {  1,  0 }, {  0, -1 }, {  0,  1 },
        };

        for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); ++i)
        {
          uint32_t neighbour;
          if (lg_cursorMaskedXor(image,
                x + offsets[i][0], y + offsets[i][1], &neighbour))
            return neighbour | 0xFF000000U;
        }

        return 0;
      }

      return (~value & 0x00FFFFFFU) | 0xFF000000U;
    }

    case LG_DS_CURSOR_MONOCHROME:
    {
      const int decodedHeight = lg_cursorDecodedHeight(image);
      const uint8_t * xorRow = image->data +
        (size_t)(decodedHeight + y) * (size_t)image->pitch;
      const uint8_t mask = 0x80U >> (x % 8);

      const bool andBit = row   [x / 8] & mask;
      const bool xorBit = xorRow[x / 8] & mask;

      if (andBit)
        return 0;
      return xorBit ? 0xFFFFFFFFU : 0xFF000000U;
    }
  }

  return 0;
}

static inline uint32_t lg_cursorLerp(uint32_t a, uint32_t b, float t)
{
  const float inverse = 1.0f - t;
  const uint32_t aa = a >> 24;
  const uint32_t ar = (a >> 16) & 0xFFU;
  const uint32_t ag = (a >>  8) & 0xFFU;
  const uint32_t ab =  a        & 0xFFU;
  const uint32_t ba = b >> 24;
  const uint32_t br = (b >> 16) & 0xFFU;
  const uint32_t bg = (b >>  8) & 0xFFU;
  const uint32_t bb =  b        & 0xFFU;

  const uint32_t ra = (uint32_t)lrintf((float)aa * inverse + (float)ba * t);
  const uint32_t rr = (uint32_t)lrintf((float)ar * inverse + (float)br * t);
  const uint32_t rg = (uint32_t)lrintf((float)ag * inverse + (float)bg * t);
  const uint32_t rb = (uint32_t)lrintf((float)ab * inverse + (float)bb * t);
  return (ra << 24) | (rr << 16) | (rg << 8) | rb;
}

static inline uint32_t lg_cursorSample(const LG_DSCursorImage * image,
    float x, float y)
{
  const int width  = image->width;
  const int height = lg_cursorDecodedHeight(image);

  if (x < 0.0f)
    x = 0.0f;
  else if (x > (float)(width - 1))
    x = (float)(width - 1);

  if (y < 0.0f)
    y = 0.0f;
  else if (y > (float)(height - 1))
    y = (float)(height - 1);

  const int   x0 = (int)floorf(x);
  const int   y0 = (int)floorf(y);
  const int   x1 = x0 + 1 < width  ? x0 + 1 : x0;
  const int   y1 = y0 + 1 < height ? y0 + 1 : y0;
  const float fx = x - (float)x0;
  const float fy = y - (float)y0;

  const uint32_t top = lg_cursorLerp(
      lg_cursorRawPixel(image, x0, y0),
      lg_cursorRawPixel(image, x1, y0), fx);
  const uint32_t bottom = lg_cursorLerp(
      lg_cursorRawPixel(image, x0, y1),
      lg_cursorRawPixel(image, x1, y1), fx);
  return lg_cursorLerp(top, bottom, fy);
}

static inline bool lg_cursorBitmapBuild(const LG_DSCursorImage * image,
    LG_CursorBitmap * bitmap)
{
  if (!image || !image->data || !bitmap)
    return false;

  if (image->width <= 0 || image->height <= 0 || image->pitch <= 0 ||
      image->width > 4096 || image->height > 4096)
    return false;

  const int decodedHeight = lg_cursorDecodedHeight(image);
  if (decodedHeight <= 0)
    return false;

  if (image->type == LG_DS_CURSOR_COLOR ||
      image->type == LG_DS_CURSOR_MASKED_COLOR)
  {
    if (image->pitch < image->width * 4)
      return false;
  }
  else if (image->type == LG_DS_CURSOR_MONOCHROME)
  {
    if (image->height & 1 ||
        image->pitch < (image->width + 7) / 8)
      return false;
  }
  else
    return false;

  float scale = image->scale;
  if (!(scale > 0.0f) || !isfinite(scale))
    scale = 1.0f;

  int scaledWidth  = (int)lroundf((float)image->width * scale);
  int scaledHeight = (int)lroundf((float)decodedHeight * scale);
  if (scaledWidth  < 1) scaledWidth  = 1;
  if (scaledHeight < 1) scaledHeight = 1;

  /* Do not allow a corrupt or absurd scale to exhaust memory. */
  if ((int64_t)scaledWidth * scaledHeight > 32 * 1024 * 1024)
    return false;

  const int rotate = ((image->rotate % 4) + 4) % 4;
  const int width  = (rotate & 1) ? scaledHeight : scaledWidth;
  const int height = (rotate & 1) ? scaledWidth  : scaledHeight;

  uint32_t * pixels = calloc((size_t)width * (size_t)height,
      sizeof(*pixels));
  if (!pixels)
    return false;

  for (int dy = 0; dy < height; ++dy)
    for (int dx = 0; dx < width; ++dx)
    {
      int sx;
      int sy;

      switch (rotate)
      {
        case 0:
          sx = dx;
          sy = dy;
          break;

        case 1:
          sx = dy;
          sy = scaledHeight - 1 - dx;
          break;

        case 2:
          sx = scaledWidth  - 1 - dx;
          sy = scaledHeight - 1 - dy;
          break;

        case 3:
          sx = scaledWidth  - 1 - dy;
          sy = dx;
          break;

        default:
          free(pixels);
          return false;
      }

      const float gx = ((float)sx + 0.5f) / scale - 0.5f;
      const float gy = ((float)sy + 0.5f) / scale - 0.5f;
      pixels[(size_t)dy * (size_t)width + (size_t)dx] =
        lg_cursorSample(image, gx, gy);
    }

  float hotspotX = (float)image->hotspotX * scale;
  float hotspotY = (float)image->hotspotY * scale;
  switch (rotate)
  {
    case 1:
    {
      const float temp = hotspotX;
      hotspotX = (float)scaledHeight - hotspotY;
      hotspotY = temp;
      break;
    }

    case 2:
      hotspotX = (float)scaledWidth  - hotspotX;
      hotspotY = (float)scaledHeight - hotspotY;
      break;

    case 3:
    {
      const float temp = hotspotX;
      hotspotX = hotspotY;
      hotspotY = (float)scaledWidth - temp;
      break;
    }
  }

  int hx = (int)lroundf(hotspotX);
  int hy = (int)lroundf(hotspotY);
  if (hx < 0) hx = 0;
  if (hy < 0) hy = 0;
  if (hx >= width ) hx = width  - 1;
  if (hy >= height) hy = height - 1;

  bitmap->width    = width;
  bitmap->height   = height;
  bitmap->hotspotX = hx;
  bitmap->hotspotY = hy;
  bitmap->pixels   = pixels;
  return true;
}

#endif
