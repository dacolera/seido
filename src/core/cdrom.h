#ifndef SEIDO_CDROM_H
#define SEIDO_CDROM_H

#include "types.h"
#include "disc.h"

/* The CD drive on the expansion bus: the Matsushita (MEI) drive of the
 * FZ-1 and FZ-10, unit 0 of the bus. Commands go in as 7 bytes through
 * Clio's command FIFO; each answer comes back through the status FIFO as
 * the command byte, what the command returns, and the drive status.
 * Sector data comes through the data FIFO, read a byte at a time or moved
 * to memory by the expansion bus DMA. */

/* poll register bits */
#define XBUS_STAT_INT_EN  0x01
#define XBUS_READ_INT_EN  0x02
#define XBUS_WRIT_INT_EN  0x04
#define XBUS_RESET        0x08
#define XBUS_STAT_VALID   0x10
#define XBUS_READ_VALID   0x20
#define XBUS_WRIT_VALID   0x40
#define XBUS_MEDIA_ACCESS 0x80

/* drive status byte */
#define CD_DOOR      0x80
#define CD_DISC_IN   0x40
#define CD_SPIN_UP   0x20
#define CD_ERROR     0x10
#define CD_DOUBLE    0x02
#define CD_READY     0x01

#define CD_SECTORS_BUFFERED 8

typedef struct cdrom {
    disc_t *disc;

    u8  poll;                 /* the interrupt enables the host wrote */
    bool media_access;        /* a disc went in: Poll bit 7 until the host clears it */
    u8  cmd[7];
    int cmd_len;
    u8  status[64];
    int status_len, status_pos;
    int status_delay;         /* lines until the answer shows */

    u8  data[CD_SECTORS_BUFFERED * DISC_SECTOR_SIZE];
    int data_len, data_pos;

    u8  drive_status;
    u8  error;                /* MEI error code for READ ERROR */
    u32 commands;
    u8  last_command;
    u32 read_fad;             /* next sector of a READ DATA */
    u32 read_left;
    int read_wait;            /* lines until the next sector arrives */
    int block_size;           /* 2048 or 2352 */
    bool double_speed;
    u64 sectors_read;
} cdrom_t;

struct tdo;

void cdrom_reset(cdrom_t *c, bool disc);
u8   cdrom_poll(struct tdo *t);
void cdrom_set_poll(struct tdo *t, u8 v);
void cdrom_command(struct tdo *t, u8 v);
u8   cdrom_status_byte(struct tdo *t);
u8   cdrom_data_byte(struct tdo *t);
/* once a video line: answers show up, sectors arrive, the DMA moves them */
void cdrom_tick(struct tdo *t);
/* true when the drive wants the expansion bus interrupt */
bool cdrom_irq(const cdrom_t *c);

#endif
