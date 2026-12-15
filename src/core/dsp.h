#ifndef SEIDO_DSP_H
#define SEIDO_DSP_H

#include "types.h"

/* The DSPP inside Clio: the sound processor. It runs its program from the
 * top once per sample, 44100 times a second, until a SLEEP; what it leaves
 * in the two DAC words is the sample played.
 *
 * Code memory (N): 1024 words of 16 bits, written by the ARM only.
 * Data memory (I), 1024 words of 16 bits as the DSPP addresses it:
 *   0x000-0x07F  EI, words the ARM writes (0x70-0x7C stand in for the
 *                input FIFOs when the ARM feeds them by hand)
 *   0x0D0-0x0DE  input FIFO status, 0x0E0-0x0E3 output FIFO status
 *   0x0EA noise, 0x0EB audio out status, 0x0EC/0x0ED semaphore, 0x0EE
 *                PC, 0x0EF down counter
 *   0x0F0-0x0FC  input FIFOs (a word from the DMA channel each read)
 *   0x100-0x2FF  the DSPP's own memory
 *   0x300-0x3FF  EO, words the ARM reads; 0x3EB-0x3EF control, 0x3F0-0x3F3
 *                output FIFOs, 0x3FE/0x3FF the DAC (left, right)
 *
 * The 13 input FIFOs are DMA channels from memory (Madam 0x400 + 16n:
 * address, length - 4, next address, next length - 4), the 4 output
 * FIFOs channels to memory (Madam 0x500 + 16n). */

#define DSP_IN_FIFOS  13
#define DSP_OUT_FIFOS 4

typedef struct dsp_fifo {
    u32 addr, len, pos;      /* the transfer in progress; pos in bytes */
    u32 next_addr, next_len; /* the one that follows it */
} dsp_fifo_t;

typedef struct dsp {
    u16 code[1024];
    u16 data[1024];
    bool fed[DSP_IN_FIFOS];  /* the ARM wrote the FIFO's word in EI */

    bool running;
    u16  pc;
    /* per run: register base, register map, operand mask */
    u16  rbase;
    u8   rmap;
    u8   op_mask;            /* the operand requests masked off */
    /* the operand latches keep their values from one instruction to the next */
    s16  mult1, mult2, alu1, alu2;
    s32  shift;

    u16 sema_status, sema_data;
    u16 audio_status;
    u16 int_word;
    s16 count, reload;
    bool want_irq;
    u32 noise;

    dsp_fifo_t in[DSP_IN_FIFOS], out[DSP_OUT_FIFOS];

    u32 sample_acc;          /* paces the samples against the video lines */
    u64 samples, runs;
} dsp_t;

struct tdo;

void dsp_reset(dsp_t *d);
/* the ARM's side, Clio 0x17D0 to 0x3FFF */
u32  dsp_clio_read(struct tdo *t, u32 off);
void dsp_clio_write(struct tdo *t, u32 off, u32 v);
/* the DMA registers in Madam, 0x400 to 0x53F */
u32  dsp_fifo_read(struct tdo *t, u32 off);
void dsp_fifo_write(struct tdo *t, u32 off, u32 v);
/* Clio 0x300: stop and clear the channels given */
void dsp_fifo_init(struct tdo *t, u32 v);
/* once a video line: the samples due, into t->audio */
void dsp_line(struct tdo *t);

#endif
