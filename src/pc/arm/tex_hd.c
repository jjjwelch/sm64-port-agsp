/* tex_hd.c -- finer pictures for the game's textures, from a file that hdpack.py makes from a texture pack for emulators (the same in all these ports). */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include "tex_hd.h"

void arm_log(const char *fmt, ...);

/* The emulators keep the N64's memory as 32-bit words of their own byte order, and read the sum's words from there, aligned or not.
 * `turned`: the game's texture code would have changed the halves of every other row's 64 bits about (of 128 for 32-bit colours), which the N64's texture
 * memory undoes; the ports leave that out, so what lies here is the plain picture, and the sum is of the other. */
static inline uint32_t word_at(const uint8_t *first, uint32_t off, uint32_t turn)
{
    /* (from the texture's start, which lies at a multiple of 8 there; a part of it may not, and rows can be of an odd number of bytes) */
    if ((off & 3) == 0) { uint32_t v; memcpy(&v, first + (off ^ turn), 4); return __builtin_bswap32(v); }
    return (uint32_t)first[off ^ 3 ^ turn] | (uint32_t)first[(off + 1) ^ 3 ^ turn] << 8 | (uint32_t)first[(off + 2) ^ 3 ^ turn] << 16 | (uint32_t)first[(off + 3) ^ 3 ^ turn] << 24;
}

uint32_t tex_crc(const uint8_t *s, int lead, int siz, int w, int h, int stride, int turned)
{
    const int line = (w << siz) >> 1;
    uint32_t crc = 0, e = 0, row = (uint32_t)lead;
    int x, y;

    s -= lead;
    for (y = h - 1; y >= 0; y--, row += (uint32_t)stride)
    {
        const uint32_t turn = turned && ((h - 1 - y) & 1) ? siz == 3 ? 8 : 4 : 0;

        for (x = line - 4; x >= 0; x -= 4)
        {
            e = word_at(s, row + (uint32_t)x, turn) ^ (uint32_t)x;
            crc = (crc << 4 | crc >> 28) + e;
        }
        crc += e ^ (uint32_t)y;
    }
    return crc;
}

uint32_t tex_crc_palette(const uint8_t *s, int siz, int w, int h, int stride, const uint8_t *tlut)
{
    const int line = (w << siz) >> 1, all = siz == 0 ? 15 : 255;
    int most = 0, x, y;
    uint32_t crc = 0, e = 0;

    for (y = 0; y < h && most < all; y++, s += stride)
        for (x = 0; x < line; x++)
        {
            if (siz == 0) { if ((s[x] >> 4) > most) most = s[x] >> 4; if ((s[x] & 15) > most) most = s[x] & 15; }
            else if (s[x] > most) most = s[x];
        }
    for (x = (most + 1) * 2 - 4; x >= 0; x -= 4)
    {
        e = word_at(tlut, (uint32_t)x, 0) ^ (uint32_t)x;
        crc = (crc << 4 | crc >> 28) + e;
    }
    return crc + e;     /* (^ 0, the only row) */
}

/* ------------------------------------------------------------------------------------------------ the file */
typedef struct Entry { uint32_t crc, pal; uint8_t fmt, siz, kind, levels; uint16_t w, h; uint32_t at, bytes; } Entry;
static const Entry *sE;
static const uint8_t *sFile;
static size_t sBytes;
static int sBig;                        /* more than is read through at the start */
static int sN;

static volatile uint32_t sQuiet;        /* until then (ms) the card is the game's */
static volatile int sReading;

static uint32_t now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)t.tv_sec * 1000u + (uint32_t)(t.tv_nsec / 1000000);
}

static void *read_through(void *none)
{
    volatile uint8_t sum = 0;
    size_t i, k;

    prctl(PR_SET_NAME, "hd");
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 5);            /* the game comes first */
    for (i = 0; i < sBytes; i += 256u << 10)    /* a piece at a time, and only while nobody waits for the card: it does one thing after the other */
    {
        while ((int32_t)(sQuiet - now_ms()) > 0) { const struct timespec t = { 0, 40000000 }; nanosleep(&t, NULL); }
        for (k = i; k < sBytes && k < i + (256u << 10); k += 4096) sum = (uint8_t)(sum + sFile[k]);
    }
    sReading = 0;
    return none;
}

static uint32_t must_have(const Entry *e)
{
    uint32_t n = 0;
    int i, w = e->w, h = e->h;

    if (e->kind > HD_ROW8) return 512u + 4u;
    for (i = 0; i < e->levels; i++)
    {
        n += e->kind == HD_ETC1 ? (uint32_t)((w + 3) / 4 * ((h + 3) / 4) * 8) : (uint32_t)(w * h * 2);
        w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1;
    }
    return n;
}

int hd_open(const char *file)
{
    const uint32_t *head;
    struct stat st;
    pthread_attr_t a;
    pthread_t t;
    void *m;
    int i, fd = open(file, O_RDONLY | O_CLOEXEC);

    if (fd < 0) return 0;
    if (fstat(fd, &st) != 0 || st.st_size < 40 || (m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0)) == MAP_FAILED) { close(fd); return 0; }
    close(fd);
    head = m;
    sFile = m;
    sBytes = (size_t)st.st_size;
    if (memcmp(head, "GEHD", 4) != 0 || head[1] != 2 || head[2] > 65536 || 16 + head[2] * sizeof(Entry) > sBytes) { arm_log("hd: %s is not for this version\n", file); return 0; }
    sE = (const Entry *)(sFile + 16);
    for (i = 0; i < (int)head[2]; i++)
    {
        const Entry *e = &sE[i];

        if (e->kind > HD_PAL4444 || e->levels < 1 || e->levels > 11 || e->w > 2048 || e->h > 2048 || (uint64_t)e->at + e->bytes > sBytes ||
            (e->kind != HD_ROW8 && (e->bytes != must_have(e) || (e->kind > HD_ROW8 && e->levels != 1)))) { arm_log("hd: %s is damaged\n", file); return 0; }
        if (e->kind > HD_ROW8)
        {
            uint32_t at;

            memcpy(&at, sFile + e->at + 512, 4);
            if ((uint64_t)at + e->w * e->h > sBytes) { arm_log("hd: %s is damaged\n", file); return 0; }
        }
    }
    sN = (int)head[2];
    sQuiet = now_ms() + 4000;           /* (the game's own start) */
    if (sBytes > 100u << 20) { sBig = 1; return sN; }         /* more than there is room for: each from the card when it's first asked for (the file has what belongs together side by side) */
    sReading = 1;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 64 * 1024);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_create(&t, &a, read_through, NULL);
    pthread_attr_destroy(&a);
    return sN;
}

/* in the file's order: by sum, format, size, palette (0: any) */
static int order(const Entry *e, uint32_t crc, uint32_t pal, int fmt, int siz)
{
    if (e->crc != crc) return e->crc < crc ? -1 : 1;
    if (e->fmt != fmt) return e->fmt < fmt ? -1 : 1;
    if (e->siz != siz) return e->siz < siz ? -1 : 1;
    return e->pal == pal ? 0 : e->pal < pal ? -1 : 1;
}

int hd_find(uint32_t crc, uint32_t pal, int fmt, int siz, HdPic *p)
{
    static const struct { uint32_t format, type; } how[7] =
        { { 0x8D64, 0 }, { 0x1908, 0x8033 }, { 0x1908, 0x8034 }, { 0x190A, 0x1401 }, { 0, 0 }, { 0x1908, 0x8034 }, { 0x1908, 0x8033 } };

    for (;;)
    {
        int a = 0, b = sN;

        while (a < b)
        {
            const int m = (a + b) / 2, o = order(&sE[m], crc, pal, fmt, siz);

            if (o == 0)
            {
                const Entry *e = &sE[m];

                p->format = how[e->kind].format; p->type = how[e->kind].type;
                p->w = e->w; p->h = e->h; p->kind = e->kind; p->levels = e->levels; p->bytes = e->bytes; p->data = sFile + e->at; p->plane = NULL;
                if (sBig || sReading)   /* on its way from the card by the time the chip's side wants it */
                {
                    const size_t from = e->at & ~4095u;

                    sQuiet = now_ms() + 300;

                    madvise((void *)(sFile + from), e->at + e->bytes - from, MADV_WILLNEED);
                }
                if (e->kind > HD_ROW8) { uint32_t at; memcpy(&at, sFile + e->at + 512, 4); p->plane = sFile + at; }
                return 1;
            }
            if (o < 0) a = m + 1;
            else b = m;
        }
        if (pal == 0) return 0;
        pal = 0;
    }
}

int hd_join(const HdPic *p, int n, int over, HdPic *out)
{
    const int w = p[0].w, h = p[0].h;
    int i, k, kind = p[0].kind;
    uint8_t *to, *o;

    for (i = 1; i < n; i++) if (p[i].w != w || p[i].h != h || (p[i].kind != kind && (p[i].kind <= HD_ROW8 || kind <= HD_ROW8)) || p[i].levels != p[0].levels) return 0;
    *out = p[0];
    if (kind > HD_ROW8)
    {
        uint16_t both[256];
        uint16_t *d = malloc((size_t)(w * h * n * 2));

        if (d == NULL) return 0;
        for (i = 1; i < n; i++) if (p[i].kind == HD_PAL4444) *out = p[i];      /* (one that needs the finer alpha: all in that) */
        kind = out->kind;
        out->data = d;
        out->h = (uint16_t)(h * n);
        out->bytes = (uint32_t)(w * h * n * 2);
        for (i = 0; i < n; i++)
        {
            const uint16_t *pal = p[i].data;
            const uint8_t *s = p[i].plane, *end = s + w * h;

            if (i) s += w * over;
            if (p[i].kind != kind)
            {
                for (k = 0; k < 256; k++) both[k] = (uint16_t)((pal[k] & 0xF000) | (pal[k] >> 7 & 0xF) << 8 | (pal[k] >> 2 & 0xF) << 4 | (pal[k] & 1) * 15);
                pal = both;
            }
            for (; s + 4 <= end; s += 4, d += 4) { d[0] = pal[s[0]]; d[1] = pal[s[1]]; d[2] = pal[s[2]]; d[3] = pal[s[3]]; }
            for (; s < end; s++) *d++ = pal[*s];
        }
        for (i = 0; i < over * (n - 1); i++, d += w) memcpy(d, d - w, (size_t)w * 2);
        return 1;
    }
    if (n == 1 || over || kind == HD_ROW8) return 0;
    {
        /* level by level: each one's rows after the last one's; n is a power of two, and then there is one level more for each doubling */
        uint32_t total = 0, off = 0;
        int lw = w, lh = h * n, more = 0;

        while (lw > 1 || lh > 1) { lw = lw > 1 ? lw / 2 : 1; lh = lh > 1 ? lh / 2 : 1; more++; }
        more = p[0].levels > 1 ? more + 1 : 1;
        for (k = 0, lw = w, lh = h * n; k < more; k++)
        {
            total += kind == HD_ETC1 ? (uint32_t)((lw + 3) / 4 * ((lh + 3) / 4) * 8) : (uint32_t)(lw * lh * 2);
            lw = lw > 1 ? lw / 2 : 1; lh = lh > 1 ? lh / 2 : 1;
        }
        if ((to = o = malloc(total)) == NULL) return 0;
        for (k = 0, lw = w, lh = h; k < more; k++)
        {
            const int all = (h * n) >> k ? (h * n) >> k : 1;
            const uint32_t each = kind == HD_ETC1 ? (uint32_t)((lw + 3) / 4 * ((lh + 3) / 4) * 8) : (uint32_t)(lw * lh * 2);
            uint32_t want = kind == HD_ETC1 ? (uint32_t)((lw + 3) / 4 * ((all + 3) / 4) * 8) : (uint32_t)(lw * all * 2);

            for (i = 0; want > 0; i = i + 1 < n ? i + 1 : i)     /* (the last small ones, of less than a block each: as good as they come) */
            {
                const uint32_t m = want < each ? want : each;

                memcpy(o, (const uint8_t *)p[i].data + (k < p[0].levels ? off : p[0].bytes - each), m);
                o += m;
                want -= m;
            }
            if (k < p[0].levels) off += each;
            lw = lw > 1 ? lw / 2 : 1; lh = lh > 1 ? lh / 2 : 1;
        }
        out->data = to;
        out->h = (uint16_t)(h * n);
        out->levels = (uint8_t)more;
        out->bytes = total;
    }
    return 1;
}

/* ------------------------------------------------------------------------------------------------ the edges of what is drawn past them */
static inline int clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

/* a block of 4 x 4 texels as r g b a */
static void etc1_block(const uint8_t *b, uint8_t o[4][4][4])
{
    static const uint8_t how[8][2] = { { 2, 8 }, { 5, 17 }, { 9, 29 }, { 13, 42 }, { 18, 60 }, { 24, 80 }, { 33, 106 }, { 47, 183 } };
    const unsigned bits = (unsigned)b[4] << 24 | (unsigned)b[5] << 16 | (unsigned)b[6] << 8 | b[7];
    int base[2][3], i, x, y;

    for (i = 0; i < 3; i++)
    {
        if (b[3] & 2)
        {
            const int a = b[i] >> 3, d = (a + ((b[i] & 7) ^ 4) - 4) & 31;

            base[0][i] = a << 3 | a >> 2; base[1][i] = d << 3 | d >> 2;
        }
        else { base[0][i] = (b[i] >> 4) * 17; base[1][i] = (b[i] & 15) * 17; }
    }
    for (x = 0; x < 4; x++)
        for (y = 0; y < 4; y++)
        {
            const int half = (b[3] & 1 ? y : x) >> 1, k = x * 4 + y, m = how[b[3] >> (half ? 2 : 5) & 7][bits >> k & 1], v = bits >> (k + 16) & 1 ? -m : m;

            for (i = 0; i < 3; i++) o[y][x][i] = (uint8_t)clamp8(base[half][i] + v);
            o[y][x][3] = 255;
        }
}

static void texel(const uint8_t *d, int kind, int w, int x, int y, uint8_t *o)
{
    const uint8_t *b = d + (y * w + x) * 2;
    const unsigned v = kind == HD_ETC1 ? 0 : b[0] | (unsigned)b[1] << 8;

    if (kind == HD_ETC1)
    {
        uint8_t all[4][4][4];

        etc1_block(d + ((y >> 2) * ((w + 3) >> 2) + (x >> 2)) * 8, all);
        memcpy(o, all[y & 3][x & 3], 4);
    }
    else if (kind == HD_LA88) { o[0] = o[1] = o[2] = b[0]; o[3] = b[1]; }
    else if (kind == HD_4444) { o[0] = (uint8_t)((v >> 12) * 17); o[1] = (uint8_t)((v >> 8 & 15) * 17); o[2] = (uint8_t)((v >> 4 & 15) * 17); o[3] = (uint8_t)((v & 15) * 17); }
    else { o[0] = (uint8_t)((v >> 11) * 255 / 31); o[1] = (uint8_t)((v >> 6 & 31) * 255 / 31); o[2] = (uint8_t)((v >> 1 & 31) * 255 / 31); o[3] = v & 1 ? 255 : 0; }
}

static uint16_t packed(const uint8_t *c, int kind)
{
    if (kind == HD_ETC1) return (uint16_t)((c[0] * 31 + 127) / 255 << 11 | (c[1] * 63 + 127) / 255 << 5 | (c[2] * 31 + 127) / 255);
    if (kind == HD_LA88) return (uint16_t)(c[0] | c[3] << 8);
    if (kind == HD_4444) return (uint16_t)((c[0] + 8) / 17 << 12 | (c[1] + 8) / 17 << 8 | (c[2] + 8) / 17 << 4 | (c[3] + 8) / 17);
    return (uint16_t)((c[0] * 31 + 127) / 255 << 11 | (c[1] * 31 + 127) / 255 << 6 | (c[2] * 31 + 127) / 255 << 1 | c[3] >> 7);
}

/* the edges left, right, top and bottom of a picture, and those of the next smaller copy: theirs alone */
typedef struct Edges { uint8_t c[4][512][4]; } Edges;
static void edges_halved(Edges *e, int w, int h)
{
    int k, i, j;

    for (k = 0; k < 4; k++)
    {
        const int n = k < 2 ? h : w;

        for (i = 0; n > 1 && i < n / 2; i++) for (j = 0; j < 4; j++) e->c[k][i][j] = (uint8_t)((e->c[k][2 * i][j] + e->c[k][2 * i + 1][j] + 1) >> 1);
    }
}

#define SIDE(k) ((k) < 2 ? s : t)
int hd_edges(const HdPic *p, int s, int t, HdPic *out)
{
    enum { MOST = 256, NEAR = 24 };
    static Edges first, e;              /* (only the drawing's thread comes here) */
    const uint8_t *d = p->data;
    const int kind = p->kind;
    int k, i, j, l, x, y, w = p->w, h = p->h, far = 0;
    uint16_t *to;
    uint32_t n = 0;

    if (kind > HD_LA88 || p->levels < 2 || w > 512 || h > 512 || !(s || t)) return 0;
    for (k = 0; k < 4; k++)
        for (i = 0; SIDE(k) && i < (k < 2 ? h : w); i++) texel(d, kind, w, k == 0 ? 0 : k == 1 ? w - 1 : i, k == 2 ? 0 : k == 3 ? h - 1 : i, first.c[k][i]);
    e = first;
    for (l = 0; l < p->levels && !far && w >= 8 && h >= 8; l++)
    {
        for (k = 0; l && k < 4; k++)
            for (i = 0; SIDE(k) && i < (k < 2 ? h : w); i++)
            {
                uint8_t c[4];
                const uint8_t *q = e.c[k][i];

                texel(d, kind, w, k == 0 ? 0 : k == 1 ? w - 1 : i, k == 2 ? 0 : k == 3 ? h - 1 : i, c);
                if (abs(c[3] - q[3]) > NEAR) far++;
                else if (c[3] > NEAR) for (j = 0; j < 3; j++) if (abs(c[j] - q[j]) > NEAR) { far++; break; }
            }
        edges_halved(&e, w, h);
        d += kind == HD_ETC1 ? (w + 3) / 4 * ((h + 3) / 4) * 8 : w * h * 2;
        w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1;
    }
    if (!far) return 0;
    d = p->data; w = p->w; h = p->h;
    *out = *p;
    for (l = 0; kind == HD_ETC1 && (w > MOST || h > MOST); l++)       /* (four times as large as it was, as the chip's own kind can't be made here) */
    {
        d += (w + 3) / 4 * ((h + 3) / 4) * 8;
        edges_halved(&first, w, h);
        w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1;
    }
    out->w = (uint16_t)w; out->h = (uint16_t)h; out->levels = (uint8_t)(p->levels - l);
    for (i = l, x = w, y = h; i < p->levels; i++) { n += (uint32_t)(x * y * 2); x = x > 1 ? x / 2 : 1; y = y > 1 ? y / 2 : 1; }
    if ((to = malloc(n)) == NULL) return 0;
    out->data = to; out->bytes = n;
    if (kind == HD_ETC1) { out->format = 0x1907; out->type = 0x8363; out->kind = HD_5551; }        /* (r g b in 5 6 5 bits) */
    for (; l < p->levels; l++)
    {
        if (kind == HD_ETC1)
        {
            uint8_t all[4][4][4];

            for (y = 0; y < h; y += 4)
                for (x = 0; x < w; x += 4, d += 8)
                {
                    etc1_block(d, all);
                    for (i = 0; i < 4 && y + i < h; i++) for (j = 0; j < 4 && x + j < w; j++) to[(y + i) * w + x + j] = packed(all[i][j], kind);
                }
        }
        else { memcpy(to, d, (size_t)(w * h * 2)); d += w * h * 2; }
        for (k = 0; k < 4; k++)
            for (i = 0; SIDE(k) && i < (k < 2 ? h : w); i++) to[k == 0 ? i * w : k == 1 ? i * w + w - 1 : k == 2 ? i : (h - 1) * w + i] = packed(first.c[k][i], kind);
        to += w * h;
        edges_halved(&first, w, h);
        w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1;
    }
    return 1;
}
