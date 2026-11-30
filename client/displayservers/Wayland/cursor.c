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

#define _GNU_SOURCE
#include "wayland.h"
#include "interface/cursor.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "common/debug.h"

#define MTRACE(fmt, ...) \
  do \
  { \
    const uint64_t seq = app_mouseSeq(); \
    if (seq) \
      app_mouseTrace(__FILE__, __LINE__, __FUNCTION__, seq, \
          "wl.cursor." fmt, ##__VA_ARGS__); \
  } \
  while (0)

struct WaylandCursorBuffer
{
  struct wl_buffer * buffer;
  void             * data;
  size_t             size;
  atomic_bool        released;
  struct WaylandCursorBuffer * next;
};

static void waylandSetPointerLocked(LG_DSPointer pointer);
static bool waylandShowGuestCursorLocked(bool show, bool visible,
    float scale, float pixelScale, int rotate);

static const uint32_t cursorBitmap[] = {
  0x000000, 0x000000, 0x000000, 0x000000,
  0x000000, 0xFFFFFF, 0xFFFFFF, 0x000000,
  0x000000, 0xFFFFFF, 0xFFFFFF, 0x000000,
  0x000000, 0x000000, 0x000000, 0x000000,
};

static struct wl_buffer * createSquareCursorBuffer(void)
{
  int fd = memfd_create("lg-cursor", 0);
  if (fd < 0)
  {
    DEBUG_ERROR("Failed to create cursor shared memory: %d", errno);
    return NULL;
  }

  struct wl_buffer * result = NULL;

  if (ftruncate(fd, sizeof cursorBitmap) < 0)
  {
    DEBUG_ERROR("Failed to ftruncate cursor shared memory: %d", errno);
    goto fail;
  }

  void * shm_data = mmap(NULL, sizeof cursorBitmap, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (shm_data == MAP_FAILED)
  {
    DEBUG_ERROR("Failed to map memory for cursor: %d", errno);
    goto fail;
  }

  struct wl_shm_pool * pool = wl_shm_create_pool(wlWm.shm, fd, sizeof cursorBitmap);
  result = wl_shm_pool_create_buffer(pool, 0, 4, 4, 16, WL_SHM_FORMAT_XRGB8888);
  wl_shm_pool_destroy(pool);

  memcpy(shm_data, cursorBitmap, sizeof cursorBitmap);
  munmap(shm_data, sizeof cursorBitmap);

fail:
  close(fd);
  return result;
}

static bool loadThemedCursor(const char * name, struct wl_surface ** surface,
    struct Point * hotspot)
{
  struct wl_cursor * cursor = wl_cursor_theme_get_cursor(wlWm.cursorTheme, name);
  if (!cursor)
    return false;

  struct wl_buffer * buffer = wl_cursor_image_get_buffer(cursor->images[0]);
  if (!buffer)
    return false;

  *surface = wl_compositor_create_surface(wlWm.compositor);
  if (!*surface)
    return NULL;

  wl_surface_attach(*surface, buffer, 0, 0);
  wl_surface_set_buffer_scale(*surface, wlWm.cursorScale);
  wl_surface_commit(*surface);

  *hotspot = (struct Point) {
    .x = cursor->images[0]->hotspot_x,
    .y = cursor->images[0]->hotspot_y,
  };
  return true;
}

static const char ** nameLists[LG_POINTER_COUNT] = {
  [LG_POINTER_ARROW      ] = (const char *[]) { "left_ptr", "arrow", NULL },
  [LG_POINTER_INPUT      ] = (const char *[]) { "text", "xterm", "ibeam", NULL },
  [LG_POINTER_MOVE       ] = (const char *[]) {
    "move", "4498f0e0c1937ffe01fd06f973665830", "9081237383d90e509aa00f00170e968f", NULL
  },
  [LG_POINTER_RESIZE_NS  ] = (const char *[]) {
    "sb_v_double_arrow", "size_ver", "v_double_arrow",
    "2870a09082c103050810ffdffffe0204", "00008160000006810000408080010102", NULL
  },
  [LG_POINTER_RESIZE_EW  ] = (const char *[]) {
    "sb_h_double_arrow", "size_hor", "h_double_arrow",
    "14fef782d02440884392942c11205230", "028006030e0e7ebffc7f7070c0600140", NULL
  },
  [LG_POINTER_RESIZE_NESW] = (const char *[]) {
    "fd_double_arrow", "size_bdiag", "fcf1c3c7cd4491d801f1e1c78f100000", NULL
  },
  [LG_POINTER_RESIZE_NWSE] = (const char *[]) {
    "bd_double_arrow", "size_fdiag", "c7088f0f3e6c8088236ef8e1e3e70000", NULL
  },
  [LG_POINTER_HAND       ] = (const char *[]) {
    "hand", "pointing_hand", "hand1", "hand2", "pointer",
    "e29285e634086352946a0e7090d73106", "9d800788f1b08800ae810202380a0822", NULL
  },
  [LG_POINTER_NOT_ALLOWED] = (const char *[]) { "crossed_circle", "not-allowed", NULL },
};

static void reloadCursors(void)
{
  if (wlWm.cursorTheme)
    for (LG_DSPointer pointer = LG_POINTER_ARROW; pointer < LG_POINTER_COUNT; ++pointer)
      for (const char ** names = nameLists[pointer]; *names; ++names)
        if (loadThemedCursor(*names, wlWm.cursors + pointer, wlWm.cursorHot + pointer))
          break;
}

bool waylandCursorInit(void)
{
  LG_LOCK_INIT(wlWm.guestCursorLock);
  if (!wlWm.compositor)
  {
    DEBUG_ERROR("Compositor missing wl_compositor, will not proceed");
    return false;
  }

  wlWm.guestCursorSurface = wl_compositor_create_surface(wlWm.compositor);

  wlWm.cursorSquareBuffer = createSquareCursorBuffer();
  if (wlWm.cursorSquareBuffer)
  {
    wlWm.cursors[LG_POINTER_SQUARE]   = wl_compositor_create_surface(wlWm.compositor);
    wlWm.cursorHot[LG_POINTER_SQUARE] = (struct Point) { 2, 2 };
    wl_surface_attach(wlWm.cursors[LG_POINTER_SQUARE], wlWm.cursorSquareBuffer, 0, 0);
    wl_surface_commit(wlWm.cursors[LG_POINTER_SQUARE]);
  }

  wlWm.cursorThemeName = getenv("XCURSOR_THEME");
  wlWm.cursorSize      = 24;

  const char * cursorSizeEnv = getenv("XCURSOR_SIZE");
  if (cursorSizeEnv)
  {
    int size = atoi(cursorSizeEnv);
    if (size)
      wlWm.cursorSize = size;
  }

  wlWm.cursorTheme = wl_cursor_theme_load(wlWm.cursorThemeName, wlWm.cursorSize, wlWm.shm);
  wlWm.cursorScale = 1;
  reloadCursors();

  return true;
}

void waylandCursorFree(void)
{
  for (int i = 0; i < LG_POINTER_COUNT; ++i)
    if (wlWm.cursors[i])
      wl_surface_destroy(wlWm.cursors[i]);
  if (wlWm.cursorTheme)
    wl_cursor_theme_destroy(wlWm.cursorTheme);
  if (wlWm.cursorSquareBuffer)
    wl_buffer_destroy(wlWm.cursorSquareBuffer);

  if (wlWm.guestCursorSurface)
    wl_surface_destroy(wlWm.guestCursorSurface);

  struct WaylandCursorBuffer * entry = wlWm.guestCursorBuffers;
  while (entry)
  {
    struct WaylandCursorBuffer * next = entry->next;
    wl_buffer_destroy(entry->buffer);
    munmap(entry->data, entry->size);
    free(entry);
    entry = next;
  }
  free(wlWm.guestCursorData);
  wlWm.guestCursorData = NULL;
}

void waylandCursorScaleChange(void)
{
  int newScale = waylandScaleCeil(wlWm.scale);
  MTRACE("scale old=%d new=%d ratio=%d/%d pointer=%d",
      wlWm.cursorScale, newScale, wlWm.scale.num, wlWm.scale.den,
      wlWm.cursorId);
  if (newScale == wlWm.cursorScale)
    return;

  struct wl_cursor_theme * new = wl_cursor_theme_load(wlWm.cursorThemeName,
      wlWm.cursorSize * newScale, wlWm.shm);

  if (!new)
  {
    MTRACE("scale drop=theme new=%d", newScale);
    return;
  }

  LG_LOCK(wlWm.guestCursorLock);

  struct wl_surface * old[LG_POINTER_COUNT];
  memcpy(old, wlWm.cursors, sizeof(old));
  memset(wlWm.cursors, 0, sizeof(wlWm.cursors));

  /* the diagnostic cursor is not part of the cursor theme */
  wlWm.cursors[LG_POINTER_SQUARE] = old[LG_POINTER_SQUARE];
  old[LG_POINTER_SQUARE]          = NULL;

  if (wlWm.cursorTheme)
    wl_cursor_theme_destroy(wlWm.cursorTheme);

  wlWm.cursorTheme = new;
  wlWm.cursorScale = newScale;
  reloadCursors();

  const bool guestCursor = wlWm.guestCursorActive;
  waylandSetPointerLocked(wlWm.cursorId);
  if (guestCursor)
    waylandShowGuestCursorLocked(true, wlWm.guestCursorVisible,
        wlWm.guestCursorImage.scale, wlWm.guestCursorImage.pixelScale,
        wlWm.guestCursorImage.rotate);

  LG_UNLOCK(wlWm.guestCursorLock);

  for (int i = 0; i < LG_POINTER_COUNT; ++i)
    if (old[i])
      wl_surface_destroy(old[i]);
}

static void waylandSetPointerLocked(LG_DSPointer pointer)
{
  wlWm.cursorId = pointer;
  if (wlWm.guestCursorActive)
  {
    wlWm.guestCursorActive  = false;
    wlWm.guestCursorApplied = false;
  }

  wlWm.cursor     = wlWm.cursors[pointer];
  wlWm.cursorHotX = wlWm.cursorHot[pointer].x;
  wlWm.cursorHotY = wlWm.cursorHot[pointer].y;
  MTRACE("set id=%d surface=%p hot=%d,%d scale=%d entered=%d",
      pointer, (void *)wlWm.cursor, wlWm.cursorHotX, wlWm.cursorHotY,
      wlWm.cursorScale, wlWm.input.pointerInSurface);
  if (wlWm.pointer)
    wl_pointer_set_cursor(wlWm.pointer, wlWm.pointerEnterSerial, wlWm.cursor, wlWm.cursorHotX, wlWm.cursorHotY);
}

void waylandSetPointer(LG_DSPointer pointer)
{
  LG_LOCK(wlWm.guestCursorLock);
  waylandSetPointerLocked(pointer);
  LG_UNLOCK(wlWm.guestCursorLock);
}

static void guestCursorBufferRelease(void * data, struct wl_buffer * buffer)
{
  struct WaylandCursorBuffer * entry = data;
  atomic_store_explicit(
      &entry->released, true, memory_order_release);
}

static const struct wl_buffer_listener guestCursorBufferListener =
{
  .release = guestCursorBufferRelease,
};

static void guestCursorBufferSweep(void)
{
  struct WaylandCursorBuffer ** link = &wlWm.guestCursorBuffers;
  while (*link)
  {
    struct WaylandCursorBuffer * entry = *link;
    if (!atomic_load_explicit(
          &entry->released, memory_order_acquire))
    {
      link = &entry->next;
      continue;
    }

    if (entry->buffer == wlWm.guestCursorBuffer)
    {
      link = &entry->next;
      continue;
    }

    *link = entry->next;
    wl_buffer_destroy(entry->buffer);
    munmap(entry->data, entry->size);
    free(entry);
  }
}

static struct wl_buffer * guestCursorBufferCreate(
    const LG_CursorBitmap * bitmap)
{
  const size_t stride = (size_t)bitmap->width * sizeof(uint32_t);
  const size_t size   = stride * (size_t)bitmap->height;

  int fd = memfd_create("lg-guest-cursor", 0);
  if (fd < 0)
  {
    DEBUG_ERROR("Failed to create the guest cursor shared memory: %d",
        errno);
    return NULL;
  }

  if (ftruncate(fd, size) < 0)
  {
    DEBUG_ERROR("Failed to size the guest cursor shared memory: %d",
        errno);
    close(fd);
    return NULL;
  }

  void * data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (data == MAP_FAILED)
  {
    DEBUG_ERROR("Failed to map the guest cursor shared memory: %d", errno);
    close(fd);
    return NULL;
  }

  memcpy(data, bitmap->pixels, size);

  struct wl_shm_pool * pool = wl_shm_create_pool(wlWm.shm, fd, size);
  if (!pool)
  {
    munmap(data, size);
    close(fd);
    return NULL;
  }

  struct wl_buffer * buffer = wl_shm_pool_create_buffer(pool, 0,
      bitmap->width, bitmap->height, stride, WL_SHM_FORMAT_ARGB8888);
  wl_shm_pool_destroy(pool);
  close(fd);

  if (!buffer)
  {
    munmap(data, size);
    return NULL;
  }

  struct WaylandCursorBuffer * entry = calloc(1, sizeof(*entry));
  if (!entry)
  {
    wl_buffer_destroy(buffer);
    munmap(data, size);
    return NULL;
  }

  entry->buffer = buffer;
  entry->data   = data;
  entry->size   = size;
  atomic_init(&entry->released, false);
  entry->next = wlWm.guestCursorBuffers;
  wlWm.guestCursorBuffers = entry;
  wl_buffer_add_listener(buffer, &guestCursorBufferListener, entry);
  return buffer;
}

static bool waylandApplyGuestCursor(bool visible)
{
  guestCursorBufferSweep();

  if (!visible)
  {
    int bufferScale = wlWm.cursorScale > 0 ? wlWm.cursorScale : 1;
    const int pixelScale = (int)lroundf(
        wlWm.guestCursorImage.pixelScale > 0.0f ?
          wlWm.guestCursorImage.pixelScale : 1.0f);
    if (pixelScale > bufferScale)
      bufferScale = pixelScale;

    wlWm.cursor     = NULL;
    wlWm.cursorHotX = 0;
    wlWm.cursorHotY = 0;
    wlWm.guestCursorBufScale      = bufferScale;
    wlWm.guestCursorAppliedScale  = wlWm.guestCursorImage.scale;
    wlWm.guestCursorAppliedRotate = wlWm.guestCursorImage.rotate;
    wlWm.guestCursorShownVisible  = false;
    wlWm.guestCursorApplied       = true;
    wlWm.guestCursorDirty         = false;
    if (wlWm.pointer)
      wl_pointer_set_cursor(wlWm.pointer, wlWm.pointerEnterSerial,
          NULL, 0, 0);
    return true;
  }

  int bufferScale = wlWm.cursorScale > 0 ? wlWm.cursorScale : 1;
  const int pixelScale = (int)lroundf(
      wlWm.guestCursorImage.pixelScale > 0.0f ?
        wlWm.guestCursorImage.pixelScale : 1.0f);
  if (pixelScale > bufferScale)
    bufferScale = pixelScale;

  LG_DSCursorImage image = wlWm.guestCursorImage;
  const float appliedScale = image.scale;
  image.scale     *= (float)bufferScale;
  image.pixelScale = 1.0f;

  LG_CursorBitmap bitmap;
  if (!lg_cursorBitmapBuild(&image, &bitmap))
  {
    DEBUG_ERROR("Failed to decode the guest cursor image");
    return false;
  }

  struct wl_buffer * buffer = guestCursorBufferCreate(&bitmap);
  if (!buffer)
  {
    lg_cursorBitmapFree(&bitmap);
    return false;
  }

  if (!wlWm.guestCursorSurface)
    wlWm.guestCursorSurface = wl_compositor_create_surface(
        wlWm.compositor);
  if (!wlWm.guestCursorSurface)
  {
    lg_cursorBitmapFree(&bitmap);
    return false;
  }

  wl_surface_set_buffer_scale(wlWm.guestCursorSurface, bufferScale);
  wl_surface_attach(wlWm.guestCursorSurface, buffer, 0, 0);
  if (wl_proxy_get_version((struct wl_proxy *)wlWm.guestCursorSurface) >=
      WL_SURFACE_DAMAGE_BUFFER_SINCE_VERSION)
    wl_surface_damage_buffer(wlWm.guestCursorSurface, 0, 0,
        bitmap.width, bitmap.height);
  else
    wl_surface_damage(wlWm.guestCursorSurface, 0, 0,
        (bitmap.width  + bufferScale - 1) / bufferScale,
        (bitmap.height + bufferScale - 1) / bufferScale);
  wl_surface_commit(wlWm.guestCursorSurface);
  wlWm.guestCursorBuffer = buffer;

  const int hotspotX = (int)lroundf(
      (float)bitmap.hotspotX / (float)bufferScale);
  const int hotspotY = (int)lroundf(
      (float)bitmap.hotspotY / (float)bufferScale);

  wlWm.cursor                  = wlWm.guestCursorSurface;
  wlWm.cursorHotX              = hotspotX;
  wlWm.cursorHotY               = hotspotY;
  wlWm.guestCursorBufScale      = bufferScale;
  wlWm.guestCursorAppliedScale  = appliedScale;
  wlWm.guestCursorAppliedRotate = image.rotate;
  wlWm.guestCursorShownVisible  = true;
  wlWm.guestCursorApplied       = true;
  wlWm.guestCursorDirty         = false;

  lg_cursorBitmapFree(&bitmap);

  if (wlWm.pointer)
    wl_pointer_set_cursor(wlWm.pointer, wlWm.pointerEnterSerial,
        wlWm.cursor, wlWm.cursorHotX, wlWm.cursorHotY);
  return true;
}

bool waylandSetGuestCursor(const LG_DSCursorImage * image)
{
  if (!image || !image->data ||
      image->width <= 0 || image->height <= 0 || image->pitch <= 0)
    return false;

  if (image->type != LG_DS_CURSOR_COLOR &&
      image->type != LG_DS_CURSOR_MONOCHROME &&
      image->type != LG_DS_CURSOR_MASKED_COLOR)
    return false;

  const size_t size = (size_t)image->height * (size_t)image->pitch;
  if (!size)
    return false;

  LG_LOCK(wlWm.guestCursorLock);
  if (size > wlWm.guestCursorDataSize)
  {
    uint8_t * data = realloc(wlWm.guestCursorData, size);
    if (!data)
    {
      LG_UNLOCK(wlWm.guestCursorLock);
      DEBUG_ERROR("Failed to allocate the guest cursor image");
      return false;
    }

    wlWm.guestCursorData     = data;
    wlWm.guestCursorDataSize = size;
  }

  memcpy(wlWm.guestCursorData, image->data, size);
  wlWm.guestCursorImage      = *image;
  wlWm.guestCursorImage.data = wlWm.guestCursorData;
  wlWm.guestCursorValid      = true;
  wlWm.guestCursorDirty      = true;
  LG_UNLOCK(wlWm.guestCursorLock);
  return true;
}

static bool waylandShowGuestCursorLocked(bool show, bool visible, float scale,
    float pixelScale, int rotate)
{
  wlWm.guestCursorVisible = visible;

  if (!show)
  {
    if (!wlWm.guestCursorActive)
      return true;

    waylandSetPointerLocked(wlWm.cursorId);
    return true;
  }

  if (!wlWm.guestCursorValid)
    return false;

  wlWm.guestCursorImage.scale      = scale;
  wlWm.guestCursorImage.pixelScale = pixelScale;
  wlWm.guestCursorImage.rotate     = rotate;

  int bufferScale = wlWm.cursorScale > 0 ? wlWm.cursorScale : 1;
  const int requestedPixelScale = (int)lroundf(
      wlWm.guestCursorImage.pixelScale > 0.0f ?
        wlWm.guestCursorImage.pixelScale : 1.0f);
  if (requestedPixelScale > bufferScale)
    bufferScale = requestedPixelScale;

  const bool needsApply =
    !wlWm.guestCursorActive ||
    !wlWm.guestCursorApplied ||
    wlWm.guestCursorDirty ||
    wlWm.guestCursorShownVisible != visible ||
    wlWm.guestCursorBufScale != bufferScale ||
    wlWm.guestCursorAppliedScale != wlWm.guestCursorImage.scale ||
    wlWm.guestCursorAppliedRotate != wlWm.guestCursorImage.rotate;

  wlWm.guestCursorActive = true;
  if (!needsApply)
    return true;

  MTRACE("guest show=%d visible=%d scale=%d dirty=%d",
      show, visible, bufferScale, wlWm.guestCursorDirty);

  if (!waylandApplyGuestCursor(visible))
  {
    wlWm.guestCursorActive = false;
    return false;
  }

  return true;
}

bool waylandShowGuestCursor(bool show, bool visible, float scale,
    float pixelScale, int rotate)
{
  LG_LOCK(wlWm.guestCursorLock);
  const bool result = waylandShowGuestCursorLocked(show, visible, scale,
      pixelScale, rotate);
  LG_UNLOCK(wlWm.guestCursorLock);
  return result;
}
