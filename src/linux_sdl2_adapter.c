#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "linux_sdl2_internal.h"
#include "clock_api.h"
#include "device.h"
#include "paddle.h"
#include "resources.h"
#include <SDL2/SDL.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

#define LOGICAL_W 640
#define LOGICAL_H 480
#define MSG_QUEUE_CAP 256

/* =========================================================================
 * SDL2 Window & Renderer State
 * ========================================================================= */

static SDL_Window *sdl_window = NULL;
static SDL_Renderer *sdl_renderer = NULL;
static SDL_Texture *sdl_texture = NULL;
static uint32_t framebuffer_argb[LOGICAL_W * LOGICAL_H];
static SDL_Rect present_rect = {0, 0, LOGICAL_W, LOGICAL_H};
static int window_fullscreen = 0;
static int dummy_video = 0;
static int sdl_video_initialized = 0;
static DxBallWindowProc registered_wnd_proc = NULL;
static int last_mouse_lx = LOGICAL_W / 2;
static int last_mouse_ly = LOGICAL_H / 2;
static uint64_t start_mono_ns = 0;
static uint64_t last_flip_ns = 0;
static int smoke_frame_count = 0;
static int smoke_exit_posted = 0;
static uint32_t last_palette_present_ms = 0;

/* Single-instance lock */
static int lock_fd = -1;
static char lock_path[256];

/* =========================================================================
 * Monotonic Clock (avoiding 32-bit QPC overflow in clock.cpp)
 * ========================================================================= */

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static DxBallUInt DXBALL_DDCALL linux_time_ms(void)
{
    if (start_mono_ns == 0) start_mono_ns = monotonic_ns();
    return (DxBallUInt)((monotonic_ns() - start_mono_ns) / 1000000ULL);
}

static DxBallInt DXBALL_DDCALL linux_clock_freq(DxBallCounter *out)
{
    if (out != NULL) {
        out->low = 1000000U;
        out->high = 0;
    }
    return 1;
}

static DxBallInt DXBALL_DDCALL linux_clock_counter(DxBallCounter *out)
{
    uint64_t us;
    if (start_mono_ns == 0) start_mono_ns = monotonic_ns();
    us = (monotonic_ns() - start_mono_ns) / 1000ULL;
    if (out != NULL) {
        out->low = (DxBallUInt)(us & 0xFFFFFFFFULL);
        out->high = (DxBallInt)(us >> 32);
    }
    return 1;
}

/* =========================================================================
 * DirectDraw 1 Software Surface / Palette / Clipper Backend
 * ========================================================================= */

typedef struct LinuxDDPalette {
    DxBallDDPalette base;
    int ref_count;
    DxBallPaletteEntry entries[256];
} LinuxDDPalette;

typedef struct LinuxDDSurface LinuxDDSurface;
struct LinuxDDSurface {
    DxBallDDSurface base;
    int ref_count;
    int is_primary;
    int is_backbuffer;
    DxBallUInt width;
    DxBallUInt height;
    DxBallInt pitch;
    DxBallByte *pixels;
    int has_color_key;
    DxBallByte key_low;
    DxBallByte key_high;
    LinuxDDSurface *attached_back;
    LinuxDDPalette *palette;
};

typedef struct LinuxDDClipper {
    DxBallDDClipper base;
    int ref_count;
    DxBallHandle window;
} LinuxDDClipper;

typedef struct LinuxDDraw {
    DxBallDDraw base;
    int ref_count;
} LinuxDDraw;

static LinuxDDSurface *active_primary_surface = NULL;
static LinuxDDPalette *active_palette = NULL;

static void update_present_rect(void)
{
    int ww = LOGICAL_W, wh = LOGICAL_H;
    float scale_x, scale_y, scale;
    int dw, dh;
    if (sdl_renderer == NULL) return;
    SDL_GetRendererOutputSize(sdl_renderer, &ww, &wh);
    if (ww <= 0 || wh <= 0) {
        present_rect.x = 0;
        present_rect.y = 0;
        present_rect.w = LOGICAL_W;
        present_rect.h = LOGICAL_H;
        return;
    }
    scale_x = (float)ww / (float)LOGICAL_W;
    scale_y = (float)wh / (float)LOGICAL_H;
    scale = (scale_x < scale_y) ? scale_x : scale_y;
    dw = (int)((float)LOGICAL_W * scale + 0.5f);
    dh = (int)((float)LOGICAL_H * scale + 0.5f);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    present_rect.x = (ww - dw) / 2;
    present_rect.y = (wh - dh) / 2;
    present_rect.w = dw;
    present_rect.h = dh;
}

static void map_window_to_logical(int wx, int wy, int *lx, int *ly)
{
    int ww = LOGICAL_W, wh = LOGICAL_H;
    int rw = LOGICAL_W, rh = LOGICAL_H;
    float ox, oy;
    if (sdl_window != NULL && sdl_renderer != NULL) {
        SDL_GetWindowSize(sdl_window, &ww, &wh);
        SDL_GetRendererOutputSize(sdl_renderer, &rw, &rh);
    }
    if (ww <= 0) ww = LOGICAL_W;
    if (wh <= 0) wh = LOGICAL_H;
    ox = (float)wx * ((float)rw / (float)ww);
    oy = (float)wy * ((float)rh / (float)wh);

    update_present_rect();
    if (present_rect.w > 0 && present_rect.h > 0) {
        *lx = (int)((ox - (float)present_rect.x) * (float)LOGICAL_W / (float)present_rect.w);
        *ly = (int)((oy - (float)present_rect.y) * (float)LOGICAL_H / (float)present_rect.h);
    } else {
        *lx = wx;
        *ly = wy;
    }
    if (*lx < 0) *lx = 0;
    if (*lx >= LOGICAL_W) *lx = LOGICAL_W - 1;
    if (*ly < 0) *ly = 0;
    if (*ly >= LOGICAL_H) *ly = LOGICAL_H - 1;
}

void dxball_linux_present_now(void)
{
    const LinuxDDSurface *src = active_primary_surface;
    const DxBallPaletteEntry *pal;
    uint32_t lut[256];
    int i, y, x;

    if (sdl_renderer == NULL || sdl_texture == NULL || src == NULL || src->pixels == NULL) {
        return;
    }

    pal = (src->palette != NULL) ? src->palette->entries :
          (active_palette != NULL) ? active_palette->entries : dxball_live_palette;

    for (i = 0; i < 256; ++i) {
        lut[i] = 0xFF000000U |
                 ((uint32_t)pal[i].red << 16) |
                 ((uint32_t)pal[i].green << 8) |
                 ((uint32_t)pal[i].blue);
    }

    {
        int copy_w = (int)((src->width < LOGICAL_W) ? src->width : LOGICAL_W);
        int copy_h = (int)((src->height < LOGICAL_H) ? src->height : LOGICAL_H);
        for (y = 0; y < copy_h; ++y) {
            const DxBallByte *row = src->pixels + y * src->pitch;
            uint32_t *dst = framebuffer_argb + y * LOGICAL_W;
            for (x = 0; x < copy_w; ++x) {
                dst[x] = lut[row[x]];
            }
        }
    }

    update_present_rect();
    SDL_UpdateTexture(sdl_texture, NULL, framebuffer_argb, LOGICAL_W * (int)sizeof(uint32_t));
    SDL_SetRenderDrawColor(sdl_renderer, 0, 0, 0, 255);
    SDL_RenderClear(sdl_renderer);
    SDL_RenderCopy(sdl_renderer, sdl_texture, NULL, &present_rect);
    SDL_RenderPresent(sdl_renderer);
}

static DxBallUInt DXBALL_DDCALL pal_release(DxBallDDPalette *self)
{
    LinuxDDPalette *p = (LinuxDDPalette *)self;
    if (p == NULL) return 0;
    if (--p->ref_count > 0) return (DxBallUInt)p->ref_count;
    if (active_palette == p) active_palette = NULL;
    if (active_primary_surface != NULL && active_primary_surface->palette == p) {
        active_primary_surface->palette = NULL;
    }
    free(p);
    return 0;
}

static DxBallInt DXBALL_DDCALL pal_set_entries(DxBallDDPalette *self,
    DxBallUInt flags, DxBallUInt first, DxBallUInt count, DxBallPaletteEntry *entries)
{
    LinuxDDPalette *p = (LinuxDDPalette *)self;
    DxBallUInt i;
    uint32_t now_ms;
    (void)flags;
    if (p == NULL || entries == NULL || first >= 256) return 0;
    if (first + count > 256) count = 256 - first;
    for (i = 0; i < count; ++i) {
        p->entries[first + i] = entries[i];
    }
    now_ms = linux_time_ms();
    if (now_ms - last_palette_present_ms >= 8 || dxball_linux_config.headless) {
        last_palette_present_ms = now_ms;
        dxball_linux_present_now();
    }
    return 0;
}

static const DxBallDDPaletteVTable palette_vtable = {
    {NULL, NULL, (DxBallUnknownDDMethod)pal_release, NULL, NULL, NULL},
    pal_set_entries
};

static DxBallUInt DXBALL_DDCALL surf_release(DxBallDDSurface *self)
{
    LinuxDDSurface *s = (LinuxDDSurface *)self;
    if (s == NULL) return 0;
    if (--s->ref_count > 0) return (DxBallUInt)s->ref_count;
    if (s->attached_back != NULL) {
        surf_release(&s->attached_back->base);
        s->attached_back = NULL;
    }
    if (active_primary_surface == s) active_primary_surface = NULL;
    free(s->pixels);
    free(s);
    return 0;
}

static DxBallInt DXBALL_DDCALL surf_blt(DxBallDDSurface *self, DxBallRect *dst_rect,
    DxBallDDSurface *src_iface, DxBallRect *src_rect, DxBallUInt flags, void *blt_fx)
{
    LinuxDDSurface *dst = (LinuxDDSurface *)self;
    LinuxDDSurface *src = (LinuxDDSurface *)src_iface;
    DxBallRect dr, sr;
    int dw, dh, sw, sh, y, x;
    int use_key = (flags & 0x8000U) != 0; /* DDBLT_KEYSRC */

    if (dst == NULL || dst->pixels == NULL) return -1;

    if (dst_rect != NULL) dr = *dst_rect;
    else { dr.left = 0; dr.top = 0; dr.right = (DxBallInt)dst->width; dr.bottom = (DxBallInt)dst->height; }

    /* DDBLT_COLORFILL (0x400) */
    if ((flags & 0x400U) != 0 && blt_fx != NULL) {
        const DxBallColorFillFx *fx = (const DxBallColorFillFx *)blt_fx;
        DxBallByte fill = (DxBallByte)(fx->fill_color & 0xFFU);
        if (dr.left < 0) dr.left = 0;
        if (dr.top < 0) dr.top = 0;
        if (dr.right > (DxBallInt)dst->width) dr.right = (DxBallInt)dst->width;
        if (dr.bottom > (DxBallInt)dst->height) dr.bottom = (DxBallInt)dst->height;
        if (dr.right > dr.left && dr.bottom > dr.top) {
            for (y = dr.top; y < dr.bottom; ++y) {
                memset(dst->pixels + y * dst->pitch + dr.left, fill, (size_t)(dr.right - dr.left));
            }
        }
        return 0;
    }

    if (src == NULL || src->pixels == NULL) return 0;

    if (src_rect != NULL) sr = *src_rect;
    else { sr.left = 0; sr.top = 0; sr.right = (DxBallInt)src->width; sr.bottom = (DxBallInt)src->height; }

    dw = dr.right - dr.left;
    dh = dr.bottom - dr.top;
    sw = sr.right - sr.left;
    sh = sr.bottom - sr.top;
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return 0;

    /* Fast unscaled blit with clipping and overlap safety */
    if (dw == sw && dh == sh) {
        if (dr.left < 0) { sr.left -= dr.left; dr.left = 0; }
        if (dr.top < 0) { sr.top -= dr.top; dr.top = 0; }
        if (dr.right > (DxBallInt)dst->width) { sr.right -= (dr.right - (DxBallInt)dst->width); dr.right = (DxBallInt)dst->width; }
        if (dr.bottom > (DxBallInt)dst->height) { sr.bottom -= (dr.bottom - (DxBallInt)dst->height); dr.bottom = (DxBallInt)dst->height; }
        if (sr.left < 0) { dr.left -= sr.left; sr.left = 0; }
        if (sr.top < 0) { dr.top -= sr.top; sr.top = 0; }
        if (sr.right > (DxBallInt)src->width) { dr.right -= (sr.right - (DxBallInt)src->width); sr.right = (DxBallInt)src->width; }
        if (sr.bottom > (DxBallInt)src->height) { dr.bottom -= (sr.bottom - (DxBallInt)src->height); sr.bottom = (DxBallInt)src->height; }

        dw = dr.right - dr.left;
        dh = dr.bottom - dr.top;
        if (dw <= 0 || dh <= 0) return 0;

        if (!use_key || !src->has_color_key) {
            if (dst == src && dr.top > sr.top) {
                for (y = dh - 1; y >= 0; --y) {
                    memmove(dst->pixels + (dr.top + y) * dst->pitch + dr.left,
                            src->pixels + (sr.top + y) * src->pitch + sr.left,
                            (size_t)dw);
                }
            } else {
                for (y = 0; y < dh; ++y) {
                    memmove(dst->pixels + (dr.top + y) * dst->pitch + dr.left,
                            src->pixels + (sr.top + y) * src->pitch + sr.left,
                            (size_t)dw);
                }
            }
        } else {
            DxBallByte kl = src->key_low, kh = src->key_high;
            for (y = 0; y < dh; ++y) {
                const DxBallByte *sp = src->pixels + (sr.top + y) * src->pitch + sr.left;
                DxBallByte *dp = dst->pixels + (dr.top + y) * dst->pitch + dr.left;
                for (x = 0; x < dw; ++x) {
                    DxBallByte c = sp[x];
                    if (c < kl || c > kh) dp[x] = c;
                }
            }
        }
        return 0;
    }

    /* Nearest-neighbor stretched blit */
    {
        int x0 = dr.left < 0 ? 0 : dr.left;
        int y0 = dr.top < 0 ? 0 : dr.top;
        int x1 = dr.right > (DxBallInt)dst->width ? (DxBallInt)dst->width : dr.right;
        int y1 = dr.bottom > (DxBallInt)dst->height ? (DxBallInt)dst->height : dr.bottom;
        DxBallByte kl = src->key_low, kh = src->key_high;

        for (y = y0; y < y1; ++y) {
            int sy = sr.top + (int)(((long long)(y - dr.top) * sh) / dh);
            const DxBallByte *sp;
            DxBallByte *dp;
            if (sy < 0 || sy >= (DxBallInt)src->height) continue;
            sp = src->pixels + sy * src->pitch;
            dp = dst->pixels + y * dst->pitch;
            for (x = x0; x < x1; ++x) {
                int sx = sr.left + (int)(((long long)(x - dr.left) * sw) / dw);
                DxBallByte c;
                if (sx < 0 || sx >= (DxBallInt)src->width) continue;
                c = sp[sx];
                if (!use_key || !src->has_color_key || c < kl || c > kh) {
                    dp[x] = c;
                }
            }
        }
    }
    return 0;
}

static DxBallInt DXBALL_DDCALL surf_blt_fast(DxBallDDSurface *self,
    DxBallUInt x, DxBallUInt y, DxBallDDSurface *src_iface, DxBallRect *src_rect, DxBallUInt flags)
{
    LinuxDDSurface *dst = (LinuxDDSurface *)self;
    LinuxDDSurface *src = (LinuxDDSurface *)src_iface;
    DxBallRect sr, dr;
    DxBallUInt blt_flags = 0;

    if (dst == NULL || src == NULL) return -1;
    if (src_rect != NULL) sr = *src_rect;
    else { sr.left = 0; sr.top = 0; sr.right = (DxBallInt)src->width; sr.bottom = (DxBallInt)src->height; }

    dr.left = (DxBallInt)x;
    dr.top = (DxBallInt)y;
    dr.right = dr.left + (sr.right - sr.left);
    dr.bottom = dr.top + (sr.bottom - sr.top);

    if (flags & 0x01U) blt_flags |= 0x8000U; /* DDBLTFAST_SRCCOLORKEY -> DDBLT_KEYSRC */
    return surf_blt(self, &dr, src_iface, &sr, blt_flags, NULL);
}

static DxBallInt DXBALL_DDCALL surf_flip(DxBallDDSurface *self,
    DxBallDDSurface *target, DxBallUInt flags)
{
    LinuxDDSurface *primary = (LinuxDDSurface *)self;
    (void)target;
    (void)flags;

    if (primary != NULL && primary->attached_back != NULL) {
        DxBallByte *tmp = primary->pixels;
        primary->pixels = primary->attached_back->pixels;
        primary->attached_back->pixels = tmp;
    }

    dxball_linux_present_now();

    if (!dxball_linux_config.headless) {
        uint64_t now_ns = monotonic_ns();
        uint64_t target_ns = last_flip_ns + 16666667ULL; /* Authentic ~60 Hz DX-Ball pacing */
        if (last_flip_ns != 0 && now_ns < target_ns) {
            uint64_t rem_ms = (target_ns - now_ns) / 1000000ULL;
            if (rem_ms > 0 && rem_ms <= 20) SDL_Delay((Uint32)rem_ms);
            now_ns = monotonic_ns();
        }
        last_flip_ns = now_ns;
    }

    if (dxball_linux_config.smoke_frames > 0 && !smoke_exit_posted) {
        smoke_frame_count++;
        if (smoke_frame_count >= dxball_linux_config.smoke_frames) {
            smoke_exit_posted = 1;
            dxball_window_post_message(dxball_main_window, 0x10 /* WM_CLOSE */, 0, 0);
        }
    }
    return 0;
}

static DxBallInt DXBALL_DDCALL surf_get_attached(DxBallDDSurface *self,
    const DxBallUInt *caps, DxBallDDSurface **out)
{
    LinuxDDSurface *s = (LinuxDDSurface *)self;
    (void)caps;
    if (s == NULL || s->attached_back == NULL || out == NULL) return -1;
    s->attached_back->ref_count++;
    *out = &s->attached_back->base;
    return 0;
}

static DxBallInt DXBALL_DDCALL surf_get_blt_status(DxBallDDSurface *self, DxBallUInt flags)
{
    (void)self;
    (void)flags;
    return 0;
}

static DxBallInt DXBALL_DDCALL surf_get_desc(DxBallDDSurface *self, DxBallSurfaceDesc *desc)
{
    LinuxDDSurface *s = (LinuxDDSurface *)self;
    if (s == NULL || desc == NULL) return -1;
    desc->width = s->width;
    desc->height = s->height;
    desc->pitch = s->pitch;
    desc->flags |= 0x0E;
    desc->pixel_format[0] = 32;
    desc->pixel_format[1] = 0x20; /* DDPF_PALETTEINDEXED8 */
    desc->pixel_format[3] = 8;
    return 0;
}

static DxBallInt DXBALL_DDCALL surf_lock(DxBallDDSurface *self, DxBallRect *rect,
    DxBallSurfaceDesc *desc, DxBallUInt flags, void *event)
{
    LinuxDDSurface *s = (LinuxDDSurface *)self;
    (void)flags;
    (void)event;
    if (s == NULL || desc == NULL || s->pixels == NULL) return -1;
    desc->width = s->width;
    desc->height = s->height;
    desc->pitch = s->pitch;
    if (rect != NULL) {
        desc->pixels = s->pixels + rect->top * s->pitch + rect->left;
    } else {
        desc->pixels = s->pixels;
    }
    return 0;
}

static DxBallInt DXBALL_DDCALL surf_restore(DxBallDDSurface *self)
{
    (void)self;
    return 0;
}

static DxBallInt DXBALL_DDCALL surf_set_clipper(DxBallDDSurface *self, DxBallDDClipper *clipper)
{
    (void)self;
    (void)clipper;
    return 0;
}

static DxBallInt DXBALL_DDCALL surf_set_color_key(DxBallDDSurface *self,
    DxBallUInt flags, DxBallColorKey *key)
{
    LinuxDDSurface *s = (LinuxDDSurface *)self;
    if (s == NULL) return -1;
    if ((flags & 8) != 0 && key != NULL) {
        s->has_color_key = 1;
        s->key_low = (DxBallByte)(key->low & 0xFFU);
        s->key_high = (DxBallByte)(key->high & 0xFFU);
    }
    return 0;
}

static DxBallInt DXBALL_DDCALL surf_set_palette(DxBallDDSurface *self, DxBallDDPalette *pal)
{
    LinuxDDSurface *s = (LinuxDDSurface *)self;
    if (s == NULL) return -1;
    s->palette = (LinuxDDPalette *)pal;
    if (pal != NULL) active_palette = (LinuxDDPalette *)pal;
    return 0;
}

static DxBallInt DXBALL_DDCALL surf_unlock(DxBallDDSurface *self, void *ptr)
{
    LinuxDDSurface *s = (LinuxDDSurface *)self;
    (void)ptr;
    if (s != NULL && s->is_primary && dxball_draw_to_primary) {
        dxball_linux_present_now();
    }
    return 0;
}

static const DxBallDDSurfaceVTable surface_vtable = {
    NULL, NULL,
    surf_release,
    NULL, NULL,
    surf_blt,
    NULL,
    surf_blt_fast,
    {NULL, NULL, NULL},
    surf_flip,
    (DxBallUnknownDDMethod)surf_get_attached,
    surf_get_blt_status,
    {NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL},
    surf_get_desc,
    NULL, NULL,
    surf_lock,
    NULL,
    surf_restore,
    (DxBallUnknownDDMethod)surf_set_clipper,
    surf_set_color_key,
    NULL,
    surf_set_palette,
    surf_unlock
};

static LinuxDDSurface *alloc_surface(DxBallUInt w, DxBallUInt h, int is_primary, int is_back)
{
    LinuxDDSurface *s;
    if (w == 0) w = LOGICAL_W;
    if (h == 0) h = LOGICAL_H;
    s = (LinuxDDSurface *)calloc(1, sizeof(*s));
    if (s == NULL) return NULL;
    s->base.vtable = &surface_vtable;
    s->ref_count = 1;
    s->is_primary = is_primary;
    s->is_backbuffer = is_back;
    s->width = w;
    s->height = h;
    s->pitch = (DxBallInt)w;
    s->pixels = (DxBallByte *)calloc((size_t)w * (size_t)h, 1);
    if (s->pixels == NULL) {
        free(s);
        return NULL;
    }
    return s;
}

static DxBallInt DXBALL_DDCALL clip_set_window(DxBallDDClipper *self, DxBallUInt flags, size_t hwnd)
{
    LinuxDDClipper *c = (LinuxDDClipper *)self;
    (void)flags;
    if (c != NULL) c->window = (DxBallHandle)hwnd;
    return 0;
}

static const DxBallDDClipperVTable clipper_vtable = {
    {NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL},
    clip_set_window
};

static DxBallUInt DXBALL_DDCALL ddraw_release(DxBallDDraw *self)
{
    LinuxDDraw *d = (LinuxDDraw *)self;
    if (d == NULL) return 0;
    if (--d->ref_count > 0) return (DxBallUInt)d->ref_count;
    free(d);
    return 0;
}

static DxBallInt DXBALL_DDCALL ddraw_create_clipper(DxBallDDraw *self,
    DxBallUInt flags, DxBallDDClipper **out, void *outer)
{
    LinuxDDClipper *c;
    (void)self;
    (void)flags;
    (void)outer;
    if (out == NULL) return -1;
    c = (LinuxDDClipper *)calloc(1, sizeof(*c));
    if (c == NULL) return -1;
    c->base.vtable = &clipper_vtable;
    c->ref_count = 1;
    *out = &c->base;
    return 0;
}

static DxBallInt DXBALL_DDCALL ddraw_create_palette(DxBallDDraw *self,
    DxBallUInt flags, DxBallPaletteEntry *entries, DxBallDDPalette **out, void *outer)
{
    LinuxDDPalette *p;
    (void)self;
    (void)flags;
    (void)outer;
    if (out == NULL) return -1;
    p = (LinuxDDPalette *)calloc(1, sizeof(*p));
    if (p == NULL) return -1;
    p->base.vtable = &palette_vtable;
    p->ref_count = 1;
    if (entries != NULL) memcpy(p->entries, entries, sizeof(p->entries));
    active_palette = p;
    *out = &p->base;
    return 0;
}

static DxBallInt DXBALL_DDCALL ddraw_create_surface(DxBallDDraw *self,
    DxBallSurfaceDesc *desc, DxBallDDSurface **out, void *outer)
{
    LinuxDDSurface *s;
    int is_primary = 0;
    int want_back = 0;
    DxBallUInt w = LOGICAL_W, h = LOGICAL_H;
    (void)self;
    (void)outer;
    if (desc == NULL || out == NULL) return -1;

    if ((desc->flags & 1) != 0 && (desc->caps & 0x200) != 0) {
        is_primary = 1;
        if ((desc->caps & 0x18) == 0x18) want_back = 1;
    }
    if ((desc->flags & 2) != 0 && desc->height > 0) h = desc->height;
    if ((desc->flags & 4) != 0 && desc->width > 0) w = desc->width;

    s = alloc_surface(w, h, is_primary, 0);
    if (s == NULL) return -1;

    if (is_primary) {
        active_primary_surface = s;
        if (want_back) {
            s->attached_back = alloc_surface(w, h, 0, 1);
            if (s->attached_back == NULL) {
                free(s->pixels);
                free(s);
                return -1;
            }
        }
    }

    *out = &s->base;
    return 0;
}

static DxBallInt DXBALL_DDCALL ddraw_get_caps(DxBallDDraw *self, void *hal, void *hel)
{
    DxBallDrawCaps *caps = (DxBallDrawCaps *)hal;
    (void)self;
    (void)hel;
    if (caps != NULL) {
        caps->caps = 0; /* Full hardware-style features (full particles/effects) */
        caps->free_video_memory = 64U * 1024U * 1024U;
    }
    return 0;
}

static DxBallInt DXBALL_DDCALL ddraw_set_coop(DxBallDDraw *self, size_t hwnd, DxBallUInt flags)
{
    (void)self;
    (void)hwnd;
    (void)flags;
    return 0;
}

static DxBallInt DXBALL_DDCALL ddraw_set_mode(DxBallDDraw *self,
    DxBallUInt w, DxBallUInt h, DxBallUInt bpp)
{
    (void)self;
    (void)w;
    (void)h;
    (void)bpp;
    return 0;
}

static DxBallInt DXBALL_DDCALL ddraw_wait_vblank(DxBallDDraw *self, DxBallUInt flags, void *event)
{
    (void)self;
    (void)flags;
    (void)event;
    SDL_Delay(16);
    return 0;
}

static const DxBallDDrawVTable ddraw_vtable = {
    {NULL, NULL, (DxBallUnknownDDMethod)ddraw_release, NULL, (DxBallUnknownDDMethod)ddraw_create_clipper},
    ddraw_create_palette,
    ddraw_create_surface,
    {
        NULL, NULL, NULL, NULL,
        (DxBallUnknownDDMethod)ddraw_get_caps,
        NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
        (DxBallUnknownDDMethod)ddraw_set_coop,
        (DxBallUnknownDDMethod)ddraw_set_mode
    },
    ddraw_wait_vblank
};

static DxBallInt DXBALL_DDCALL linux_ddraw_create(void *guid, DxBallDDraw **out, void *outer)
{
    LinuxDDraw *d;
    (void)guid;
    (void)outer;
    if (out == NULL) return -1;
    d = (LinuxDDraw *)calloc(1, sizeof(*d));
    if (d == NULL) return -1;
    d->base.vtable = &ddraw_vtable;
    d->ref_count = 1;
    *out = &d->base;
    return 0;
}

/* =========================================================================
 * Win32 Message Queue + SDL2 Event Pump
 * ========================================================================= */

static DxBallMessage msg_queue[MSG_QUEUE_CAP];
static int mq_head = 0;
static int mq_tail = 0;
static int mq_count = 0;
static int quit_posted = 0;
static DxBallHandle quit_code = 0;

static void enqueue_msg(DxBallHandle wnd, DxBallUInt msg, DxBallHandle wp, DxBallWindowResult lp)
{
    DxBallMessage *m;
    if (msg == 0x12 /* WM_QUIT */) {
        quit_posted = 1;
        quit_code = wp;
        return;
    }
    if (mq_count >= MSG_QUEUE_CAP) return;
    m = &msg_queue[mq_tail];
    m->window = wnd;
    m->message = msg;
    m->wparam = wp;
    m->lparam = lp;
    m->time = linux_time_ms();
    m->point.x = last_mouse_lx;
    m->point.y = last_mouse_ly;
    mq_tail = (mq_tail + 1) % MSG_QUEUE_CAP;
    mq_count++;
}

static int dequeue_msg(DxBallMessage *out, int remove)
{
    if (mq_count > 0) {
        *out = msg_queue[mq_head];
        if (remove) {
            mq_head = (mq_head + 1) % MSG_QUEUE_CAP;
            mq_count--;
        }
        return 1;
    }
    if (quit_posted) {
        out->window = dxball_main_window;
        out->message = 0x12;
        out->wparam = quit_code;
        out->lparam = 0;
        out->time = linux_time_ms();
        out->point.x = last_mouse_lx;
        out->point.y = last_mouse_ly;
        if (remove) quit_posted = 0;
        return 1;
    }
    return 0;
}

static DxBallHandle sdl_key_to_vk(SDL_Keycode key)
{
    if (key >= SDLK_a && key <= SDLK_z) return (DxBallHandle)('A' + (key - SDLK_a));
    if (key >= SDLK_0 && key <= SDLK_9) return (DxBallHandle)('0' + (key - SDLK_0));
    if (key >= SDLK_F1 && key <= SDLK_F12) return (DxBallHandle)(0x70 + (key - SDLK_F1));
    switch (key) {
    case SDLK_BACKSPACE: return 0x08;
    case SDLK_TAB: return 0x09;
    case SDLK_RETURN:
    case SDLK_KP_ENTER: return 0x0D;
    case SDLK_LSHIFT:
    case SDLK_RSHIFT: return 0x10;
    case SDLK_LCTRL:
    case SDLK_RCTRL: return 0x11;
    case SDLK_ESCAPE: return 0x1B;
    case SDLK_SPACE: return 0x20;
    case SDLK_LEFT: return 0x25;
    case SDLK_UP: return 0x26;
    case SDLK_RIGHT: return 0x27;
    case SDLK_DOWN: return 0x28;
    case SDLK_DELETE: return 0x2E;
    case SDLK_EQUALS:
    case SDLK_PLUS:
    case SDLK_KP_PLUS: return 0xBB;
    case SDLK_MINUS:
    case SDLK_KP_MINUS: return 0xBD;
    default: return 0;
    }
}

static void toggle_fullscreen(void)
{
    if (sdl_window == NULL || dummy_video) return;
    window_fullscreen = !window_fullscreen;
    SDL_SetWindowFullscreen(sdl_window, window_fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
    update_present_rect();
    dxball_linux_present_now();
}

static void pump_sdl_events(void)
{
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
        case SDL_QUIT:
            enqueue_msg(dxball_main_window, 0x10 /* WM_CLOSE */, 0, 0);
            break;
        case SDL_WINDOWEVENT:
            if (ev.window.event == SDL_WINDOWEVENT_CLOSE) {
                enqueue_msg(dxball_main_window, 0x10 /* WM_CLOSE */, 0, 0);
            } else if (ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
                       ev.window.event == SDL_WINDOWEVENT_RESIZED ||
                       ev.window.event == SDL_WINDOWEVENT_EXPOSED) {
                update_present_rect();
                dxball_linux_present_now();
            } else if (ev.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) {
                enqueue_msg(dxball_main_window, 0x1C /* WM_ACTIVATEAPP */, 1, 0);
                enqueue_msg(dxball_main_window, 0x07 /* WM_SETFOCUS */, 0, 0);
            } else if (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
                enqueue_msg(dxball_main_window, 0x08 /* WM_KILLFOCUS */, 0, 0);
                enqueue_msg(dxball_main_window, 0x1C /* WM_ACTIVATEAPP */, 0, 0);
            }
            break;
        case SDL_KEYDOWN:
            if (ev.key.keysym.sym == SDLK_F11 ||
                (ev.key.keysym.sym == SDLK_RETURN && (ev.key.keysym.mod & KMOD_ALT))) {
                toggle_fullscreen();
                break;
            }
            {
                DxBallHandle vk = sdl_key_to_vk(ev.key.keysym.sym);
                if (vk != 0) enqueue_msg(dxball_main_window, 0x100 /* WM_KEYDOWN */, vk, 0);
            }
            break;
        case SDL_KEYUP:
            {
                DxBallHandle vk = sdl_key_to_vk(ev.key.keysym.sym);
                if (vk != 0) enqueue_msg(dxball_main_window, 0x101 /* WM_KEYUP */, vk, 0);
            }
            break;
        case SDL_MOUSEMOTION:
            map_window_to_logical(ev.motion.x, ev.motion.y, &last_mouse_lx, &last_mouse_ly);
            enqueue_msg(dxball_main_window, 0x200 /* WM_MOUSEMOVE */, 0, 0);
            break;
        case SDL_MOUSEBUTTONDOWN:
            map_window_to_logical(ev.button.x, ev.button.y, &last_mouse_lx, &last_mouse_ly);
            enqueue_msg(dxball_main_window, 0x200 /* WM_MOUSEMOVE */, 0, 0);
            if (ev.button.button == SDL_BUTTON_LEFT) {
                enqueue_msg(dxball_main_window, 0x201 /* WM_LBUTTONDOWN */, 1, 0);
            } else if (ev.button.button == SDL_BUTTON_RIGHT) {
                enqueue_msg(dxball_main_window, 0x204 /* WM_RBUTTONDOWN */, 2, 0);
            }
            break;
        case SDL_MOUSEBUTTONUP:
            map_window_to_logical(ev.button.x, ev.button.y, &last_mouse_lx, &last_mouse_ly);
            if (ev.button.button == SDL_BUTTON_LEFT) {
                enqueue_msg(dxball_main_window, 0x202 /* WM_LBUTTONUP */, 0, 0);
            } else if (ev.button.button == SDL_BUTTON_RIGHT) {
                enqueue_msg(dxball_main_window, 0x205 /* WM_RBUTTONUP */, 0, 0);
            }
            break;
        default:
            break;
        }
    }
}

/* =========================================================================
 * Win32 API Shims bound into platform.c
 * ========================================================================= */

static DxBallHandle DXBALL_DDCALL win_load_icon(DxBallHandle inst, DxBallHandle name)
{ (void)inst; (void)name; return 1; }

static DxBallHandle DXBALL_DDCALL win_load_cursor(DxBallHandle inst, DxBallHandle name)
{ (void)inst; (void)name; return 1; }

static DxBallHandle DXBALL_DDCALL win_stock_object(DxBallInt obj)
{ (void)obj; return 1; }

static DxBallUInt DXBALL_DDCALL win_register_class(const DxBallWindowClass *wc)
{
    if (wc != NULL) registered_wnd_proc = wc->procedure;
    return 1;
}

static DxBallHandle DXBALL_DDCALL win_create_window(DxBallUInt ex, const char *cls,
    const char *title, DxBallUInt style, DxBallInt x, DxBallInt y, DxBallInt w, DxBallInt h,
    DxBallHandle parent, DxBallHandle menu, DxBallHandle inst, void *param)
{
    const char *driver;
    int scale = dxball_linux_config.scale;
    int win_w, win_h;
    Uint32 flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI;
    (void)ex; (void)cls; (void)style; (void)x; (void)y; (void)w; (void)h;
    (void)parent; (void)menu; (void)inst; (void)param;

    if (scale < 1) scale = 1;
    if (scale > 4) scale = 4;
    win_w = LOGICAL_W * scale;
    win_h = LOGICAL_H * scale;

    if (!sdl_video_initialized) {
        if (dxball_linux_config.headless) {
            SDL_setenv("SDL_VIDEODRIVER", "dummy", 1);
        }
        if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) {
            fprintf(stderr, "DX-Ball: SDL_Init failed: %s\n", SDL_GetError());
            return 0;
        }
        sdl_video_initialized = 1;
    }

    driver = SDL_GetCurrentVideoDriver();
    dummy_video = (driver != NULL && strcmp(driver, "dummy") == 0);

    if (dxball_linux_config.start_fullscreen && !dummy_video) {
        flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
        window_fullscreen = 1;
    }

    sdl_window = SDL_CreateWindow(title ? title : "DX-Ball",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, win_w, win_h, flags);
    if (sdl_window == NULL) {
        fprintf(stderr, "DX-Ball: SDL_CreateWindow failed: %s\n", SDL_GetError());
        return 0;
    }

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "nearest");
    sdl_renderer = SDL_CreateRenderer(sdl_window, -1,
        dummy_video ? SDL_RENDERER_SOFTWARE : (SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC));
    if (sdl_renderer == NULL) {
        sdl_renderer = SDL_CreateRenderer(sdl_window, -1, SDL_RENDERER_SOFTWARE);
    }
    if (sdl_renderer == NULL) {
        fprintf(stderr, "DX-Ball: SDL_CreateRenderer failed: %s\n", SDL_GetError());
        SDL_DestroyWindow(sdl_window);
        sdl_window = NULL;
        return 0;
    }

    sdl_texture = SDL_CreateTexture(sdl_renderer, SDL_PIXELFORMAT_ARGB8888,
        SDL_TEXTUREACCESS_STREAMING, LOGICAL_W, LOGICAL_H);
    if (sdl_texture == NULL) {
        fprintf(stderr, "DX-Ball: SDL_CreateTexture failed: %s\n", SDL_GetError());
        SDL_DestroyRenderer(sdl_renderer);
        SDL_DestroyWindow(sdl_window);
        sdl_renderer = NULL;
        sdl_window = NULL;
        return 0;
    }

    SDL_ShowCursor(SDL_DISABLE);
    update_present_rect();

    /* Activate the window immediately so dxball_win_main runs frames right away */
    enqueue_msg(1, 0x1C /* WM_ACTIVATEAPP */, 1, 0);
    enqueue_msg(1, 0x07 /* WM_SETFOCUS */, 0, 0);
    return 1;
}

static DxBallInt DXBALL_DDCALL win_show_window(DxBallHandle wnd, DxBallInt show)
{
    (void)wnd;
    if (sdl_window != NULL && !dummy_video) {
        if (show == 0) {
            /* Keep window visible on Linux so WM managers don't flicker/steal focus */
        } else {
            SDL_ShowWindow(sdl_window);
        }
    }
    return 1;
}

static DxBallInt DXBALL_DDCALL win_update_window(DxBallHandle wnd)
{ (void)wnd; return 1; }

static DxBallHandle DXBALL_DDCALL win_set_focus(DxBallHandle wnd)
{
    if (sdl_window != NULL && !dummy_video) SDL_RaiseWindow(sdl_window);
    return wnd;
}

static DxBallInt DXBALL_DDCALL win_destroy_window(DxBallHandle wnd)
{
    (void)wnd;
    if (registered_wnd_proc != NULL) {
        registered_wnd_proc(dxball_main_window, 0x02 /* WM_DESTROY */, 0, 0);
    }
    dxball_linux_platform_shutdown();
    return 1;
}

static DxBallInt DXBALL_DDCALL win_message_box(DxBallHandle wnd,
    const char *msg, const char *title, DxBallUInt flags)
{
    (void)wnd;
    if (dxball_linux_config.no_audio && msg != NULL &&
        (strstr(msg, "sound") != NULL || strstr(msg, "Sound") != NULL)) {
        return 6; /* IDYES: continue silently without sound when --no-audio was passed */
    }
    fprintf(stderr, "[%s] %s\n", title ? title : "DX-Ball", msg ? msg : "");
    if (!dxball_linux_config.headless && !dummy_video && sdl_video_initialized) {
        SDL_ShowSimpleMessageBox((flags == 0x24 || flags == 0x42) ? SDL_MESSAGEBOX_WARNING : SDL_MESSAGEBOX_INFORMATION,
            title ? title : "DX-Ball", msg ? msg : "", sdl_window);
    }
    return 1;
}

static DxBallInt DXBALL_DDCALL win_get_cursor_pos(DxBallPoint *pt)
{
    if (pt != NULL) {
        pt->x = last_mouse_lx;
        pt->y = last_mouse_ly;
    }
    return 1;
}

static DxBallInt DXBALL_DDCALL win_set_cursor_pos(DxBallInt x, DxBallInt y)
{
    last_mouse_lx = x;
    last_mouse_ly = y;
    if (last_mouse_lx < 0) last_mouse_lx = 0;
    if (last_mouse_lx >= LOGICAL_W) last_mouse_lx = LOGICAL_W - 1;
    if (last_mouse_ly < 0) last_mouse_ly = 0;
    if (last_mouse_ly >= LOGICAL_H) last_mouse_ly = LOGICAL_H - 1;
    /* Do not forcibly warp the desktop pointer inside a windowed session unless
       running fullscreen, so X11/Wayland pointer feel stays natural. */
    if (window_fullscreen && sdl_window != NULL && !dummy_video) {
        int ww = LOGICAL_W, wh = LOGICAL_H;
        int rw = LOGICAL_W, rh = LOGICAL_H;
        float ox, oy;
        int wx, wy;
        SDL_GetWindowSize(sdl_window, &ww, &wh);
        SDL_GetRendererOutputSize(sdl_renderer, &rw, &rh);
        update_present_rect();
        if (rw > 0 && rh > 0) {
            ox = (float)present_rect.x + ((float)last_mouse_lx * (float)present_rect.w) / (float)LOGICAL_W;
            oy = (float)present_rect.y + ((float)last_mouse_ly * (float)present_rect.h) / (float)LOGICAL_H;
            wx = (int)(ox * (float)ww / (float)rw);
            wy = (int)(oy * (float)wh / (float)rh);
            SDL_WarpMouseInWindow(sdl_window, wx, wy);
        }
    }
    return 1;
}

static DxBallInt DXBALL_DDCALL win_peek_message(DxBallMessage *msg, DxBallHandle wnd,
    DxBallUInt first, DxBallUInt last, DxBallUInt remove)
{
    (void)wnd; (void)first; (void)last;
    pump_sdl_events();
    return dequeue_msg(msg, (remove & 1) != 0);
}

static DxBallInt DXBALL_DDCALL win_wait_message(void)
{
    if (mq_count > 0 || quit_posted) return 1;
    SDL_Delay(10);
    pump_sdl_events();
    return 1;
}

static DxBallInt DXBALL_DDCALL win_get_message(DxBallMessage *msg, DxBallHandle wnd,
    DxBallUInt first, DxBallUInt last)
{
    (void)wnd; (void)first; (void)last;
    while (!dequeue_msg(msg, 1)) {
        SDL_Delay(5);
        pump_sdl_events();
    }
    return (msg->message == 0x12 /* WM_QUIT */) ? 0 : 1;
}

static DxBallInt DXBALL_DDCALL win_translate_message(const DxBallMessage *msg)
{ (void)msg; return 1; }

static DxBallWindowResult DXBALL_DDCALL win_dispatch_message(const DxBallMessage *msg)
{
    if (msg == NULL || registered_wnd_proc == NULL) return 0;
    return registered_wnd_proc(msg->window, msg->message, msg->wparam, msg->lparam);
}

static DxBallWindowResult DXBALL_DDCALL win_default_proc(DxBallHandle wnd,
    DxBallUInt msg, DxBallHandle wp, DxBallWindowResult lp)
{
    if (msg == 0x10 /* WM_CLOSE */) {
        win_destroy_window(wnd);
        return 0;
    }
    (void)wp; (void)lp;
    return 0;
}

static DxBallInt DXBALL_DDCALL win_post_message(DxBallHandle wnd,
    DxBallUInt msg, DxBallHandle wp, DxBallWindowResult lp)
{
    enqueue_msg(wnd, msg, wp, lp);
    return 1;
}

static void DXBALL_DDCALL win_post_quit(DxBallInt code)
{
    enqueue_msg(dxball_main_window, 0x12 /* WM_QUIT */, (DxBallHandle)code, 0);
}

static DxBallHandle DXBALL_DDCALL win_set_cursor(DxBallHandle cursor)
{
    if (sdl_window != NULL && !dummy_video) {
        SDL_ShowCursor(cursor == 0 ? SDL_DISABLE : SDL_ENABLE);
    }
    return cursor;
}

static DxBallHandle DXBALL_DDCALL win_set_capture(DxBallHandle wnd)
{ (void)wnd; return wnd; }

static DxBallInt DXBALL_DDCALL win_release_capture(void)
{ return 1; }

static DxBallInt DXBALL_DDCALL win_get_version_ex(DxBallVersionInfo *info)
{
    if (info != NULL) {
        info->major = 4;
        info->minor = 0;
        info->build = 1;
        /* platform=1 tells dxball_detect_clock to use timeGetTime() (monotonic ms),
           preventing 32-bit overflow in clock.cpp's QPC low-word division. */
        info->platform = 1;
        info->service_pack[0] = '\0';
    }
    return 1;
}

static DxBallHandle DXBALL_DDCALL win_open_semaphore(DxBallUInt access_flags,
    DxBallInt inherit, const char *name)
{
    (void)access_flags; (void)inherit; (void)name;
    /* Always return 0 so claim_instance calls create_semaphore where we acquire flock. */
    return 0;
}

static DxBallHandle DXBALL_DDCALL win_create_semaphore(const DxBallSecurityAttributes *attrs,
    DxBallInt initial, DxBallInt maximum, const char *name)
{
    const char *rt;
    (void)attrs; (void)initial; (void)maximum; (void)name;
    if (dxball_linux_config.allow_multiple || dxball_linux_config.headless) {
        return (DxBallHandle)0; /* Note: close_instance skips 0; return non-zero fake below? */
    }
    rt = getenv("XDG_RUNTIME_DIR");
    if (rt != NULL && rt[0] != '\0') {
        snprintf(lock_path, sizeof(lock_path), "%s/dxball.lock", rt);
    } else {
        snprintf(lock_path, sizeof(lock_path), "/tmp/dxball-%lu.lock", (unsigned long)getuid());
    }
    lock_fd = open(lock_path, O_CREAT | O_RDWR, 0600);
    if (lock_fd < 0) return 0;
    if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        close(lock_fd);
        lock_fd = -1;
        return 0;
    }
    /* Return sentinel handle backed by a real LinuxFileHandle shape so dxball_file_close works */
    {
        struct { int fd; int is_file; } *h = malloc(sizeof(*h));
        if (h == NULL) {
            close(lock_fd);
            lock_fd = -1;
            return 0;
        }
        h->fd = lock_fd;
        h->is_file = 1;
        lock_fd = -1;
        return (DxBallHandle)(uintptr_t)h;
    }
}

/* Override close_instance safety when --allow-multiple: claim_instance checks != 0 */
static DxBallHandle DXBALL_DDCALL win_create_semaphore_safe(const DxBallSecurityAttributes *attrs,
    DxBallInt initial, DxBallInt maximum, const char *name)
{
    if (dxball_linux_config.allow_multiple || dxball_linux_config.headless) {
        struct { int fd; int is_file; } *h = malloc(sizeof(*h));
        if (h == NULL) return 0;
        h->fd = -1;
        h->is_file = 0;
        return (DxBallHandle)(uintptr_t)h;
    }
    return win_create_semaphore(attrs, initial, maximum, name);
}

int dxball_linux_is_dummy_video(void)
{
    return dummy_video;
}

void dxball_linux_bind_platform(void)
{
    dxball_window_load_icon = win_load_icon;
    dxball_window_load_cursor = win_load_cursor;
    dxball_window_stock_object = win_stock_object;
    dxball_window_register_class = win_register_class;
    dxball_window_create_window_ex = win_create_window;
    dxball_window_show_window = win_show_window;
    dxball_window_update_window = win_update_window;
    dxball_window_set_focus = win_set_focus;
    dxball_window_destroy_window = win_destroy_window;
    dxball_window_message_box = win_message_box;
    dxball_window_get_cursor_pos = win_get_cursor_pos;
    dxball_window_peek_message = win_peek_message;
    dxball_window_wait_message = win_wait_message;
    dxball_window_get_message = win_get_message;
    dxball_window_translate_message = win_translate_message;
    dxball_window_dispatch_message = win_dispatch_message;
    dxball_window_default_window_proc = win_default_proc;
    dxball_window_post_message = win_post_message;
    dxball_window_post_quit_message = win_post_quit;
    dxball_window_set_cursor = win_set_cursor;
    dxball_window_set_capture = win_set_capture;
    dxball_window_release_capture = win_release_capture;
    dxball_window_get_version_ex = win_get_version_ex;
    dxball_window_open_semaphore = win_open_semaphore;
    dxball_window_create_semaphore = win_create_semaphore_safe;

    dxball_clock_ops.time_ms = linux_time_ms;
    dxball_clock_ops.frequency = linux_clock_freq;
    dxball_clock_ops.counter = linux_clock_counter;
    dxball_time_get_time = linux_time_ms;
    dxball_query_performance_frequency = linux_clock_freq;
    dxball_query_performance_counter = linux_clock_counter;
    dxball_set_cursor_position = win_set_cursor_pos;

    dxball_draw_factory_backend = linux_ddraw_create;
}

void dxball_linux_platform_shutdown(void)
{
    if (sdl_texture != NULL) {
        SDL_DestroyTexture(sdl_texture);
        sdl_texture = NULL;
    }
    if (sdl_renderer != NULL) {
        SDL_DestroyRenderer(sdl_renderer);
        sdl_renderer = NULL;
    }
    if (sdl_window != NULL) {
        SDL_DestroyWindow(sdl_window);
        sdl_window = NULL;
    }
    if (sdl_video_initialized) {
        SDL_Quit();
        sdl_video_initialized = 0;
    }
}
