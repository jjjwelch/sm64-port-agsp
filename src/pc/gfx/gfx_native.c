/* gfx_native.c -- the console's own renderer for the game's display lists, in place of the port's Fast3D emulation (gfx_pc.c and
 * gfx_opengl.c, still there as sm64.ini native=0).
 *
 * The old way ran every triangle through a model of the N64's graphics chips: its state checked piece by piece, its culling done with six
 * divisions, three whole vertices written for it (up to 26 floats each, every colour of the combiner in each corner), and each run of
 * triangles copied to the driver by itself. Here:
 *   - a vertex is 28 bytes, transformed on the vector unit and written once however many triangles share it;
 *   - what is the same for a whole draw (texture scale and offset, colours, fog) is a constant of the shaders, and the shaders are written
 *     for what the material comes to: a colour known to be 0 or 1 is folded away, an alpha that is always 1 isn't blended;
 *   - the list is read once, in one loop, and only notes the draws down. The state is worked out when something changed and a triangle
 *     that can be seen follows. Solid draws of the same material are put together, so there are fewer of them;
 *   - the frame's vertices and indices go to the driver in one piece;
 *   - textures go to the GPU in the N64's own 16-bit layout where there is one (half the memory and bandwidth), once, and stay. */
#ifdef TARGET_ARM
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <arm_neon.h>
#ifndef _LANGUAGE_C
#define _LANGUAGE_C
#endif
#include <ultra64.h>
#define GL_GLEXT_PROTOTYPES 1
#include <SDL2/SDL_opengles2.h>
#include "gfx_pc.h"
#include "gfx_native.h"
#include "../arm/arm_platform.h"
#include "../arm/tex_hd.h"

#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)

int gNativeGfx;
/* ------------------------------------------------------------------------------------------------ what is noted down while the list is read */
typedef struct {
    float x, y, z, w, u, v;
    uint32_t c;                         /* shade r g b, and its alpha or the fog's factor */
} NVtx;
typedef struct {
    NVtx v;
    uint32_t gen, slot;                 /* where it is in the frame's buffer, if gen is the buffer's */
    uint8_t clip;                       /* which sides of the picture it is outside of */
} LVtx;
typedef struct Program Program;
/* all that a draw depends on, compared as bytes (no gaps) */
typedef struct {
    Program *prg;
    uint32_t tex[2];                    /* GL names */
    uint8_t depth;                      /* 1 test, 2 write, 4 decal */
    uint8_t blend, pad[2];
    int16_t vp[4], sc[4];
    float st[4];                        /* texture coordinate = (u, v) * xy + zw */
    float prim[4], env[4], fog[4];
} NState;
typedef struct { NState s; uint32_t hash, count; int solid; } NDraw;
typedef struct { uint32_t first, draw; } NRun;

#define MAX_NV 60000
#define MAX_NI (3 * 24000)
#define MAX_DRAWS 2048
#define MAX_RUNS 8192
static NVtx *nVtx;
static uint16_t *nIdx, *nIdx2;
static NDraw *nDraw;
static NRun *nRun;
static uint32_t nv, ni, nDraws, nRuns, nGen = 1;
static int nMerged, sSort;

/* ------------------------------------------------------------------------------------------------ the list's state */
#define NVERTS 64
static LVtx L[NVERTS + 8];                /* the last: a rectangle's four, and those of a triangle that is cut */
static float MV[11][4][4], P[4][4], MP[4][4];
static int mvTop, mpDirty, lightsDirty, lookDirty;
static Light_t lights[4];
static float lightDir[3][3], lookDir[2][3];
static unsigned numLights;              /* the last one is the ambient light */
static uint32_t geom, omL, omH, ccHi, ccLo;
static int fogMul, fogOfs, scaleS, scaleT;
static uint8_t primC[4], envC[4], fogC[4], fillC[4];
static struct { const uint8_t *addr; uint8_t siz, slot; } img;
static struct { const uint8_t *addr; uint32_t bytes; } loaded[2];
static const uint8_t *palette;
static struct { uint8_t fmt, siz, cms, cmt; uint16_t uls, ult, lrs, lrt; uint32_t line; } tile;
static int16_t vp[4], sc[4];
static void *zImg, *cImg;
static int dirty;                       /* something the triangles' state is made of changed */
static float ratioX, ratioY, aspectX;
/* The game draws nothing that is nearer to the camera than its near plane, 100 mostly. It looks past what comes between the camera and Mario that way, a door or a
 * post; but a wall beside the camera has a hole in it then, in a wide picture more than in the N64's. So the depth's range begins at NEAREST: z' = z * nearS + w * (1 - nearS), which leaves the far plane where it is (and the fog is told), and
 * near_part() decides what of a triangle that comes nearer than the game's own plane (nearW) is drawn. */
#define NEAREST 10.0f
static float nearS = 1.0f, nearW;
static void near_of(void) {
    nearS = 1.0f; nearW = 0.0f;
    if (P[0][3] == 0.0f && P[1][3] == 0.0f && P[2][3] < 0.0f && P[3][3] == 0.0f && P[2][2] < -1.0f) {       /* (a plain perspective) */
        const float n = P[3][2] / (P[2][2] + P[2][3]);
        if (n > NEAREST) { nearS = NEAREST / n; nearW = n; }
    }
}
static float rtSx = 1.0f;

/* ------------------------------------------------------------------------------------------------ textures */
typedef struct { const uint8_t *addr, *pal; uint32_t bytes; uint16_t line; uint8_t fmt, siz, mode; GLuint id; uint32_t sum; int next; int16_t w, h, ax, ay, aw, ah; uint32_t used, size; uint8_t past; } Tex;      /* ax..ah: in the atlas; size: a finer picture's bytes; past: that is drawn past its edge, 1 across, 2 down */
static Tex *sTex;
static int sTexN, sTexMax, sTexHash[2048];
static unsigned sTexBytes;
static GLuint boundTex[3];
static int activeUnit;
extern const char __executable_start[], _end[];

static void bind_tex(int unit, GLuint id) {
    if (boundTex[unit] == id) return;
    if (activeUnit != unit) { glActiveTexture(GL_TEXTURE0 + unit); activeUnit = unit; }
    glBindTexture(GL_TEXTURE_2D, id);
    boundTex[unit] = id;
}

static void bind_tex_params(GLuint id, int linear, GLenum ws, GLenum wt) {
    bind_tex(0, id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, linear ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, linear ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, ws);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wt);
}

static void tex_size(Tex *t) {
    const int l = t->line, h = l ? (int)(t->bytes / l) : 0;
    t->h = (int16_t)(t->siz == G_IM_SIZ_32b ? h / 2 : h);
    t->w = (int16_t)(t->siz == G_IM_SIZ_4b ? l * 2 : t->siz == G_IM_SIZ_8b ? l : l / 2);
}

/* ---- finer pictures (tex_hd.h), from sm64hd.dat if it is there and sm64.ini doesn't say hdtextures=0 */
static int sHd, sTexLog;
static uint32_t sPic;                   /* counts the pictures */
#define FINE_MOST (40u << 20)
void arm_log(const char *f, ...) { va_list a; if (!sTexLog) return; va_start(a, f); vfprintf(stderr, f, a); va_end(a); }

/* the emulators add up the tile as it is drawn, of which the loaded rows can be more */
static int finer(const Tex *t, HdPic *p) {
    const int tw = (tile.lrs - tile.uls + 4) / 4, th = (tile.lrt - tile.ult + 4) / 4;
    const int stride = t->siz == G_IM_SIZ_32b ? t->line * 2 : t->line;
    int k;
    for (k = 0; k < 2; k++) {
        const int w = k || tw > t->w ? t->w : tw, h = k || th > t->h ? t->h : th;
        uint32_t crc, pal;
        int there;
        if (k && w == (tw > t->w ? t->w : tw) && h == (th > t->h ? t->h : th)) break;
        crc = tex_crc(t->addr, 0, t->siz, w, h, stride, 0);
        pal = t->fmt == G_IM_FMT_CI ? tex_crc_palette(t->addr, t->siz, w, h, stride, t->pal) : 0;
        there = hd_find(crc, pal, t->fmt, t->siz, p) && p->kind < HD_ROW8;
        if (sTexLog) arm_log("tex: %08X %d %d %dx%d %08X of %dx%d%s\n", crc, t->fmt, t->siz, w, h, pal, t->w, t->h, there ? " there" : "");
        if (there) return 1;
    }
    return 0;
}

static uint8_t pixels[65536];
/* its texels as the GPU takes them; `wide`: as 8-bit r g b a, for the atlas */
static const void *decode(const Tex *t, GLenum *fmt, GLenum *type, int wide) {
    const uint8_t *a = t->addr;
    const uint32_t n = t->bytes, texels = (uint32_t)t->w * t->h;
    uint32_t i;
    const void *px = pixels;
    *fmt = GL_LUMINANCE_ALPHA; *type = GL_UNSIGNED_BYTE;
    if (t->fmt == G_IM_FMT_RGBA && t->siz == G_IM_SIZ_16b) {
        *fmt = GL_RGBA; *type = GL_UNSIGNED_SHORT_5_5_5_1;
        for (i = 0; i + 1 < n; i += 2) { pixels[i] = a[i + 1]; pixels[i + 1] = a[i]; }
    } else if (t->fmt == G_IM_FMT_RGBA && t->siz == G_IM_SIZ_32b) {
        *fmt = GL_RGBA; px = a;
    } else if (t->fmt == G_IM_FMT_CI) {
        uint16_t *o = (uint16_t *)pixels;
        *fmt = GL_RGBA; *type = GL_UNSIGNED_SHORT_5_5_5_1;
        if (t->siz == G_IM_SIZ_4b)
            for (i = 0; i < n * 2; i++) { const unsigned c = a[i / 2] >> (4 - (i & 1) * 4) & 15; o[i] = (uint16_t)(t->pal[c * 2] << 8 | t->pal[c * 2 + 1]); }
        else
            for (i = 0; i < n; i++) o[i] = (uint16_t)(t->pal[a[i] * 2] << 8 | t->pal[a[i] * 2 + 1]);
    } else if (t->fmt == G_IM_FMT_IA && t->siz == G_IM_SIZ_16b) {
        px = a;
    } else if (t->fmt == G_IM_FMT_IA && t->siz == G_IM_SIZ_8b) {
        for (i = 0; i < n; i++) { pixels[2 * i] = (a[i] >> 4) * 0x11; pixels[2 * i + 1] = (a[i] & 15) * 0x11; }
    } else if (t->fmt == G_IM_FMT_IA) {
        for (i = 0; i < n * 2; i++) { const unsigned c = a[i / 2] >> (4 - (i & 1) * 4) & 15; pixels[2 * i] = (c >> 1) * 0x24; pixels[2 * i + 1] = c & 1 ? 255 : 0; }
    } else {                            /* I: the alpha is 1, as the old renderer has it */
        *fmt = GL_LUMINANCE;
        if (t->siz == G_IM_SIZ_4b) for (i = 0; i < n * 2; i++) pixels[i] = (a[i / 2] >> (4 - (i & 1) * 4) & 15) * 0x11;
        else px = a;
    }
    if (wide) {                         /* (from the end, as it grows in place) */
        uint32_t *o = (uint32_t *)pixels;
        const uint8_t *q = px;
        for (i = texels; i-- > 0;) {
            if (*type != GL_UNSIGNED_BYTE) {
                const unsigned c = ((const uint16_t *)q)[i];
                o[i] = ((c >> 11) * 255 + 15) / 31 | ((c >> 6 & 31) * 255 + 15) / 31 << 8 | ((c >> 1 & 31) * 255 + 15) / 31 << 16 | (c & 1 ? 0xFF000000u : 0);
            } else if (*fmt == GL_RGBA) memcpy(&o[i], q + 4 * i, 4);
            else if (*fmt == GL_LUMINANCE) o[i] = q[i] * 0x010101u | 0xFF000000u;
            else o[i] = q[2 * i] * 0x010101u | (uint32_t)q[2 * i + 1] << 24;
        }
        px = pixels;
    }
    return px;
}

static GLenum wrap_of(unsigned cm) { return cm & G_TX_CLAMP ? GL_CLAMP_TO_EDGE : cm & G_TX_MIRROR ? GL_MIRRORED_REPEAT : GL_REPEAT; }

static void upload(Tex *t) {
    GLenum fmt, type;
    const void *px;
    HdPic p;
    if (!t->id) glGenTextures(1, &t->id);
    bind_tex_params(t->id, t->mode >> 4, wrap_of(t->mode & 3), wrap_of(t->mode >> 2 & 3));
    if ((sHd || sTexLog) && finer(t, &p)) {
        const uint8_t *d;
        HdPic q;
        const int made = hd_edges(&p, t->past & 1, t->past >> 1, &q);      /* (the goombas' faces) */
        int i, w, h;
        if (made) { if (sTexLog) arm_log("hd: edges of %dx%d, %u for %u bytes\n", q.w, q.h, q.bytes, p.bytes); p = q; }
        d = p.data; w = p.w; h = p.h;
        for (i = 0; i < p.levels; i++) {
            const int n = p.kind == HD_ETC1 ? (w + 3) / 4 * ((h + 3) / 4) * 8 : w * h * 2;
            if (p.kind == HD_ETC1) glCompressedTexImage2D(GL_TEXTURE_2D, i, p.format, w, h, 0, n, d);
            else glTexImage2D(GL_TEXTURE_2D, i, p.format, w, h, 0, p.format, p.type, d);
            d += n;
            w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1;
        }
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, p.levels > 1 ? GL_LINEAR_MIPMAP_NEAREST : GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        t->size = p.bytes;
        if (made) free((void *)p.data);
        return;
    }
    t->size = 0;
    px = decode(t, &fmt, &type, 0);
    glTexImage2D(GL_TEXTURE_2D, 0, fmt, t->w, t->h, 0, fmt, type, px);
    sTexBytes += (unsigned)t->w * t->h * (type != GL_UNSIGNED_BYTE ? 2 : fmt == GL_RGBA ? 4 : fmt == GL_LUMINANCE ? 1 : 2);
}

/* what tile `t` was loaded with. The game's textures are parts of the program and never change; one that is somewhere else (made while the
 * game runs) is looked at again each time */
static Tex *texture(int t, int linear) {
    const uint8_t *a = loaded[t].addr;
    const uint8_t mode = (uint8_t)((linear ? 16 : 0) | (tile.cms & 3) | (tile.cmt & 3) << 2);
    const uint8_t *pal = tile.fmt == G_IM_FMT_CI ? palette : NULL;
    const unsigned h = (unsigned)((uintptr_t)a >> 3 ^ (uintptr_t)a >> 13 ^ (unsigned)mode * 37u) & 2047;
    const int fixed = (const char *)a >= __executable_start && (const char *)a < _end;
    uint32_t sum = 0, i;
    int k;
    Tex *x;
    if (!fixed && a) for (i = 0; i < loaded[t].bytes; i++) sum = sum * 31 + a[i];
    for (k = sTexHash[h]; k; k = sTex[k].next) {
        x = &sTex[k];
        if (x->addr == a && x->mode == mode && x->fmt == tile.fmt && x->siz == tile.siz && x->line == tile.line && x->bytes == loaded[t].bytes && x->pal == pal) {
            if (x->sum != sum) {        /* (a draw of this frame that still needs the old one: not in this game) */
                x->sum = sum;
                x->ax = -2;
                if (x->id) upload(x);
            }
            return x;
        }
    }
    if (sTexN + 1 >= sTexMax) { sTexMax = sTexMax ? sTexMax * 2 : 1024; sTex = realloc(sTex, sTexMax * sizeof(Tex)); if (!sTexN) sTexN = 1; }
    k = sTexN++;
    x = &sTex[k];
    memset(x, 0, sizeof(*x));
    x->addr = a; x->pal = pal; x->bytes = loaded[t].bytes; x->line = (uint16_t)tile.line; x->fmt = tile.fmt; x->siz = tile.siz; x->mode = mode; x->sum = sum;
    tex_size(x);
    x->ax = fixed && a && x->w > 0 && x->h > 0 && x->w <= 64 && x->h <= 64 ? -1 : -2;
    x->next = sTexHash[h];
    sTexHash[h] = k;
    return x;
}
static GLuint tex_gl(Tex *t) {
    t->used = sPic;
    if (!t->id && t->addr && t->w > 0 && t->h > 0) upload(t);
    return t->id;
}

/* The finer pictures are many times as large: once they come to a lot, those that nothing has used for a while go. (Between two pictures.) */
static void tex_trim(void) {
    static uint32_t most;
    uint32_t all = 0, age;
    int i;
    for (i = 1; i < sTexN; i++) all += sTex[i].size;
    if (sTexLog && all > most + (2u << 20)) arm_log("hd: %u MB of finer pictures at once\n", (most = all) >> 20);
    for (age = 900; all > FINE_MOST && age >= 30; age /= 3)
        for (i = 1; i < sTexN; i++) {
            Tex *t = &sTex[i];
            if (!t->size || !t->id || sPic - t->used <= age) continue;
            all -= t->size;
            glDeleteTextures(1, &t->id);
            if (boundTex[0] == t->id) boundTex[0] = 0;
            if (boundTex[1] == t->id) boundTex[1] = 0;
            t->id = 0; t->size = 0;
        }
}

/* The small pictures of the flat parts of the screen -- letters, numbers, the pieces of the sky -- go into one large texture each time a new
 * one is met, so that a page of text is one draw and not one a letter. Each has a border as its edges would be continued. */
#define AW 1024
#define AH 1024
static struct Atlas { GLuint id; uint32_t *px; int y, y0, y1, shelves; struct { int16_t y, h, x; } shelf[AH / 10]; } sAtlas[2];
static int atlas_add(Tex *t) {
    struct Atlas *A = &sAtlas[t->mode >> 4 & 1];
    int w, h;
    GLenum f, ty;
    const uint32_t *px;
    HdPic p;
    int i, x, y, fine = 0;
    if (t->ax != -1) return t->ax >= 0;
    t->ax = -2;
    t->aw = t->w; t->ah = t->h;
    if (sHd && finer(t, &p)) {          /* a letter: in here; a piece of the sky: a picture of its own */
        if (p.kind == HD_ETC1 || p.w > 128 || p.h > 128 || (t->w > 16 && t->h > 16)) return 0;
        fine = 1;
        t->aw = (int16_t)p.w; t->ah = (int16_t)p.h;
    }
    w = t->aw + 2; h = t->ah + 2;
    if (!A->px) {
        A->px = calloc(AW * AH, 4);
        if (!A->px) return 0;
        glGenTextures(1, &A->id);
        bind_tex_params(A->id, t->mode >> 4, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, AW, AH, 0, GL_RGBA, GL_UNSIGNED_BYTE, A->px);
        A->y0 = AH; A->y1 = 0;
    }
    for (i = 0; i < A->shelves; i++) if (A->shelf[i].h == h && A->shelf[i].x + w <= AW) break;
    if (i == A->shelves) {
        if (A->y + h > AH || i >= AH / 10) return 0;    /* full: the rest are textures of their own */
        A->shelf[i].y = (int16_t)A->y; A->shelf[i].h = (int16_t)h; A->shelf[i].x = 0;
        A->y += h;
        A->shelves++;
    }
    t->ax = (int16_t)(A->shelf[i].x + 1); t->ay = (int16_t)(A->shelf[i].y + 1);
    A->shelf[i].x += w;
    if (fine) {
        const uint16_t *d = p.data;
        uint32_t *o = (uint32_t *)pixels;   /* (128 x 128 at most) */
        for (i = 0; i < p.w * p.h; i++) {
            const uint32_t c = d[i];
            o[i] = p.kind == HD_LA88 ? (c & 255) * 0x010101u | (c >> 8) << 24 : p.kind == HD_4444 ? (c >> 12) * 0x11 | (c >> 8 & 15) * 0x1100 | (c >> 4 & 15) * 0x110000 | (c & 15) * 0x11000000u :
                ((c >> 11) * 255 + 15) / 31 | ((c >> 6 & 31) * 255 + 15) / 31 << 8 | ((c >> 1 & 31) * 255 + 15) / 31 << 16 | (c & 1 ? 0xFF000000u : 0);
        }
        px = o;
    } else px = decode(t, &f, &ty, 1);
    for (y = -1; y <= t->ah; y++)
        for (x = -1; x <= t->aw; x++) {
            const int rx = t->mode & 3, ry = t->mode >> 2 & 3;
            const int sx = x < 0 ? (rx ? 0 : t->aw - 1) : x >= t->aw ? (rx ? t->aw - 1 : 0) : x, sy = y < 0 ? (ry ? 0 : t->ah - 1) : y >= t->ah ? (ry ? t->ah - 1 : 0) : y;
            A->px[(t->ay + y) * AW + t->ax + x] = px[sy * t->aw + sx];
        }
    if (t->ay - 1 < A->y0) A->y0 = t->ay - 1;
    if (t->ay + t->ah + 1 > A->y1) A->y1 = t->ay + t->ah + 1;
    return 1;
}
static void atlas_update(void) {        /* what is new in them, in one piece */
    int i;
    for (i = 0; i < 2; i++) {
        struct Atlas *A = &sAtlas[i];
        if (A->px && A->y1 > A->y0) {
            bind_tex(0, A->id);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, A->y0, AW, A->y1 - A->y0, GL_RGBA, GL_UNSIGNED_BYTE, A->px + A->y0 * AW);
            A->y0 = AH; A->y1 = 0;
        }
    }
}

/* ------------------------------------------------------------------------------------------------ materials and their shaders */
enum { I_0, I_1, I_T0, I_T1, I_PRIM, I_SHADE, I_ENV, I_T0A, I_T1A, I_PRIMA, I_SHADEA, I_ENVA, I_LOD };
enum { F_ALPHA = 1, F_FOG = 2, F_EDGE = 4, F_NOISE = 8 };
enum { K_CONST, K_ZERO, K_ONE };        /* what is known of prim rgb (bits 0-1), prim a (2-3), env rgb (4-5), env a (6-7) */

/* (a - b) * c + d, colour and alpha, four bits each, and the flags: what a list's combiner and render mode come to */
typedef struct {
    uint32_t hi, lo, modes;             /* the list's own words, to find it by */
    uint32_t cc, flags;
    int used;                           /* the kinds' bits that its colours depend on */
    int tex[2];
    struct { unsigned kinds; Program *p; } v[24];
    int n;
} Material;
struct Program {
    GLuint id;
    uint32_t cc, flags, kinds;
    int blend;                          /* its alpha can be other than 1 */
    int reads[2], shade;
    GLint uSt, uPrim, uEnv, uFog, uNoise;
    float hSt[4], hPrim[4], hEnv[4], hFog[4], hNoise[4];
    Program *next;
};
static struct { Program *p; int depth, blend; int16_t vp[4], sc[4]; } gl = { NULL, -1, -1, { -1, -1, -1, -1 }, { -1, -1, -1, -1 } };   /* as GL has it */
static Material sMat[128];
static int sMatN;
static Program *sPrograms;

typedef struct { char s[300]; int k; } Val;     /* k 0 or 1: that, whatever the pixel; -1: s */
static Val val(int k, const char *f, ...) {
    Val v;
    va_list ap;
    v.k = k; v.s[0] = 0;
    if (f) { va_start(ap, f); vsnprintf(v.s, sizeof(v.s), f, ap); va_end(ap); }
    return v;
}
static Val text(Val v, int rgb) {
    if (v.k >= 0) strcpy(v.s, rgb ? (v.k ? "vec3(1.0)" : "vec3(0.0)") : (v.k ? "1.0" : "0.0"));
    return v;
}
static int same(const Val *a, const Val *b) { return a->k == b->k && (a->k >= 0 || !strcmp(a->s, b->s)); }
static Val mul(Val a, Val b) {
    if (a.k == 0 || b.k == 0) return val(0, NULL);
    if (a.k == 1) return b;
    if (b.k == 1) return a;
    return val(-1, "%s * %s", a.s, b.s);
}
static Val item(int it, int alpha, int asMul, unsigned kinds) {
    static const char *const rgb[] = { "", "", "t0.rgb", "t1.rgb", "uPrim.rgb", "vCol.rgb", "uEnv.rgb", "t0.a", "t1.a", "uPrim.a", "vCol.a", "uEnv.a", "vLod" };
    static const char *const a[] = { "", "", "t0.a", "t1.a", "uPrim.a", "vCol.a", "uEnv.a", "t0.a", "t1.a", "uPrim.a", "vCol.a", "uEnv.a", "vLod" };
    int k = K_CONST;
    if (it == I_0) return val(0, NULL);
    if (it == I_1) return val(1, NULL);
    if (it == I_PRIM) k = kinds >> (alpha ? 2 : 0) & 3;
    else if (it == I_ENV) k = kinds >> (alpha ? 6 : 4) & 3;
    else if (it == I_PRIMA) k = kinds >> 2 & 3;
    else if (it == I_ENVA) k = kinds >> 6 & 3;
    if (k != K_CONST) return val(k == K_ONE, NULL);
    return alpha || asMul || it < I_T0A ? val(-1, "%s", alpha ? a[it] : rgb[it]) : val(-1, "vec3(%s)", rgb[it]);
}
static Val formula(uint32_t cc, int alpha, unsigned kinds, int *over) {
    const int s = alpha ? 16 : 0;
    Val a = item(cc >> s & 15, alpha, 0, kinds), b = item(cc >> (s + 4) & 15, alpha, 0, kinds), c = item(cc >> (s + 8) & 15, alpha, 1, kinds), d = item(cc >> (s + 12) & 15, alpha, 0, kinds), m;
    if (c.k == 0 || same(&a, &b)) return d;
    if (same(&b, &d)) {
        if (c.k == 1) return a;
        if (b.k == 0) return mul(a, c);
        return val(-1, "mix(%s, %s, %s)", text(b, !alpha).s, text(a, !alpha).s, text(c, 0).s);
    }
    *over = 1;
    if (b.k == 0) {
        m = mul(a, c);
        if (d.k == 0 || m.k == 0) { *over = 0; return d.k == 0 ? m : d; }
        return val(-1, "(%s + %s)", text(m, !alpha).s, text(d, !alpha).s);
    }
    m = val(-1, "(%s - %s)", text(a, !alpha).s, text(b, !alpha).s);
    if (c.k != 1) m = val(-1, "%s * %s", m.s, text(c, 0).s);
    if (d.k != 0) m = val(-1, "%s + %s", m.s, text(d, !alpha).s);
    return m;
}

static GLuint compile(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    GLint ok = 0;
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = "";
        glGetShaderInfoLog(s, sizeof(log) - 1, NULL, log);
        fprintf(stderr, "shader: %s\n%s\n", log, src);
        arm_exit_now();
    }
    return s;
}

static Program *build(uint32_t cc, uint32_t flags, unsigned kinds) {
    static char vs[2048], fs[4096], body[2048];
    int over = 0, overA = 0, k, n = 0;
    Program *p;
    Val c, a = val(1, NULL);
    GLuint v, f;
    GLint l;
    for (p = sPrograms; p; p = p->next) if (p->cc == cc && p->flags == flags && p->kinds == kinds) return p;
    p = calloc(1, sizeof(*p));
    p->cc = cc; p->flags = flags; p->kinds = kinds;
    c = formula(cc, 0, kinds, &over);
    if (flags & F_ALPHA) a = formula(cc, 1, kinds, &overA);
    p->blend = a.k != 1 || (flags & F_NOISE);
    n += sprintf(body + n, " vec3 r = %s;\n", text(c, 1).s);
    if (over) n += sprintf(body + n, " r = clamp(r, 0.0, 1.0);\n");
    if (p->blend) {
        n += sprintf(body + n, " float a = %s;\n", text(a, 0).s);
        if (overA) n += sprintf(body + n, " a = clamp(a, 0.0, 1.0);\n");
        if (flags & F_EDGE) {
            n += sprintf(body + n, flags & F_NOISE ? " if (a > 0.3) a = 1.0; else discard;\n" : " if (a <= 0.3) discard;\n");
            if (!(flags & F_NOISE)) p->blend = 0;       /* whole or not there at all */
        }
    }
    if (flags & F_FOG) n += sprintf(body + n, " r = mix(r, uFog.rgb, vCol.a);\n");
    if (flags & F_NOISE) n += sprintf(body + n, " a *= texture2D(uTex2, gl_FragCoord.xy * uNoise.xy + uNoise.zw).r;\n");
    n += sprintf(body + n, p->blend ? " gl_FragColor = vec4(r, a);\n" : " gl_FragColor = vec4(r, 1.0);\n");
    p->reads[0] = strstr(body, "t0.") != NULL;
    p->reads[1] = strstr(body, "t1.") != NULL;
    p->shade = strstr(body, "vCol") != NULL;
    k = strstr(body, "vLod") != NULL;
    n = sprintf(vs, "#version 100\nprecision highp float;\nattribute vec4 aPos;\n%s%s%svoid main() {\n gl_Position = aPos;\n%s%s%s}\n",
                p->reads[0] || p->reads[1] ? "attribute vec2 aUv;\nuniform vec4 uSt;\nvarying vec2 vUv;\n" : "",
                p->shade ? "attribute vec4 aCol;\nvarying vec4 vCol;\n" : "", k ? "varying float vLod;\n" : "",
                p->reads[0] || p->reads[1] ? " vUv = aUv * uSt.xy + uSt.zw;\n" : "", p->shade ? " vCol = aCol;\n" : "",
                k ? " vLod = clamp((aPos.w - 3000.0) / 3000.0, 0.0, 1.0);\n" : "");
    n = sprintf(fs, "#version 100\n#ifdef GL_FRAGMENT_PRECISION_HIGH\nprecision highp float;\n#else\nprecision mediump float;\n#endif\n");
    if (p->reads[0] || p->reads[1]) n += sprintf(fs + n, "varying vec2 vUv;\n");
    if (p->reads[0]) n += sprintf(fs + n, "uniform sampler2D uTex0;\n");
    if (p->reads[1]) n += sprintf(fs + n, "uniform sampler2D uTex1;\n");
    if (p->shade) n += sprintf(fs + n, "varying vec4 vCol;\n");
    if (k) n += sprintf(fs + n, "varying float vLod;\n");
    if (strstr(body, "uPrim")) n += sprintf(fs + n, "uniform vec4 uPrim;\n");
    if (strstr(body, "uEnv")) n += sprintf(fs + n, "uniform vec4 uEnv;\n");
    if (flags & F_FOG) n += sprintf(fs + n, "uniform vec4 uFog;\n");
    if (flags & F_NOISE) n += sprintf(fs + n, "uniform sampler2D uTex2;\nuniform vec4 uNoise;\n");
    n += sprintf(fs + n, "void main() {\n%s%s%s}\n", p->reads[0] ? " vec4 t0 = texture2D(uTex0, vUv);\n" : "", p->reads[1] ? " vec4 t1 = texture2D(uTex1, vUv);\n" : "", body);
    v = compile(GL_VERTEX_SHADER, vs);
    f = compile(GL_FRAGMENT_SHADER, fs);
    p->id = glCreateProgram();
    glAttachShader(p->id, v);
    glAttachShader(p->id, f);
    glBindAttribLocation(p->id, 0, "aPos");
    glBindAttribLocation(p->id, 1, "aUv");
    glBindAttribLocation(p->id, 2, "aCol");
    glLinkProgram(p->id);
    glDeleteShader(v);
    glDeleteShader(f);
    p->uSt = glGetUniformLocation(p->id, "uSt");
    p->uPrim = glGetUniformLocation(p->id, "uPrim");
    p->uEnv = glGetUniformLocation(p->id, "uEnv");
    p->uFog = glGetUniformLocation(p->id, "uFog");
    p->uNoise = glGetUniformLocation(p->id, "uNoise");
    memset(p->hSt, 0x7F, sizeof(p->hSt) * 5);
    glUseProgram(p->id);
    gl.p = p;
    for (k = 0; k < 3; k++) { char nm[8]; sprintf(nm, "uTex%d", k); l = glGetUniformLocation(p->id, nm); if (l >= 0) glUniform1i(l, k); }
    p->next = sPrograms;
    sPrograms = p;
    return p;
}

static int item_of(int v, int field, int alpha) {
    if (alpha && field != 2) return v == 1 ? I_T0 : v == 2 ? I_T1 : v == 3 ? I_PRIM : v == 4 ? I_SHADE : v == 5 ? I_ENV : v == 6 ? I_1 : I_0;
    if (alpha) return v == 0 ? I_LOD : v == 1 ? I_T0 : v == 2 ? I_T1 : v == 3 ? I_PRIM : v == 4 ? I_SHADE : v == 5 ? I_ENV : I_0;
    if (v >= 1 && v <= 5) return v == 1 ? I_T0 : v == 2 ? I_T1 : v == 3 ? I_PRIM : v == 4 ? I_SHADE : I_ENV;
    if (v == 6 && (field == 0 || field == 3)) return I_1;
    if (field == 2) return v == 8 ? I_T0A : v == 9 ? I_T1A : v == 10 ? I_PRIMA : v == 11 ? I_SHADEA : v == 12 ? I_ENVA : v == 13 ? I_LOD : I_0;
    return I_0;
}

#define MODE_BITS (3u << 30 | (uint32_t)(G_BL_A_MEM << 18) | CVG_X_ALPHA | 3u)
static Material *material(void) {
    static Material *last = sMat;
    const uint32_t modes = omL & MODE_BITS;
    int i, k, f[8];
    Material *m;
    if (last->hi == ccHi && last->lo == ccLo && last->modes == modes && sMatN) return last;
    for (i = 0; i < sMatN; i++)
        if (sMat[i].hi == ccHi && sMat[i].lo == ccLo && sMat[i].modes == modes) return last = &sMat[i];
    if (sMatN == 128) sMatN = 0;        /* (not in this game) */
    m = &sMat[sMatN++];
    memset(m, 0, sizeof(*m));
    m->hi = ccHi; m->lo = ccLo; m->modes = modes;
    if ((omL & CVG_X_ALPHA) == CVG_X_ALPHA) m->flags |= F_EDGE | F_ALPHA;
    if ((omL & (G_BL_A_MEM << 18)) == 0) m->flags |= F_ALPHA;
    if (omL >> 30 == G_BL_CLR_FOG) m->flags |= F_FOG;
    if ((omL & G_AC_DITHER) == G_AC_DITHER && (m->flags & F_ALPHA)) m->flags |= F_NOISE;
    f[0] = item_of(ccHi >> 20 & 15, 0, 0); f[1] = item_of(ccLo >> 28 & 15, 1, 0); f[2] = item_of(ccHi >> 15 & 31, 2, 0); f[3] = item_of(ccLo >> 15 & 7, 3, 0);
    f[4] = item_of(ccHi >> 12 & 7, 0, 1); f[5] = item_of(ccLo >> 12 & 7, 1, 1); f[6] = item_of(ccHi >> 9 & 7, 2, 1); f[7] = item_of(ccLo >> 9 & 7, 3, 1);
    for (i = 0; i < 8; i += 4) if (f[i] == f[i + 1] || f[i + 2] == I_0) f[i] = f[i + 1] = f[i + 2] = I_0;
    if (!(m->flags & F_ALPHA)) f[4] = f[5] = f[6] = f[7] = I_0;
    if (m->flags & F_FOG)               /* the vertex's alpha is the fog's factor then, the shade's own is 1 */
        for (i = 0; i < 8; i++) if (f[i] == I_SHADEA || (i >= 4 && f[i] == I_SHADE)) f[i] = I_1;
    for (i = 0; i < 8; i++) {
        m->cc |= (uint32_t)f[i] << (4 * i);
        k = f[i];
        if (k == I_PRIM) m->used |= i < 4 ? 3 : 12;
        if (k == I_ENV) m->used |= i < 4 ? 48 : 192;
        if (k == I_PRIMA) m->used |= 12;
        if (k == I_ENVA) m->used |= 192;
    }
    return last = m;
}

static inline unsigned known(const uint8_t *c) { return (c[0] == 0 && c[1] == 0 && c[2] == 0 ? K_ZERO : c[0] == 255 && c[1] == 255 && c[2] == 255 ? K_ONE : K_CONST) | (c[3] == 0 ? K_ZERO : c[3] == 255 ? K_ONE : K_CONST) << 2; }

static Program *program(Material *m) {
    const unsigned kinds = m->used ? (known(primC) | known(envC) << 4) & m->used : 0;
    Program *p;
    int i;
    for (i = 0; i < m->n; i++) if (m->v[i].kinds == kinds) return m->v[i].p;
    for (p = sPrograms; p; p = p->next) if (p->cc == m->cc && p->flags == m->flags && p->kinds == kinds) break;
    if (!p) p = build(m->cc, m->flags, 0);      /* the one that takes its 0s and 1s as they come */
    if (m->n < 24) { m->v[m->n].kinds = kinds; m->v[m->n++].p = p; }
    return p;
}

/* ------------------------------------------------------------------------------------------------ GL */
static GLuint fbo, fboTex, noiseTex, blitPrg;
static int picW, picH, scrW, scrH, sFrame, sBegun;

static void set_depth(int d) {
    const int x = gl.depth < 0 ? 7 : gl.depth ^ d;
    if (x & 1) { if (d & 1) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST); }
    if (x & 2) glDepthMask(d & 2 ? GL_TRUE : GL_FALSE);
    if (x & 4) { if (d & 4) glEnable(GL_POLYGON_OFFSET_FILL); else glDisable(GL_POLYGON_OFFSET_FILL); }
    gl.depth = d;
}
static void set_blend(int b) {
    if (gl.blend == b) return;
    if (b) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    gl.blend = b;
}
static inline void vec4(GLint loc, float *have, const float *want) {
    if (loc >= 0 && memcmp(have, want, 16) != 0) { memcpy(have, want, 16); glUniform4fv(loc, 1, want); }
}

/* a see-through draw with nothing see-through in it (the sky is one): the alpha is the shade's, and that is 1 in every corner */
static int whole(const Program *p, const uint16_t *x, uint32_t n) {
    uint32_t i;
    if (p->cc >> 16 != (uint32_t)I_SHADE << 12 || (p->flags & (F_NOISE | F_EDGE)) || n > 600) return 0;
    for (i = 0; i < n; i++) if (nVtx[x[i]].c >> 24 != 255) return 0;
    return 1;
}

/* the draws noted so far */
static void submit(int last) {
    static GLuint vb[8], ib[8];
    static unsigned next;
    static float noise[4];
    const unsigned k = next++ & 7;
    const uint16_t *idx = nIdx;
    const uint32_t blitV = nv;
    uint32_t i, first = 0;
    if (ni == 0 && !last) return;
    if (!sBegun) {
        sBegun = 1;
        if (fbo) glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glDisable(GL_SCISSOR_TEST);
        set_depth(2);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glEnable(GL_SCISSOR_TEST);
    }
    if (!vb[0]) { glGenBuffers(8, vb); glGenBuffers(8, ib); }
    if (nRuns) for (i = 0; i < nDraws; i++) nDraw[i].count = 0;
#define RUN_END(i) ((i) + 1 < nRuns ? nRun[(i) + 1].first : ni)
    for (i = 0; i < nRuns; i++) nDraw[nRun[i].draw].count += RUN_END(i) - nRun[i].first;
    if (nMerged) {                      /* each draw's triangles, one run after the other */
        static uint32_t at[MAX_DRAWS];
        uint32_t n = 0;
        for (i = 0; i < nDraws; i++) { at[i] = n; n += nDraw[i].count; }
        for (i = 0; i < nRuns; i++) {
            const uint32_t c = RUN_END(i) - nRun[i].first;
            memcpy(&nIdx2[at[nRun[i].draw]], &nIdx[nRun[i].first], c * 2);
            at[nRun[i].draw] += c;
        }
        idx = nIdx2;
    }
    if (last && fbo) {                  /* the finished picture, stretched to the screen, goes with them */
        static const float q[4][4] = { { -1, -1, 0, 0 }, { 1, -1, 1, 0 }, { -1, 1, 0, 1 }, { 1, 1, 1, 1 } };
        static const uint16_t qi[6] = { 0, 1, 2, 2, 1, 3 };
        uint16_t *o = (uint16_t *)&idx[ni];
        for (i = 0; i < 4; i++) { NVtx *d = &nVtx[blitV + i]; d->x = q[i][0]; d->y = q[i][1]; d->z = 0; d->w = 1; d->u = q[i][2]; d->v = q[i][3]; d->c = 0; }
        for (i = 0; i < 6; i++) o[i] = (uint16_t)(blitV + qi[i]);
    }
    {
        const uint32_t v = nv + (last && fbo ? 4 : 0), n = ni + (last && fbo ? 6 : 0);
        glBindBuffer(GL_ARRAY_BUFFER, vb[k]);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(v * sizeof(NVtx)), nVtx, GL_STREAM_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ib[k]);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(n * 2), idx, GL_STREAM_DRAW);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(NVtx), (const void *)offsetof(NVtx, x));
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(NVtx), (const void *)offsetof(NVtx, u));
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(NVtx), (const void *)offsetof(NVtx, c));
    }
    atlas_update();
    for (i = 0; i < nDraws; i++) {
        const NState *s = &nDraw[i].s;
        Program *p = s->prg;
        if (nDraw[i].count == 0) continue;
        if (p != gl.p) { gl.p = p; glUseProgram(p->id); }
        if (p->reads[0]) bind_tex(0, s->tex[0]);
        if (p->reads[1]) bind_tex(1, s->tex[1]);
        vec4(p->uSt, p->hSt, s->st);
        vec4(p->uPrim, p->hPrim, s->prim);
        vec4(p->uEnv, p->hEnv, s->env);
        vec4(p->uFog, p->hFog, s->fog);
        if (p->uNoise >= 0) {           /* cells of a 320x240 picture; another place in the noise every frame */
            noise[0] = 320.0f / (aspectX * picW * 64.0f); noise[1] = 240.0f / (picH * 64.0f);
            noise[2] = (sFrame * 29 & 63) / 64.0f; noise[3] = (sFrame * 43 & 63) / 64.0f;
            vec4(p->uNoise, p->hNoise, noise);
            bind_tex(2, noiseTex);
        }
        if (memcmp(gl.vp, s->vp, 8) != 0) { memcpy(gl.vp, s->vp, 8); glViewport(s->vp[0], s->vp[1], s->vp[2], s->vp[3]); }
        if (memcmp(gl.sc, s->sc, 8) != 0) { memcpy(gl.sc, s->sc, 8); glScissor(s->sc[0], s->sc[1], s->sc[2], s->sc[3]); }
        set_blend(s->blend && !whole(p, idx + first, nDraw[i].count));
        set_depth(s->depth);
        glDrawElements(GL_TRIANGLES, (GLsizei)nDraw[i].count, GL_UNSIGNED_SHORT, (const void *)(uintptr_t)(first * 2));
        first += nDraw[i].count;
    }
    if (last && fbo) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_SCISSOR_TEST);
        set_depth(2);
        set_blend(0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);     /* (or the GPU would first read back what the screen's buffer has) */
        glViewport(0, 0, scrW, scrH);
        gl.vp[0] = -1;
        glUseProgram(blitPrg);
        gl.p = NULL;
        bind_tex(0, fboTex);
        glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, (const void *)(uintptr_t)(ni * 2));
    }
    nv = ni = nDraws = nRuns = 0;
    if (last && (++sPic & 15) == 0 && sHd) tex_trim();
    nMerged = 0;
    nGen++;
    dirty = 1;
}

/* ------------------------------------------------------------------------------------------------ the triangles */
static int sSolid;                      /* the state's triangles hide what is behind them */
static int atlasOn, sNoAtlas, sUseAtlas;        /* the state's texture is in the atlas; not for this one; there is one */
static float aSt[4], aW, aH, aX, aY;
static int sWatch;                              /* the state's texture, if it is a finer one whose edge goes on for ever, until a triangle is past that */
static uint8_t sWatchFor;
static float wSt[4];
static uint8_t past_edge(const LVtx *v) {
    const float x = v->v.u * wSt[0] + wSt[2], y = v->v.v * wSt[1] + wSt[3];
    return (uint8_t)((x < -0.04f || x > 1.04f) | (y < -0.04f || y > 1.04f) << 1);
}
/* what the triangles after this are drawn with */
static void set_state(void) {
    Material *m = material();
    NState s;
    NDraw *d;
    uint32_t h = 2166136261u, i;
    const uint32_t *w = (const uint32_t *)&s;
    int solid;
    const int wasAtlas = atlasOn;
    dirty = atlasOn = sWatch = 0;
    memset(&s, 0, sizeof(s));
    s.prg = program(m);
    if (s.prg->reads[0] || s.prg->reads[1]) {
        const int linear = (omH & (3U << G_MDSFT_TEXTFILT)) != G_TF_POINT;
        const float iw = 1.0f / (float)((unsigned)(tile.lrs - tile.uls + 4) / 4), ih = 1.0f / (float)((unsigned)(tile.lrt - tile.ult + 4) / 4), add = linear ? 0.5f : 0.0f;
        s.st[0] = iw / 32.0f; s.st[1] = ih / 32.0f;
        s.st[2] = (add - tile.uls * 0.25f) * iw; s.st[3] = (add - tile.ult * 0.25f) * ih;
        if (s.prg->reads[0]) {
            Tex *t = texture(0, linear);
            if (!sNoAtlas && !s.prg->reads[1] && !(geom & G_ZBUFFER) && sUseAtlas && atlas_add(t)) {
                memcpy(aSt, s.st, 16);
                aW = t->aw * (1.0f / AW); aH = t->ah * (1.0f / AH); aX = t->ax * (1.0f / AW); aY = t->ay * (1.0f / AH);
                atlasOn = 1;
                s.st[0] = s.st[1] = 1.0f; s.st[2] = s.st[3] = 0.0f;
                s.tex[0] = sAtlas[linear].id;
            } else {
                s.tex[0] = tex_gl(t);
                sWatchFor = (uint8_t)(((t->mode & G_TX_CLAMP) != 0) | ((t->mode >> 2 & G_TX_CLAMP) != 0) << 1) & (uint8_t)~t->past;
                if (t->size && sWatchFor) { sWatch = (int)(t - sTex); memcpy(wSt, s.st, 16); }
            }
        }
        if (s.prg->reads[1]) s.tex[1] = tex_gl(texture(1, linear));
    }
    if (wasAtlas | atlasOn) nGen++;     /* (their coordinates are worked out for the one picture: not to be shared with the next draw) */
    if (geom & G_ZBUFFER) s.depth = (uint8_t)(1 | ((omL & Z_UPD) ? 2 : 0) | ((omL & ZMODE_DEC) == ZMODE_DEC ? 4 : 0));
    s.blend = (uint8_t)s.prg->blend;
    sSolid = (s.depth & 2) && !s.blend;
    memcpy(s.vp, vp, 8);
    memcpy(s.sc, sc, 8);
    for (i = 0; i < 4; i++) {
        if (s.prg->uPrim >= 0) s.prim[i] = primC[i] * (1.0f / 255.0f);
        if (s.prg->uEnv >= 0) s.env[i] = envC[i] * (1.0f / 255.0f);
        if (s.prg->uFog >= 0 && i < 3) s.fog[i] = fogC[i] * (1.0f / 255.0f);
    }
    for (i = 0; i < sizeof(s) / 4; i++) h = (h ^ w[i]) * 16777619u;
    if (nRuns) {
        const NRun *r = &nRun[nRuns - 1];
        d = &nDraw[r->draw];
        if (d->hash == h && memcmp(&d->s, &s, sizeof(s)) == 0) return;
        if (r->first == ni) {           /* nothing was drawn in it */
            if (r->draw == nDraws - 1 && !d->count) nDraws--;
            nRuns--;
        }
    }
    if (nDraws >= MAX_DRAWS - 1 || nRuns >= MAX_RUNS - 1) { submit(0); dirty = 0; }
    solid = sSort && s.depth == 3 && !s.blend;
    if (solid)                          /* the same draw earlier, with only solid ones since: its triangles go to it */
        for (i = nDraws; i-- > 0 && nDraw[i].solid;)
            if (nDraw[i].hash == h && memcmp(&nDraw[i].s, &s, sizeof(s)) == 0) {
                nDraw[i].count = 1;
                nRun[nRuns].first = ni;
                nRun[nRuns++].draw = i;
                nMerged = 1;
                return;
            }
    d = &nDraw[nDraws];
    d->s = s; d->hash = h; d->count = 0; d->solid = solid;
    nRun[nRuns].first = ni;
    nRun[nRuns++].draw = nDraws++;
}

static inline uint16_t slot(LVtx *v) {
    if (v->gen != nGen) {
        v->gen = nGen;
        v->slot = nv;
        nVtx[nv] = v->v;
        if (atlasOn) { nVtx[nv].u = (v->v.u * aSt[0] + aSt[2]) * aW + aX; nVtx[nv].v = (v->v.v * aSt[1] + aSt[3]) * aH + aY; }
        nv++;
    }
    return (uint16_t)v->slot;
}

static inline int in_picture(const LVtx *v) {
    const float x = v->v.u * aSt[0] + aSt[2], y = v->v.v * aSt[1] + aSt[3];
    return x >= -0.001f && x <= 1.001f && y >= -0.001f && y <= 1.001f;
}

#define NEARER 64                       /* in `clip`: nearer than the game's own near plane */
/* the part of a polygon where x * k[0] + y * k[1] + w * k[2] + k[3] >= 0 */
static int cut(NVtx *o, const NVtx *p, int n, const float k[4]) {
    int i, j, m = 0;
    for (i = 0; i < n; i++) {
        const NVtx *a = &p[i], *b = &p[i + 1 < n ? i + 1 : 0];
        const float da = a->x * k[0] + a->y * k[1] + a->w * k[2] + k[3], db = b->x * k[0] + b->y * k[1] + b->w * k[2] + k[3];
        if (da >= 0.0f) o[m++] = *a;
        if ((da >= 0.0f) != (db >= 0.0f)) {
            const float f = da / (da - db), *fa = &a->x, *fb = &b->x;
            float *fo = &o[m].x;
            for (j = 0; j < 6; j++) fo[j] = fa[j] + (fb[j] - fa[j]) * f;
            for (j = 0; j < 4; j++) { const int ca = ((const uint8_t *)&a->c)[j], cb = ((const uint8_t *)&b->c)[j]; ((uint8_t *)&o[m].c)[j] = (uint8_t)(ca + (float)(cb - ca) * f + 0.5f); }
            m++;
        }
    }
    return m;
}

static void put(LVtx *a, LVtx *b, LVtx *c);
/* A triangle that comes nearer than the game's near plane. 1: it is drawn as it is. Else what is beyond the plane has been drawn, as the game would have it. */
static int near_part(const LVtx *a, const LVtx *b, const LVtx *c) {
    /* where Mario mostly is, in parts of the half picture: what would be drawn over that is left out */
    static const float kMid[4][4] = { { 1, 0, 0.3f, 0 }, { -1, 0, 0.3f, 0 }, { 0, 1, 0.75f, 0 }, { 0, -1, 0.6f, 0 } };
    const float here[4] = { 0, 0, -1, nearW }, there[4] = { 0, 0, 1, -nearW }, eye[4] = { 0, 0, 1, -NEAREST };
    NVtx p[2][12], in[3];
    int n, i;
    in[0] = a->v; in[1] = b->v; in[2] = c->v;
    if (sSolid) {
        n = cut(p[0], in, 3, here);
        n = cut(p[1], p[0], n, eye);
        for (i = 0; i < 4 && n; i++) n = cut(p[i & 1], p[~i & 1], n, kMid[i]);
        if (!n) return 1;
    }
    n = cut(p[0], in, 3, there);
    for (i = 0; i < n; i++) { LVtx *d = &L[NVERTS + 4 + i]; d->v = p[0][i]; d->gen = 0; d->clip = 0; }
    for (i = 2; i < n; i++) put(&L[NVERTS + 4], &L[NVERTS + 4 + i - 1], &L[NVERTS + 4 + i]);
    return 0;
}

static inline void tri(unsigned ia, unsigned ib, unsigned ic) {
    LVtx *a = &L[ia], *b = &L[ib], *c = &L[ic];
    const uint32_t cull = geom & G_CULL_BOTH;
    if (a->clip & b->clip & c->clip & (NEARER - 1)) return;
    if (cull) {                         /* which way it faces: the sign of the corners' determinant */
        const float ax = a->v.x, ay = a->v.y, aw = a->v.w;
        const float ex = b->v.x - ax, ey = b->v.y - ay, ew = b->v.w - aw, fx = c->v.x - ax, fy = c->v.y - ay, fw = c->v.w - aw;
        const float det = ax * (ey * fw - ew * fy) + ay * (ew * fx - ex * fw) + aw * (ex * fy - ey * fx);
        if (cull == G_CULL_BACK ? det <= 0.0f : cull == G_CULL_FRONT ? det >= 0.0f : 1) return;
    }
    if (UNLIKELY(nv + 8 > MAX_NV || ni + 12 > MAX_NI)) submit(0);
    if (UNLIKELY(dirty)) { sNoAtlas = 0; set_state(); }
    if (UNLIKELY((a->clip | b->clip | c->clip) & NEARER) && !near_part(a, b, c)) return;
    put(a, b, c);
}

static void put(LVtx *a, LVtx *b, LVtx *c) {
    uint16_t *o;
    if (UNLIKELY(atlasOn) && !(in_picture(a) && in_picture(b) && in_picture(c))) { sNoAtlas = 1; set_state(); }  /* it goes round: a texture of its own */
    if (UNLIKELY(sWatch)) {
        const uint8_t past = (past_edge(a) | past_edge(b) | past_edge(c)) & sWatchFor;
        if (past) {                     /* the same name, so what was noted down with it has it too */
            Tex *t = &sTex[sWatch];
            t->past |= past;
            upload(t);
            sWatchFor &= (uint8_t)~past;
            if (!sWatchFor) sWatch = 0;
        }
    }
    o = &nIdx[ni];
    o[0] = slot(a); o[1] = slot(b); o[2] = slot(c);
    ni += 3;
}

/* ------------------------------------------------------------------------------------------------ the vertices */
static inline void mat_mul(float r[4][4], const float a[4][4], const float b[4][4]) {
    const float32x4_t b0 = vld1q_f32(b[0]), b1 = vld1q_f32(b[1]), b2 = vld1q_f32(b[2]), b3 = vld1q_f32(b[3]);
    float32x4_t t[4];
    int i;
    for (i = 0; i < 4; i++) {
        const float32x4_t x = vld1q_f32(a[i]);
        t[i] = vmlaq_lane_f32(vmlaq_lane_f32(vmlaq_lane_f32(vmulq_lane_f32(b0, vget_low_f32(x), 0), b1, vget_low_f32(x), 1), b2, vget_high_f32(x), 0), b3, vget_high_f32(x), 1);
    }
    for (i = 0; i < 4; i++) vst1q_f32(r[i], t[i]);
}

/* a light's direction in the model's own space */
static void to_model(float r[3], const float d[3]) {
    const float (*m)[4] = MV[mvTop];
    const float x = d[0] * m[0][0] + d[1] * m[0][1] + d[2] * m[0][2], y = d[0] * m[1][0] + d[1] * m[1][1] + d[2] * m[1][2], z = d[0] * m[2][0] + d[1] * m[2][1] + d[2] * m[2][2];
    const float s = 1.0f / (sqrtf(x * x + y * y + z * z) * 127.0f);     /* (the normals' own 127 with it) */
    r[0] = x * s; r[1] = y * s; r[2] = z * s;
}

static void vertices(unsigned n, unsigned dest, const Vtx *v) {
    static const uint32_t kLow[4] = { 1, 4, 16, 0 }, kHigh[4] = { 2, 8, 32, 0 };
    const uint32x4_t low = vld1q_u32(kLow), high = vld1q_u32(kHigh);
    const int fog = (geom & G_FOG) != 0, lit = (geom & G_LIGHTING) != 0, gen = lit && (geom & G_TEXTURE_GEN);
    const float fm = (float)fogMul / nearS, fo = (float)fogOfs - (float)fogMul * (1.0f - nearS) / nearS;
    const int32_t ss[2] = { scaleS, scaleT };
    const int32x2_t s2 = vld1_s32(ss);
    float32x4_t m0, m1, m2, m3, amb = vdupq_n_f32(0);
    unsigned nl = 0;
    LVtx *d;
    if (dest >= NVERTS) return;
    if (dest + n > NVERTS) n = NVERTS - dest;
    if (mpDirty) { int i; mat_mul(MP, MV[mvTop], P); for (i = 0; nearS < 1.0f && i < 4; i++) MP[i][2] = MP[i][2] * nearS + MP[i][3] * (1.0f - nearS); mpDirty = 0; }
    m0 = vld1q_f32(MP[0]); m1 = vld1q_f32(MP[1]); m2 = vld1q_f32(MP[2]); m3 = vld1q_f32(MP[3]);
    m0 = vsetq_lane_f32(MP[0][0] * aspectX, m0, 0); m1 = vsetq_lane_f32(MP[1][0] * aspectX, m1, 0);
    m2 = vsetq_lane_f32(MP[2][0] * aspectX, m2, 0); m3 = vsetq_lane_f32(MP[3][0] * aspectX, m3, 0);
    if (lit) {
        const Light_t *a = &lights[numLights - 1];
        const float c[4] = { a->col[0], a->col[1], a->col[2], 0 };
        unsigned i;
        nl = numLights - 1;
        if (nl > 3) nl = 3;
        if (lightsDirty) {
            for (i = 0; i < nl; i++) { const float dir[3] = { lights[i].dir[0], lights[i].dir[1], lights[i].dir[2] }; to_model(lightDir[i], dir); }
            lightsDirty = 0;
        }
        if (gen && lookDirty) {
            static const float X[3] = { 1, 0, 0 }, Y[3] = { 0, 1, 0 };
            to_model(lookDir[0], X);
            to_model(lookDir[1], Y);
            lookDirty = 0;
        }
        amb = vld1q_f32(c);
    }
    for (d = &L[dest]; n; n--, v++, d++) {
        const float32x4_t ob = vld1q_f32(v->v.ob);      /* (the fourth is the flag and a coordinate: not used) */
        const float32x4_t p = vmlaq_lane_f32(vmlaq_lane_f32(vmlaq_lane_f32(m3, m0, vget_low_f32(ob), 0), m1, vget_low_f32(ob), 1), m2, vget_high_f32(ob), 0);
        const float32x4_t w = vdupq_lane_f32(vget_high_f32(p), 1);
        const uint32x4_t out = vorrq_u32(vandq_u32(vcltq_f32(p, vnegq_f32(w)), low), vandq_u32(vcgtq_f32(p, w), high));
        const uint32x2_t o2 = vorr_u32(vget_low_u32(out), vget_high_u32(out));
        int32x2_t uv;
        vst1q_f32(&d->v.x, p);
        vst1_lane_u8(&d->clip, vreinterpret_u8_u32(vorr_u32(o2, vdup_lane_u32(o2, 1))), 0);
        if (UNLIKELY(d->v.w < nearW)) d->clip |= NEARER;
        d->gen = 0;
        if (!gen) {                     /* the coordinates, as shorts (they wrap), then as numbers */
            uv = vget_low_s32(vmovl_s16(vreinterpret_s16_s32(vld1_dup_s32((const int32_t *)v->v.tc))));
            uv = vshr_n_s32(vshl_n_s32(vshr_n_s32(vmul_s32(uv, s2), 16), 16), 16);
            vst1_f32(&d->v.u, vcvt_f32_s32(uv));
        }
        if (lit) {
            const float nx = v->n.n[0], ny = v->n.n[1], nz = v->n.n[2];
            float32x4_t c = amb;
            uint16x4_t c16;
            unsigned i;
            for (i = 0; i < nl; i++) {
                const float f = nx * lightDir[i][0] + ny * lightDir[i][1] + nz * lightDir[i][2];
                if (f > 0.0f) {
                    const float col[4] = { lights[i].col[0], lights[i].col[1], lights[i].col[2], 0 };
                    c = vmlaq_n_f32(c, vld1q_f32(col), f);
                }
            }
            c16 = vmovn_u32(vcvtq_u32_f32(c));
            vst1_lane_u32(&d->v.c, vreinterpret_u32_u8(vqmovn_u16(vcombine_u16(c16, c16))), 0);
            ((uint8_t *)&d->v.c)[3] = v->n.a;
            if (gen) {
                d->v.u = (float)(int16_t)(int32_t)((nx * lookDir[0][0] + ny * lookDir[0][1] + nz * lookDir[0][2] + 1.0f) * 0.25f * scaleS);
                d->v.v = (float)(int16_t)(int32_t)((nx * lookDir[1][0] + ny * lookDir[1][1] + nz * lookDir[1][2] + 1.0f) * 0.25f * scaleT);
            }
        } else {
            memcpy(&d->v.c, v->v.cn, 4);
        }
        if (fog) {
            const float ww = d->v.w;
            float f;
            if (LIKELY(ww >= 0.001f)) {
                float32x2_t e = vrecpe_f32(vget_low_f32(w));
                e = vmul_f32(e, vrecps_f32(vget_low_f32(w), e));
                e = vmul_f32(e, vrecps_f32(vget_low_f32(w), e));
                f = d->v.z * vget_lane_f32(e, 0) * fm + fo;
            } else {
                f = d->v.z * (ww <= -0.001f ? 32767.0f : 1000.0f) * fm + fo;
            }
            ((uint8_t *)&d->v.c)[3] = f <= 0.0f ? 0 : f >= 255.0f ? 255 : (uint8_t)f;
        }
    }
}

/* ------------------------------------------------------------------------------------------------ rectangles */
static void rectangle(int ulx, int uly, int lrx, int lry) {
    const uint32_t g = geom, h = omH;
    int16_t v[4];
    const float x0 = (ulx / 640.0f - 1.0f) * aspectX, x1 = (lrx / 640.0f - 1.0f) * aspectX, y0 = 1.0f - uly / 480.0f, y1 = 1.0f - lry / 480.0f;
    const float xy[4][2] = { { x0, y0 }, { x0, y1 }, { x1, y1 }, { x1, y0 } };
    int i;
    if ((omH & (3U << G_MDSFT_CYCLETYPE)) == G_CYC_COPY) omH = (omH & ~(3U << G_MDSFT_TEXTFILT)) | G_TF_POINT;
    for (i = 0; i < 4; i++) { LVtx *d = &L[NVERTS + i]; d->v.x = xy[i][0]; d->v.y = xy[i][1]; d->v.z = -1.0f; d->v.w = 1.0f; d->gen = 0; d->clip = 0; }
    memcpy(v, vp, 8);
    vp[0] = vp[1] = 0; vp[2] = (int16_t)picW; vp[3] = (int16_t)picH;      /* a rectangle goes past the viewport */
    geom = 0;
    dirty = 1;
    tri(NVERTS, NVERTS + 1, NVERTS + 3);
    tri(NVERTS + 1, NVERTS + 2, NVERTS + 3);
    memcpy(vp, v, 8);
    geom = g; omH = h;
    dirty = 1;
}

static const Gfx kDecal = gsDPSetCombineMode(G_CC_DECALRGBA, G_CC_DECALRGBA), kShade = gsDPSetCombineMode(G_CC_SHADE, G_CC_SHADE);

static void tex_rectangle(int ulx, int uly, int lrx, int lry, int uls, int ult, int dsdx, int dtdy, int flip) {
    const uint32_t hi = ccHi, lo = ccLo;
    LVtx *q = &L[NVERTS];
    int w, h;
    float lrs, lrt;
    if ((omH & (3U << G_MDSFT_CYCLETYPE)) == G_CYC_COPY) {
        dsdx >>= 2;                     /* (four pixels at a time) */
        ccHi = kDecal.words.w0 & 0xFFFFFF; ccLo = kDecal.words.w1;      /* the texture as it is */
        lrx += 4; lry += 4;
    }
    if (flip) { dsdx = -dsdx; dtdy = -dtdy; }
    w = (int16_t)(!flip ? lrx - ulx : lry - uly);
    h = (int16_t)(!flip ? lry - uly : lrx - ulx);
    lrs = (float)((uls * 128 + dsdx * w) >> 7);
    lrt = (float)((ult * 128 + dtdy * h) >> 7);
    q[0].v.u = uls; q[0].v.v = ult; q[2].v.u = lrs; q[2].v.v = lrt;
    q[1].v.u = !flip ? uls : lrs; q[1].v.v = !flip ? lrt : ult; q[3].v.u = !flip ? lrs : uls; q[3].v.v = !flip ? ult : lrt;
    rectangle(ulx, uly, lrx, lry);
    ccHi = hi; ccLo = lo;
}

static void fill_rectangle(int ulx, int uly, int lrx, int lry) {
    const uint32_t hi = ccHi, lo = ccLo, mode = omH & (3U << G_MDSFT_CYCLETYPE);
    int i;
    if (cImg == zImg) return;           /* the depth is cleared at the start of the frame */
    if (mode == G_CYC_COPY || mode == G_CYC_FILL) { lrx += 4; lry += 4; }
    for (i = 0; i < 4; i++) { memcpy(&L[NVERTS + i].v.c, fillC, 4); L[NVERTS + i].v.u = L[NVERTS + i].v.v = 0; }
    ccHi = kShade.words.w0 & 0xFFFFFF; ccLo = kShade.words.w1;
    rectangle(ulx, uly, lrx, lry);
    ccHi = hi; ccLo = lo;
}

/* ------------------------------------------------------------------------------------------------ the list */
#define C0(pos, width) ((w0 >> (pos)) & ((1U << (width)) - 1))
#define C1(pos, width) ((w1 >> (pos)) & ((1U << (width)) - 1))
static inline void rgba(uint8_t *c, uint32_t v) { c[0] = v >> 24; c[1] = v >> 16; c[2] = v >> 8; c[3] = v; }

static void run(const Gfx *g) {
    const Gfx *ret[32];
    int depth = 0, rcOp = 0;
    int32_t rx0 = 0, ry0 = 0, rx1 = 0, ry1 = 0, rs = 0, rt = 0;
    for (;; g++) {
        const uint32_t w0 = g->words.w0, w1 = g->words.w1;
        switch (w0 >> 24) {
            case G_VTX: vertices(C0(12, 8), C0(1, 7) - C0(12, 8), (const Vtx *)w1); break;
            case G_TRI2: tri(C0(16, 8) / 2, C0(8, 8) / 2, C0(0, 8) / 2); tri(C1(16, 8) / 2, C1(8, 8) / 2, C1(0, 8) / 2); break;
            case (uint8_t)G_TRI1: tri(C0(16, 8) / 2, C0(8, 8) / 2, C0(0, 8) / 2); break;
            case G_DL:
                if (C0(16, 1) == 0 && depth < 32) ret[depth++] = g;
                g = (const Gfx *)w1 - 1;
                break;
            case (uint8_t)G_ENDDL:
                if (depth == 0) return;
                g = ret[--depth];
                break;
            case G_MTX: {
                const float (*m)[4] = (const float (*)[4])w1;
                const uint32_t p = C0(0, 8) ^ G_MTX_PUSH;
                if (p & G_MTX_PROJECTION) {
                    if (p & G_MTX_LOAD) memcpy(P, m, 64); else mat_mul(P, m, P);
                    near_of();
                } else {
                    if ((p & G_MTX_PUSH) && mvTop < 10) { memcpy(MV[mvTop + 1], MV[mvTop], 64); mvTop++; }
                    if (p & G_MTX_LOAD) memcpy(MV[mvTop], m, 64); else mat_mul(MV[mvTop], m, MV[mvTop]);
                    lightsDirty = lookDirty = 1;
                }
                mpDirty = 1;
                break;
            }
            case (uint8_t)G_POPMTX:
                mvTop -= (int)(w1 / 64);
                if (mvTop < 0) mvTop = 0;
                mpDirty = lightsDirty = lookDirty = 1;
                break;
            case G_GEOMETRYMODE: {
                const uint32_t n = (geom & C0(0, 24)) | w1;
                if ((geom ^ n) & G_ZBUFFER) dirty = 1;
                geom = n;
                break;
            }
            case G_MOVEMEM:
                if (C0(0, 8) == G_MV_VIEWPORT) {
                    const Vp_t *v = (const Vp_t *)w1;
                    const float w = v->vscale[0] * 0.5f, h = v->vscale[1] * 0.5f, x = v->vtrans[0] * 0.25f - w * 0.5f, y = 240.0f - (v->vtrans[1] * 0.25f + h * 0.5f);
                    int X = (int)(x * ratioX), W = (int)(w * ratioX);
                    if (rtSx != 1.0f) { X = (int)(X * rtSx + 0.5f); W = (int)(W * rtSx + 0.5f); }
                    vp[0] = (int16_t)X; vp[1] = (int16_t)(int)(y * ratioY); vp[2] = (int16_t)W; vp[3] = (int16_t)(int)(h * ratioY);
                    dirty = 1;
                } else if (C0(0, 8) == G_MV_LIGHT) {
                    const int i = (int)(C0(8, 8) * 8) / 24 - 2;
                    if (i >= 0 && i < 4) {
                        memcpy(&lights[i], (const void *)w1, i + 1 == (int)numLights ? 8 : sizeof(Light_t));
                        lightsDirty = 1;
                    }
                }
                break;
            case (uint8_t)G_MOVEWORD:
                if (C0(16, 8) == G_MW_NUMLIGHT) { numLights = w1 / 24 + 1; if (numLights > 4) numLights = 4; lightsDirty = 1; }
                else if (C0(16, 8) == G_MW_FOG) { fogMul = (int16_t)(w1 >> 16); fogOfs = (int16_t)w1; }
                break;
            case (uint8_t)G_TEXTURE: scaleS = C1(16, 16); scaleT = C1(0, 16); break;
            case (uint8_t)G_SETOTHERMODE_L: {
                const uint32_t n = C0(0, 8) + 1, s = 31 - C0(8, 8) - C0(0, 8), mask = (n >= 32 ? 0xFFFFFFFFu : (1u << n) - 1) << s, o = (omL & ~mask) | w1;
                if (o != omL) { omL = o; dirty = 1; }
                break;
            }
            case (uint8_t)G_SETOTHERMODE_H: {
                const uint32_t n = C0(0, 8) + 1, s = 31 - C0(8, 8) - C0(0, 8), mask = (n >= 32 ? 0xFFFFFFFFu : (1u << n) - 1) << s, o = (omH & ~mask) | w1;
                if (o != omH) { omH = o; dirty = 1; }
                break;
            }
            case G_SETTIMG: img.addr = (const uint8_t *)w1; img.siz = C0(19, 2); break;
            case G_LOADBLOCK:
                if (C1(24, 3) == 1) break;
                loaded[img.slot].addr = img.addr;
                loaded[img.slot].bytes = (C1(12, 12) + 1) << (img.siz == G_IM_SIZ_16b ? 1 : img.siz == G_IM_SIZ_32b ? 2 : 0);
                dirty = 1;
                break;
            case G_LOADTILE:
                if (C1(24, 3) == 1) break;
                loaded[img.slot].addr = img.addr;
                loaded[img.slot].bytes = (((C1(12, 12) >> G_TEXTURE_IMAGE_FRAC) + 1) * ((C1(0, 12) >> G_TEXTURE_IMAGE_FRAC) + 1)) << (img.siz == G_IM_SIZ_16b ? 1 : img.siz == G_IM_SIZ_32b ? 2 : 0);
                tile.uls = C0(12, 12); tile.ult = C0(0, 12); tile.lrs = C1(12, 12); tile.lrt = C1(0, 12);
                dirty = 1;
                break;
            case G_SETTILE:
                if (C1(24, 3) == G_TX_RENDERTILE) {
                    tile.fmt = C0(21, 3); tile.siz = C0(19, 2); tile.line = C0(9, 9) * 8; tile.cmt = C1(18, 2); tile.cms = C1(8, 2);
                    dirty = 1;
                } else if (C1(24, 3) == G_TX_LOADTILE) {
                    img.slot = (C0(0, 9) / 256) & 1;
                }
                break;
            case G_SETTILESIZE:
                if (C1(24, 3) == G_TX_RENDERTILE) { tile.uls = C0(12, 12); tile.ult = C0(0, 12); tile.lrs = C1(12, 12); tile.lrt = C1(0, 12); dirty = 1; }
                break;
            case G_LOADTLUT: palette = img.addr; break;
            case G_SETENVCOLOR: rgba(envC, w1); dirty = 1; break;
            case G_SETPRIMCOLOR: rgba(primC, w1); dirty = 1; break;
            case G_SETFOGCOLOR: rgba(fogC, w1); dirty = 1; break;
            case G_SETFILLCOLOR:
                fillC[0] = (C1(11, 5) * 255) / 31; fillC[1] = (C1(6, 5) * 255) / 31; fillC[2] = (C1(1, 5) * 255) / 31; fillC[3] = C1(0, 1) * 255;
                break;
            case G_SETCOMBINE:
                if (ccHi != C0(0, 24) || ccLo != w1) { ccHi = C0(0, 24); ccLo = w1; dirty = 1; }
                break;
            case G_SETSCISSOR: {
                const int ulx = C0(12, 12), uly = C0(0, 12), lrx = C1(12, 12), lry = C1(0, 12);
                int X = (int)(ulx / 4.0f * ratioX), W = (int)((lrx - ulx) / 4.0f * ratioX);
                if (rtSx != 1.0f) { X = (int)(X * rtSx + 0.5f); W = (int)(W * rtSx + 0.5f); }
                sc[0] = (int16_t)X; sc[1] = (int16_t)(int)((240 - lry / 4.0f) * ratioY); sc[2] = (int16_t)W; sc[3] = (int16_t)(int)((lry - uly) / 4.0f * ratioY);
                dirty = 1;
                break;
            }
            case G_SETZIMG: zImg = (void *)w1; break;
            case G_SETCIMG: cImg = (void *)w1; break;
            /* a rectangle takes two or three commands (F3DEX2E) */
            case G_TEXRECT: case G_TEXRECTFLIP: case G_FILLRECT:
                rcOp = w0 >> 24;
                rx1 = (int32_t)(w0 << 8) >> 8; ry1 = (int32_t)(w1 << 8) >> 8;
                break;
            case (uint8_t)G_RDPHALF_1:
                if (rcOp == G_FILLRECT) { fill_rectangle((int32_t)(w0 << 8) >> 8, (int32_t)(w1 << 8) >> 8, rx1, ry1); rcOp = 0; }
                else if (rcOp) { rx0 = (int32_t)(w0 << 8) >> 8; rs = (int16_t)(w1 >> 16); rt = (int16_t)w1; }
                break;
            case (uint8_t)G_RDPHALF_2:
                ry0 = (int32_t)(w0 << 8) >> 8;
                if (rcOp == G_TEXRECT || rcOp == G_TEXRECTFLIP) tex_rectangle(rx0, ry0, rx1, ry1, rs, rt, (int16_t)(w1 >> 16), (int16_t)w1, rcOp == G_TEXRECTFLIP);
                rcOp = 0;
                break;
        }
    }
}

void gfx_native_run(const Gfx *list) {
    sFrame++;
    ratioX = gfx_current_dimensions.width / 320.0f;
    ratioY = gfx_current_dimensions.height / 240.0f;
    aspectX = (4.0f / 3.0f) / ((float)gfx_current_dimensions.width / (float)gfx_current_dimensions.height);
    mvTop = 0;
    numLights = 2;
    lightsDirty = lookDirty = mpDirty = dirty = 1;
    run(list);
    submit(1);
    sBegun = 0;
}

/* ------------------------------------------------------------------------------------------------ start */
static const struct { uint32_t cc; uint8_t flags, kinds; } kShaders[] = {
#include "native_shaders.inc"
};

bool gfx_native_init(void) {
    unsigned i;
    if (!arm_cfg_int("native", 1)) return false;
    sTexLog = arm_cfg_int("texlog", 0);
    if (arm_cfg_int("hdtextures", 1)) sHd = hd_open("sm64hd.dat");
    nVtx = malloc(sizeof(NVtx) * (MAX_NV + 4));
    nIdx = malloc(2 * (MAX_NI + 6));
    nIdx2 = malloc(2 * (MAX_NI + 6));
    nDraw = malloc(sizeof(NDraw) * MAX_DRAWS);
    nRun = malloc(sizeof(NRun) * MAX_RUNS);
    if (!nVtx || !nIdx || !nIdx2 || !nDraw || !nRun) return false;
    sSort = sUseAtlas = 1;
    arm_rt_setup(&fbo, &fboTex, &picW, &picH, &scrW, &scrH, &rtSx);
    glDepthFunc(GL_LEQUAL);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glPolygonOffset(-2, -2);
    glClearColor(0, 0, 0, 1);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);
    activeUnit = -1;
    {   /* what the vanish cap and the like are see-through with: half the cells on, half off */
        static uint8_t px[64 * 64];
        uint32_t r = 0x12345678;
        for (i = 0; i < sizeof(px); i++) { r ^= r << 13; r ^= r >> 17; r ^= r << 5; px[i] = r >> 16 & 1 ? 255 : 0; }
        glGenTextures(1, &noiseTex);
        bind_tex(2, noiseTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, 64, 64, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, px);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    if (fbo) {
        const GLuint v = compile(GL_VERTEX_SHADER, "attribute vec4 aPos; attribute vec2 aUv; varying vec2 vUv;\nvoid main() { vUv = aUv; gl_Position = aPos; }");
        const GLuint fr = compile(GL_FRAGMENT_SHADER, "precision mediump float; varying vec2 vUv; uniform sampler2D uTex0;\nvoid main() { gl_FragColor = vec4(texture2D(uTex0, vUv).rgb, 1.0); }");
        blitPrg = glCreateProgram();
        glAttachShader(blitPrg, v);
        glAttachShader(blitPrg, fr);
        glBindAttribLocation(blitPrg, 0, "aPos");
        glBindAttribLocation(blitPrg, 1, "aUv");
        glLinkProgram(blitPrg);
        glUseProgram(blitPrg);
        glUniform1i(glGetUniformLocation(blitPrg, "uTex0"), 0);
    }
    for (i = 0; i < sizeof(kShaders) / sizeof(kShaders[0]); i++) build(kShaders[i].cc, kShaders[i].flags, kShaders[i].kinds);
    gNativeGfx = 1;
    return true;
}
#endif
