/* Madam, see madam.h. */
#include "tdo.h"
#include "hal.h"

#include <string.h>

void madam_reset(madam_t *m)
{
    memset(m, 0, sizeof *m);
}

u32 madam_read(tdo_t *t, u32 off)
{
    madam_t *m = &t->madam;
    switch (off) {
    case 0x000: return 0x01020000;           /* revision */
    case 0x004: return m->msysbits;
    case 0x008: return m->mctl;
    case 0x00C: return m->sltime;
    case 0x580: return m->regs[off >> 2];
    case 0x028: return (m->regs[0x028 >> 2] & ~0x30u) | cel_status(t);
    case 0x7F8: return m->regs[off >> 2];   /* matrix status: never busy */
    default: break;
    }
    if (off >= 0x400 && off < 0x540)
        return dsp_fifo_read(t, off);
    if ((off >= 0x110 && off < 0x200) || (off >= 0x5A0 && off < 0x5C0) || (off >= 0x600 && off < 0x800))
        return m->regs[off >> 2];       /* the DMA channels of the DSPP */
    tdo_unmapped(t, "madam", 0x03300000 + off, 0, false);
    return off < sizeof m->regs ? m->regs[off >> 2] : 0;
}

void madam_write(tdo_t *t, u32 off, u32 v)
{
    madam_t *m = &t->madam;
    /* CEL engine setup, PLUT, matrix operands: kept as written */
    if ((off >= 0x110 && off < 0x200) || (off >= 0x5A0 && off < 0x5C0) || (off >= 0x600 && off < 0x7FC)) {
        m->regs[off >> 2] = v;
        return;
    }
    if (off >= 0x400 && off < 0x540) {
        dsp_fifo_write(t, off, v);
        if (off >= 0x4D0 && off < 0x500)
            m->regs[off >> 2] = v;          /* the channels that are not the DSPP's */
        return;
    }
    switch (off) {
    case 0x000:
        /* the debug console: the kernel prints its messages here, a
         * character at a time; the BIOS writes codes before it runs */
        if (v == '\n' || v == '\r' || m->print_len == (int)sizeof m->print - 1 || v > 0xFF) {
            if (m->print_len || v > 0xFF) {
                m->print[m->print_len] = 0;
                if (t->verbose) {
                    if (v > 0xFF)
                        hal_log("console: %s[%08X]", m->print, (unsigned)v);
                    else
                        hal_log("console: %s", m->print);
                }
            }
            m->print_len = 0;
            if (v == '\n' || v == '\r' || v > 0xFF)
                return;
        }
        if (v >= 32 && v < 127)
            m->print[m->print_len++] = (char)v;
        return;
    case 0x004: m->msysbits = v; tdo_memory_config(t, v); return;
    case 0x008: m->mctl = v; return;
    case 0x00C: m->sltime = v; return;
    case 0x580: m->regs[off >> 2] = v; return;     /* where the display list starts */
    case 0x100: case 0x104: case 0x108: case 0x10C:
        cel_control(t, off);
        return;
    case 0x7FC:
        if (!t->matrix.ops && t->verbose)
            hal_log("madam: first matrix operation %u", (unsigned)v);
        matrix_start(t, v);
        return;
    default: break;
    }
    tdo_unmapped(t, "madam", 0x03300000 + off, v, true);
    if (off < sizeof m->regs)
        m->regs[off >> 2] = v;
}

/* The player bus: the controllers are a chain, each one shifting its
 * bytes along. Once a field, with PLAYXEN (MCTL 0x8000) set, Madam moves
 * what came in to memory: to the address at 0x570, 0x574 bytes - 4, the
 * first word being junk from the port (all ones). The end clears
 * PLAYXEN and raises the player bus interrupt.
 *
 * The standard pad sends two bytes, 1 for a button held: the first is
 * 0x80 (its ID) | down 0x10 | up 0x08 | right 0x04 | left 0x02 | A 0x01,
 * the second B 0x80 | C 0x40 | P 0x20 | X 0x10 | R 0x08 | L 0x04. The
 * chain ends in 0xFF bytes. */
static void pbus_bytes(u16 pad, u8 out[2])
{
    u16 held = (u16)~pad;               /* the HAL keeps buttons active low */
    out[0] = 0x80;
    if (held & PAD_DOWN)  out[0] |= 0x10;
    if (held & PAD_UP)    out[0] |= 0x08;
    if (held & PAD_RIGHT) out[0] |= 0x04;
    if (held & PAD_LEFT)  out[0] |= 0x02;
    if (held & PAD_A)     out[0] |= 0x01;
    out[1] = 0;
    if (held & PAD_B) out[1] |= 0x80;
    if (held & PAD_C) out[1] |= 0x40;
    if (held & PAD_P) out[1] |= 0x20;
    if (held & PAD_X) out[1] |= 0x10;
    if (held & PAD_R) out[1] |= 0x08;
    if (held & PAD_L) out[1] |= 0x04;
}

void madam_field(tdo_t *t)
{
    madam_t *m = &t->madam;
    if (!(m->mctl & 0x8000))
        return;
    u32 *dst = &m->regs[0x570 >> 2], *len = &m->regs[0x574 >> 2], *done = &m->regs[0x578 >> 2];
    if ((s32)*len >= 0) {
        u8 chain[4] = { 0xFF, 0xFF, 0xFF, 0xFF };
        pbus_bytes(t->pad, chain);
        tdo_write(t, *dst, 0xFFFFFFFFu, 4);
        *dst += 4;
        *done += 4;
        bool first = true;
        while ((s32)*len > 0) {
            tdo_write(t, *dst, first ? be_read(chain, 4) : 0xFFFFFFFFu, 4);
            first = false;
            *len -= 4;
            *dst += 4;
            *done += 4;
        }
        *len = 0xFFFFFFFCu;
    }
    m->mctl &= ~0x8000u;
    if (!m->pbus_transfers++ && t->verbose)
        hal_log("madam: first player bus transfer, pad %04X", (unsigned)t->pad);
    clio_raise(t, 0, CLIO_INT1_PLAYER);
}
