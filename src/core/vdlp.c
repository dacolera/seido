/* The display list processor and the VRAM serial port, see vdlp.h. */
#include "tdo.h"
#include "vdlp.h"
#include "hal.h"

#include <string.h>

/* The list: each entry has four words, then the optional words.
 *   0  DMA control: bits 0-8 how many lines the entry lasts, 9-14 how
 *      many optional words follow, 15 load the previous buffer address,
 *      16 load the current one, 18 the next entry is relative (to the
 *      end of these four words), 21 video DMA on, 23-25 the line length
 *      (320, 384, 512, 640, 1024)
 *   1  current frame buffer address, 2 previous one, 3 next entry
 * An optional word with bit 31 clear loads the colour tables: bits 29-30
 * pick the tables (0 all three, 1 blue, 2 green, 3 red), 24-28 the entry,
 * 16-23 red, 8-15 green, 0-7 blue. 0xC0000000 and up is a display control
 * word, 0xE0000000 and up the background colour (0xE0RRGGBB).
 *
 * The frame buffer keeps two lines together: each 32-bit word has the
 * pixel of an even line in the high half and the one below it in the low
 * half. From one line to the next the address moves 2 bytes, then back
 * and on by a whole line pair.
 *
 * Each field the processor starts at the address in Madam 0x580 and
 * takes the first entry at line FIRST_ENTRY_LINE. Lines from FIRST_LINE
 * on are shown. */
#define FIRST_ENTRY_LINE 5
#define FIRST_LINE 21

static const int line_widths[8] = { 320, 384, 512, 640, 1024, 320, 320, 320 };

static u32 vram32(const tdo_t *t, u32 addr)
{
    return be_read(t->vram + ((addr - 0x00200000u) & (TDO_VRAM_SIZE - 4)), 4);
}

static void take_entry(tdo_t *t)
{
    vdlp_t *v = &t->vdlp;
    u32 at = v->next;
    if (!at) {
        v->done = true;
        return;
    }
    u32 ctl = vram32(t, at);
    v->dmactl = ctl;
    if (ctl & 0x10000)
        v->cur_buf = vram32(t, at + 4);
    if (ctl & 0x8000)
        v->prev_buf = vram32(t, at + 8);
    u32 next = vram32(t, at + 12);
    if (ctl & 0x40000)
        next += at + 16;
    int words = (int)(ctl >> 9) & 0x3F;
    bool colors_only = false;
    for (int i = 0; i < words; i++) {
        u32 w = vram32(t, at + 16 + 4 * (u32)i);
        if (!(w & 0x80000000u)) {
            int sel = (int)(w >> 29) & 3, n = (int)(w >> 24) & 0x1F;
            if (sel == 0 || sel == 3) v->clut[0][n] = (u8)(w >> 16);
            if (sel == 0 || sel == 2) v->clut[1][n] = (u8)(w >> 8);
            if (sel == 0 || sel == 1) v->clut[2][n] = (u8)w;
        } else if ((w & 0xE0000000u) == 0xC0000000u) {
            if (!colors_only) {
                v->disp = w;
                colors_only = (w & 0x02) != 0;
            }
        } else if ((w & 0xE0000000u) == 0xE0000000u) {
            v->background = w & 0xFFFFFF;
        }
    }
    v->next = next;
    v->lines_left = (int)(ctl & 0x1FF);
    v->entries++;
}

static u32 pixel(const vdlp_t *v, u16 p)
{
    if (p == 0)
        return v->background;
    if ((p & 0x8000) && (v->disp & 0x02000000)) {
        /* the colour tables bypassed: 5 bits each, as they are */
        u32 r = (p >> 10) & 0x1F, g = (p >> 5) & 0x1F, b = p & 0x1F;
        return ((r << 19 | r << 14) & 0xFF0000) | ((g << 11 | g << 6) & 0xFF00) | ((b << 3 | b >> 2) & 0xFF);
    }
    return (u32)v->clut[0][(p >> 10) & 0x1F] << 16 | (u32)v->clut[1][(p >> 5) & 0x1F] << 8 |
           v->clut[2][p & 0x1F];
}

void vdlp_line(tdo_t *t, int line)
{
    vdlp_t *v = &t->vdlp;
    if (line == 0) {
        v->next = t->madam.regs[0x580 >> 2];
        v->done = false;
        v->lines_left = 0;
        v->width = 320;
    }
    if (line < FIRST_ENTRY_LINE)
        return;
    bool clut_dma = (t->madam.mctl & 0x2000) != 0;
    if (clut_dma && !v->done && (line == FIRST_ENTRY_LINE || v->lines_left <= 0)) {
        /* an entry of no lines only loads its settings, and the next one
         * is taken on the same line; a list that loops on such entries
         * stops after a few */
        for (int n = 0; n < 32 && !v->done; n++) {
            take_entry(t);
            if (v->lines_left > 0)
                break;
        }
    }

    int width = line_widths[(v->dmactl >> 23) & 7];
    int row = line - FIRST_LINE;
    if (row >= 0 && row < TDO_MAX_H / 2) {
        if (width > TDO_MAX_W)
            width = TDO_MAX_W;
        u32 *out = t->out + row * TDO_MAX_W;
        bool video = (t->madam.mctl & 0x4000) && (v->dmactl & 0x200000);
        if (!video) {
            for (int x = 0; x < width; x++)
                out[x] = 0;
        } else {
            u32 a = v->cur_buf;
            for (int x = 0; x < width; x++) {
                u32 w = vram32(t, (a & ~3u) + 4 * (u32)x);
                out[x] = pixel(v, (u16)((a & 2) ? w : w >> 16));
            }
        }
        if (row == 0)
            v->width = width;
    }

    /* to the next line: the low half of the pair, then the next pair */
    u32 a = v->cur_buf;
    v->cur_buf = a + ((a & 2) ? (u32)width * 4 - 2 : 2);
    if (v->lines_left > 0)
        v->lines_left--;
}

void vdlp_frame_end(tdo_t *t)
{
    t->out_w = t->vdlp.width > TDO_MAX_W ? TDO_MAX_W : t->vdlp.width;
    t->out_h = 240;
}

/* SPORT: VRAM is 512 pages of 2 KB, and each page has a serial register
 * behind it on the chip. With page * 4 added to the address:
 *   read  03200000   loads the page into the serial register
 *   write 03200000   copies the serial register into the page, the value
 *                    written being the mask of the bits that change
 *   write 03202000   (no page) sets the colour for flash writes
 *   write 03204000   fills the page with that colour, under the mask
 *                    written (flash write)
 * The VRAM test of the BIOS and the screen clears use them. */
#define SPORT_PAGE 2048

static int sport_page(u32 addr)
{
    return (int)((addr >> 2) & (TDO_VRAM_SIZE / SPORT_PAGE - 1));
}

u32 vdlp_sport_read(tdo_t *t, u32 addr)
{
    if (!(addr & 0x6000))
        memcpy(t->sport, t->vram + sport_page(addr) * SPORT_PAGE, SPORT_PAGE);
    else
        tdo_unmapped(t, "sport", addr, 0, false);
    return 0;
}

void vdlp_sport_write(tdo_t *t, u32 addr, u32 v)
{
    u8 *page = t->vram + sport_page(addr) * SPORT_PAGE;
    switch (addr & 0x6000) {
    case 0x0000:
        for (int i = 0; i < SPORT_PAGE; i += 4) {
            u32 d = be_read(page + i, 4), s = be_read(t->sport + i, 4);
            be_write(page + i, (d & ~v) | (s & v), 4);
        }
        return;
    case 0x2000:
        t->sport_color = v;
        return;
    case 0x4000:
        for (int i = 0; i < SPORT_PAGE; i += 4) {
            u32 d = be_read(page + i, 4);
            be_write(page + i, (d & ~v) | (t->sport_color & v), 4);
        }
        return;
    default:
        tdo_unmapped(t, "sport", addr, v, true);
        return;
    }
}
