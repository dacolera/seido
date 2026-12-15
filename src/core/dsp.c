/* The DSPP, see dsp.h. */
#include "tdo.h"
#include "hal.h"

#include <string.h>

#define SAMPLE_RATE 44100
/* the DSPP's down counter loses this much each sample (25 MHz / 44100) */
#define TICKS_PER_SAMPLE 568
/* a program that never sleeps is cut off here */
#define MAX_STEPS 4096
#define SLEEP_WORD 0x8380

void dsp_reset(dsp_t *d)
{
    memset(d, 0, sizeof *d);
    for (int i = 0; i < 1024; i++)
        d->code[i] = SLEEP_WORD;
    d->reload = TICKS_PER_SAMPLE;
    d->count = TICKS_PER_SAMPLE;
    d->noise = 0x2545F491u;
}

static u16 noise16(dsp_t *d)
{
    /* xorshift: the hardware has a noise generator, its sequence is not known */
    u32 x = d->noise;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    d->noise = x;
    return (u16)(x >> 8);
}

/* ---- memory moved by the DMA channels --------------------------------- */

static u16 mem16(tdo_t *t, u32 addr)
{
    u32 w = tdo_read(t, addr & ~3u, 4);
    return (u16)((addr & 2) ? w : w >> 16);
}

static void mem16_write(tdo_t *t, u32 addr, u16 v)
{
    tdo_write(t, addr, v >> 8, 1);
    tdo_write(t, addr + 1, v & 0xFF, 1);
}

/* the end of an input transfer: the channel's interrupt, and the next
 * transfer when one is set up and the channel still enabled */
static void in_done(tdo_t *t, int n)
{
    dsp_fifo_t *f = &t->dsp.in[n];
    f->pos = 0;
    clio_raise(t, 1u << (16 + n), 0);
    if (f->next_addr && (t->clio.dmareq & (1u << n))) {
        f->addr = f->next_addr;
        f->len = f->next_len;
    } else {
        f->addr = 0;
    }
}

static u16 fifo_pop(tdo_t *t, int n)
{
    dsp_fifo_t *f = &t->dsp.in[n];
    if (f->addr && f->pos >= f->len)
        in_done(t, n);
    if (!f->addr)
        return 0;
    u16 v = mem16(t, f->addr + f->pos);
    f->pos += 2;
    if (f->pos >= f->len)
        in_done(t, n);
    return v;
}

static void fifo_push(tdo_t *t, int n, u16 v)
{
    dsp_fifo_t *f = &t->dsp.out[n];
    if (!f->addr)
        return;
    if (f->pos < f->len) {
        mem16_write(t, f->addr + f->pos, v);
        f->pos += 2;
        return;
    }
    f->pos = 0;
    clio_raise(t, 1u << (12 + n), 0);
    if (f->next_addr && (t->clio.dmareq & (1u << (16 + n)))) {
        f->addr = f->next_addr;
        f->len = f->next_len;
    } else {
        f->addr = 0;
    }
}

/* ---- the DSPP's data memory -------------------------------------------- */

static u16 dread(tdo_t *t, u32 a)
{
    dsp_t *d = &t->dsp;
    a &= 0x3FF;
    if (a >= 0xF0 && a <= 0xFC) {
        int n = (int)a - 0xF0;
        if (d->fed[n]) {
            d->fed[n] = false;
            return d->data[0x70 + n];
        }
        return fifo_pop(t, n);
    }
    if (a >= 0x70 && a <= 0x7C) {
        int n = (int)a - 0x70;
        if (d->fed[n]) {
            d->fed[n] = false;
            return d->data[a];
        }
        return mem16(t, d->in[n].addr + d->in[n].pos);
    }
    if (a >= 0xD0 && a <= 0xDE) {
        int n = (int)a - 0xD0;
        if (n >= DSP_IN_FIFOS)
            return 0;
        return (d->fed[n] || d->in[n].addr) ? 2 : 0;
    }
    if (a >= 0xE0 && a <= 0xE3)
        return d->out[a - 0xE0].addr ? 1 : 0;
    switch (a) {
    case 0xEA: return noise16(d);
    case 0xEB: return d->audio_status;
    case 0xEC: return d->sema_status;
    case 0xED: return d->sema_data;
    case 0xEE: return d->pc;
    case 0xEF: return (u16)d->count;
    }
    if (a >= 0x100 && a < 0x300)
        return d->data[a];
    /* the rest of the low page and all of EO read as EI */
    return d->data[a & 0x7F];
}

static void dwrite(tdo_t *t, u32 a, u16 v)
{
    dsp_t *d = &t->dsp;
    a &= 0x3FF;
    switch (a) {
    case 0x3EB: d->audio_status = v; return;
    case 0x3EC: d->sema_status |= 0x01; return;          /* the DSPP acknowledges */
    case 0x3ED: d->sema_data = v; d->sema_status = 0x04; return;
    case 0x3EE: d->int_word = v; d->want_irq = true; return;
    case 0x3EF: d->reload = (s16)v; return;
    case 0x3F0: case 0x3F1: case 0x3F2: case 0x3F3:
        fifo_push(t, (int)a - 0x3F0, v);
        return;
    case 0x3FD: return;                                   /* flush the output FIFOs */
    }
    if (a < 0x100)
        return;                                           /* EI is the ARM's to write */
    d->data[a] = v;
}

/* ---- the program ------------------------------------------------------- */

/* Register r of the 16 the instructions name: a data address picked by
 * the register map, moved by the register base. */
static u32 reg_addr(const dsp_t *d, int r)
{
    int x = (r >> 2) & 1, y = (r >> 3) & 1, page;
    switch (d->rmap) {
    case 4:  page = y; break;
    case 5:  page = !y; break;
    case 6:  page = x & y; break;
    case 7:  page = x | y; break;
    default: page = x; break;
    }
    return ((u32)(r & 7) | (u32)page << 8 | (u32)y << 9) ^ d->rbase;
}

typedef struct {
    u32 y;                     /* the accumulator, 16.16 */
    bool z, n, c, v, exact;
    u16 ret;                   /* return address of a JSR */
} run_t;

/* the operand that follows a MOVE: its value */
static u16 single_operand(tdo_t *t)
{
    dsp_t *d = &t->dsp;
    u16 w = d->code[d->pc++ & 0x3FF];
    switch (w >> 13) {
    case 4: {
        u16 v = dread(t, w & 0x3FF);
        return (w & 0x400) ? dread(t, v) : v;
    }
    case 5: {
        u16 v = dread(t, reg_addr(d, w & 0xF));
        return (w & 0x10) ? dread(t, v) : v;
    }
    case 6: case 7: {
        s32 imm = (s32)((u32)(w & 0x1FFF) << 19) >> 19;
        return (u16)(imm << ((w & 0x2000) ? 3 : 0));
    }
    default: {                 /* three registers: the first one named */
        u16 v = dread(t, reg_addr(d, (w >> 10) & 0xF));
        return (w & 0x4000) ? dread(t, v) : v;
    }
    }
}

/* operand request bits of an arithmetic instruction */
#define RQ_SHIFT 0x01
#define RQ_ALU2  0x02
#define RQ_ALU1  0x04
#define RQ_MULT2 0x08
#define RQ_MULT1 0x10

static u8 requests(u16 op)
{
    u8 rq = 0;
    int muxa = (op >> 10) & 3, muxb = (op >> 8) & 3;
    bool m2 = (op >> 12) & 1;
    if ((op & 0xF) == 8)
        rq |= RQ_SHIFT;
    for (int i = 0; i < 2; i++) {
        int mux = i ? muxb : muxa;
        if (mux == 1) rq |= RQ_ALU1;
        if (mux == 2) rq |= RQ_ALU2;
        if (mux == 3) rq |= RQ_MULT1 | (m2 ? RQ_MULT2 : 0);
    }
    return rq;
}

/* Reads the operand words of an arithmetic instruction into the latches
 * it asks for (multiplier, ALU inputs, shift). An operand beyond those is
 * where the result goes, unless an operand was marked for write-back.
 * Returns the write-back address, 0 for none. */
static u32 load_operands(tdo_t *t, u16 op)
{
    dsp_t *d = &t->dsp;
    u8 rq = requests(op);
    int want = (op >> 13) & 3;
    if (want == 0) {
        if (!rq)
            return 0;
        want = 4;
    }
    u16 vals[8];
    int n = 0;
    u32 last = 0, marked = 0;
    while (n < want) {
        u16 w = d->code[d->pc++ & 0x3FF];
        int type = w >> 13;
        if (type < 4) {
            /* three registers, the third named first */
            static const int shift[3] = { 10, 5, 0 };
            static const u16 ind[3] = { 0x4000, 0x200, 0x10 };
            for (int i = 0; i < 3; i++) {
                last = reg_addr(d, (w >> shift[i]) & 0xF);
                u16 v = dread(t, last);
                vals[n++] = (w & ind[i]) ? dread(t, v) : v;
            }
        } else if (type == 4) {
            last = w & 0x3FF;
            u16 v = dread(t, last);
            vals[n++] = (w & 0x400) ? dread(t, v) : v;
            if (w & 0x800)
                marked = last;
        } else if (type == 5) {
            if (w & 0x400) {           /* two registers: the second first */
                last = reg_addr(d, (w >> 5) & 0xF);
                if (w & 0x200)
                    last = dread(t, last);
                vals[n++] = dread(t, last);
                if (w & 0x1000)
                    marked = last;
            }
            last = reg_addr(d, w & 0xF);
            if (w & 0x10)
                last = dread(t, last);
            vals[n++] = dread(t, last);
            if (w & 0x800)
                marked = last;
        } else {
            s32 imm = (s32)((u32)(w & 0x1FFF) << 19) >> 19;
            u16 v = (u16)(imm << ((w & 0x2000) ? 3 : 0));
            vals[n++] = v;
            last = v;              /* an immediate past the inputs is an address */
        }
    }
    rq &= (u8)~d->op_mask;
    int used = 0;
    if (rq & RQ_MULT1) d->mult1 = (s16)vals[used++];
    if (rq & RQ_MULT2) d->mult2 = (s16)vals[used++];
    if (rq & RQ_ALU1)  d->alu1 = (s16)vals[used++];
    if (rq & RQ_ALU2)  d->alu2 = (s16)vals[used++];
    if (rq & RQ_SHIFT) d->shift = (s16)vals[used++];
    if (n != used && !marked)
        return last;
    return marked;
}

static bool add_carry(u32 a, u32 b, u32 y)
{
    return ((a & b) | (a & ~y) | (b & ~y)) >> 31;
}

static bool sub_carry(u32 a, u32 b, u32 y)
{
    return ((a & ~b) | (a & ~y) | (~b & ~y)) >> 31;
}

static bool add_over(u32 a, u32 b, u32 y)
{
    return ((a & b & ~y) | (~a & ~b & y)) >> 31;
}

static bool sub_over(u32 a, u32 b, u32 y)
{
    return ((a & ~b & ~y) | (~a & b & y)) >> 31;
}

static void arithmetic(tdo_t *t, run_t *r, u16 op)
{
    dsp_t *d = &t->dsp;
    int alu = (op >> 4) & 0xF, muxa = (op >> 10) & 3, muxb = (op >> 8) & 3;
    bool m2 = (op >> 12) & 1;
    d->shift = (op & 0xF) | ((alu & 8) << 1);
    u32 wb = load_operands(t, op);
    /* ALU ops 3 and 5 add or subtract the carry */
    bool with_carry = alu == 3 || alu == 5;

    u32 a = 0, b = 0;
    switch (muxa) {
    case 0: a = r->y; break;
    case 1: a = (u32)(s32)d->alu1 << 16; break;
    case 2: a = (u32)(s32)d->alu2 << 16; break;
    case 3:
        if (m2)
            a = (u32)((s32)d->mult1 * (s32)d->mult2 * 2);
        else if (with_carry)
            a = r->c ? (u32)(s32)d->mult1 << 16 : 0;
        else
            a = (u32)((s32)d->mult1 * (((s32)r->y >> 15) & ~1));
        break;
    }
    if (with_carry) {
        b = (u32)r->c << 16;
    } else {
        switch (muxb) {
        case 0: b = r->y; break;
        case 1: b = (u32)(s32)d->alu1 << 16; break;
        case 2: b = (u32)(s32)d->alu2 << 16; break;
        case 3:
            if (m2)
                b = (u32)((s32)d->mult1 * (s32)d->mult2 * 2);
            else
                b = (u32)((s32)d->mult1 * ((s32)r->y >> 15)) & ~1u;
            break;
        }
    }

    u32 y = 0;
    r->c = r->v = false;
    switch (alu) {
    case 0: y = a; break;
    case 1: y = 0 - b; r->c = sub_carry(0, b, y); r->v = sub_over(0, b, y); break;
    case 2: case 3: y = a + b; r->c = add_carry(a, b, y); r->v = add_over(a, b, y); break;
    case 4: case 5: y = a - b; r->c = sub_carry(a, b, y); r->v = sub_over(a, b, y); break;
    case 6: y = a + 0x1000; r->c = add_carry(a, 0x1000, y); r->v = add_over(a, 0x1000, y); break;
    case 7: y = a - 0x1000; r->c = sub_carry(a, 0x1000, y); r->v = sub_over(a, 0x1000, y); break;
    case 8: y = a; break;
    case 9: y = ~a; break;
    case 10: y = a & b; break;
    case 11: y = ~(a & b); break;
    case 12: y = a | b; break;
    case 13: y = ~(a | b); break;
    case 14: y = a ^ b; break;
    case 15: y = ~(a ^ b); break;
    }
    r->z = (y & 0xFFFF0000u) == 0;
    r->n = y >> 31;
    r->exact = (y & 0xF000) == 0;

    /* the barrel shifter: codes 1-6 shift left (by 1, 2, 3, 4, 5, 8),
     * 9-15 right by 16, 8, 5, 4, 3, 2, 1 (arithmetic; 25-31 logical),
     * 7 clips an overflow, 8 shifts left through the carry */
    static const u8 left[7] = { 0, 1, 2, 3, 4, 5, 8 };
    static const u8 right[7] = { 16, 8, 5, 4, 3, 2, 1 };
    s32 s = d->shift;
    if ((s >= 1 && s <= 6) || (s >= 17 && s <= 22)) {
        y <<= left[s & 0xF];
    } else if (s >= 9 && s <= 15) {
        y = (u32)((s32)y >> right[s - 9]);
    } else if (s >= 25 && s <= 31) {
        y >>= right[s - 25];
    } else if (s == 7 || s == 23) {
        if (r->v)
            y = r->n ? 0x7FFFF000u : 0x80000000u;
    } else if (s == 8 || s == 24) {
        r->c = y >> 31;
        y = ((y << 1) & 0xFFFE0000u) | (r->c ? 0x10000u : 0) | (y & 0xF000);
    }
    r->y = y;
    if (wb)
        dwrite(t, wb, (u16)((s32)y >> 16));
}

/* Conditional branch: bits 13-14 the mode, 12 picks the flags (0: N and
 * V, 1: C and Z), 10-11 which of the two count. Mode 1 branches when the
 * flags counted are set, mode 2 when they are clear (with none counted,
 * mode 1 tests the result for zero, exactly or not); mode 3 compares:
 * signed less (or equal), unsigned higher, or the low bits exact. */
static bool condition(const run_t *r, u16 op)
{
    int mode = (op >> 13) & 3;
    bool sel = (op >> 12) & 1, m1 = (op >> 11) & 1, m0 = (op >> 10) & 1;
    if (mode == 1 || mode == 2) {
        if (!m0 && !m1) {
            if (mode != 1)
                return false;
            bool zero = r->z && r->exact;
            return sel ? !zero : zero;
        }
        bool f0 = sel ? r->c : r->n, f1 = sel ? r->z : r->v;
        if (mode == 2) {
            f0 = !f0;
            f1 = !f1;
        }
        return (!m1 || f0) && (!m0 || f1);
    }
    if (!sel)
        return (((r->n != r->v) || (r->z && m0)) != m1);
    if (!m1)
        return (r->c && !r->z) != m0;
    return r->exact != m0;
}

static void control(tdo_t *t, run_t *r, u16 op, bool *sleep)
{
    dsp_t *d = &t->dsp;
    int cls = (op >> 7) & 0xFF;
    u16 target = op & 0x3FF;
    if (cls >= 64) {
        if (condition(r, op))
            d->pc = target;
        return;
    }
    if (cls >= 48) {                       /* MOVE to an address */
        u16 v = single_operand(t);
        u32 a = target;
        if (op & 0x400)
            a = dread(t, a);
        dwrite(t, a, v);
        return;
    }
    if (cls >= 32) {                       /* MOVE to a register */
        u16 v = single_operand(t);
        u32 a = reg_addr(d, op & 0xF);
        if (op & 0x10)
            a = dread(t, a);
        dwrite(t, a, v);
        return;
    }
    if (cls >= 16 && cls < 24) {           /* JSR */
        r->ret = d->pc;
        d->pc = target;
        return;
    }
    if (cls >= 8) {                        /* JUMP */
        d->pc = target;
        return;
    }
    switch (cls) {
    case 1: d->pc = (u16)((r->y >> 16) & 0x3FF); break;
    case 2: d->rbase = (u16)((op & 0x3F) << 2); break;
    case 3: d->rmap = op & 7; break;
    case 4: d->pc = r->ret; break;
    case 5: d->op_mask = op & 0x1F; break;
    case 7: *sleep = true; break;
    default: break;                        /* NOP */
    }
}

/* one sample: the program from the top until SLEEP */
static void run(tdo_t *t)
{
    dsp_t *d = &t->dsp;
    d->pc = 0;
    d->rbase = 0;
    d->rmap = 0;
    d->op_mask = 0;
    d->count = d->reload;
    run_t r = { 0 };
    bool sleep = false;
    for (int steps = 0; !sleep && steps < MAX_STEPS; steps++) {
        u16 op = d->code[d->pc++ & 0x3FF];
        if (op & 0x8000)
            control(t, &r, op, &sleep);
        else
            arithmetic(t, &r, op);
    }
    d->runs++;
    if (d->want_irq) {
        d->want_irq = false;
        clio_raise(t, CLIO_INT_DSPP, 0);
    }
    d->count = (s16)(d->count - TICKS_PER_SAMPLE);
    if (d->count <= 0)
        d->count = (s16)(d->count + d->reload);
}

void dsp_line(tdo_t *t)
{
    dsp_t *d = &t->dsp;
    /* 44100 samples a second against the line rate of the CPU clock */
    d->sample_acc += SAMPLE_RATE * TDO_LINE_CYCLES;
    while (d->sample_acc >= TDO_CPU_HZ) {
        d->sample_acc -= TDO_CPU_HZ;
        if (d->running)
            run(t);
        d->samples++;
        if (t->audio_len < (int)(sizeof t->audio / sizeof t->audio[0]) / 2) {
            t->audio[2 * t->audio_len] = (s16)d->data[0x3FE];
            t->audio[2 * t->audio_len + 1] = (s16)d->data[0x3FF];
            t->audio_len++;
        }
    }
}

/* ---- the ARM's side ---------------------------------------------------- */

static void ei_write(dsp_t *d, u32 a, u16 v)
{
    if (a >= 0x70 && a <= 0x7C) {
        d->fed[a - 0x70] = true;
        d->data[a] = v;
    } else if (!(a & 0x80)) {
        d->data[a & 0x7F] = v;
    }
}

static u16 eo_read(dsp_t *d, u32 a)
{
    a &= 0x3FF;
    switch (a) {
    case 0x3EB: return d->audio_status;
    case 0x3EC: return d->sema_status;
    case 0x3ED: return d->sema_data;
    case 0x3EE: return d->int_word;
    case 0x3EF: return (u16)d->reload;
    }
    return d->data[a];
}

u32 dsp_clio_read(tdo_t *t, u32 off)
{
    dsp_t *d = &t->dsp;
    if (off >= 0x3800 && off < 0x3C00) {
        u32 a = (((off - 0x3800) >> 1) & 0xFF) + 0x300;
        return (u32)eo_read(d, a) << 16 | eo_read(d, a + 1);
    }
    if (off >= 0x3C00 && off < 0x4000)
        return eo_read(d, (((off - 0x3C00) >> 2) & 0xFF) + 0x300);
    switch (off) {
    case 0x17D0: return (u32)d->sema_status << 16 | d->sema_data;
    case 0x17F0: return (u32)noise16(d) << 16 | noise16(d);
    case 0x17F4: return d->pc;
    case 0x17FC: return d->running;
    }
    tdo_unmapped(t, "dsp", 0x03400000 + off, 0, false);
    return 0;
}

void dsp_clio_write(tdo_t *t, u32 off, u32 v)
{
    dsp_t *d = &t->dsp;
    if (off >= 0x1800 && off < 0x2000) {
        /* two instructions a word */
        u32 a = ((off & ~0x400u) - 0x1800) >> 1;
        d->code[a & 0x3FF] = (u16)(v >> 16);
        d->code[(a + 1) & 0x3FF] = (u16)v;
        return;
    }
    if (off >= 0x2000 && off < 0x3000) {
        d->code[(((off & ~0x800u) - 0x2000) >> 2) & 0x3FF] = (u16)v;
        return;
    }
    if (off >= 0x3000 && off < 0x3400) {
        u32 a = ((off - 0x3000) >> 1) & 0xFF;
        ei_write(d, a, (u16)(v >> 16));
        ei_write(d, a + 1, (u16)v);
        return;
    }
    if (off >= 0x3400 && off < 0x3800) {
        ei_write(d, ((off - 0x3400) >> 2) & 0xFF, (u16)v);
        return;
    }
    switch (off) {
    case 0x17D0:                       /* the ARM writes the semaphore */
        d->sema_data = (u16)v;
        d->sema_status = 0x08;
        return;
    case 0x17E8:                       /* reset */
        d->pc = 0;
        d->rbase = 0;
        d->rmap = 0;
        d->op_mask = 0;
        d->count = d->reload;
        return;
    case 0x17FC:                       /* go (nonzero) or stop */
        if (t->verbose && d->running != (v != 0))
            hal_log("dsp: %s", v ? "running" : "stopped");
        d->running = v != 0;
        return;
    }
    tdo_unmapped(t, "dsp", 0x03400000 + off, v, true);
}

static dsp_fifo_t *fifo_of(tdo_t *t, u32 off, bool *in)
{
    int n = (int)(off >> 4) & 0xF;
    if (off >= 0x400 && off < 0x4D0) {
        *in = true;
        return &t->dsp.in[n];
    }
    if (off >= 0x500 && off < 0x540) {
        *in = false;
        return &t->dsp.out[n & 3];
    }
    return NULL;
}

u32 dsp_fifo_read(tdo_t *t, u32 off)
{
    bool in;
    dsp_fifo_t *f = fifo_of(t, off, &in);
    if (!f)
        return 0;
    switch (off & 0xC) {
    case 0x0: return f->addr + f->pos;
    case 0x4: return f->len - f->pos;
    case 0x8: return f->next_addr;
    default:  return f->next_len;
    }
}

void dsp_fifo_write(tdo_t *t, u32 off, u32 v)
{
    bool in;
    dsp_fifo_t *f = fifo_of(t, off, &in);
    if (!f)
        return;
    /* lengths are written as bytes - 4 */
    u32 len = (v || !in) ? v + 4 : 0;
    switch (off & 0xC) {
    case 0x0:
        f->addr = v;
        if (in) {
            f->pos = 0;
            f->next_addr = 0;
        }
        break;
    case 0x4:
        f->len = len;
        if (in)
            f->next_len = 0;
        break;
    case 0x8: f->next_addr = v; break;
    default:  f->next_len = len; break;
    }
}

void dsp_fifo_init(tdo_t *t, u32 v)
{
    t->clio.dmareq &= ~v;
    for (int i = 0; i < DSP_IN_FIFOS; i++)
        if (v & (1u << i))
            memset(&t->dsp.in[i], 0, sizeof t->dsp.in[i]);
    for (int i = 0; i < DSP_OUT_FIFOS; i++)
        if (v & (1u << (16 + i)))
            memset(&t->dsp.out[i], 0, sizeof t->dsp.out[i]);
}
