/* Decoding the GP0 display list and drawing it: integer edge functions and
 * affine texture mapping, as the hardware did.  See wipe/gpu.h. */

#include "wipe/gpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#ifdef SHIP_CLASSIC_RASTER
#include "classic/classic_raster.h"
static uint16_t *vram;
static struct {
    int x, y, width, height, scale, pitch;
    uint16_t *pixels;
    uint8_t *rgb;
} scaled;
static void (*const classic_texture_hook)(const uint16_t *, int, int, int, int) = NULL;
#define gpu_texture_hook classic_texture_hook
#else
static uint16_t vram[VRAM_W * VRAM_H];
void (*gpu_parallel_rows)(GpuRows *, const void *, int, int);
void (*gpu_list_profile)(bool entering);
#endif

/* COLOUR_TRUE shadow at 8 bits per channel, read only by the display; VRAM
 * stays authoritative for textures, copies and read-back. */
static uint8_t    vram_hi[VRAM_W * VRAM_H * 3];
static ColourMode colour_mode = COLOUR_TRUNCATE;

#ifndef SHIP_CLASSIC_RASTER
void gpu_set_colour(ColourMode mode) { colour_mode = mode; }

void gpu_copy_vram(uint16_t *out) { memcpy(out, vram, sizeof vram); }

void (*gpu_texture_hook)(const uint16_t *, int, int, int, int);

void gpu_observe_vram(void)
{
    if (gpu_texture_hook) gpu_texture_hook(vram, 0, 0, VRAM_W, VRAM_H);
}
#endif

/* Drawing state, set by the GP0 environment commands. */
static int  area_x0, area_y0, area_x1 = VRAM_W - 1, area_y1 = VRAM_H - 1;
static int  off_x, off_y;
typedef struct { int x, y, depth, blend; } TexturePage;
static TexturePage page;
/* GP0(0xE1) bit 9: permission to dither; each primitive still decides. */
static bool tex_dither;
/* Texture window: the mask selects which texel-coordinate bits the offset
 * replaces, so zero is the whole page. */
static int  tw_mask_u, tw_mask_v, tw_off_u, tw_off_v;
static bool mask_set, mask_check;
/* Environment words as sent, for GP1(0x10) read-back. */
static uint32_t env_texwindow, env_area_tl, env_area_br, env_offset;

#ifndef SHIP_CLASSIC_RASTER
/* Display state, set by GP1. */
static int  disp_x, disp_y, disp_w = 320, disp_h = 240;
/* Height comes from the GP1(0x07) vertical range, not the mode word. */
static int  disp_lines = 240;
/* Width comes from the GP1(0x06) horizontal range and the dot clock divider. */
static int  hrange_x1, hrange_x2, dot_div = 8;
static unsigned vrange_start = 16, vrange_end = 256;
static bool hrange_set;
static bool disp_double;
/* 24-bit display: VRAM holds packed RGB triples. */
static bool disp_24bit;
static bool disp_pal;
/* GP1(0x03) bit 0; reported in GPUSTAT, not obeyed by the display. */
static bool disp_off;

/* The frame as of the last vertical blank. */
static uint8_t *scan_rows;
static int scan_w, scan_h, scan_stride;
static bool scan_rgb24;
static bool scan_valid;

/* GP1(0x04) DMA direction, readable in GPUSTAT. */
static unsigned dma_dir;
#else
static int disp_w, disp_h;
enum { disp_24bit = false };
#endif

/* ---- VRAM -------------------------------------------------------------- */

static inline uint16_t vram_get(int x, int y)
{
    return vram[(y & (VRAM_H - 1)) * VRAM_W + (x & (VRAM_W - 1))];
}

static inline int vram_at(int x, int y)
{
    return (y & (VRAM_H - 1)) * VRAM_W + (x & (VRAM_W - 1));
}

/* The per-pixel helpers must inline so each specialised pixel loop folds
 * its constant flags. */
#define ALWAYS_INLINE inline __attribute__((always_inline))

/* VRAM write state. Pixel loops snapshot it: a byte store to vram_hi may
 * alias any global, which would otherwise reload it for every pixel. That
 * includes the VRAM pointer itself where it is one. */
typedef struct { uint16_t *px; ColourMode mode; bool set, check; uint8_t *rgb; } Store;

static inline Store store_now(void) { return (Store){ vram, colour_mode, mask_set, mask_check, vram_hi }; }

/* One pixel to both buffers under one mask test.  `r`,`g`,`b` are the
 * untruncated colour, used only in COLOUR_TRUE. */
static ALWAYS_INLINE void store_at(Store st, int i, uint16_t colour, int r, int g, int b)
{
    if (st.check && (st.px[i] & 0x8000u)) return;
    st.px[i] = st.set ? (colour | 0x8000u) : colour;
    if (st.mode == COLOUR_TRUE) {
        st.rgb[i * 3 + 0] = (uint8_t)r;
        st.rgb[i * 3 + 1] = (uint8_t)g;
        st.rgb[i * 3 + 2] = (uint8_t)b;
    }
}

/* expand5 is the display's 5-to-8 widening (white reaches 255); the colour
 * pipeline widens by << 3, which the blender and dither depend on. */
static inline int expand5(int v) { return (v * 527 + 23) >> 6; }
static inline int widen5(int v)  { return v << 3; }

/* An already-packed pixel (copied texel, CPU transfer). */
static ALWAYS_INLINE void put_at(Store st, int i, uint16_t colour)
{
    store_at(st, i, colour, expand5(colour & 31), expand5((colour >> 5) & 31),
             expand5((colour >> 10) & 31));
}

/* ---- colour ------------------------------------------------------------ */

typedef struct { int r, g, b; } Rgb;

static inline int clamp8(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

static inline uint16_t pack(int r, int g, int b)
{
    r = clamp8(r); g = clamp8(g); b = clamp8(b);
    return (uint16_t)((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10));
}

/* The hardware's ordered dither, added before truncation and clamp. */
static const int DITHER[4][4] = {
    { -4,  0, -3,  1 },
    {  2, -2,  3, -1 },
    { -3,  1, -4,  0 },
    {  3, -1,  2, -2 },
};

static ALWAYS_INLINE uint16_t pack_at(ColourMode mode, int x, int y, int r, int g, int b, bool dither)
{
    if (mode == COLOUR_DITHER && dither) {
        int d = DITHER[y & 3][x & 3];
        r += d; g += d; b += d;
    }
    return pack(r, g, b);
}

static inline Rgb unpack(uint16_t c)
{
    return (Rgb){ widen5(c & 31), widen5((c >> 5) & 31),
                  widen5((c >> 10) & 31) };
}

/* The four semi-transparency modes over backdrop `k`, left unclamped. */
static ALWAYS_INLINE Rgb blend(Rgb k, int r, int g, int b, int mode)
{
    switch (mode) {
    case 0: return (Rgb){ (k.r + r) / 2, (k.g + g) / 2, (k.b + b) / 2 };
    case 1: return (Rgb){ k.r + r, k.g + g, k.b + b };
    case 2: return (Rgb){ k.r - r, k.g - g, k.b - b };
    default: return (Rgb){ k.r + r / 4, k.g + g / 4, k.b + b / 4 };
    }
}

static ALWAYS_INLINE void put_rgb(Store st, int i, int x, int y, Rgb c, bool dither)
{
    store_at(st, i, pack_at(st.mode, x, y, c.r, c.g, c.b, dither),
             clamp8(c.r), clamp8(c.g), clamp8(c.b));
}

/* ---- texture ----------------------------------------------------------- */

#ifndef SHIP_CLASSIC_RASTER
uint32_t gpu_glyph_row(unsigned page, unsigned clut, int u, int v, unsigned width)
{
    /* Read the retail atlas directly. Its UVs have no GPU texture window. */
    const int x = (page & 15) * 64, y = ((page >> 4) & 1) * 256 + v;
    const int palette_x = (clut & 63) * 16, palette_y = (clut >> 6) & 511;
    uint32_t row = 0;
    for (unsigned i = 0; i < width; ++i, ++u) {
        const unsigned index = (vram_get(x + (u >> 2), y) >> ((u & 3) * 4)) & 15;
        if (vram_get(palette_x + index, palette_y)) row |= UINT32_C(1) << i;
    }
    return row;
}
#endif

/* ---- primitives -------------------------------------------------------- */

typedef struct {
    int x, y;           /* screen, after the drawing offset */
    int u, v;
    Rgb c;
} Vertex;

typedef struct {
    bool textured, gouraud, semi, raw;
    bool dither;
    int  clut_x, clut_y;
    TexturePage page;
    /* The texture window as masks, u = (u & u_keep) | u_set within the page,
     * and the mask bits, as they stood when the primitive arrived: a queued
     * draw keeps them through later GP0(0xE2) and GP0(0xE6). */
    int  u_keep, u_set, v_keep, v_set;
    bool mask_set, mask_check;
} Style;

static void style_state(Style *s)
{
    s->u_keep = ~tw_mask_u & 0xFF;
    s->u_set = tw_off_u & tw_mask_u & 0xFF;
    s->v_keep = ~tw_mask_v & 0xFF;
    s->v_set = tw_off_v & tw_mask_v & 0xFF;
    s->mask_set = mask_set;
    s->mask_check = mask_check;
}

/* A draw's state for its pixel loop, read into registers once. */
typedef struct {
    Style s;
    Store st;
    int u_keep, u_set, v_keep, v_set;
    /* The texture page's first row and the CLUT, for texel_in(). */
    const uint16_t *tex, *clut;
} Pen;

static inline Pen pen_of(const Style *s)
{
    Store st = { vram, colour_mode, s->mask_set, s->mask_check, vram_hi };
    return (Pen){ *s, st, s->u_keep, s->u_set, s->v_keep, s->v_set,
                  st.px + s->page.y * VRAM_W + s->page.x,
                  st.px + s->clut_y * VRAM_W + s->clut_x };
}

/* How a specialised pixel loop stores: whatever the state says, read per
 * pixel, or one fixed case with neither mask bit. Truncation covers dithered
 * mode for a primitive that is not dithered, which is all that differs. */
enum { STORE_ANY, STORE_TRUNCATE, STORE_DITHER, STORE_TRUE };

static int store_how(const Style *s)
{
    if (s->mask_set || s->mask_check) return STORE_ANY;
    if (colour_mode == COLOUR_TRUE) return STORE_TRUE;
    return colour_mode == COLOUR_DITHER && s->dither ? STORE_DITHER : STORE_TRUNCATE;
}

/* The pen with the fixed case's state as constants, for the loop to fold. */
static ALWAYS_INLINE Pen pen_as(const Style *s, int how)
{
    Pen p = pen_of(s);
    if (how != STORE_ANY) {
        p.st.mode = how == STORE_TRUE ? COLOUR_TRUE : how == STORE_DITHER ? COLOUR_DITHER : COLOUR_TRUNCATE;
        p.st.set = p.st.check = false;
        p.s.dither = how == STORE_DITHER;
    }
    return p;
}

/* The texel depth when no texel read can wrap around the end of a VRAM row,
 * or -1. Coordinates stay within 0..255 and a page's rows within VRAM, so
 * only the column can wrap: 4-bit pages and CLUTs never do. */
static int unwrapped_depth(const Style *s)
{
    switch (s->page.depth) {
    case 0: return 0;
    case 1: return s->page.x + 128 <= VRAM_W && s->clut_x + 256 <= VRAM_W ? 1 : -1;
    default: return s->page.x + 256 <= VRAM_W ? 2 : -1;
    }
}

/* Fetch one texel through the texture page and CLUT.  Returns false for
 * colour zero, which the hardware treats as transparent. */
static ALWAYS_INLINE bool texel(const Pen *p, int u, int v, uint16_t *out)
{
    u = (u & p->u_keep) | p->u_set;
    v = (v & p->v_keep) | p->v_set;

    const TexturePage *page = &p->s.page;
    const uint16_t *px = vram;
#define AT(x, y) px[vram_at(x, y)]
    uint16_t raw;
    switch (page->depth) {
    case 0: {                                                   /* 4 bit */
        uint16_t word = AT(page->x + (u >> 2), page->y + v);
        unsigned index = (word >> ((u & 3) * 4)) & 0xF;
        raw = AT(p->s.clut_x + (int)index, p->s.clut_y);
        break;
    }
    case 1: {                                                   /* 8 bit */
        uint16_t word = AT(page->x + (u >> 1), page->y + v);
        unsigned index = (word >> ((u & 1) * 8)) & 0xFF;
        raw = AT(p->s.clut_x + (int)index, p->s.clut_y);
        break;
    }
    default:                                                    /* 15 bit */
        raw = AT(page->x + u, page->y + v);
        break;
    }
#undef AT
    if (raw == 0) return false;
    *out = raw;
    return true;
}

/* texel() for a page and CLUT that unwrapped_depth() found need no wrap. */
static ALWAYS_INLINE bool texel_in(const Pen *p, int u, int v, uint16_t *out, int depth)
{
    u = (u & p->u_keep) | p->u_set;
    v = (v & p->v_keep) | p->v_set;
    const uint16_t *row = p->tex + v * VRAM_W;
    uint16_t raw;
    if (depth == 0) raw = p->clut[(row[u >> 2] >> ((u & 3) * 4)) & 0xF];
    else if (depth == 1) raw = p->clut[(row[u >> 1] >> ((u & 1) * 8)) & 0xFF];
    else raw = row[u];
    if (raw == 0) return false;
    *out = raw;
    return true;
}

/* Fixed-point attribute shifts for triangle interpolation. */
#define ATTRIB_SHIFT 12
#define ATTRIB_POST_SHIFT 12

static ALWAYS_INLINE Rgb dither_at(ColourMode mode, int x, int y, int r, int g, int b, bool dither)
{
    if (mode == COLOUR_DITHER && dither) {
        int d = DITHER[y & 3][x & 3];
        r += d; g += d; b += d;
    }
    return (Rgb){ clamp8(r), clamp8(g), clamp8(b) };
}

/* One pixel. Callers pass the primitive's flags as constants where they can,
 * leaving no flag tests in their loops; `raw`, `depth` and `u`,`v` matter
 * only when textured, and a negative depth reads through texel(). */
static ALWAYS_INLINE void plot(const Pen *p, int i, int x, int y, Rgb c, int u, int v,
                               bool textured, bool semi, bool raw, int depth)
{
    const Style *s = &p->s;
    uint16_t fg_bits;
    Rgb fg8;

    if (textured) {
        uint16_t t;
        if (!(depth < 0 ? texel(p, u, v, &t) : texel_in(p, u, v, &t, depth))) return;
        Rgb tc = unpack(t);
        if (raw) {
            if (!(semi && (t & 0x8000u))) { put_at(p->st, i, t); return; }
            /* Raw texels are never dithered. */
            fg_bits = pack(tc.r, tc.g, tc.b);
            fg8 = tc;
        } else {
            int r = ((tc.r >> 3) * c.r) >> 4;
            int g = ((tc.g >> 3) * c.g) >> 4;
            int b = ((tc.b >> 3) * c.b) >> 4;
            if (!(semi && (t & 0x8000u))) {
                put_rgb(p->st, i, x, y, (Rgb){ r, g, b }, s->dither);
                return;
            }
            fg8 = dither_at(p->st.mode, x, y, r, g, b, s->dither);
            fg_bits = pack(fg8.r, fg8.g, fg8.b);
        }
    } else if (semi) {
        fg8 = dither_at(p->st.mode, x, y, c.r, c.g, c.b, s->dither);
        fg_bits = pack(fg8.r, fg8.g, fg8.b);
    } else {
        put_rgb(p->st, i, x, y, c, s->dither);
        return;
    }

    /* COLOUR_TRUE blends at 8 bits against the shadow; every other mode
     * blends in 5 bits exactly as the hardware does. */
    if (p->st.mode == COLOUR_TRUE) {
        const uint8_t *rgb = p->st.rgb + i * 3;
        Rgb k = { rgb[0], rgb[1], rgb[2] };
        Rgb out = blend(k, fg8.r, fg8.g, fg8.b, s->page.blend);
        store_at(p->st, i, pack(out.r, out.g, out.b), clamp8(out.r),
                 clamp8(out.g), clamp8(out.b));
        return;
    }
    uint16_t bg_bits = p->st.px[i];
    uint16_t out_color;
    uint32_t sum, carry, diff, borrow;
    uint32_t fg_m, bg_m;

    switch (s->page.blend) {
        case 0:
            fg_m = fg_bits | 0x8000u;
            bg_m = bg_bits | 0x8000u;
            out_color = ((fg_m + bg_m) - ((fg_m ^ bg_m) & 0x0421u)) >> 1;
            break;
        case 1:
            fg_m = fg_bits | 0x8000u;
            bg_m = bg_bits & ~0x8000u;
            sum = fg_m + bg_m;
            carry = (sum - ((fg_m ^ bg_m) & 0x8421u)) & 0x8420u;
            out_color = (sum - carry) | (carry - (carry >> 5));
            break;
        case 2:
            fg_m = fg_bits & ~0x8000u;
            bg_m = bg_bits | 0x8000u;
            diff = bg_m - fg_m + 0x108420u;
            borrow = (diff - ((bg_m ^ fg_m) & 0x108420u)) & 0x108420u;
            out_color = (diff - borrow) & (borrow - (borrow >> 5));
            break;
        default: /* case 3 */
            bg_m = bg_bits & ~0x8000u;
            fg_m = (((fg_bits | 0x8000u) >> 2) & 0x1CE7u) | 0x8000u;
            sum = fg_m + bg_m;
            carry = (sum - ((fg_m ^ bg_m) & 0x8421u)) & 0x8420u;
            out_color = (sum - carry) | (carry - (carry >> 5));
            break;
    }

    if (textured) out_color |= 0x8000u;
    else          out_color &= ~0x8000u;

    put_at(p->st, i, out_color);
}

#ifdef SHIP_CLASSIC_RASTER
/* Lines and sprites still cover whole native pixels. Blend each sample
 * separately: their background can be a subpixel triangle edge. */
static void scaled_pixel(Pen pen, int x, int y, Rgb c, int u, int v)
{
    x -= scaled.x;
    y -= scaled.y;
    if ((unsigned)x >= (unsigned)scaled.width || (unsigned)y >= (unsigned)scaled.height) return;
    pen.st.px = scaled.pixels;
    pen.st.rgb = scaled.rgb;
    const int n = scaled.scale;
    for (int j = y*n; j < (y+1)*n; ++j)
        for (int k = x*n; k < (x+1)*n; ++k)
            plot(&pen, j*scaled.pitch+k, k, j, c, u, v, pen.s.textured, pen.s.semi, pen.s.raw, -1);
}
#endif

/* texel() wraps both page and CLUT reads around the end of a VRAM row.
 * Reject a whole page rather than predicting which interpolated UVs hit. */
static bool overlaps_x(int lo, int hi, int start, int width)
{
    return (hi >= start && lo < start + width) || lo < start + width - VRAM_W;
}

enum { MIN_SPLIT_PIXELS = 32768 };

static bool independent(const Style *s, int x, int right, int y, int end)
{
    if (!s->textured) return true;
    int depth = s->page.depth < 2 ? s->page.depth : 2;
    if (end > s->page.y && y < s->page.y + 256 &&
        overlaps_x(x, right - 1, s->page.x, 64 << depth)) return false;
    return depth == 2 || s->clut_y < y || s->clut_y >= end ||
           !overlaps_x(x, right - 1, s->clut_x, depth ? 256 : 16);
}

/* At integer y the top-left rule covers [ceil(left), ceil(right)).
 * Track each exact rational intersection by quotient and positive remainder;
 * no per-pixel edge tests and no rounding drift when a band starts mid-edge. */
typedef struct { int x, step, rem, carry, dy; } SpanEdge;

static SpanEdge span_edge(const Vertex *a, const Vertex *b, int y)
{
    int dx = b->x - a->x, dy = b->y - a->y;
    int step = dx / dy, rem = dx % dy;
    if (rem < 0) { rem += dy; --step; }
    int n = y - a->y, carry = rem * n + dy - 1;
    return (SpanEdge){a->x + n * step + carry / dy, step, rem, carry % dy, dy};
}

static inline void span_next(SpanEdge *e)
{
    e->x += e->step;
    e->carry += e->rem;
    if (e->carry >= e->dy) { e->carry -= e->dy; ++e->x; }
}

#ifdef __SIZEOF_INT128__
/* n / d truncated toward zero, exactly as C divides, by one reciprocal of d
 * shared across numerators: q = floor(a * floor((2^64 - 1) / b) / 2^64) for
 * a = |n|, b = |d| is floor(a / b) or one less, and one test settles it. */
__extension__ typedef unsigned __int128 Wide;
typedef struct { uint64_t m, b; bool negative; } Recip;

static inline Recip recip_of(long long d)
{
    const uint64_t b = d < 0 ? -(uint64_t)d : (uint64_t)d;
    return (Recip){ UINT64_MAX / b, b, d < 0 };
}

static inline long long div_by(long long n, Recip r)
{
    const uint64_t a = n < 0 ? -(uint64_t)n : (uint64_t)n;
    uint64_t q = (uint64_t)(((Wide)a * r.m) >> 64);
    if (a - q * r.b >= r.b) ++q;
    return (n < 0) != r.negative ? -(long long)q : (long long)q;
}
#endif

typedef struct {
    const Vertex *v[3], *origin;
    const Style *style;
    Rgb flat;
    int left, right;
    bool short_right;
    long long dudx, dvdx, dudy, dvdy, drdx, dgdx, dbdx, drdy, dgdy, dbdy;
} Triangle;

/* The row loop as one instance per combination of flags, all constants. */
static ALWAYS_INLINE void triangle_rows_as(const Triangle *t, int first, int end,
                                           bool textured, bool gouraud, bool semi, bool raw,
                                           int depth, int how, int pitch)
{
    Pen pen = pen_as(t->style, how);
#ifdef SHIP_CLASSIC_RASTER
    if (pitch) {
        pen.st.px = scaled.pixels;
        pen.st.rgb = scaled.rgb;
    }
#endif
    const Vertex *o = t->origin;
    const int shift = ATTRIB_SHIFT + ATTRIB_POST_SHIFT;
    const long long half = 1LL << (shift - 1);
    const long long dudx = t->dudx, dvdx = t->dvdx, drdx = t->drdx, dgdx = t->dgdx, dbdx = t->dbdx;
    const Rgb flat = t->flat;
    const int left_bound = t->left, right_bound = t->right;
    for (int i = 0; i < 2; ++i) {
        int y = first > t->v[i]->y ? first : t->v[i]->y;
        int limit = end < t->v[i+1]->y ? end : t->v[i+1]->y;
        if (y >= limit) continue;
        SpanEdge short_edge = span_edge(t->v[i], t->v[i+1], y);
        SpanEdge long_edge = span_edge(t->v[0], t->v[2], y);
        SpanEdge left = t->short_right ? long_edge : short_edge;
        SpanEdge right = t->short_right ? short_edge : long_edge;
        for (; y < limit; ++y, span_next(&left), span_next(&right)) {
            int x = left.x > left_bound ? left.x : left_bound;
            int stop = right.x < right_bound ? right.x : right_bound;
            int dx = x - o->x, dy = y - o->y;
            long long u = 0, v = 0, r = 0, g = 0, b = 0;
            if (textured) {
                u = ((long long)o->u << shift) + half + dudx * dx + t->dudy * dy;
                v = ((long long)o->v << shift) + half + dvdx * dx + t->dvdy * dy;
            }
            if (gouraud) {
                r = ((long long)o->c.r << shift) + half + drdx * dx + t->drdy * dy;
                g = ((long long)o->c.g << shift) + half + dgdx * dx + t->dgdy * dy;
                b = ((long long)o->c.b << shift) + half + dbdx * dx + t->dbdy * dy;
            }
            for (; x < stop; ++x) {
                Rgb col = flat;
                if (gouraud) {
                    col = (Rgb){r >> shift, g >> shift, b >> shift};
                    r += drdx; g += dgdx; b += dbdx;
                }
                plot(&pen, pitch ? y*pitch+x : vram_at(x,y), x, y, col,
                     (int)(u >> shift), (int)(v >> shift), textured, semi, raw, depth);
                if (textured) { u += dudx; v += dvdx; }
            }
        }
    }
}

/* The loop instance for the flags, the texel depth if no read wraps, and the
 * store case; `k` packs textured, gouraud, semi and raw from bit 3 down.
 * Raw texels ignore the colour and the dither, so those drop out. */
static unsigned rows_key(const Style *s, unsigned k, int *depth, int *how)
{
    *how = store_how(s);
    *depth = s->textured ? unwrapped_depth(s) : -1;
    if (k & 1) {
        k &= ~4u;
        if (*how == STORE_DITHER) *how = STORE_TRUNCATE;
    }
    if (*how == STORE_ANY || (s->textured && *depth < 0)) {
        *how = STORE_ANY;
        *depth = -1;
    }
    return k << 4 | (unsigned)(*depth + 1) << 2 | (unsigned)*how;
}

#ifdef SHIP_CLASSIC_RASTER
/* Only increase the sampling density. Keep the GTE's integer vertices,
 * native span rejection, and quantized affine gradients. Each worker
 * owns the same band of native rows on both targets. */
static void scaled_triangle(const Triangle *t, int first, int end)
{
    const int n = scaled.scale;
    first -= scaled.y;
    end -= scaled.y;
    if (first < 0) first = 0;
    if (end > scaled.height) end = scaled.height;
    if (first >= end) return;
    Triangle hi = *t;
    hi.left = (t->left-scaled.x)*n;
    hi.right = (t->right-scaled.x)*n;
    if (hi.left < 0) hi.left = 0;
    if (hi.right > scaled.pitch) hi.right = scaled.pitch;
    if (hi.left >= hi.right) return;
    Vertex v[3];
    for (int i = 0; i < 3; ++i) {
        v[i] = *t->v[i];
        v[i].x = (v[i].x-scaled.x)*n;
        v[i].y = (v[i].y-scaled.y)*n;
        hi.v[i] = &v[i];
        if (t->origin == t->v[i]) hi.origin = &v[i];
    }
    const Style *s = t->style;
    if (s->textured) {
        hi.dudx /= n; hi.dudy /= n;
        hi.dvdx /= n; hi.dvdy /= n;
    }
    if (s->gouraud) {
        hi.drdx /= n; hi.drdy /= n;
        hi.dgdx /= n; hi.dgdy /= n;
        hi.dbdx /= n; hi.dbdy /= n;
    }
    triangle_rows_as(&hi, first*n, end*n, s->textured, s->gouraud, s->semi, s->raw,
                     unwrapped_depth(s), STORE_ANY, scaled.pitch);
}
#endif

static void triangle_rows(const void *data, int first, int end)
{
    const Triangle *t = data;
#ifdef SHIP_CLASSIC_RASTER
    if (scaled.scale) scaled_triangle(t, first, end);
#endif
    const Style *s = t->style;
    const unsigned k = s->textured << 3 | s->gouraud << 2 | s->semi << 1 | (s->textured && s->raw);
    int depth, how;
    switch (rows_key(s, k, &depth, &how)) {
#define ROWS(k, d, h) case (k) << 4 | ((d) + 1) << 2 | (h): \
        triangle_rows_as(t, first, end, (k) & 8, (k) & 4, (k) & 2, (k) & 1, d, h, 0); return;
#define PLAIN(k, d) ROWS(k, d, STORE_TRUNCATE) ROWS(k, d, STORE_TRUE)
#define SHADED(k, d) PLAIN(k, d) ROWS(k, d, STORE_DITHER)
#define PAGES(k, as) as(k, 0) as(k, 1) as(k, 2)
    PLAIN(0, -1) PLAIN(2, -1) SHADED(4, -1) SHADED(6, -1)
    PAGES(8, SHADED) PAGES(10, SHADED) PAGES(12, SHADED) PAGES(14, SHADED)
    PAGES(9, PLAIN) PAGES(11, PLAIN)
    default: break;
    }
    /* Anything else: the masks, or a page or CLUT that wraps. */
    switch (k << 4) {
    ROWS(0, -1, STORE_ANY) ROWS(2, -1, STORE_ANY) ROWS(4, -1, STORE_ANY) ROWS(6, -1, STORE_ANY)
    ROWS(8, -1, STORE_ANY) ROWS(9, -1, STORE_ANY) ROWS(10, -1, STORE_ANY) ROWS(11, -1, STORE_ANY)
    ROWS(12, -1, STORE_ANY) ROWS(13, -1, STORE_ANY) ROWS(14, -1, STORE_ANY) ROWS(15, -1, STORE_ANY)
#undef ROWS
    }
}

typedef struct {
    int left, right, u, v;
    Rgb colour;
    const Style *style;
} Rectangle;

static ALWAYS_INLINE void rect_rows_as(const Rectangle *r, int y, int end, bool textured, bool semi, bool raw,
                                       int depth, int how)
{
    const Pen pen = pen_as(r->style, how);
    const int left = r->left, right = r->right, u = r->u, v = r->v;
    const Rgb colour = r->colour;
    for (; y < end; ++y)
        for (int x = left; x < right; ++x)
            plot(&pen, vram_at(x,y), x, y, colour, u + x, v + y, textured, semi, raw, depth);
}

/* As triangle_rows(), in the same key; rectangles are never dithered. */
static void rect_rows(const void *data, int y, int end)
{
    const Rectangle *r = data;
    const Style *s = r->style;
#ifdef SHIP_CLASSIC_RASTER
    if (scaled.scale) {
        const Pen pen = pen_of(s);
        for (int j = y; j < end; ++j)
            for (int x = r->left; x < r->right; ++x)
                scaled_pixel(pen, x, j, r->colour, r->u+x, r->v+j);
    }
#endif
    const unsigned k = s->textured << 3 | s->semi << 1 | (s->textured && s->raw);
    int depth, how;
    switch (rows_key(s, k, &depth, &how)) {
#define ROWS(k, d, h) case (k) << 4 | ((d) + 1) << 2 | (h): \
        rect_rows_as(r, y, end, (k) & 8, (k) & 2, (k) & 1, d, h); return;
    PLAIN(0, -1) PLAIN(2, -1)
    PAGES(8, PLAIN) PAGES(9, PLAIN) PAGES(10, PLAIN) PAGES(11, PLAIN)
    default: break;
    }
    switch (k << 4) {
    ROWS(0, -1, STORE_ANY) ROWS(2, -1, STORE_ANY)
    ROWS(8, -1, STORE_ANY) ROWS(9, -1, STORE_ANY) ROWS(10, -1, STORE_ANY) ROWS(11, -1, STORE_ANY)
#undef ROWS
#undef PLAIN
#undef SHADED
#undef PAGES
    }
}

/* Deferred only inside one synchronous SDK word list. Environment changes
 * drain the queue; each draw already owns its texture page. A queued source
 * must be disjoint from the entire drawing area, not just its own bounds:
 * this excludes both read-after-write and write-after-read across commands. */
typedef struct {
    Style style;
    int first, end;
    bool polygon;
    union {
        struct { Triangle tri; Vertex vertices[3]; } poly;
        Rectangle rect;
    };
} Draw;
static Draw draws[256];
static int draw_count, batch_first, batch_end, batch_pixels;
static bool batching;

static void draw_band(const void *unused, int y, int end)
{
    (void)unused;
    for (int i = 0; i < draw_count; ++i) {
        const Draw *d = &draws[i];
        int a = y > d->first ? y : d->first, b = end < d->end ? end : d->end;
        if (a >= b) continue;
        if (d->polygon) triangle_rows(&d->poly.tri, a, b);
        else rect_rows(&d->rect, a, b);
    }
}

static void flush_draws(void)
{
    if (!draw_count) return;
    if (batch_pixels >= MIN_SPLIT_PIXELS && batch_end - batch_first >= 2)
        gpu_parallel_rows(draw_band, NULL, batch_first, batch_end);
    else draw_band(NULL, batch_first, batch_end);
    draw_count = batch_pixels = 0;
}

static Draw *queue_draw(const Style *s, int y, int end, int width)
{
    if (!batching) return NULL;
    if (!independent(s, area_x0, area_x1 + 1, area_y0, area_y1 + 1)) {
        flush_draws();
        return NULL;
    }
    if (draw_count == (int)(sizeof draws / sizeof *draws)) flush_draws();
    if (!draw_count || y < batch_first) batch_first = y;
    if (!draw_count || end > batch_end) batch_end = end;
    batch_pixels += width * (end - y);
    Draw *d = &draws[draw_count++];
    d->style = *s;
    d->first = y;
    d->end = end;
    return d;
}

static void triangle(const Vertex *v0_in, const Vertex *v1_in, const Vertex *v2_in,
                     const Style *s)
{
    /* Sort by y, tracking which vertex is top-left, for attribute stepping */
    const Vertex *v0 = v0_in, *v1 = v1_in, *v2 = v2_in;
    unsigned tl = 0;
    if (v1->x <= v0->x)
        tl = (v2->x <= v1->x) ? 4 : 2;
    else if (v2->x < v0->x)
        tl = 4;
    else
        tl = 1;

    if (v2->y < v1->y) {
        const Vertex *tmp = v2; v2 = v1; v1 = tmp;
        tl = ((tl >> 1) & 0x2) | ((tl << 1) & 0x4) | (tl & 0x1);
    }
    if (v1->y < v0->y) {
        const Vertex *tmp = v1; v1 = v0; v0 = tmp;
        tl = ((tl >> 1) & 0x1) | ((tl << 1) & 0x2) | (tl & 0x4);
    }
    if (v2->y < v1->y) {
        const Vertex *tmp = v2; v2 = v1; v1 = tmp;
        tl = ((tl >> 1) & 0x2) | ((tl << 1) & 0x4) | (tl & 0x1);
    }

    const Vertex *sorted_vertices[3] = {v0, v1, v2};
    tl = tl >> 1;
    const Vertex *tl_v = sorted_vertices[tl];

    long long det = ((long long)(v1->x - v0->x) * (v2->y - v1->y)) - ((long long)(v2->x - v1->x) * (v1->y - v0->y));
    if (det == 0) return;

    int minx = v0_in->x; if (v1_in->x < minx) minx = v1_in->x; if (v2_in->x < minx) minx = v2_in->x;
    int maxx = v0_in->x; if (v1_in->x > maxx) maxx = v1_in->x; if (v2_in->x > maxx) maxx = v2_in->x;
    int miny = v0->y, maxy = v2->y;

    /* The hardware refuses primitives spanning more than 1023x511. */
    if (maxx - minx > 1023 || maxy - miny > 511) return;

    if (minx < area_x0) minx = area_x0;
    if (miny < area_y0) miny = area_y0;
    /* Both the right edge and the bottom scanline are exclusive. */
    int right = maxx < area_x1 ? maxx : area_x1 + 1;
    int end = maxy < area_y1 ? maxy : area_y1 + 1;
    if (minx >= right || miny >= end) return;

    long long dudx = 0, dvdx = 0, dudy = 0, dvdy = 0;
    long long drdx = 0, dgdx = 0, dbdx = 0, drdy = 0, dgdy = 0, dbdy = 0;

    /* Gradients may be negative; multiply to define fixed-point scaling. Up
     * to ten of them share one divisor, so where the compiler has 128-bit
     * products they share one division too. */
#ifdef __SIZEOF_INT128__
    Recip per_det = {0};
    if (s->textured || s->gouraud) per_det = recip_of(det);
#define GRADIENT(n) (div_by((n) * (1 << ATTRIB_SHIFT), per_det) * (1LL << ATTRIB_POST_SHIFT))
#else
#define GRADIENT(n) (((n) * (1 << ATTRIB_SHIFT) / det) * (1LL << ATTRIB_POST_SHIFT))
#endif

    if (s->textured) {
        long long du_y = ((long long)(v1->u - v0->u) * (v2->y - v1->y)) - ((long long)(v2->u - v1->u) * (v1->y - v0->y));
        long long dv_y = ((long long)(v1->v - v0->v) * (v2->y - v1->y)) - ((long long)(v2->v - v1->v) * (v1->y - v0->y));
        long long dx_u = ((long long)(v1->x - v0->x) * (v2->u - v1->u)) - ((long long)(v2->x - v1->x) * (v1->u - v0->u));
        long long dx_v = ((long long)(v1->x - v0->x) * (v2->v - v1->v)) - ((long long)(v2->x - v1->x) * (v1->v - v0->v));

        dudx = GRADIENT(du_y);
        dvdx = GRADIENT(dv_y);
        dudy = GRADIENT(dx_u);
        dvdy = GRADIENT(dx_v);
    }

    if (s->gouraud) {
        long long dr_y = ((long long)(v1->c.r - v0->c.r) * (v2->y - v1->y)) - ((long long)(v2->c.r - v1->c.r) * (v1->y - v0->y));
        long long dg_y = ((long long)(v1->c.g - v0->c.g) * (v2->y - v1->y)) - ((long long)(v2->c.g - v1->c.g) * (v1->y - v0->y));
        long long db_y = ((long long)(v1->c.b - v0->c.b) * (v2->y - v1->y)) - ((long long)(v2->c.b - v1->c.b) * (v1->y - v0->y));
        long long dx_r = ((long long)(v1->x - v0->x) * (v2->c.r - v1->c.r)) - ((long long)(v2->x - v1->x) * (v1->c.r - v0->c.r));
        long long dx_g = ((long long)(v1->x - v0->x) * (v2->c.g - v1->c.g)) - ((long long)(v2->x - v1->x) * (v1->c.g - v0->c.g));
        long long dx_b = ((long long)(v1->x - v0->x) * (v2->c.b - v1->c.b)) - ((long long)(v2->x - v1->x) * (v1->c.b - v0->c.b));

        drdx = GRADIENT(dr_y);
        dgdx = GRADIENT(dg_y);
        dbdx = GRADIENT(db_y);
        drdy = GRADIENT(dx_r);
        dgdy = GRADIENT(dx_g);
        dbdy = GRADIENT(dx_b);
    }
#undef GRADIENT

    Triangle tri = {{v0, v1, v2}, tl_v, s, v0_in->c, minx, right, det > 0,
                    dudx, dvdx, dudy, dvdy, drdx, dgdx, dbdx, drdy, dgdy, dbdy};
    Draw *d = queue_draw(s, miny, end, right - minx);
    if (d) {
        d->polygon = true;
        for (int i = 0; i < 3; ++i) {
            d->poly.vertices[i] = *tri.v[i];
            tri.v[i] = &d->poly.vertices[i];
        }
        tri.origin = tri.v[tl];
        tri.style = &d->style;
        d->poly.tri = tri;
    } else if (gpu_parallel_rows && (right - minx) * (end - miny) >= MIN_SPLIT_PIXELS &&
               independent(s, minx, right, miny, end))
        gpu_parallel_rows(triangle_rows, &tri, miny, end);
    else triangle_rows(&tri, miny, end);
}

static void rectangle(int x, int y, int w, int h, Rgb c, const Style *s,
                      int u0, int v0)
{
    int left = x > area_x0 ? x : area_x0, right = x + w;
    int first = y > area_y0 ? y : area_y0, end = y + h;
    if (right > area_x1 + 1) right = area_x1 + 1;
    if (end > area_y1 + 1) end = area_y1 + 1;
    if (left >= right || first >= end) return;
    Rectangle rect = {left, right, u0 - x, v0 - y, c, s};
    Draw *d = queue_draw(s, first, end, right - left);
    if (d) {
        d->polygon = false;
        rect.style = &d->style;
        d->rect = rect;
    } else if (gpu_parallel_rows && (right - left) * (end - first) >= MIN_SPLIT_PIXELS &&
               independent(s, left, right, first, end))
        gpu_parallel_rows(rect_rows, &rect, first, end);
    else rect_rows(&rect, first, end);
}

/* ---- the command stream ------------------------------------------------ */

/* Commands are buffered until complete; transfers and polylines stream. */
#define FIFO_MAX 32

static uint32_t fifo[FIFO_MAX];
static unsigned fifo_len, fifo_want;

/* CPU-to-VRAM transfer in progress. */
static int  xfer_x, xfer_y, xfer_w, xfer_h, xfer_col, xfer_row;
static bool xfer_in, xfer_out;
#ifndef SHIP_CLASSIC_RASTER
static uint32_t read_latch;
#endif

static inline int16_t coord(uint32_t word)
{
    /* Coordinates are 11 bits signed, and the upper bits carry other fields. */
    int v = (int)(word & 0x7FFu);
    return (int16_t)(v & 0x400 ? v - 0x800 : v);
}

static Vertex vertex(uint32_t xy, uint32_t uv, Rgb c, bool textured)
{
    Vertex v = { coord(xy) + off_x, coord(xy >> 16) + off_y, 0, 0, c };
    if (textured) { v.u = (int)(uv & 0xFF); v.v = (int)((uv >> 8) & 0xFF); }
    return v;
}

static Rgb colour_of(uint32_t word)
{
    return (Rgb){ (int)(word & 0xFF), (int)((word >> 8) & 0xFF),
                  (int)((word >> 16) & 0xFF) };
}

/* Bits 0..8 of a texture page word, from GP0(0xE1) or a polygon's own. */
static void set_tex_page(uint32_t word)
{
    page.x = (int)(word & 0xF) * 64;
    page.y = (int)((word >> 4) & 1) * 256;
    page.blend = (int)((word >> 5) & 3);
    page.depth = (int)((word >> 7) & 3);
}

static void draw_polygon(void)
{
    uint32_t cmd = fifo[0] >> 24;
    Style s = {.textured = cmd & 4, .gouraud = cmd & 0x10, .semi = cmd & 2, .raw = cmd & 1};
    /* Only interpolated or modulated polygons are dithered. */
    s.dither = tex_dither && (s.gouraud || (s.textured && !s.raw));
    int verts = (cmd & 8) ? 4 : 3;

    Vertex v[4];
    /* fifo[0] carries the first vertex's colour; vertices start at fifo[1]. */
    unsigned w = 1;
    Rgb first = colour_of(fifo[0]);
    for (int i = 0; i < verts; i++) {
        Rgb c = (s.gouraud && i) ? colour_of(fifo[w++]) : first;
        uint32_t xy = fifo[w++];
        uint32_t uv = s.textured ? fifo[w++] : 0;
        if (s.textured && i == 0) {
            uint32_t clut = uv >> 16;
            s.clut_x = (int)(clut & 0x3F) * 16;
            s.clut_y = (int)((clut >> 6) & 0x1FF);
        }
        if (s.textured && i == 1) set_tex_page(uv >> 16);
        v[i] = vertex(xy, uv, c, s.textured);
    }

    s.page = page;
    style_state(&s);
    triangle(&v[0], &v[1], &v[2], &s);
    if (verts == 4) triangle(&v[1], &v[3], &v[2], &s);
}

static void draw_rect(void)
{
    uint32_t cmd = fifo[0] >> 24;
    /* Rectangles are never dithered. */
    Style s = {.textured = cmd & 4, .semi = cmd & 2, .raw = cmd & 1, .page = page};
    style_state(&s);
    unsigned w = 1;
    Rgb c = colour_of(fifo[0]);
    uint32_t xy = fifo[w++];
    int u = 0, v = 0;
    if (s.textured) {
        uint32_t word = fifo[w++];
        u = (int)(word & 0xFF);
        v = (int)((word >> 8) & 0xFF);
        uint32_t clut = word >> 16;
        s.clut_x = (int)(clut & 0x3F) * 16;
        s.clut_y = (int)((clut >> 6) & 0x1FF);
    }
    int size = (int)((cmd >> 3) & 3);
    int rw, rh;
    if (size == 0) { uint32_t d = fifo[w++]; rw = (int)(d & 0x3FF); rh = (int)((d >> 16) & 0x1FF); }
    else if (size == 1) { rw = rh = 1; }
    else if (size == 2) { rw = rh = 8; }
    else { rw = rh = 16; }

    rectangle(coord(xy) + off_x, coord(xy >> 16) + off_y, rw, rh, c, &s, u, v);
}

/* Lines walk the dominant axis in fixed point: 32 fractional bits for
 * coordinates, 12 for colour, each starting on a half so the walk rounds. */
#define XY_SHIFT  32
#define RGB_SHIFT 12

static inline long long fp_xy(int v)
{
    return (long long)v * (1LL << XY_SHIFT) + (1LL << (XY_SHIFT - 1));
}

/* Divided away from zero so the k-th step lands on the far vertex. */
static inline long long fp_step_xy(int delta, int k)
{
    long long d = (long long)delta * (1LL << XY_SHIFT);
    if (delta < 0) d -= k - 1;
    else if (delta > 0) d += k - 1;
    return d / k;
}

/* Vertex coordinates wrap at eleven bits signed. */
static inline int sext11(int v)
{
    return ((v & 0x7FF) ^ 0x400) - 0x400;
}

static void line_segment(int x0, int y0, int x1, int y1, Rgb c0, Rgb c1,
                         bool semi)
{
    /* Same 1023x511 span limit as polygons, between the endpoints as sent. */
    if ((x1 > x0 ? x1 - x0 : x0 - x1) > 1023 ||
        (y1 > y0 ? y1 - y0 : y0 - y1) > 511) return;

    /* Lines are dithered whenever the draw mode allows, shaded or not. */
    Style s = {.semi = semi, .dither = tex_dither, .page = page};
    style_state(&s);
    const Pen pen = pen_of(&s);

    int i_dx = x1 > x0 ? x1 - x0 : x0 - x1;
    int i_dy = y1 > y0 ? y1 - y0 : y0 - y1;
    int k = i_dx > i_dy ? i_dx : i_dy;

    /* The walk starts from the left end. */
    if (x0 >= x1 && k > 0) {
        int tx = x0; x0 = x1; x1 = tx;
        int ty = y0; y0 = y1; y1 = ty;
        Rgb tc = c0; c0 = c1; c1 = tc;
    }

    long long dxdk = 0, dydk = 0;
    int drdk = 0, dgdk = 0, dbdk = 0;
    if (k) {
        dxdk = fp_step_xy(x1 - x0, k);
        dydk = fp_step_xy(y1 - y0, k);
        drdk = ((c1.r - c0.r) * (1 << RGB_SHIFT)) / k;
        dgdk = ((c1.g - c0.g) * (1 << RGB_SHIFT)) / k;
        dbdk = ((c1.b - c0.b) * (1 << RGB_SHIFT)) / k;
    }

    /* The hardware biases x by -1024, and y only when the line runs upwards. */
    long long curx = fp_xy(x0) - 1024;
    long long cury = fp_xy(y0) - (dydk < 0 ? 1024 : 0);
    int curr = (c0.r << RGB_SHIFT) | (1 << (RGB_SHIFT - 1));
    int curg = (c0.g << RGB_SHIFT) | (1 << (RGB_SHIFT - 1));
    int curb = (c0.b << RGB_SHIFT) | (1 << (RGB_SHIFT - 1));

    for (int i = 0; i <= k; i++) {
        int x = sext11((int)(curx >> XY_SHIFT));
        int y = sext11((int)(cury >> XY_SHIFT));
        if (x >= area_x0 && x <= area_x1 && y >= area_y0 && y <= area_y1) {
            Rgb c = { (curr >> RGB_SHIFT) & 0xFF, (curg >> RGB_SHIFT) & 0xFF,
                      (curb >> RGB_SHIFT) & 0xFF };
#ifdef SHIP_CLASSIC_RASTER
            if (scaled.scale) scaled_pixel(pen, x, y, c, 0, 0);
#endif
            plot(&pen, vram_at(x,y), x, y, c, 0, 0, false, semi, false, -1);
        }
        curx += dxdk; cury += dydk;
        curr += drdk; curg += dgdk; curb += dbdk;
    }
}

/* A polyline keeps taking vertices (each preceded by a colour when shaded)
 * until a terminator word arrives. */
static bool poly_active, poly_shaded, poly_semi, poly_want_colour;
static int  poly_x, poly_y;
static Rgb  poly_c;
static Rgb  poly_pc;    /* colour of the previous chain end */

/* The hardware tests four bits of each halfword, not 0x55555555 exactly. */
static inline bool poly_terminator(uint32_t word)
{
    return (word & 0xF000F000u) == 0x50005000u;
}

static void draw_line(void)
{
    uint32_t cmd = fifo[0] >> 24;
    bool gouraud = (cmd & 0x10) != 0;
    unsigned w = 0;
    Rgb c0 = colour_of(fifo[w++]);
    uint32_t xy0 = fifo[w++];
    Rgb c1 = gouraud ? colour_of(fifo[w++]) : c0;
    uint32_t xy1 = fifo[w++];

    int x0 = coord(xy0) + off_x, y0 = coord(xy0 >> 16) + off_y;
    int x1 = coord(xy1) + off_x, y1 = coord(xy1 >> 16) + off_y;
    line_segment(x0, y0, x1, y1, c0, c1, (cmd & 2) != 0);

    if (cmd & 8) {
        poly_active = true;
        poly_shaded = gouraud;
        poly_semi = (cmd & 2) != 0;
        poly_want_colour = gouraud;
        poly_x = x1;
        poly_y = y1;
        poly_pc = poly_c = c1;
    }
}

/* One word of a running polyline. */
static void poly_word(uint32_t word)
{
    if (poly_terminator(word)) { poly_active = false; return; }
    if (poly_want_colour) {
        poly_pc = poly_c;
        poly_c = colour_of(word);
        poly_want_colour = false;
        return;
    }
    int x = coord(word) + off_x, y = coord(word >> 16) + off_y;
    line_segment(poly_x, poly_y, x, y, poly_pc, poly_c, poly_semi);
    poly_x = x;
    poly_y = y;
    poly_want_colour = poly_shaded;
}

#ifdef SHIP_CLASSIC_RASTER
/* Seed untouched samples from the display page. Also mirror VRAM clears
 * and transfers, which bypass the primitive rasterizer. */
static void scaled_run(int x, int y, int count)
{
    const int n = scaled.scale;
    if (y < scaled.y || y >= scaled.y + scaled.height) return;
    int end = x + count;
    if (end > scaled.x + scaled.width) end = scaled.x + scaled.width;
    if (x < scaled.x) x = scaled.x;
    if (x >= end) return;
    const int start = ((y-scaled.y)*scaled.pitch + x-scaled.x)*n;
    const int length = (end-x)*n;
    int at = start;
    for (; x < end; ++x) {
        const int src = vram_at(x,y);
        for (int j = 0; j < n; ++j, ++at) {
            scaled.pixels[at] = vram[src];
            if (colour_mode == COLOUR_TRUE) memcpy(scaled.rgb+3*at, vram_hi+3*src, 3);
        }
    }
    for (int j = 1; j < n; ++j) {
        at = start+j*scaled.pitch;
        memcpy(scaled.pixels+at, scaled.pixels+start, length*sizeof(uint16_t));
        if (colour_mode == COLOUR_TRUE) memcpy(scaled.rgb+3*at, scaled.rgb+3*start, length*3);
    }
}
#endif

/* `n` pixels from VRAM index `i` in one colour, sixteen at a time. */
static void fill_run(int i, int n, uint16_t colour, const uint8_t *hi16)
{
    const uint64_t four = colour * UINT64_C(0x0001000100010001);
    uint16_t *px = &vram[i];
    for (int k = 0; k < n; k += 4) memcpy(px + k, &four, sizeof four);
    if (hi16)
        for (int k = 0; k < n; k += 16) memcpy(&vram_hi[(size_t)(i + k) * 3], hi16, 48);
#ifdef SHIP_CLASSIC_RASTER
    if (scaled.scale) scaled_run(i % VRAM_W, i / VRAM_W, n);
#endif
}

static void fill_rect(void)
{
    /* GP0(0x02) ignores the drawing area, the mask bit and the dither. */
    Rgb c = colour_of(fifo[0]);
    int x = (int)(fifo[1] & 0x3F0), y = (int)((fifo[1] >> 16) & 0x1FF);
    int w = (int)(((fifo[2] & 0x3FF) + 15) & ~15), h = (int)((fifo[2] >> 16) & 0x1FF);
    uint16_t colour = pack(c.r, c.g, c.b);
    Rgb      hi     = { clamp8(c.r), clamp8(c.g), clamp8(c.b) };
    /* x and w are whole multiples of sixteen, so each row is at most two
     * such runs, split where it wraps around the end of VRAM's row. */
    uint8_t hi16[48];
    for (int k = 0; k < 16; ++k) {
        hi16[k * 3 + 0] = (uint8_t)hi.r;
        hi16[k * 3 + 1] = (uint8_t)hi.g;
        hi16[k * 3 + 2] = (uint8_t)hi.b;
    }
    const uint8_t *shadow = colour_mode == COLOUR_TRUE ? hi16 : NULL;
    const int run = VRAM_W - x < w ? VRAM_W - x : w;
    for (int row = 0; row < h; row++) {
        const int line = vram_at(0, y + row);
        fill_run(line + x, run, colour, shadow);
        fill_run(line, w - run, colour, shadow);
    }
}

static void copy_vram(void)
{
    int sx = (int)(fifo[1] & 0x3FF), sy = (int)((fifo[1] >> 16) & 0x1FF);
    int dx = (int)(fifo[2] & 0x3FF), dy = (int)((fifo[2] >> 16) & 0x1FF);
    int w = (int)(((fifo[3] - 1) & 0x3FF) + 1), h = (int)((((fifo[3] >> 16) - 1) & 0x1FF) + 1);
    const Store st = store_now();
    for (int row = 0; row < h; row++)
        for (int col = 0; col < w; col++) {
            int      si = vram_at(sx + col, sy + row);
            int      di = vram_at(dx + col, dy + row);
            uint16_t v  = vram[si];
            if (st.mode == COLOUR_TRUE)
                store_at(st, di, v, vram_hi[si * 3], vram_hi[si * 3 + 1], vram_hi[si * 3 + 2]);
            else
                put_at(st, di, v);
#ifdef SHIP_CLASSIC_RASTER
            if (scaled.scale) scaled_run(di % VRAM_W, di / VRAM_W, 1);
#endif
        }
    if (gpu_texture_hook) gpu_texture_hook(vram, dx, dy, w, h);
}

/* How many words a command needs before it can run. */
static unsigned command_length(uint32_t word)
{
    unsigned cmd = word >> 24;
    if (cmd >= 0x20 && cmd < 0x40) {
        unsigned verts = (cmd & 8) ? 4 : 3;
        unsigned per = 1 + ((cmd & 4) ? 1 : 0);
        return 1 + verts * per + ((cmd & 0x10) ? verts - 1 : 0);
    }
    if (cmd >= 0x40 && cmd < 0x60) {
        /* A polyline's first segment; further vertices stream separately. */
        return (cmd & 0x10) ? 4 : 3;
    }
    if (cmd >= 0x60 && cmd < 0x80) {
        unsigned n = 2;
        if (cmd & 4) n++;
        if (((cmd >> 3) & 3) == 0) n++;
        return n;
    }
    switch (cmd) {
    case 0x02: return 3;
    case 0x80: return 4;
    case 0xA0: case 0xC0: return 3;
    default: break;
    }
    if (cmd >= 0x80 && cmd < 0xA0) return 4;
    if (cmd >= 0xA0 && cmd < 0xE0) return 3;
    return 1;
}

static void run_command(void)
{
    unsigned cmd = fifo[0] >> 24;

    if (cmd >= 0x20 && cmd < 0x40) { draw_polygon(); return; }
    if (cmd == 0xE1) {
        set_tex_page(fifo[0]);
        tex_dither = (fifo[0] >> 9) & 1;
        return;
    }
    if (cmd >= 0x60 && cmd < 0x80) { draw_rect(); return; }
    /* Queued draws carry their own texture window and mask bits, and the
     * offset only moves later vertices; the drawing area still drains the
     * queue, which relies on one area for all its draws. */
    switch (cmd) {
    case 0xE2:
        /* Texture window, in units of eight texels. */
        tw_mask_u = (int)((fifo[0] & 0x1F) * 8);
        tw_mask_v = (int)(((fifo[0] >> 5) & 0x1F) * 8);
        tw_off_u  = (int)(((fifo[0] >> 10) & 0x1F) * 8);
        tw_off_v  = (int)(((fifo[0] >> 15) & 0x1F) * 8);
        env_texwindow = fifo[0] & 0xFFFFFu;
        return;
    case 0xE5:
        off_x = (int)(fifo[0] & 0x7FF);
        off_y = (int)((fifo[0] >> 11) & 0x7FF);
        env_offset = fifo[0] & 0x3FFFFFu;
        if (off_x & 0x400) off_x -= 0x800;
        if (off_y & 0x400) off_y -= 0x800;
        return;
    case 0xE6:
        mask_set   = (fifo[0] & 1) != 0;
        mask_check = (fifo[0] & 2) != 0;
        return;
    default:
        break;
    }
    flush_draws();
    if (cmd >= 0x40 && cmd < 0x60) { draw_line(); return; }
    if (cmd >= 0x80 && cmd < 0xA0) { copy_vram(); return; }

    if (cmd >= 0xA0 && cmd < 0xC0) {                    /* CPU to VRAM */
        xfer_x = (int)(fifo[1] & 0x3FF);
        xfer_y = (int)((fifo[1] >> 16) & 0x1FF);
        xfer_w = (int)(((fifo[2] - 1) & 0x3FF) + 1);
        xfer_h = (int)((((fifo[2] >> 16) - 1) & 0x1FF) + 1);
        xfer_col = xfer_row = 0;
        xfer_in = true;
        return;
    }
    if (cmd >= 0xC0 && cmd < 0xE0) {                    /* VRAM to CPU */
        xfer_x = (int)(fifo[1] & 0x3FF);
        xfer_y = (int)((fifo[1] >> 16) & 0x1FF);
        xfer_w = (int)(((fifo[2] - 1) & 0x3FF) + 1);
        xfer_h = (int)((((fifo[2] >> 16) - 1) & 0x1FF) + 1);
        xfer_col = xfer_row = 0;
        xfer_out = true;
        return;
    }

    switch (cmd) {
    case 0x00: case 0x01: case 0x03: case 0x1F: break;  /* nop, cache, irq */
    case 0x02: fill_rect(); break;
    case 0xE3:
        area_x0 = (int)(fifo[0] & 0x3FF);
        area_y0 = (int)((fifo[0] >> 10) & 0x1FF);
        env_area_tl = fifo[0] & 0xFFFFFFu;
        break;
    case 0xE4:
        area_x1 = (int)(fifo[0] & 0x3FF);
        area_y1 = (int)((fifo[0] >> 10) & 0x1FF);
        env_area_br = fifo[0] & 0xFFFFFFu;
        break;
    default:
        break;
    }
}

#ifdef SHIP_CLASSIC_RASTER
static inline void classic_word(uint32_t word)
#else
void gpu_gp0(uint32_t word)
#endif
{
    if (xfer_in) {
        /* Two texels per word, left to right, wrapping at the rectangle. */
        for (int half = 0; half < 2 && xfer_row < xfer_h; half++) {
            uint16_t v = (uint16_t)(word >> (16 * half));
            int      i = vram_at(xfer_x + xfer_col, xfer_y + xfer_row);
            vram[i] = v;
            if (colour_mode == COLOUR_TRUE) {
                vram_hi[i * 3 + 0] = (uint8_t)expand5(v & 31);
                vram_hi[i * 3 + 1] = (uint8_t)expand5((v >> 5) & 31);
                vram_hi[i * 3 + 2] = (uint8_t)expand5((v >> 10) & 31);
            }
            if (++xfer_col == xfer_w) { xfer_col = 0; xfer_row++; }
#ifdef SHIP_CLASSIC_RASTER
            if (scaled.scale) scaled_run(i % VRAM_W, i / VRAM_W, 1);
#endif
        }
        if (xfer_row >= xfer_h) {
            xfer_in = false;
            if (gpu_texture_hook) gpu_texture_hook(vram, xfer_x, xfer_y, xfer_w, xfer_h);
        }
        return;
    }

    if (poly_active) { poly_word(word); return; }

    if (fifo_len == 0) fifo_want = command_length(word);
    if (fifo_len < FIFO_MAX) fifo[fifo_len] = word;
    fifo_len++;

    if (fifo_len >= fifo_want || fifo_len >= FIFO_MAX) {
        run_command();
        fifo_len = 0;
    }
}

#ifndef SHIP_CLASSIC_RASTER
void gpu_gp0_list(const uint32_t *words, int count)
{
    if (!count) return;
    if (gpu_list_profile) gpu_list_profile(true);
    batching = gpu_parallel_rows != NULL;
    for (int i = 0; i < count; ++i) gpu_gp0(words[i]);
    flush_draws();
    batching = false;
    if (gpu_list_profile) gpu_list_profile(false);
}

/* The drawing state a list sent between the game's own may change. */
static struct {
    int area_x0, area_y0, area_x1, area_y1, off_x, off_y;
    TexturePage page;
    bool tex_dither, mask_set, mask_check;
    int tw_mask_u, tw_mask_v, tw_off_u, tw_off_v;
    uint32_t env_texwindow, env_area_tl, env_area_br, env_offset;
} aside;

void gpu_aside_begin(void)
{
    aside.area_x0 = area_x0; aside.area_y0 = area_y0; aside.area_x1 = area_x1; aside.area_y1 = area_y1;
    aside.off_x = off_x; aside.off_y = off_y;
    aside.page = page;
    aside.tex_dither = tex_dither; aside.mask_set = mask_set; aside.mask_check = mask_check;
    aside.tw_mask_u = tw_mask_u; aside.tw_mask_v = tw_mask_v; aside.tw_off_u = tw_off_u; aside.tw_off_v = tw_off_v;
    aside.env_texwindow = env_texwindow; aside.env_area_tl = env_area_tl;
    aside.env_area_br = env_area_br; aside.env_offset = env_offset;
}

void gpu_aside_end(void)
{
    area_x0 = aside.area_x0; area_y0 = aside.area_y0; area_x1 = aside.area_x1; area_y1 = aside.area_y1;
    off_x = aside.off_x; off_y = aside.off_y;
    page = aside.page;
    tex_dither = aside.tex_dither; mask_set = aside.mask_set; mask_check = aside.mask_check;
    tw_mask_u = aside.tw_mask_u; tw_mask_v = aside.tw_mask_v; tw_off_u = aside.tw_off_u; tw_off_v = aside.tw_off_v;
    env_texwindow = aside.env_texwindow; env_area_tl = aside.env_area_tl;
    env_area_br = aside.env_area_br; env_offset = aside.env_offset;
}

/* Displayed width from the horizontal range: both ends floored to a whole
 * dot and clamped to the scanline's active window. */
static void derive_display_width(void)
{
    if (!hrange_set || dot_div <= 0) return;

    const int total = disp_pal ? 3406 : 3413;
    const int act_s = 488;
    const int act_e = disp_pal ? 3300 : 3288;

    int x1 = hrange_x1 < total ? hrange_x1 : total;
    int x2 = hrange_x2 < total ? hrange_x2 : total;
    int hs = (x1 / dot_div) * dot_div;
    int he = (x2 / dot_div) * dot_div;

    if (hs < act_s) hs = act_s;
    if (hs > act_e) hs = act_e;
    if (he < hs) he = hs;
    if (he > act_e) he = act_e;

    int w = (he - hs) / dot_div;
    if (w > 0) disp_w = w;
}

static void gpu_reset(void);

void gpu_gp1(uint32_t word)
{
    unsigned cmd = (word >> 24) & 0xFF;
    switch (cmd) {
    case 0x00: gpu_reset(); break;
    case 0x01:
        fifo_len = 0;
        xfer_in = xfer_out = false;
        poly_active = false;
        break;
    case 0x03:
        disp_off = (word & 1) != 0;
        break;
    case 0x04:
        dma_dir = word & 3u;
        break;
    case 0x05:
        disp_x = (int)(word & 0x3FF);
        disp_y = (int)((word >> 10) & 0x1FF);
        break;
    case 0x06:
        hrange_x1 = (int)(word & 0xFFF);
        hrange_x2 = (int)((word >> 12) & 0xFFF);
        hrange_set = true;
        derive_display_width();
        break;
    case 0x07: {
        /* The vertical range is the only source of the display height. */
        int y1 = (int)(word & 0x3FF), y2 = (int)((word >> 10) & 0x3FF);
        vrange_start = y1; vrange_end = y2;
        if (y2 > y1) {
            disp_lines = y2 - y1;
            disp_h = disp_lines * (disp_double ? 2 : 1);
        }
        break;
    }
    case 0x08: {
        static const int widths[] = { 256, 320, 512, 640 };
        /* Dot clock divider, indexed by mode bits 0..1 and bit 6. */
        static const int dividers[] = { 10, 8, 5, 4, 7, 7, 7, 7 };
        disp_w = (word & 0x40) ? 368 : widths[word & 3];
        dot_div = dividers[(word & 3) | ((word & 0x40) ? 4 : 0)];
        disp_double = (word & 4) && (word & 0x20);
        disp_h = disp_lines * (disp_double ? 2 : 1);
        disp_24bit = (word & 0x10) != 0;
        disp_pal   = (word & 8) != 0;
        derive_display_width();
        break;
    }
    case 0x10:
        /* Get GPU info: latch an environment word (or the GPU type, 2) for
         * the next GPUREAD; other selectors leave the latch alone. */
        switch (word & 0xF) {
        case 0x02: read_latch = env_texwindow; break;
        case 0x03: read_latch = env_area_tl;   break;
        case 0x04: read_latch = env_area_br;   break;
        case 0x05: read_latch = env_offset;    break;
        case 0x07: read_latch = 2;             break;
        case 0x08: read_latch = 0;             break;
        default: break;
        }
        break;
    default:
        break;
    }
}

bool gpu_pal(void)
{
    return disp_pal;
}

void gpu_timing(GpuTiming *out)
{
    unsigned line = disp_pal ? 3406 : 3413;
    unsigned lines = disp_pal ? 314 : 263;
    out->horizontal_start = hrange_set ? (unsigned)hrange_x1 : 512;
    out->horizontal_end = hrange_set ? (unsigned)hrange_x2 : 3072;
    if (out->horizontal_start > line) out->horizontal_start = line;
    if (out->horizontal_end > line) out->horizontal_end = line;
    out->vertical_start = vrange_start < lines ? vrange_start : lines;
    out->vertical_end = vrange_end < lines ? vrange_end : lines;
    out->dot_divider = dot_div;
    out->pal = disp_pal;
}

uint32_t gpu_read(void)
{
    if (!xfer_out) return read_latch;
    uint32_t word = 0;
    for (int half = 0; half < 2 && xfer_row < xfer_h; half++) {
        word |= (uint32_t)vram_get(xfer_x + xfer_col, xfer_y + xfer_row) << (16 * half);
        if (++xfer_col == xfer_w) { xfer_col = 0; xfer_row++; }
    }
    if (xfer_row >= xfer_h) xfer_out = false;
    read_latch = word;
    return word;
}

uint32_t gpu_status_bits(void)
{
    uint32_t bits = xfer_out ? 0x08000000u : 0u;  /* VRAM data waiting to be read */
    if (disp_off) bits |= 0x00800000u;            /* bit 23: display blanked */
    bits |= (uint32_t)dma_dir << 29;              /* bits 29..30: DMA direction */
    /* Bit 25, DMA request, depends on the direction. */
    switch (dma_dir) {
    case 1: bits |= 0x02000000u; break;                        /* FIFO not full */
    case 2: bits |= 0x02000000u; break;                        /* ready for CPU->GP0 */
    case 3: if (xfer_out) bits |= 0x02000000u; break;          /* ready for GPUREAD */
    default: break;                                            /* off: nothing wanted */
    }
    return bits;
}

static void gpu_reset(void)
{
    fifo_len = 0;
    xfer_in = xfer_out = false;
    poly_active = false;
    area_x0 = area_y0 = 0;
    area_x1 = VRAM_W - 1;
    area_y1 = VRAM_H - 1;
    off_x = off_y = 0;
    disp_lines = 240;
    disp_double = false;
    hrange_set = false;
    hrange_x1 = hrange_x2 = 0;
    dot_div = 8;
    vrange_start = 16; vrange_end = 256;
    disp_w = 320;
    /* GP1(0x00) blanks the display and turns DMA off. */
    disp_off = true;
    dma_dir = 0;
    tw_mask_u = tw_mask_v = tw_off_u = tw_off_v = 0;
    mask_set = mask_check = false;
}

void gpu_display_rect(int *x, int *y, int *w, int *h)
{
    *x = disp_x; *y = disp_y;
    if (scan_valid) { *w = scan_w; *h = scan_h; }
    else            { *w = disp_w; *h = disp_h; }
}

bool gpu_display_rgb24(void)
{
    return scan_valid ? scan_rgb24 : disp_24bit;
}
#endif

/* The displayed rectangle as 8-bit RGB rows.  The hardware fetches VRAM four
 * pixels at a time, so columns past the rounded fetch width stay black. */
typedef struct { uint8_t *rgb; int stride, x, y; } DisplayRows;

/* `bytes` from a ring of `size` bytes, starting `at` bytes in. */
static void copy_ring(uint8_t *out, const uint8_t *ring, size_t size, size_t at, size_t bytes)
{
    while (bytes) {
        size_t n = size - at < bytes ? size - at : bytes;
        memcpy(out, ring + at, n);
        out += n;
        bytes -= n;
        at = 0;
    }
}

/* `n` 15-bit pixels widened to RGB with expand5(), whose values `wide` holds. */
static void expand_run(uint8_t *out, const uint16_t *src, int n, const uint8_t *wide)
{
#ifdef __ARM_NEON
    const uint16x8_t mask = vdupq_n_u16(31), scale = vdupq_n_u16(527), bias = vdupq_n_u16(23);
    for (; n >= 8; n -= 8, src += 8, out += 24) {
        const uint16x8_t v = vld1q_u16(src);
        uint8x8x3_t rgb;
        rgb.val[0] = vshrn_n_u16(vmlaq_u16(bias, vandq_u16(v, mask), scale), 6);
        rgb.val[1] = vshrn_n_u16(vmlaq_u16(bias, vandq_u16(vshrq_n_u16(v, 5), mask), scale), 6);
        rgb.val[2] = vshrn_n_u16(vmlaq_u16(bias, vandq_u16(vshrq_n_u16(v, 10), mask), scale), 6);
        vst3_u8(out, rgb);
    }
#endif
    for (; n > 0; --n, ++src, out += 3) {
        const unsigned v = *src;
        out[0] = wide[v & 31];
        out[1] = wide[(v >> 5) & 31];
        out[2] = wide[(v >> 10) & 31];
    }
}

static void compose_rows(const void *data, int y, int end)
{
    const DisplayRows *display = data;
    const int left = display->x & (VRAM_W - 1), top = display->y, width = disp_w;
    const bool rgb24 = disp_24bit, true_colour = colour_mode == COLOUR_TRUE;
    int vram_w = (width + 2) & ~3;
    if (vram_w > width) vram_w = width;
    if (vram_w < 0) vram_w = 0;
    uint8_t wide[32];
    for (int v = 0; v < 32; ++v) wide[v] = (uint8_t)expand5(v);
    for (; y < end; y++) {
        const int line = ((top + y) & (VRAM_H - 1)) * VRAM_W;
        uint8_t *out = display->rgb + (size_t)y * display->stride;
        if (rgb24) {
            /* Packed triples, wrapping at the end of the VRAM row. */
            copy_ring(out, (const uint8_t *)&vram[line], VRAM_W * 2, (size_t)left * 2, (size_t)vram_w * 3);
        } else if (true_colour) {
            copy_ring(out, &vram_hi[(size_t)line * 3], VRAM_W * 3, (size_t)left * 3, (size_t)vram_w * 3);
        } else {
            const int run = VRAM_W - left < vram_w ? VRAM_W - left : vram_w;
            expand_run(out, &vram[line + left], run, wide);
            expand_run(out + run * 3, &vram[line], vram_w - run, wide);
        }
        if (width > vram_w) memset(out + vram_w * 3, 0, (size_t)(width - vram_w) * 3);
    }
}

static void compose_display(uint8_t *rgb, int stride, int x, int y)
{
    DisplayRows rows = {rgb, stride, x, y};
    if (gpu_parallel_rows && disp_h * disp_w >= MIN_SPLIT_PIXELS)
        gpu_parallel_rows(compose_rows, &rows, 0, disp_h);
    else compose_rows(&rows, 0, disp_h);
}

#ifdef SHIP_CLASSIC_RASTER
void classic_raster_begin(uint16_t *pixels, ColourMode mode)
{
    vram = pixels;
    colour_mode = mode;
    batching = gpu_parallel_rows != NULL;
}

void classic_raster_scale(uint16_t *pixels, uint8_t *rgb, int x, int y, int width, int height, int scale)
{
    scaled.x = x;
    scaled.y = y;
    scaled.width = width;
    scaled.height = height;
    scaled.pitch = width*scale;
    scaled.scale = scale;
    scaled.pixels = pixels;
    scaled.rgb = rgb;
    for (int row = y; row < y+height; ++row) scaled_run(x,row,width);
}

void classic_raster_words(const uint32_t *words, unsigned count)
{
    for (unsigned i = 0; i < count; ++i) classic_word(words[i]);
}

void classic_raster_rgb(uint8_t *out, int pitch, int x, int y, int width, int height)
{
    flush_draws();
    batching = false;
    disp_w = width;
    disp_h = height;
    if (scaled.scale) {
        const int rows = height*scaled.scale;
        const int used = (width - (width%4 == 1))*scaled.scale;
        uint8_t wide[32];
        for (int v = 0; v < 32; ++v) wide[v] = (uint8_t)expand5(v);
        for (int row = 0; row < rows; ++row) {
            const int start = row*scaled.pitch;
            if (colour_mode != COLOUR_TRUE)
                expand_run(out+3*start, scaled.pixels+start, used, wide);
            if (used < scaled.pitch) memset(out+3*(start+used), 0, 3*(scaled.pitch-used));
        }
        scaled.scale = 0;
    } else compose_display(out, pitch, x, y);
    vram = NULL;
}
#else
void gpu_discard_scanout(void) { scan_valid = false; }

const uint8_t *gpu_scanout_at(int x, int y)
{
    if (!scan_rows || scan_w != disp_w || scan_h != disp_h) {
        free(scan_rows);
        scan_w = disp_w;
        scan_h = disp_h;
        scan_stride = scan_w * 3;
        scan_rows = malloc((size_t)scan_h * scan_stride);
        if (!scan_rows) {
            scan_valid = false;
            return NULL;
        }
    }
    compose_display(scan_rows, scan_stride, x & 0x3FF, y & 0x1FF);
    scan_rgb24 = disp_24bit;
    scan_valid = true;
    return scan_rows;
}

const uint8_t *gpu_scanout(void) { return gpu_scanout_at(disp_x, disp_y); }

void gpu_copy_display(uint8_t *rgb, int stride)
{
    if (!scan_valid) {
        compose_display(rgb, stride, disp_x, disp_y);
        return;
    }
    for (int y = 0; y < scan_h; y++)
        memcpy(rgb + (size_t)y * stride, scan_rows + (size_t)y * scan_stride,
               (size_t)scan_w * 3);
}

bool gpu_write_ppm(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    int x, y, w, h;
    gpu_display_rect(&x, &y, &w, &h);
    uint8_t *rgb = malloc((size_t)w * h * 3);
    if (!rgb) { fclose(f); return false; }
    gpu_copy_display(rgb, w * 3);
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    fwrite(rgb, 1, (size_t)w * h * 3, f);
    free(rgb);
    fclose(f);
    return true;
}
#endif
