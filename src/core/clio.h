#ifndef SEIDO_CLIO_H
#define SEIDO_CLIO_H

#include "types.h"

/* Clio: the interrupt controller (two words of sources, all of them on the
 * ARM's FIQ line), sixteen 16 bit timers that count in pairs, the video
 * line counter and its two line interrupts, the expansion bus (XBUS) the
 * CD drive hangs on, and the DSP that makes the sound. */

#define CLIO_TIMERS 16

/* first word of interrupt sources (0x40 to 0x4C); bits 12 to 28 are the
 * DMA channels between memory and the DSP */
#define CLIO_INT_VINT0    (1u << 0)
#define CLIO_INT_VINT1    (1u << 1)
#define CLIO_INT_EXINT    (1u << 2) /* the expansion bus */
#define CLIO_INT_TIMER15  (1u << 3)
#define CLIO_INT_TIMER13  (1u << 4)
#define CLIO_INT_TIMER11  (1u << 5)
#define CLIO_INT_TIMER9   (1u << 6)
#define CLIO_INT_TIMER7   (1u << 7)
#define CLIO_INT_TIMER5   (1u << 8)
#define CLIO_INT_TIMER3   (1u << 9)
#define CLIO_INT_TIMER1   (1u << 10)
#define CLIO_INT_DSPP     (1u << 11)
#define CLIO_INT_DEXINT   (1u << 29) /* expansion bus DMA done */
#define CLIO_INT_SOFTWARE (1u << 30)
#define CLIO_INT_SECOND   (1u << 31) /* something pending in the second word */

/* second word (0x60 to 0x6C) */
#define CLIO_INT1_PLAYER  (1u << 0)  /* player bus DMA done */
#define CLIO_INT1_DIPIR   (1u << 1)  /* a disc went in or out */

typedef struct clio {
    u32 irq0, mask0, irq1, mask1;
    u32 vint0, vint1;             /* lines the two video interrupts come at */
    u32 mode;                     /* 0x50 / 0x54 */
    u32 csysbits, cstatbits;
    u32 hdelay, adbio, adbctl;
    u32 seed;

    u16 timer_count[CLIO_TIMERS], timer_backup[CLIO_TIMERS];
    u64 timer_ctl;                /* four bits a timer: 0x200 to 0x20C */
    u32 slack;                    /* prescaler reload, 0x220 */
    s32 slack_left;

    u32 expctl, dmareq;           /* 0x400 expansion bus control, 0x304 DMA enables */
    u32 xbus_unit;                /* the unit selected, with 0x80 for external */
    u32 dipir[2];                 /* 0x410, 0x414: the units that reported a disc change */
    u32 regs[0x400];              /* everything else in the first 4 KB, as written */


    /* DSP: its program, data and the words the ARM exchanges with it */
    u16 dsp_n[0x400];             /* program memory */
    u16 dsp_ei[0x100];            /* inputs the ARM writes */
    u16 dsp_eo[0x100];            /* outputs the ARM reads */
    u32 dsp_ctl;
    bool dsp_running;

    u64 accesses_unknown;
} clio_t;

struct tdo;

void clio_reset(clio_t *c);
u32  clio_read(struct tdo *t, u32 off);
void clio_write(struct tdo *t, u32 off, u32 v);
/* The video line moved on (called at the start of every line). */
void clio_line(struct tdo *t, int line, int field);
/* cycles of the ARM went by: the timers count */
void clio_tick(struct tdo *t, int cycles);
/* raises or drops the FIQ line after a change */
void clio_update_irq(struct tdo *t);
void clio_raise(struct tdo *t, u32 bits0, u32 bits1);

void clio_soft_reset(struct tdo *t, bool clear_dipir);

#endif
