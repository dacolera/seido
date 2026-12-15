#ifndef SEIDO_MADAM_H
#define SEIDO_MADAM_H

#include "types.h"

/* Madam: the memory controller. It decodes the memory map, runs the DMA
 * channels (to and from the DSP, the expansion bus and the player bus),
 * the CEL engine that draws into VRAM, the matrix engine, and feeds the
 * display list processor (VDLP) that turns the frame buffer into a
 * picture. */

typedef struct madam {
    u32 msysbits, mctl, sltime;
    u32 regs[0x800];              /* the 8 KB of registers, as written */

    /* the display list the VDLP reads at the start of every field */
    u64 vdl_writes;

    /* CEL engine */
    u32 spr_status;
    u64 cel_lists, cels;

    /* matrix engine */
    u32 math_status;

    /* the debug console the kernel prints to, a line at a time */
    char print[160];
    int print_len;

    u64 pbus_transfers;
    u64 accesses_unknown;
} madam_t;

struct tdo;

void madam_reset(madam_t *m);
u32  madam_read(struct tdo *t, u32 off);
void madam_write(struct tdo *t, u32 off, u32 v);

/* once a field: the player bus transfer */
void madam_field(struct tdo *t);

#endif
