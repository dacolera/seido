/* The NVRAM as a console leaves the factory, see tdo.h.
 *
 * The 32 KB hold a linked memory file system whose blocks are one byte
 * each, every number big-endian:
 *   0    the volume label, 132 bytes: record type 1, five sync bytes 0x5A,
 *        version 2 (linked memory), flags, a 32 byte comment, the 32 byte
 *        volume name "nvram" (the system mounts it as /nvram), then words:
 *        the volume id, block size 1, block count 32768, the root id, the
 *        root's block count 0 and block size 1, the last root copy 0 and
 *        eight root copies, of which the first is the anchor's offset
 *   132  the anchor block of the list of blocks
 *   152  one free block to the end
 * A block starts with five words: its kind (a fixed pattern), the offsets
 * of the next and the previous block (the list is circular), how many
 * bytes it takes with its header, and how many the header takes. */
#include "tdo.h"

#include <string.h>

#define LABEL_SIZE 132
#define BLOCK_HEADER 20
#define ANCHOR_BLOCK 0x855A02B6u
#define FREE_BLOCK 0x7AA565BDu

static void put32(u8 *p, u32 v)
{
    p[0] = (u8)(v >> 24);
    p[1] = (u8)(v >> 16);
    p[2] = (u8)(v >> 8);
    p[3] = (u8)v;
}

static void put_block(u8 *p, u32 kind, u32 next, u32 prev, u32 size)
{
    put32(p, kind);
    put32(p + 4, next);
    put32(p + 8, prev);
    put32(p + 12, size);
    put32(p + 16, BLOCK_HEADER);
}

bool tdo_nvram_valid(const u8 *nvram)
{
    if (nvram[0] != 1 || (nvram[6] != 1 && nvram[6] != 2))
        return false;
    for (int i = 1; i <= 5; i++)
        if (nvram[i] != 0x5A)
            return false;
    return true;
}

void tdo_nvram_format(u8 *nvram)
{
    const u32 anchor = LABEL_SIZE, free_at = LABEL_SIZE + BLOCK_HEADER;
    memset(nvram, 0, TDO_NVRAM_SIZE);
    nvram[0] = 1;
    memset(nvram + 1, 0x5A, 5);
    nvram[6] = 2;
    memcpy(nvram + 8, "formatted discdata", 18);
    memcpy(nvram + 40, "nvram", 5);
    put32(nvram + 72, 0xFFFFFFFFu);         /* volume id */
    put32(nvram + 76, 1);                   /* block size */
    put32(nvram + 80, TDO_NVRAM_SIZE);      /* blocks */
    put32(nvram + 84, 0xFFFFFFFEu);         /* root id */
    put32(nvram + 88, 0);                   /* root blocks */
    put32(nvram + 92, 1);                   /* root block size */
    put32(nvram + 96, 0);                   /* last root copy */
    put32(nvram + 100, anchor);             /* first root copy */
    put_block(nvram + anchor, ANCHOR_BLOCK, free_at, free_at, BLOCK_HEADER);
    put_block(nvram + free_at, FREE_BLOCK, anchor, anchor, TDO_NVRAM_SIZE - free_at);
}
