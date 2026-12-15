#ifndef SEIDO_VDLP_H
#define SEIDO_VDLP_H

#include "types.h"

/* the state of the display list processor during a field */
typedef struct vdlp {
    u32 next;                 /* address of the next list entry */
    u32 cur_buf, prev_buf;    /* frame buffer addresses of the line */
    u32 dmactl;               /* control word of the entry in force */
    u32 disp;                 /* display control word */
    u32 background;           /* 0x00RRGGBB */
    u8  clut[3][32];          /* red, green, blue */
    int lines_left;           /* lines the entry still lasts */
    bool done;                /* the list ran out for this field */
    int width;                /* of the lines drawn this field */
    u64 entries;
} vdlp_t;

struct tdo;

/* The display list processor: every field it follows the display list
 * (VDL) Madam points it at, and turns the frame buffer in VRAM into the
 * picture, through the colour tables the list loads. The SPORT (the VRAM
 * serial port) is here too: it fills and copies whole pages of VRAM. */

void vdlp_line(struct tdo *t, int line);
void vdlp_frame_end(struct tdo *t);
void vdlp_sport_write(struct tdo *t, u32 addr, u32 v);
u32  vdlp_sport_read(struct tdo *t, u32 addr);

#endif
