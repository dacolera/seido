/* Clio, see clio.h. */
#include "tdo.h"
#include "hal.h"

#include <string.h>

void clio_reset(clio_t *c)
{
    memset(c, 0, sizeof *c);
    c->cstatbits = 0x01;        /* reset by power on */
    c->vint0 = 0xFFFFFFFF;
    c->vint1 = 0xFFFFFFFF;
    c->seed = 0x12345678;
    for (int i = 0; i < CLIO_TIMERS; i++)
        c->timer_count[i] = c->timer_backup[i] = 0xFFFF;
}

void clio_update_irq(tdo_t *t)
{
    clio_t *c = &t->clio;
    if (c->irq1 & c->mask1)
        c->irq0 |= CLIO_INT_SECOND;
    else
        c->irq0 &= ~CLIO_INT_SECOND;
    /* the enable of the second word's summary (bit 31) is always on: no
     * code sets it, and the system's dispatcher reads it back as set */
    arm_set_fiq(&t->cpu, (c->irq0 & (c->mask0 | CLIO_INT_SECOND)) != 0);
}

void clio_raise(tdo_t *t, u32 bits0, u32 bits1)
{
    t->clio.irq0 |= bits0;
    t->clio.irq1 |= bits1;
    clio_update_irq(t);
}

void clio_line(tdo_t *t, int line, int field)
{
    clio_t *c = &t->clio;
    (void)field;
    if ((u32)line == (c->vint0 & 0x7FF))
        clio_raise(t, CLIO_INT_VINT0, 0);
    if ((u32)line == (c->vint1 & 0x7FF))
        clio_raise(t, CLIO_INT_VINT1, 0);
}

/* The timers count down at the rate the prescaler (slack) gives; the
 * odd ones interrupt when they pass zero. In pairs, the odd one may be
 * clocked by its even neighbour passing zero (cascade). */
static const u32 timer_irq[CLIO_TIMERS] = {
    0, CLIO_INT_TIMER1, 0, CLIO_INT_TIMER3, 0, CLIO_INT_TIMER5, 0, CLIO_INT_TIMER7,
    0, CLIO_INT_TIMER9, 0, CLIO_INT_TIMER11, 0, CLIO_INT_TIMER13, 0, CLIO_INT_TIMER15,
};

static void timers_tick(tdo_t *t)
{
    clio_t *c = &t->clio;
    bool carry = false;
    for (int i = 0; i < CLIO_TIMERS; i++) {
        unsigned ctl = (unsigned)(c->timer_ctl >> (i * 4)) & 15;
        bool decrement = ctl & 1, reload = ctl & 2, cascade = ctl & 4;
        bool clocked = decrement && (!cascade || carry);
        carry = false;
        if (!clocked)
            continue;
        if (c->timer_count[i] == 0) {
            carry = true;
            if (timer_irq[i])
                clio_raise(t, timer_irq[i], 0);
            if (reload)
                c->timer_count[i] = c->timer_backup[i];
            else
                c->timer_ctl &= ~((u64)1 << (i * 4));
        } else {
            c->timer_count[i]--;
        }
    }
}

void clio_tick(tdo_t *t, int cycles)
{
    clio_t *c = &t->clio;
    if (!c->timer_ctl)
        return;
    c->slack_left -= cycles;
    while (c->slack_left <= 0) {
        /* the prescaler: one tick every (slack + 64) cycles, at least 64 */
        c->slack_left += (s32)((c->slack & 0x3FF) + 64);
        timers_tick(t);
    }
}

/* The expansion bus, 0x500 to 0x5FF: Sel picks a unit (0x80 marks the
 * external ones); Poll, CmdStat and Data reach the unit picked. The CD
 * drive is unit 0. Unit 15 external is the bus itself (new devices,
 * overflow), with nothing to report. Any other unit is not there, and
 * the access does not complete: the ARM takes a data abort, which is how
 * the kernel learns what is on the bus. */
static bool xbus_cd(const clio_t *c)
{
    return c->xbus_unit == 0;
}

/* The DIPIR latches: a unit that reports media access while the host
 * talks to it is written in the first free latch with 0x8000; the first
 * latch raises the DIPIR interrupt. While a latch holds a unit as
 * current, the unit's command and data FIFOs refuse access, so nothing
 * but the boot code in ROM talks to a disc that has not been checked. */
#define DIPIR_CURRENT 0x8000
#define DIPIR_BEFORE_RESET 0x4000

static void media_access(tdo_t *t)
{
    clio_t *c = &t->clio;
    u32 latch = DIPIR_CURRENT | (c->xbus_unit & 0xFF);
    for (int i = 0; i < 2; i++)
        if ((c->dipir[i] & DIPIR_CURRENT) && (c->dipir[i] & 0xFF) == (latch & 0xFF))
            return;
    if (!(c->dipir[0] & DIPIR_CURRENT)) {
        c->dipir[0] = latch;
        if (t->verbose)
            hal_log("clio: DIPIR for unit %02X", (unsigned)(latch & 0xFF));
        clio_raise(t, 0, CLIO_INT1_DIPIR);
    } else if (!(c->dipir[1] & DIPIR_CURRENT)) {
        c->dipir[1] = latch;
    }
}

static bool dipir_locked(const clio_t *c)
{
    for (int i = 0; i < 2; i++)
        if ((c->dipir[i] & DIPIR_CURRENT) && (c->dipir[i] & 0xFF) == (c->xbus_unit & 0xFF))
            return true;
    return false;
}

static bool xbus_absent(tdo_t *t, u32 off)
{
    clio_t *c = &t->clio;
    bool there = xbus_cd(c) || c->xbus_unit == 0x8F;
    if (there && !(off >= 0x580 && dipir_locked(c)))
        return false;
    t->cpu.data_abort = true;
    return true;
}

static u32 xbus_read(tdo_t *t, u32 off)
{
    clio_t *c = &t->clio;
    if (off < 0x540)
        return c->xbus_unit;
    if (xbus_absent(t, off))
        return 0;
    if (!xbus_cd(c))
        return 0;                           /* unit 15: nothing new */
    if (off < 0x580)
        return cdrom_poll(t);
    if (off < 0x5C0)
        return cdrom_status_byte(t);
    return cdrom_data_byte(t);
}

static void xbus_write(tdo_t *t, u32 off, u32 v)
{
    clio_t *c = &t->clio;
    if (off < 0x540) {
        c->xbus_unit = v & 0x8F;
        return;
    }
    if (xbus_absent(t, off) || !xbus_cd(c))
        return;
    /* the drive shows media access while the host writes to it */
    if (off < 0x5C0 && t->cd.media_access)
        media_access(t);
    if (off < 0x580)
        cdrom_set_poll(t, (u8)v);
    else if (off < 0x5C0)
        cdrom_command(t, (u8)v);
}

u32 clio_read(tdo_t *t, u32 off)
{
    clio_t *c = &t->clio;
    if (off >= 0x500 && off < 0x600)
        return xbus_read(t, off);
    if (off >= 0x17D0 && off < 0x4000)
        return dsp_clio_read(t, off);
    if (off >= 0x100 && off < 0x180) {
        int i = (int)((off - 0x100) >> 3);
        return (off & 4) ? c->timer_backup[i] : c->timer_count[i];
    }
    switch (off) {
    case 0x000: return 0x02020000;           /* revision */
    case 0x004: return c->csysbits;
    case 0x008: return c->vint0;
    case 0x00C: return c->vint1;
    case 0x028: return c->cstatbits;
    case 0x410: return c->dipir[0];
    case 0x414: return c->dipir[1];
    case 0x02C: return 0;                    /* watchdog */
    case 0x030: return (u32)t->line;         /* horizontal count */
    case 0x034: /* the line and the field */
        return (u32)t->line | ((u32)(t->frame & 1) << 11);
    case 0x038: return c->seed;
    case 0x03C:                              /* random numbers */
        c->seed = c->seed * 1103515245u + 12345u;
        return c->seed >> 1;
    case 0x040: case 0x044: return c->irq0;
    case 0x048: case 0x04C: return c->mask0 | CLIO_INT_SECOND;
    case 0x050: case 0x054: return c->mode;
    case 0x060: case 0x064: return c->irq1;
    case 0x068: case 0x06C: return c->mask1;
    case 0x080: return c->hdelay;
    case 0x084: return c->adbio;
    case 0x088: return c->adbctl;
    case 0x200: case 0x204: return (u32)c->timer_ctl;
    case 0x208: case 0x20C: return (u32)(c->timer_ctl >> 32);
    case 0x220: return c->slack;
    /* bit 7: the CPU has the bus (the DMA is not using it) */
    case 0x400: case 0x404: return c->expctl | 0x80;
    case 0x304: case 0x308: return c->dmareq;
    default: break;
    }
    if (off < sizeof c->regs) {
        tdo_unmapped(t, "clio", 0x03400000 + off, 0, false);
        return c->regs[off >> 2];
    }
    tdo_unmapped(t, "clio", 0x03400000 + off, 0, false);
    return 0;
}

void clio_write(tdo_t *t, u32 off, u32 v)
{
    clio_t *c = &t->clio;
    if (off >= 0x500 && off < 0x600) {
        xbus_write(t, off, v);
        return;
    }
    if (off >= 0x17D0 && off < 0x4000) {
        dsp_clio_write(t, off, v);
        return;
    }
    if (off >= 0x100 && off < 0x180) {
        int i = (int)((off - 0x100) >> 3);
        if (off & 4)
            c->timer_backup[i] = (u16)v;
        else
            c->timer_count[i] = (u16)v;
        return;
    }
    switch (off) {
    case 0x004: c->csysbits = v; return;
    case 0x008: c->vint0 = v; return;
    case 0x00C: c->vint1 = v; return;
    case 0x028:
        /* 0x10 resets the CPU (soft reset); with 0x20 the DIPIR latches
         * turn into "before reset" and 0x40 shows it happened. The power
         * on, rollover and DIPIR reset bits clear by writing 0. */
        c->cstatbits = (v & ~0x7Fu) | (c->cstatbits & v & 0x43);
        if ((v & 0x30) == 0x30)
            c->cstatbits |= 0x40;
        if (v & 0x10)
            tdo_soft_reset(t, (v & 0x20) != 0);
        return;
    case 0x02C: return;
    case 0x038: c->seed = v; return;
    case 0x040: c->irq0 |= v; clio_update_irq(t); return;
    case 0x044: c->irq0 &= ~v; clio_update_irq(t); return;
    case 0x048: c->mask0 |= v; clio_update_irq(t); return;
    case 0x04C: c->mask0 &= ~v; clio_update_irq(t); return;
    case 0x050: c->mode |= v; return;
    case 0x054: c->mode &= ~v; return;
    case 0x060: c->irq1 |= v; clio_update_irq(t); return;
    case 0x064: c->irq1 &= ~v; clio_update_irq(t); return;
    case 0x068: c->mask1 |= v; clio_update_irq(t); return;
    case 0x06C: c->mask1 &= ~v; clio_update_irq(t); return;
    case 0x080: c->hdelay = v; return;
    case 0x084:
        /* bit 3 is the watchdog's reset output, bit 7 makes it an output:
         * with both set the whole console resets */
        c->adbio = v;
        if ((v & 0x88) == 0x88)
            t->reset_pending = true;
        return;
    case 0x088: c->adbctl = v; return;
    case 0x200: c->timer_ctl |= v; return;
    case 0x204: c->timer_ctl &= ~(u64)v; return;
    case 0x208: c->timer_ctl |= (u64)v << 32; return;
    case 0x20C: c->timer_ctl &= ~((u64)v << 32); return;
    case 0x220: c->slack = v; return;
    case 0x300: dsp_fifo_init(t, v); return;
    case 0x304: c->dmareq |= v; return;
    case 0x308: c->dmareq &= ~v; return;
    case 0x400: c->expctl |= v; return;
    case 0x404: c->expctl &= ~v; return;
    default: break;
    }
    tdo_unmapped(t, "clio", 0x03400000 + off, v, true);
    if (off < sizeof c->regs)
        c->regs[off >> 2] = v;
}

void clio_soft_reset(tdo_t *t, bool clear_dipir)
{
    clio_t *c = &t->clio;
    if (!clear_dipir)
        return;
    for (int i = 0; i < 2; i++)
        if (c->dipir[i] & DIPIR_CURRENT)
            c->dipir[i] = DIPIR_BEFORE_RESET | (c->dipir[i] & 0xFF);
    /* the expansion bus controller starts over; the drive does not */
    c->xbus_unit = 0;
    c->expctl = 0;
    c->dmareq &= ~0x00100000u;
}
