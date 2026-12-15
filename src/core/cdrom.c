/* The CD drive on the expansion bus, see cdrom.h. */
#include "tdo.h"
#include "hal.h"

#include <string.h>

/* 150 sectors a second at double speed: about one every 105 lines */
#define LINES_PER_SECTOR_2X 105
#define ANSWER_LINES 2

void cdrom_reset(cdrom_t *c, bool disc)
{
    disc_t *d = c->disc;
    memset(c, 0, sizeof *c);
    c->disc = d;
    c->block_size = 2048;
    c->double_speed = true;
    c->drive_status = disc ? CD_DOOR | CD_DISC_IN | CD_SPIN_UP | CD_DOUBLE | CD_READY : CD_DOOR;
    c->media_access = disc;
}

static void msf(u32 fad, u8 *out)
{
    out[0] = (u8)(fad / 4500);
    out[1] = (u8)(fad / 75 % 60);
    out[2] = (u8)(fad % 75);
}

static u8 bcd(int v)
{
    return (u8)((v / 10) << 4 | (v % 10));
}

static u8 drive_status(const cdrom_t *c)
{
    u8 s = c->disc ? CD_DOOR | CD_DISC_IN | CD_SPIN_UP | CD_READY : CD_DOOR;
    if (c->disc && c->double_speed)
        s |= CD_DOUBLE;
    if (c->error)
        s |= CD_ERROR;
    return s;
}

/* the answer to the command: its byte, what it returns, the status */
static void answer(cdrom_t *c, const u8 *payload, int n)
{
    c->status_len = 0;
    c->status_pos = 0;
    c->status[c->status_len++] = c->cmd[0];
    for (int i = 0; i < n && c->status_len < (int)sizeof c->status - 1; i++)
        c->status[c->status_len++] = payload[i];
    c->drive_status = drive_status(c);
    c->status[c->status_len++] = c->drive_status;
    c->status_delay = ANSWER_LINES;
}

static bool no_disc(cdrom_t *c)
{
    if (c->disc)
        return false;
    c->error = 0x15;            /* disc out */
    answer(c, NULL, 0);
    return true;
}

static void execute(tdo_t *t)
{
    cdrom_t *c = &t->cd;
    const u8 *cmd = c->cmd;
    u8 p[32];
    memset(p, 0, sizeof p);
    c->commands++;
    c->last_command = cmd[0];
    if (t->verbose)
        hal_log("cd: command %02X %02X %02X %02X %02X %02X %02X", cmd[0], cmd[1], cmd[2], cmd[3],
                cmd[4], cmd[5], cmd[6]);

    switch (cmd[0]) {
    case 0x02: case 0x03:                       /* spin up, spin down */
    case 0x04:                                  /* diagnostics */
    case 0x06: case 0x07:                       /* drawer open, close */
    case 0x0A:                                  /* reset */
        c->error = 0;
        answer(c, NULL, 0);
        return;
    case 0x08: case 0x0B:                       /* abort, flush */
        c->read_left = 0;
        c->data_len = c->data_pos = 0;
        c->error = 0;
        answer(c, p, 29);
        return;
    case 0x09:                                  /* mode set */
        if (cmd[1] == 0) {
            int len = cmd[3] << 8 | cmd[4];
            c->block_size = len >= 2340 ? 2352 : 2048;
        } else if (cmd[1] == 3) {
            c->double_speed = (cmd[2] & 0x80) != 0;
        }
        answer(c, NULL, 0);
        return;
    case 0x10: {                                /* read data: M S F, count */
        if (no_disc(c))
            return;
        c->read_fad = (u32)cmd[1] * 4500 + (u32)cmd[2] * 75 + cmd[3];
        c->read_left = (u32)cmd[4] << 16 | (u32)cmd[5] << 8 | cmd[6];
        c->read_wait = ANSWER_LINES;
        c->data_len = c->data_pos = 0;
        c->error = 0;
        c->status_len = c->status_pos = 0;
        return;
    }
    case 0x80:                                  /* data path check */
        p[0] = 0xAA; p[1] = 0x55;
        answer(c, p, 2);
        return;
    case 0x82:                                  /* read error */
        p[0] = c->error;
        c->error = 0;
        answer(c, p, 8);
        return;
    case 0x83:                                  /* read ID: maker MEI, device CD-ROM */
        p[0] = 0x00; p[1] = 0x10;
        p[2] = 0x00; p[3] = 0x01;
        answer(c, p, 10);
        return;
    case 0x84:                                  /* mode sense */
        p[0] = cmd[1];
        if (cmd[1] == 0) { p[1] = (u8)(c->block_size >> 8); p[2] = (u8)c->block_size; }
        if (cmd[1] == 3) p[1] = c->double_speed ? 0x80 : 0;
        answer(c, p, 3);
        return;
    case 0x85:                                  /* read capacity */
        if (no_disc(c))
            return;
        msf(disc_leadout_fad(c->disc), p + 1);
        answer(c, p, 6);
        return;
    case 0x87: {                                /* read sub-Q: where the head is */
        if (no_disc(c))
            return;
        u32 fad = c->read_fad;
        int tr = 0;
        for (int i = 0; i < disc_track_count(c->disc); i++)
            if (disc_track(c->disc, i)->fad_begin <= fad)
                tr = i;
        const disc_track_t *trk = disc_track(c->disc, tr);
        u32 rel = fad >= trk->fad ? fad - trk->fad : 0;
        p[1] = trk->audio ? 0x10 : 0x14;
        p[2] = bcd(trk->number);
        p[3] = 1;
        msf(fad, p + 4);
        msf(rel, p + 7);
        for (int i = 4; i < 10; i++)
            p[i] = bcd(p[i]);
        answer(c, p, 10);
        return;
    }
    case 0x8B: {                                /* disc info: CD-ROM, first, last, lead-out */
        if (no_disc(c))
            return;
        int n = disc_track_count(c->disc);
        p[0] = 0x00;
        p[1] = (u8)disc_track(c->disc, 0)->number;
        p[2] = (u8)disc_track(c->disc, n - 1)->number;
        msf(disc_leadout_fad(c->disc), p + 3);
        answer(c, p, 6);
        return;
    }
    case 0x8C: {                                /* TOC entry of a track */
        if (no_disc(c))
            return;
        int want = cmd[2];
        u32 fad = 0;
        bool audio = false, found = false;
        if (want == 0xAA) {
            fad = disc_leadout_fad(c->disc);
            found = true;
        } else {
            for (int i = 0; i < disc_track_count(c->disc); i++)
                if (disc_track(c->disc, i)->number == want) {
                    fad = disc_track(c->disc, i)->fad;
                    audio = disc_track(c->disc, i)->audio;
                    found = true;
                }
        }
        if (!found) {
            c->error = 0x07;                    /* bad track */
            answer(c, NULL, 0);
            return;
        }
        p[1] = audio ? 0x10 : 0x14;
        p[2] = (u8)want;
        msf(fad, p + 4);
        answer(c, p, 8);
        return;
    }
    case 0x8D:                                  /* session: a single one */
        if (no_disc(c))
            return;
        p[0] = 0x00;
        p[2] = 2;
        answer(c, p, 6);
        return;
    default:
        tdo_unmapped(t, "cd command", cmd[0], 0, true);
        c->error = 0x17;                        /* illegal request */
        answer(c, NULL, 0);
        return;
    }
}

u8 cdrom_poll(tdo_t *t)
{
    cdrom_t *c = &t->cd;
    u8 v = c->poll & 0x0F;
    if (c->media_access)
        v |= XBUS_MEDIA_ACCESS;
    if (c->status_pos < c->status_len && c->status_delay == 0)
        v |= XBUS_STAT_VALID;
    if (c->data_pos < c->data_len)
        v |= XBUS_READ_VALID;
    return v;
}

void cdrom_set_poll(tdo_t *t, u8 v)
{
    cdrom_t *c = &t->cd;
    bool was_reset = (c->poll & XBUS_RESET) != 0;
    if (v & XBUS_MEDIA_ACCESS)
        c->media_access = false;            /* writing 1 clears it */
    c->poll = v & 0x0F;
    if (!was_reset && (v & XBUS_RESET)) {
        /* held in reset: the drive drops what it was doing */
        c->cmd_len = 0;
        c->status_len = c->status_pos = 0;
        c->data_len = c->data_pos = 0;
        c->read_left = 0;
    }
    /* out of reset the drive reports the disc again */
    if (was_reset && !(v & XBUS_RESET) && c->disc)
        c->media_access = true;
}

void cdrom_command(tdo_t *t, u8 v)
{
    cdrom_t *c = &t->cd;
    if (c->cmd_len == 0) {
        /* a new command drops what was left of the last answer */
        c->status_len = c->status_pos = 0;
    }
    c->cmd[c->cmd_len++] = v;
    if (c->cmd_len == 7) {
        c->cmd_len = 0;
        execute(t);
    }
}

u8 cdrom_status_byte(tdo_t *t)
{
    cdrom_t *c = &t->cd;
    if (c->status_delay || c->status_pos >= c->status_len)
        return 0;
    return c->status[c->status_pos++];
}

u8 cdrom_data_byte(tdo_t *t)
{
    cdrom_t *c = &t->cd;
    if (c->data_pos >= c->data_len)
        return 0;
    return c->data[c->data_pos++];
}

bool cdrom_irq(const cdrom_t *c)
{
    bool stat = c->status_pos < c->status_len && c->status_delay == 0;
    bool data = c->data_pos < c->data_len;
    return (stat && (c->poll & XBUS_STAT_INT_EN)) || (data && (c->poll & XBUS_READ_INT_EN));
}

/* the next sector of a READ DATA into the data FIFO */
static void next_sector(tdo_t *t)
{
    cdrom_t *c = &t->cd;
    if (c->data_pos >= c->data_len)
        c->data_pos = c->data_len = 0;
    if (c->data_len + DISC_SECTOR_SIZE > (int)sizeof c->data)
        return;                                 /* full: the drive waits */
    u8 raw[DISC_SECTOR_SIZE];
    if (!disc_read_sector(c->disc, c->read_fad, raw)) {
        c->read_left = 0;
        c->error = 0x0D;                        /* bad address */
        answer(c, NULL, 0);
        return;
    }
    if (c->block_size == 2352) {
        memcpy(c->data + c->data_len, raw, DISC_SECTOR_SIZE);
        c->data_len += DISC_SECTOR_SIZE;
    } else {
        /* mode 1: the user data; mode 2 form 1: after the subheader */
        const u8 *user = raw[15] == 2 ? raw + 24 : raw + 16;
        memcpy(c->data + c->data_len, user, 2048);
        c->data_len += 2048;
    }
    if (t->verbose)
        hal_log("cd: sector %u to the FIFO (%d bytes, dma %s, expctl %X)", (unsigned)c->read_fad,
                c->block_size, (t->clio.dmareq & 0x00100000) ? "on" : "off", (unsigned)t->clio.expctl);
    c->read_fad++;
    c->read_left--;
    c->sectors_read++;
    if (c->read_left == 0)
        answer(c, NULL, 0);                     /* the status after the last block */
}

/* expansion bus DMA: Madam 0x540 is the address, 0x544 the bytes left
 * minus 4 (it ends at -4); Clio 0x304 bit 20 enables it. Its end raises
 * DEXINT. */
static void dma(tdo_t *t)
{
    cdrom_t *c = &t->cd;
    if (!(t->clio.dmareq & 0x00100000))
        return;
    u32 *addr = &t->madam.regs[0x540 >> 2], *len = &t->madam.regs[0x544 >> 2];
    s32 left = (s32)*len + 4;
    while (left > 0 && c->data_pos < c->data_len) {
        tdo_write(t, *addr, c->data[c->data_pos++], 1);
        (*addr)++;
        left--;
    }
    *len = (u32)(left - 4);
    if (left <= 0) {
        if (t->verbose)
            hal_log("cd: DMA done at %08X", (unsigned)*addr);
        *len = 0xFFFFFFFC;
        t->clio.dmareq &= ~0x00100000u;
        clio_raise(t, CLIO_INT_DEXINT, 0);
    }
}

void cdrom_tick(tdo_t *t)
{
    cdrom_t *c = &t->cd;
    if (c->status_delay > 0)
        c->status_delay--;
    if (c->read_left && c->disc && --c->read_wait <= 0) {
        c->read_wait = c->double_speed ? LINES_PER_SECTOR_2X : 2 * LINES_PER_SECTOR_2X;
        next_sector(t);
    }
    dma(t);
    if (cdrom_irq(c))
        clio_raise(t, CLIO_INT_EXINT, 0);
}
