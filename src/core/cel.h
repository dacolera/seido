#ifndef SEIDO_CEL_H
#define SEIDO_CEL_H

#include "types.h"

/* The CEL engine in Madam: it walks a list of cel control blocks (CCBs)
 * and draws each cel, a rectangle of source pixels mapped onto the frame
 * buffer through a corner point and three vectors: HD across a row (with
 * HDD added from row to row, for perspective) and VD from one row to the
 * next. Every pixel goes through the pixel processor, which can blend it
 * with what the frame buffer has. */

typedef struct cel {
    /* what the CCBs load; each stays until a CCB loads it again */
    s32 hdx, hdy, hddx, hddy;    /* 12.20 */
    s32 vdx, vdy;                /* 16.16 */
    u32 pixc, pre0, pre1;
    u16 plut[32];

    bool running, paused;
    u64 busy_until;              /* CPU cycle the engine reads as done */

    u64 lists, cels, pixels;
} cel_t;

struct tdo;

void cel_reset(cel_t *c);
/* Madam registers 0x100 to 0x10C: start, stop, continue, pause */
void cel_control(struct tdo *t, u32 off);
/* the SPRON and SPRPAU bits of StatBits (0x028) */
u32  cel_status(struct tdo *t);

#endif
