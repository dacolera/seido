#ifndef SEIDO_TDO_H
#define SEIDO_TDO_H

#include "types.h"
#include "arm.h"
#include "madam.h"
#include "clio.h"
#include "cdrom.h"
#include "dsp.h"
#include "vdlp.h"
#include "cel.h"
#include "matrix.h"
#include "disc.h"

/* The 3DO Interactive Multiplayer (the Panasonic FZ-1 and FZ-10 and the
 * machines made to the same design): an ARM60 at 12.5 MHz, 2 MB of DRAM,
 * 1 MB of VRAM, the BIOS in 1 MB of ROM, 32 KB of NVRAM, Madam (memory
 * controller, CEL engine, DMA, matrix engine, display list processor) and
 * Clio (interrupts, timers, the DSP, the expansion bus with the CD drive).
 *
 * The ARM address space:
 *   00000000  DRAM, 2 MB (the BIOS ROM shows here after reset, until the
 *             first write to the diagnostic port)
 *   00200000  VRAM, 1 MB
 *   03000000  BIOS ROM, 1 MB
 *   03100000  slow bus: 03140000 NVRAM, one byte every 4 addresses;
 *             03180000 diagnostic port
 *   03200000  VRAM serial port (SPORT): flash writes and page copies
 *   03300000  Madam
 *   03400000  Clio */

#define TDO_DRAM_SIZE  0x200000
#define TDO_VRAM_SIZE  0x100000
#define TDO_ROM_SIZE   0x100000
#define TDO_NVRAM_SIZE 0x8000

#define TDO_CPU_HZ     12500000
/* NTSC: 263 lines a field (262.5 on the console, two fields a frame) */
#define TDO_LINES      263
#define TDO_LINE_CYCLES 795

#define TDO_MAX_W 640
#define TDO_MAX_H 480

#define TDO_WATCH_MAX 256
#define TDO_WATCH_HITS 64
enum { WATCH_CPU, WATCH_CPU_SIDE, WATCH_MADAM, WATCH_CD, WATCH_DSP, WATCH_OTHER };
typedef struct {
    u64 frame;
    int line;
    int source;                 /* WATCH_* */
    u32 pc;                     /* the ARM's, when the CPU wrote */
    u32 addr;                   /* the byte that changed */
    u8 old, now;
} tdo_watch_hit_t;

typedef struct tdo {
    arm_t cpu;

    u8 *dram, *vram, *rom, *nvram;
    bool rom_at_zero;
    /* where Madam's memory configuration (msysbits) puts the two memories:
     * DRAM from 0 to dram_end, VRAM from there to vram_end, each mirrored
     * when the configuration asks for more than the console has */
    u32 dram_end, vram_end;

    u8 sport[2048];             /* the VRAM serial register */
    u32 sport_color;            /* for flash writes */
    madam_t madam;
    clio_t  clio;
    cdrom_t cd;
    dsp_t dsp;
    vdlp_t vdlp;
    cel_t cel;
    matrix_t matrix;

    /* the display: the last whole frame, 0x00RRGGBB */
    u32 out[TDO_MAX_W * TDO_MAX_H];
    int out_w, out_h;
    u64 frame;
    int line;

    u16 pad;                    /* the first controller, PAD_* bits, active low */

    /* sound made during the last frame: 44.1 kHz, 16 bit stereo pairs */
    s16 audio[2 * 1024];
    int audio_len;

    u64 unmapped_count;
    u32 unmapped_last;
    bool reset_pending;         /* the watchdog pulled the reset line */
    bool verbose;
    bool trace;

    /* a watched stretch of DRAM or VRAM (see tdo_watch); not kept in save
     * states */
    struct {
        u32 addr, len;          /* len 0: nothing watched */
        bool in_cpu;            /* the ARM is running, writes are its own */
        u8 seen[TDO_WATCH_MAX];
        tdo_watch_hit_t hits[TDO_WATCH_HITS];
        unsigned nhits;         /* hits since tdo_watch, may pass TDO_WATCH_HITS */
    } watch;

    /* a breakpoint (see tdo_break); not kept in save states */
    struct {
        bool on, hit, skip, paused;
        u32 pc;
        int slice;              /* cycles of the line left at the pause */
    } brk;

    u8 *map[1u << (32 - ARM_PAGE_BITS)];
    u8 *wmap[1u << (32 - ARM_PAGE_BITS)];
} tdo_t;

/* Watching memory: every change to [addr, addr + len) is noted with who
 * made it. The ARM's writes are caught as they happen, with their program
 * counter; other changes (DMA, the CEL engine, the drive) are found when
 * that part of the machine has had its turn. len 0 stops watching. */
void tdo_watch(tdo_t *t, u32 addr, u32 len);
const char *tdo_watch_source(int source);
/* A breakpoint: tdo_run_frame returns as soon as the ARM is about to run
 * the instruction at pc, with brk.hit set and the frame unfinished; the
 * next call goes on from there. */
void tdo_break(tdo_t *t, bool on, u32 pc);

/* rom is copied; it must be 1 MB (or less, the rest reads 0). */
tdo_t *tdo_create(const u8 *rom, size_t rom_size, char *err, size_t errcap);
void tdo_destroy(tdo_t *t);
/* the NVRAM as a console leaves the factory: an empty file system named
 * nvram; valid tells whether NVRAM holds a volume label */
void tdo_nvram_format(u8 *nvram);
bool tdo_nvram_valid(const u8 *nvram);
void tdo_reset(tdo_t *t);
/* The reset line, as the watchdog output pulls it: everything starts over
 * from the ROM like at power on, but memory keeps what it held and the
 * frame count goes on. */
void tdo_hard_reset(tdo_t *t);
/* The disc goes in the drive (NULL: empty); the machine owns it then. */
void tdo_soft_reset(tdo_t *t, bool clear_dipir);
void tdo_insert_disc(tdo_t *t, disc_t *d);
/* A disc goes in (or comes out, d NULL) while the machine runs: the drive
 * reports the change as a player opening and closing the tray would. */
void tdo_change_disc(tdo_t *t, disc_t *d);
/* Runs until the next frame is complete. */
void tdo_run_frame(tdo_t *t);

u32  tdo_read(tdo_t *t, u32 addr, unsigned size);
void tdo_write(tdo_t *t, u32 addr, u32 value, unsigned size);

/* Madam's memory configuration changed. */
void tdo_memory_config(tdo_t *t, u32 msysbits);

/* Notes an access nobody answers (once a register, with --verbose). */
void tdo_unmapped(tdo_t *t, const char *what, u32 addr, u32 value, bool write);
/* with --verbose, logs the TOP addresses not emulated that were hit most */
void tdo_unmapped_report(const tdo_t *t, int top);

bool tdo_state_save(tdo_t *t, const char *path, char *err, size_t errcap);
bool tdo_state_load(tdo_t *t, const char *path, char *err, size_t errcap);

#endif
