/* The CEL engine, see cel.h.
 *
 * Each source pixel (texel) of a cel covers the quadrilateral between
 * its corners on this row and the next one:
 *   A = row origin + j * HD,  B = A + HD          (row i)
 *   D = next row origin + j * HD', C = D + HD'    (row i + 1, HD' = HD + HDD)
 * A frame buffer pixel is drawn by the texel whose quadrilateral holds
 * the pixel's centre, so neighbouring texels meet without gaps or
 * overlap at any scale or angle. The quadrilateral is filled as the two
 * triangles ABC and ACD. The direction the corners turn says whether the
 * texel is seen from the front: clockwise on screen needs the ACW flag,
 * counter-clockwise ACCW.
 *
 * The list is drawn at once when the CPU starts the engine; the engine
 * then reads as busy for as long as the drawing would have taken. */
#include "tdo.h"
#include "hal.h"

#include <string.h>

/* CCB flags */
#define F_SKIP    0x80000000u
#define F_LAST    0x40000000u
#define F_NPABS   0x20000000u
#define F_SPABS   0x10000000u
#define F_PPABS   0x08000000u
#define F_LDSIZE  0x04000000u
#define F_LDPRS   0x02000000u
#define F_LDPPMP  0x01000000u
#define F_LDPLUT  0x00800000u
#define F_CCBPRE  0x00400000u
#define F_YOXY    0x00200000u
#define F_ACW     0x00040000u
#define F_ACCW    0x00020000u
#define F_MARIA   0x00001000u
#define F_PXOR    0x00000800u
#define F_USEAV   0x00000400u
#define F_PACKED  0x00000200u
#define F_PLUTPOS 0x00000040u
#define F_BGND    0x00000020u
#define F_NOBLK   0x00000010u

#define MAX_CELS_PER_LIST 8192
#define MAX_WIDTH 2048

void cel_reset(cel_t *c)
{
    memset(c, 0, sizeof *c);
}

/* ---- memory ------------------------------------------------------------ */

static u8 *ram(tdo_t *t, u32 a)
{
    if (a >= t->vram_end)
        return NULL;
    if (a < t->dram_end)
        return t->dram + (a % TDO_DRAM_SIZE);
    return t->vram + ((a - t->dram_end) % TDO_VRAM_SIZE);
}

static u32 rd32(tdo_t *t, u32 a)
{
    const u8 *p = ram(t, a & ~3u);
    return p ? be_read(p, 4) : 0;
}

static u16 rd16(tdo_t *t, u32 a)
{
    const u8 *p = ram(t, a & ~1u);
    return p ? (u16)be_read(p, 2) : 0;
}

static u8 rd8(tdo_t *t, u32 a)
{
    const u8 *p = ram(t, a);
    return p ? *p : 0;
}

/* ---- source bits ------------------------------------------------------- */

/* Source pixels are a bit stream, most significant bit first. In the
 * "left/right" form a row uses one half of each word, like the frame
 * buffer: logical byte k of the row is at k & 1 + (k >> 1) * 4. */
typedef struct {
    tdo_t *t;
    u32 base;
    u32 bit;
    bool lr;
} bits_t;

static u32 get_bits(bits_t *b, int n)
{
    u32 v = 0;
    while (n > 0) {
        u32 k = b->bit >> 3;
        u32 a = b->lr ? b->base + (k & 1) + (k >> 1) * 4 : b->base + k;
        int off = (int)(b->bit & 7), take = 8 - off;
        if (take > n)
            take = n;
        u32 byte = rd8(b->t, a);
        v = (v << take) | ((byte >> (8 - off - take)) & ((1u << take) - 1));
        b->bit += (u32)take;
        n -= take;
    }
    return v;
}

/* ---- the cel being drawn ----------------------------------------------- */

typedef struct {
    tdo_t *t;
    cel_t *c;
    u32 flags;
    int bpp;
    bool coded;
    int lsb_mode;            /* blue LSB of the source: 0 zero, 1 keep, 2 bit 4, 3 bit 5 */
    u32 ctl0;                /* CCBCTL0 */
    u32 wbase, rbase;        /* frame buffer write and read (CFBD) addresses */
    u32 wmod, rmod;          /* bytes per line pair */
    int clip_x, clip_y;      /* last drawable pixel */
    u16 origin_vh;           /* bits 15 and 0 when PLUTPOS is clear */
    bool noswap;
    u64 pixels;
} draw_t;

typedef struct {
    u16 p;                   /* 15-bit colour and the P bit */
    u16 amv;                 /* per channel multipliers, 3 bits each */
    u16 raw_vh;              /* bits 15 and 0 before the blue LSB rule */
    bool draw;
} texel_t;

static int mod_bytes(u32 code)
{
    static const int px[8] = { 32, 512, 256, 1024, 64, 128, 256, 1024 };
    int n = 0;
    for (int i = 0; i < 8; i++)
        if (code & (1u << i))
            n += px[i];
    return n * 4;
}

static u32 fb_offset(int x, int y, u32 mod)
{
    return (u32)(y >> 1) * mod + (u32)(y & 1) * 2 + (u32)x * 4;
}

/* ---- pixel decoder ----------------------------------------------------- */

static texel_t decode(const draw_t *d, u32 v)
{
    const cel_t *c = d->c;
    int pluta = (int)(d->flags & 0xF);
    texel_t tx = { 0, 0x49, 0, true };
    u16 p;
    switch (d->bpp) {
    case 1: p = c->plut[((pluta << 1) | (int)v) & 0x1F]; break;
    case 2: p = c->plut[(((pluta >> 1) << 2) | (int)v) & 0x1F]; break;
    case 4: p = c->plut[(((pluta >> 3) << 4) | (int)v) & 0x1F]; break;
    case 6: p = (u16)((c->plut[v & 0x1F] & 0x7FFF) | ((v & 0x20) << 10)); break;
    case 8:
        if (d->coded) {
            p = c->plut[v & 0x1F];
            u16 m = (u16)(((v >> 6) & 3) << 1 | ((v >> 5) & 1));
            tx.amv = (u16)(m * 0x49);
        } else {
            u32 r = (v >> 5) & 7, g = (v >> 2) & 7, b = v & 3;
            u32 r5 = (r << 2) + (r >> 1), g5 = (g << 2) + (g >> 1), b5 = (b << 3) + (b << 1) + (b >> 1);
            p = (u16)(r5 << 10 | g5 << 5 | b5);
        }
        break;
    default: /* 16 */
        if (d->coded) {
            p = (u16)((c->plut[v & 0x1F] & 0x7FFF) | (v & 0x8000));
            tx.amv = (u16)(((v >> 11) & 7) << 6 | ((v >> 8) & 7) << 3 | ((v >> 5) & 7));
        } else {
            p = (u16)v;
        }
        break;
    }
    tx.raw_vh = p & 0x8001;
    if (!(d->flags & F_BGND) && (p & 0x7FFF) == 0) {
        tx.draw = false;
        return tx;
    }
    switch (d->lsb_mode) {
    case 0: p &= 0xFFFE; break;
    case 2: p = (u16)((p & 0xFFFE) | ((p >> 4) & 1)); break;
    case 3: p = (u16)((p & 0xFFFE) | ((p >> 5) & 1)); break;
    default: break;
    }
    tx.p = p;
    return tx;
}

/* ---- pixel processor --------------------------------------------------- */

static int channel(int v, int shift)
{
    return (v >> shift) & 0x1F;
}

static u16 process(const draw_t *d, const texel_t *tx, u16 f)
{
    u32 flags = d->flags;
    u16 s = tx->p;
    switch ((flags >> 7) & 3) {
    case 2: s &= 0x7FFF; break;
    case 3: s |= 0x8000; break;
    default: break;
    }
    u32 ppmpc = (s & 0x8000) ? d->c->pixc >> 16 : d->c->pixc & 0xFFFF;
    bool first_fb = ppmpc & 0x8000;
    int ms = (int)(ppmpc >> 13) & 3, mf = (int)(ppmpc >> 10) & 7;
    int d1 = (int)(((ppmpc >> 8) - 1) & 3) + 1;
    int second = (int)(ppmpc >> 6) & 3, av = (int)(ppmpc >> 1) & 0x1F, d2 = (int)(ppmpc & 1);
    bool neg = false, xtend = false, wrap = false;
    int dv3 = 0;
    if (flags & F_USEAV) {
        neg = av & 1;
        xtend = av & 2;
        wrap = av & 4;
        dv3 = (av >> 3) & 3;
    }
    u16 in = first_fb ? f : s;
    u16 out = 0;
    static const int shifts[3] = { 10, 5, 0 };
    for (int ch = 0; ch < 3; ch++) {
        int sh = shifts[ch];
        int i = channel(in, sh), sc = channel(s, sh);
        int a;
        switch (ms) {
        case 0: a = (i * (mf + 1)) >> d1; break;
        case 1: a = (i * ((int)(tx->amv >> (6 - 3 * ch)) % 8 + 1)) >> d1; break;
        case 2: a = (i * ((sc >> 2) + 1)) >> ((((sc & 3) - 1) & 3) + 1); break;
        default: a = (i * ((sc >> 2) + 1)) >> d1; break;
        }
        int b;
        switch (second) {
        case 0: b = 0; break;
        case 1: b = av; break;
        case 2: b = channel(f, sh); break;
        default: b = sc; break;
        }
        b >>= dv3;
        if (xtend && (b & 0x10))
            b -= 0x20;                       /* the second source is signed */
        int r;
        if (flags & F_PXOR)
            r = b ^ (a & 0x1F);
        else if (neg)
            r = a - b;
        else
            r = a + b;
        r >>= d2;
        if (wrap)
            r &= 0x1F;
        else
            r = r < 0 ? 0 : r > 31 ? 31 : r;
        out |= (u16)(r << sh);
    }
    if (!(flags & F_NOBLK) && out == 0)
        out = 0x0400;                        /* black is drawn as the darkest red */

    /* bits 15 and 0 */
    u16 vh = (flags & F_PLUTPOS) ? tx->raw_vh : d->origin_vh;
    u32 ctl0 = d->ctl0;
    if ((ctl0 & 0x08000000u) && !d->noswap)
        vh = (u16)(((vh & 1) << 15) | ((vh >> 15) & 1));
    switch ((ctl0 >> 30) & 3) {
    case 0: vh &= 0x0001; break;
    case 1: vh |= 0x8000; break;
    default: break;
    }
    switch ((ctl0 >> 28) & 3) {
    case 0: vh &= 0x8000; break;
    case 1: vh |= 0x0001; break;
    case 2: vh = (u16)((vh & 0x8000) | (out & 1)); break;
    default: break;
    }
    return (u16)((out & 0x7FFE) | vh);
}

static void plot(draw_t *d, int x, int y, const texel_t *tx)
{
    tdo_t *t = d->t;
    u8 *w = ram(t, d->wbase + fb_offset(x, y, d->wmod));
    if (!w)
        return;
    const u8 *r = ram(t, d->rbase + fb_offset(x, y, d->rmod));
    u16 f = r ? (u16)be_read(r, 2) : 0;
    be_write(w, process(d, tx, f), 2);
    d->pixels++;
}

/* ---- rasteriser -------------------------------------------------------- */

typedef struct {
    s64 x, y;                /* 16.16 */
} pt_t;

#define FAR (4096LL << 16)

static bool far_away(pt_t p)
{
    return p.x < -FAR || p.x > FAR || p.y < -FAR || p.y > FAR;
}

/* edge P->Q at point (sx, sy): positive inside, for a triangle turned so
 * that its area is positive */
static s64 edge(pt_t p, pt_t q, s64 sx, s64 sy)
{
    return (q.x - p.x) * (sy - p.y) - (q.y - p.y) * (sx - p.x);
}

/* on the edge itself: one of the two triangles sharing it takes the pixel */
static bool owns(pt_t p, pt_t q)
{
    s64 dy = q.y - p.y;
    return dy > 0 || (dy == 0 && q.x > p.x);
}

/* returns false when MARIA stopped the texel after its first pixel */
static bool triangle(draw_t *d, pt_t a, pt_t b, pt_t c, const texel_t *tx)
{
    s64 area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    if (area == 0)
        return true;
    if (!(d->flags & (area > 0 ? F_ACW : F_ACCW)))
        return true;
    if (area < 0) {
        pt_t s = b;
        b = c;
        c = s;
    }
    s64 minx = a.x, maxx = a.x, miny = a.y, maxy = a.y;
    pt_t v[2] = { b, c };
    for (int i = 0; i < 2; i++) {
        if (v[i].x < minx) minx = v[i].x;
        if (v[i].x > maxx) maxx = v[i].x;
        if (v[i].y < miny) miny = v[i].y;
        if (v[i].y > maxy) maxy = v[i].y;
    }
    /* pixels whose centre (px + 0.5) can be inside */
    s64 x0 = (minx - 0x8000 + 0xFFFF) >> 16, x1 = (maxx - 0x8000) >> 16;
    s64 y0 = (miny - 0x8000 + 0xFFFF) >> 16, y1 = (maxy - 0x8000) >> 16;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > d->clip_x) x1 = d->clip_x;
    if (y1 > d->clip_y) y1 = d->clip_y;
    bool oab = owns(a, b), obc = owns(b, c), oca = owns(c, a);
    for (s64 py = y0; py <= y1; py++) {
        s64 sy = (py << 16) + 0x8000;
        for (s64 px = x0; px <= x1; px++) {
            s64 sx = (px << 16) + 0x8000;
            s64 e0 = edge(a, b, sx, sy), e1 = edge(b, c, sx, sy), e2 = edge(c, a, sx, sy);
            if (e0 < 0 || e1 < 0 || e2 < 0)
                continue;
            if ((e0 == 0 && !oab) || (e1 == 0 && !obc) || (e2 == 0 && !oca))
                continue;
            plot(d, (int)px, (int)py, tx);
            if (d->flags & F_MARIA)
                return false;
        }
    }
    return true;
}

static void texel(draw_t *d, pt_t a, pt_t b, pt_t c, pt_t dd, const texel_t *tx)
{
    if (far_away(a) || far_away(b) || far_away(c) || far_away(dd))
        return;
    /* the common case: an upright rectangle */
    if (a.y == b.y && dd.y == c.y && a.x == dd.x && b.x == c.x) {
        s64 area = (b.x - a.x) * (dd.y - a.y);
        if (area == 0 || !(d->flags & (area > 0 ? F_ACW : F_ACCW)))
            return;
        s64 lx = a.x < b.x ? a.x : b.x, hx = a.x < b.x ? b.x : a.x;
        s64 ly = a.y < dd.y ? a.y : dd.y, hy = a.y < dd.y ? dd.y : a.y;
        s64 x0 = (lx - 0x8000 + 0xFFFF) >> 16, x1 = (hx - 0x8000 + 0xFFFF) >> 16;
        s64 y0 = (ly - 0x8000 + 0xFFFF) >> 16, y1 = (hy - 0x8000 + 0xFFFF) >> 16;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > d->clip_x + 1) x1 = d->clip_x + 1;
        if (y1 > d->clip_y + 1) y1 = d->clip_y + 1;
        for (s64 y = y0; y < y1; y++)
            for (s64 x = x0; x < x1; x++) {
                plot(d, (int)x, (int)y, tx);
                if (d->flags & F_MARIA)
                    return;
            }
        return;
    }
    if (triangle(d, a, b, c, tx))
        triangle(d, a, c, dd, tx);
}

/* ---- source rows ------------------------------------------------------- */

/* one row of a packed cel; returns the address of the next row */
static u32 packed_row(draw_t *d, u32 row, texel_t *out, int *n, int skipx)
{
    bits_t b = { d->t, row, 0, false };
    u32 offset = get_bits(&b, d->bpp < 8 ? 8 : 16);
    u32 end = row + (offset + 2) * 4;
    *n = 0;
    while (*n < MAX_WIDTH) {
        if (row + ((b.bit + 7) >> 3) >= end)
            break;
        int type = (int)get_bits(&b, 2), count = (int)get_bits(&b, 6) + 1;
        if (type == 0)
            break;
        texel_t tx = { 0, 0, 0, false };
        if (type == 3)
            tx = decode(d, get_bits(&b, d->bpp));
        for (int i = 0; i < count && *n < MAX_WIDTH; i++) {
            if (type == 1)
                tx = decode(d, get_bits(&b, d->bpp));
            if (skipx > 0) {
                skipx--;
                continue;
            }
            out[(*n)++] = tx;
        }
    }
    return end;
}

/* ---- one cel ----------------------------------------------------------- */

static void draw_cel(tdo_t *t, u32 flags, u32 src, s32 x, s32 y)
{
    cel_t *c = &t->cel;
    madam_t *m = &t->madam;
    draw_t d = { 0 };
    d.t = t;
    d.c = c;
    d.flags = flags;
    static const int bpps[8] = { 1, 1, 2, 4, 6, 8, 16, 0 };
    d.bpp = bpps[c->pre0 & 7];
    d.coded = !(c->pre0 & 0x10);
    d.ctl0 = m->regs[0x110 >> 2];
    u32 regctl0 = m->regs[0x130 >> 2], regctl1 = m->regs[0x134 >> 2];
    d.rmod = (u32)mod_bytes(regctl0 & 0xFF);
    d.wmod = (u32)mod_bytes((regctl0 >> 8) & 0xFF);
    d.rbase = m->regs[0x138 >> 2];
    d.wbase = m->regs[0x13C >> 2];
    d.clip_x = (int)(regctl1 & 0x7FF);
    d.clip_y = (int)((regctl1 >> 16) & 0x7FF);
    d.origin_vh = (u16)((x & 1) | ((y & 1) << 15));
    d.noswap = (c->pre1 & 0x4000) != 0;
    bool packed = flags & F_PACKED;
    d.lsb_mode = packed ? (int)(d.ctl0 >> 20) & 3 : (int)(c->pre1 >> 12) & 3;

    int skipx = (int)(c->pre0 >> 24) & 0xF;
    int rows = (int)((c->pre0 >> 6) & 0x3FF) + 1;
    bool lr = !packed && (c->pre1 & 0x800);
    if (lr)
        rows *= 2;
    u32 rowbytes = d.bpp < 8 ? ((c->pre1 >> 24) + 2) * 4 : (((c->pre1 >> 16) & 0x3FF) + 2) * 4;
    int width = (int)(c->pre1 & 0x7FF) + 1;
    if (lr && d.bpp == 16)
        skipx = 0;

    /* positions in 16.16; HD and HDD are kept at their full 20 bits */
    s64 ox = (s64)x, oy = (s64)y;
    s64 hdx = c->hdx, hdy = c->hdy;               /* 12.20 */
    static texel_t row[MAX_WIDTH];
    u32 prow = src;
    if (flags & (F_ACW | F_ACCW)) {
        for (int i = 0; i < rows; i++) {
            int n = 0;
            if (packed) {
                prow = packed_row(&d, prow, row, &n, skipx);
            } else {
                bits_t b = { t, src + (u32)(lr ? (i >> 1) : i) * rowbytes + (u32)(lr ? (i & 1) * 2 : 0), 0, lr };
                b.bit = (u32)(skipx * d.bpp);
                for (int j = skipx; j < width && n < MAX_WIDTH; j++)
                    row[n++] = decode(&d, get_bits(&b, d.bpp));
            }
            s64 nhdx = hdx + c->hddx, nhdy = hdy + c->hddy;
            s64 nx = ox + c->vdx, ny = oy + c->vdy;
            for (int j = 0; j < n; j++) {
                if (!row[j].draw)
                    continue;
                pt_t a = { ox + ((hdx * j) >> 4), oy + ((hdy * j) >> 4) };
                pt_t b = { ox + ((hdx * (j + 1)) >> 4), oy + ((hdy * (j + 1)) >> 4) };
                pt_t dd = { nx + ((nhdx * j) >> 4), ny + ((nhdy * j) >> 4) };
                pt_t cc = { nx + ((nhdx * (j + 1)) >> 4), ny + ((nhdy * (j + 1)) >> 4) };
                texel(&d, a, b, cc, dd, &row[j]);
            }
            ox = nx;
            oy = ny;
            hdx = nhdx;
            hdy = nhdy;
        }
        /* the slope carries over to a cel that does not load its own */
        c->hdx = (s32)hdx;
        c->hdy = (s32)hdy;
    }
    /* the next cel without YOXY starts below this one */
    u32 nx = (u32)x + (u32)c->vdx * (u32)rows, ny = (u32)y + (u32)c->vdy * (u32)rows;
    m->regs[0x140 >> 2] = (nx & 0xFFFF0000u) | (ny >> 16);
    m->regs[0x144 >> 2] = (nx << 16) | (ny & 0xFFFF);
    c->pixels += d.pixels;
}

/* ---- the list ---------------------------------------------------------- */

static void run_list(tdo_t *t)
{
    cel_t *c = &t->cel;
    madam_t *m = &t->madam;
    u32 *next = &m->regs[0x5A4 >> 2];
    u64 pixels = c->pixels;
    int cels = 0;
    bool last = false;
    c->lists++;
    while (*next && !last && cels < MAX_CELS_PER_LIST) {
        u32 at = *next & 0x00FFFFFC;
        if (at >= t->vram_end)
            break;
        cels++;
        c->cels++;
        u32 flags = rd32(t, at);
        u32 n = rd32(t, at + 4) & 0x00FFFFFC;
        if (!(flags & F_NPABS))
            n += at + 8;
        *next = n;
        u32 src = rd32(t, at + 8) & 0x00FFFFFC;
        if (!(flags & F_SPABS))
            src += at + 12;
        u32 plut = rd32(t, at + 12) & 0x00FFFFFC;
        if (!(flags & F_PPABS))
            plut += at + 16;
        m->regs[0x5AC >> 2] = src;
        m->regs[0x5A8 >> 2] = plut;
        s32 x, y;
        if (flags & F_YOXY) {
            x = (s32)rd32(t, at + 16);
            y = (s32)rd32(t, at + 20);
        } else {
            u32 hi = m->regs[0x140 >> 2], lo = m->regs[0x144 >> 2];
            x = (s32)((hi & 0xFFFF0000u) | (lo >> 16));
            y = (s32)((hi << 16) | (lo & 0xFFFF));
        }
        u32 p = at + 24;
        if (flags & F_LDSIZE) {
            c->hdx = (s32)rd32(t, p);
            c->hdy = (s32)rd32(t, p + 4);
            c->vdx = (s32)rd32(t, p + 8);
            c->vdy = (s32)rd32(t, p + 12);
            p += 16;
        }
        if (flags & F_LDPRS) {
            c->hddx = (s32)rd32(t, p);
            c->hddy = (s32)rd32(t, p + 4);
            p += 8;
        }
        if (flags & F_LDPPMP) {
            c->pixc = rd32(t, p);
            p += 4;
        }
        /* the preamble: in the CCB, or at the start of the source data */
        u32 *pp = (flags & F_CCBPRE) ? &p : &src;
        c->pre0 = rd32(t, *pp);
        *pp += 4;
        if (!(flags & F_PACKED)) {
            c->pre1 = rd32(t, *pp);
            *pp += 4;
        }
        m->regs[0x5A0 >> 2] = p;
        last = flags & F_LAST;
        if ((c->pre0 & 7) == 7)
            continue;
        if (flags & F_LDPLUT) {
            static const int entries[8] = { 2, 2, 4, 16, 32, 32, 32, 0 };
            for (int i = 0; i < entries[c->pre0 & 7]; i++)
                c->plut[i] = rd16(t, (plut & ~1u) + 2 * (u32)i);
        }
        if (flags & F_SKIP)
            continue;
        if (flags & F_YOXY) {
            m->regs[0x140 >> 2] = ((u32)x & 0xFFFF0000u) | ((u32)y >> 16);
            m->regs[0x144 >> 2] = ((u32)x << 16) | ((u32)y & 0xFFFF);
        }
        draw_cel(t, flags, src, x, y);
    }
    /* the drawing takes its time: about 9 million pixels a second, and
     * some fixed cost for each CCB */
    u64 work = c->pixels - pixels;
    c->busy_until = t->cpu.total + work * TDO_CPU_HZ / 9000000 + (u64)cels * 22;
    c->running = false;
}

void cel_control(tdo_t *t, u32 off)
{
    cel_t *c = &t->cel;
    switch (off) {
    case 0x100:                     /* start */
        c->running = true;
        if (!c->paused)
            run_list(t);
        return;
    case 0x104:                     /* stop */
        c->running = c->paused = false;
        c->busy_until = 0;
        t->madam.regs[0x5A4 >> 2] = 0;
        return;
    case 0x108:                     /* continue */
        if (c->paused) {
            c->paused = false;
            if (c->running)
                run_list(t);
        }
        return;
    case 0x10C:                     /* pause */
        c->paused = true;
        return;
    }
}

u32 cel_status(tdo_t *t)
{
    cel_t *c = &t->cel;
    u32 s = 0;
    if (c->running || t->cpu.total < c->busy_until)
        s |= 0x10;
    if (c->paused)
        s |= 0x20;
    return s;
}
