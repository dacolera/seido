/* The machine: memory map and the order things run in, see tdo.h. */
#include "tdo.h"
#include "hal.h"
#include "vdlp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE (1u << ARM_PAGE_BITS)

static u32 bus_read(void *ctx, u32 addr, unsigned size) { return tdo_read(ctx, addr, size); }
static void bus_write(void *ctx, u32 addr, u32 v, unsigned size) { tdo_write(ctx, addr, v, size); }

/* What the CPU reaches without going through tdo_read and tdo_write. */
static void build_map(tdo_t *t)
{
    memset(t->map, 0, sizeof t->map);
    memset(t->wmap, 0, sizeof t->wmap);
    for (u32 a = 0; a < t->dram_end; a += PAGE)
        t->map[a / PAGE] = t->wmap[a / PAGE] = t->dram + (a % TDO_DRAM_SIZE);
    for (u32 a = t->dram_end; a < t->vram_end; a += PAGE)
        t->map[a / PAGE] = t->wmap[a / PAGE] = t->vram + ((a - t->dram_end) % TDO_VRAM_SIZE);
    for (u32 i = 0; i < TDO_ROM_SIZE / PAGE; i++)
        t->map[(0x03000000 / PAGE) + i] = t->rom + i * PAGE;
    if (t->rom_at_zero)
        for (u32 i = 0; i < TDO_ROM_SIZE / PAGE; i++)
            t->map[i] = t->rom + i * PAGE;
    if (t->watch.len)
        for (u32 a = t->watch.addr / PAGE; a <= (t->watch.addr + t->watch.len - 1) / PAGE; a++)
            t->wmap[a] = NULL;
}

/* ---- watching memory -------------------------------------------------------- */

static u8 *mem_byte(tdo_t *t, u32 addr)
{
    if (addr < t->dram_end)
        return t->dram + (addr % TDO_DRAM_SIZE);
    if (addr < t->vram_end)
        return t->vram + ((addr - t->dram_end) % TDO_VRAM_SIZE);
    return NULL;
}

const char *tdo_watch_source(int source)
{
    static const char *const names[] = { "cpu", "cpu side (DMA or CEL started by the CPU)", "madam",
                                         "cd", "dsp", "other" };
    return source >= 0 && source <= WATCH_OTHER ? names[source] : "?";
}

void tdo_watch(tdo_t *t, u32 addr, u32 len)
{
    if (len > TDO_WATCH_MAX)
        len = TDO_WATCH_MAX;
    if (!mem_byte(t, addr) || !mem_byte(t, addr + len - 1))
        len = 0;
    t->watch.addr = addr;
    t->watch.len = len;
    t->watch.nhits = 0;
    for (u32 i = 0; i < len; i++)
        t->watch.seen[i] = *mem_byte(t, addr + i);
    build_map(t);
}

/* compares the watched bytes with the last look and notes the changes */
static void watch_check(tdo_t *t, int source)
{
    for (u32 i = 0; i < t->watch.len; i++) {
        u8 now = *mem_byte(t, t->watch.addr + i);
        if (now == t->watch.seen[i])
            continue;
        if (t->watch.nhits < TDO_WATCH_HITS) {
            tdo_watch_hit_t *h = &t->watch.hits[t->watch.nhits];
            h->frame = t->frame;
            h->line = t->line;
            h->source = source;
            h->pc = t->cpu.r[15] - 8;
            h->addr = t->watch.addr + i;
            h->old = t->watch.seen[i];
            h->now = now;
        }
        t->watch.nhits++;
        t->watch.seen[i] = now;
    }
}


tdo_t *tdo_create(const u8 *rom, size_t rom_size, char *err, size_t errcap)
{
    tdo_t *t = calloc(1, sizeof *t);
    if (!t) {
        snprintf(err, errcap, "out of memory");
        return NULL;
    }
    t->dram = calloc(1, TDO_DRAM_SIZE);
    t->vram = calloc(1, TDO_VRAM_SIZE);
    t->rom = calloc(1, TDO_ROM_SIZE);
    t->nvram = calloc(1, TDO_NVRAM_SIZE);
    if (!t->dram || !t->vram || !t->rom || !t->nvram) {
        tdo_destroy(t);
        snprintf(err, errcap, "out of memory");
        return NULL;
    }
    memcpy(t->rom, rom, rom_size < TDO_ROM_SIZE ? rom_size : TDO_ROM_SIZE);
    tdo_nvram_format(t->nvram);
    t->pad = 0xFFFF;
    tdo_reset(t);
    return t;
}

void tdo_destroy(tdo_t *t)
{
    if (!t)
        return;
    if (t->cd.disc)
        disc_close(t->cd.disc);
    free(t->dram);
    free(t->vram);
    free(t->rom);
    free(t->nvram);
    free(t);
}

/* msysbits, as the BIOS reads it back: bits 0-2 VRAM in MB; bits 5-6 and
 * 3-4 the two DRAM banks (0, 1 or 4 MB each, 16 MB in all for 3 in bits
 * 3-4). The BIOS sizes memory by trying the configurations from the
 * largest down until every megabyte holds its own value. */
void tdo_memory_config(tdo_t *t, u32 bits)
{
    u32 vram = (bits & 7) << 20;
    u32 a = (bits >> 5) & 3, b = (bits >> 3) & 3;
    u32 dram = (a < 2 ? a : 4) + (b < 2 ? b : b == 2 ? 4 : 16);
    if (b > 2)
        dram = 16;
    dram <<= 20;
    if (dram > 0x01000000) dram = 0x01000000;
    if (dram + vram > 0x01000000) vram = 0x01000000 - dram;
    t->dram_end = dram;
    t->vram_end = dram + vram;
    build_map(t);
}

void tdo_hard_reset(tdo_t *t)
{
    if (t->verbose)
        hal_log("tdo: reset by the watchdog (pc %08X)", (unsigned)t->cpu.r[15]);
    u64 frame = t->frame;
    int line = t->line;
    u64 unmapped = t->unmapped_count;
    t->rom_at_zero = true;
    madam_reset(&t->madam);
    clio_reset(&t->clio);
    dsp_reset(&t->dsp);
    cel_reset(&t->cel);
    matrix_reset(&t->matrix);
    cdrom_reset(&t->cd, t->cd.disc != NULL);
    t->frame = frame;
    t->line = line;
    t->unmapped_count = unmapped;
    t->reset_pending = false;
    tdo_memory_config(t, 0x29);
    t->cpu.bus = (arm_bus_t){ .ctx = t, .read = bus_read, .write = bus_write, .map = t->map, .wmap = t->wmap };
    arm_reset(&t->cpu);
}

void tdo_reset(tdo_t *t)
{
    memset(t->dram, 0, TDO_DRAM_SIZE);
    memset(t->vram, 0, TDO_VRAM_SIZE);
    t->rom_at_zero = true;
    madam_reset(&t->madam);
    clio_reset(&t->clio);
    dsp_reset(&t->dsp);
    cel_reset(&t->cel);
    matrix_reset(&t->matrix);
    cdrom_reset(&t->cd, t->cd.disc != NULL);
    t->frame = 0;
    t->line = 0;
    t->unmapped_count = 0;
    tdo_memory_config(t, 0x29);        /* 2 MB of DRAM, 1 MB of VRAM */
    t->cpu.bus = (arm_bus_t){ .ctx = t, .read = bus_read, .write = bus_write, .map = t->map, .wmap = t->wmap };
    arm_reset(&t->cpu);
}

/* Clio's software reset: the CPU restarts at the ROM, mirrored at 0
 * again, while memory, video and the clock carry on. With clear_dipir
 * it is the reset that runs the disc checks (DIPIR). */
void tdo_soft_reset(tdo_t *t, bool clear_dipir)
{
    if (t->verbose)
        hal_log("tdo: soft reset%s (pc %08X)", clear_dipir ? " for DIPIR" : "",
                (unsigned)t->cpu.r[15] - 8);
    t->rom_at_zero = true;
    build_map(t);
    clio_soft_reset(t, clear_dipir);
    t->dsp.running = false;             /* the engines stop */
    t->cel.running = t->cel.paused = false;
    t->dsp.want_irq = false;
    t->cpu.soft_reset = true;
}

void tdo_insert_disc(tdo_t *t, disc_t *d)
{
    if (t->cd.disc)
        disc_close(t->cd.disc);
    t->cd.disc = d;
    cdrom_reset(&t->cd, d != NULL);
}

void tdo_change_disc(tdo_t *t, disc_t *d)
{
    tdo_insert_disc(t, d);
    /* the drive tells the host its media changed, with or without a disc:
     * Clio's DIPIR latch takes it from there */
    t->cd.media_access = true;
    if (t->verbose)
        hal_log("cd: %s", d ? "disc changed" : "tray open, no disc");
}

/* with --verbose, every address not emulated is logged the first time and
 * counted, for tdo_unmapped_report */
#define UNMAPPED_SLOTS 4096
static struct {
    u32 key;
    const char *what;
    u32 pc;
    u64 count;
} unmapped_seen[UNMAPPED_SLOTS];
static int unmapped_nseen;

void tdo_unmapped(tdo_t *t, const char *what, u32 addr, u32 value, bool write)
{
    t->unmapped_count++;
    t->unmapped_last = addr;
    if (!t->verbose)
        return;
    u32 key = addr ^ (write ? 1u : 0);
    for (int i = 0; i < unmapped_nseen; i++)
        if (unmapped_seen[i].key == key) {
            unmapped_seen[i].count++;
            return;
        }
    if (unmapped_nseen < UNMAPPED_SLOTS) {
        int i = unmapped_nseen++;
        unmapped_seen[i].key = key;
        unmapped_seen[i].what = what;
        unmapped_seen[i].pc = t->cpu.r[15] - 8;
        unmapped_seen[i].count = 1;
    }
    if (write)
        hal_log("%s: write %08X = %08X (pc %08X)", what, (unsigned)addr, (unsigned)value,
                (unsigned)t->cpu.r[15] - 8);
    else
        hal_log("%s: read %08X (pc %08X)", what, (unsigned)addr, (unsigned)t->cpu.r[15] - 8);
}

void tdo_unmapped_report(const tdo_t *t, int top)
{
    if (!t->verbose || !unmapped_nseen)
        return;
    bool shown[UNMAPPED_SLOTS] = { false };
    hal_log("most frequent accesses not emulated:");
    for (int n = 0; n < top; n++) {
        int best = -1;
        for (int i = 0; i < unmapped_nseen; i++)
            if (!shown[i] && (best < 0 || unmapped_seen[i].count > unmapped_seen[best].count))
                best = i;
        if (best < 0)
            break;
        shown[best] = true;
        u32 key = unmapped_seen[best].key;
        hal_log("  %10llu  %s %s %08X (first at pc %08X)", (unsigned long long)unmapped_seen[best].count,
                unmapped_seen[best].what, (key & 1) ? "write" : "read", (unsigned)(key & ~1u),
                (unsigned)unmapped_seen[best].pc);
    }
}

u32 tdo_read(tdo_t *t, u32 addr, unsigned size)
{
    if (addr < t->vram_end) {
        const u8 *p = addr < t->dram_end ? (t->rom_at_zero ? t->rom + (addr & 0xFFFFF)
                                                           : t->dram + (addr % TDO_DRAM_SIZE))
                                         : t->vram + ((addr - t->dram_end) % TDO_VRAM_SIZE);
        return be_read(p, size);
    }
    if (addr >= 0x03000000 && addr < 0x03100000)
        return be_read(t->rom + (addr & 0xFFFFF), size);
    if (addr >= 0x03140000 && addr < 0x03180000) {
        u32 v = t->nvram[(addr >> 2) & (TDO_NVRAM_SIZE - 1)];
        return size == 1 ? v : v;
    }
    if (addr >= 0x03180000 && addr < 0x031C0000)
        return 0;                       /* diagnostic port: nothing attached */
    if (addr >= 0x03200000 && addr < 0x03300000)
        return vdlp_sport_read(t, addr);
    if (addr >= 0x03300000 && addr < 0x03400000) {
        u32 v = madam_read(t, addr & 0xFFFFC);
        return size == 1 ? (v >> (8 * (3 - (addr & 3)))) & 0xFF : v;
    }
    if (addr >= 0x03400000 && addr < 0x03500000) {
        u32 v = clio_read(t, addr & 0xFFFFC);
        return size == 1 ? (v >> (8 * (3 - (addr & 3)))) & 0xFF : v;
    }
    tdo_unmapped(t, "unmapped", addr, 0, false);
    return 0;
}

void tdo_write(tdo_t *t, u32 addr, u32 v, unsigned size)
{
    if (addr < t->vram_end) {
        u8 *p = addr < t->dram_end ? t->dram + (addr % TDO_DRAM_SIZE)
                                   : t->vram + ((addr - t->dram_end) % TDO_VRAM_SIZE);
        be_write(p, v, size);
        if (t->watch.len && addr + size > t->watch.addr && addr < t->watch.addr + t->watch.len)
            watch_check(t, t->watch.in_cpu ? WATCH_CPU : WATCH_OTHER);
        return;
    }
    if (addr >= 0x03140000 && addr < 0x03180000) {
        t->nvram[(addr >> 2) & (TDO_NVRAM_SIZE - 1)] = (u8)v;
        return;
    }
    if (addr >= 0x03180000 && addr < 0x031C0000) {
        /* the diagnostic port; the first write also takes the ROM away
         * from address 0 */
        if (t->rom_at_zero) {
            t->rom_at_zero = false;
            build_map(t);
        }
        return;
    }
    if (addr >= 0x03200000 && addr < 0x03300000) {
        vdlp_sport_write(t, addr, v);
        return;
    }
    if (addr >= 0x03300000 && addr < 0x03400000) {
        madam_write(t, addr & 0xFFFFC, v);
        return;
    }
    if (addr >= 0x03400000 && addr < 0x03500000) {
        clio_write(t, addr & 0xFFFFC, v);
        return;
    }
    tdo_unmapped(t, "unmapped", addr, v, true);
}

/* With a breakpoint set the ARM goes one instruction at a time; reaching
 * it ends the call in the middle of the field, and the next call goes on
 * from there (see tdo_break). */
static bool run_cpu(tdo_t *t, int cycles, int *done)
{
    *done = cycles;
    if (t->trace || t->brk.on) {
        for (s64 left = cycles; left > 0;) {
            u32 pc = t->cpu.r[15];
            if (t->brk.on && pc == t->brk.pc && !t->brk.skip) {
                t->brk.hit = true;
                t->brk.skip = true;
                *done = cycles - (int)left;
                return true;
            }
            t->brk.skip = false;
            if (t->trace) {
                char text[128];
                arm_dasm(pc, tdo_read(t, pc, 4), text, sizeof text);
                hal_log("%08X: %08X  %s", (unsigned)pc, (unsigned)tdo_read(t, pc, 4), text);
            }
            t->watch.in_cpu = true;
            int n = arm_step(&t->cpu);
            t->watch.in_cpu = false;
            t->cpu.total += (u64)n;
            left -= n;
        }
        return false;
    }
    t->watch.in_cpu = true;
    arm_run(&t->cpu, cycles);
    t->watch.in_cpu = false;
    return false;
}

void tdo_break(tdo_t *t, bool on, u32 pc)
{
    t->brk.on = on;
    t->brk.pc = pc;
    t->brk.hit = false;
    t->brk.skip = false;
}

void tdo_run_frame(tdo_t *t)
{
    /* two fields make a frame on the console; one field is drawn here per
     * call, which is what the games pace themselves by (VINT each field) */
    bool resume = t->brk.paused;
    t->brk.paused = false;
    t->brk.hit = false;
    for (int line = resume ? t->line : 0; line < TDO_LINES; line++) {
        t->line = line;
        bool watch = t->watch.len != 0;
        int slice = TDO_LINE_CYCLES;
        if (resume) {
            /* the line's machinery ran before the pause */
            slice = t->brk.slice;
            resume = false;
        } else {
            if (line == 0) {
                madam_field(t);
                if (watch) watch_check(t, WATCH_MADAM);
            }
            clio_line(t, line, (int)(t->frame & 1));
            vdlp_line(t, line);
            cdrom_tick(t);
            if (watch) watch_check(t, WATCH_CD);
            dsp_line(t);
            if (watch) watch_check(t, WATCH_DSP);
        }
        while (slice > 0) {
            int run = slice > 64 ? 64 : slice, done;
            bool hit = run_cpu(t, run, &done);
            if (watch) watch_check(t, WATCH_CPU_SIDE);
            clio_tick(t, done);
            slice -= done;
            if (t->reset_pending)
                tdo_hard_reset(t);
            if (hit) {
                t->brk.paused = true;
                t->brk.slice = slice;
                return;
            }
        }
    }
    vdlp_frame_end(t);
    t->frame++;
}

/* ---- save states ------------------------------------------------------------ */

#define STATE_MAGIC "SEIDOST1"

bool tdo_state_save(tdo_t *t, const char *path, char *err, size_t errcap)
{
    size_t size = 8 + sizeof(tdo_t) + TDO_DRAM_SIZE + TDO_VRAM_SIZE + TDO_NVRAM_SIZE;
    u8 *buf = malloc(size);
    if (!buf) {
        snprintf(err, errcap, "out of memory");
        return false;
    }
    u8 *p = buf;
    memcpy(p, STATE_MAGIC, 8); p += 8;
    memcpy(p, t, sizeof *t); p += sizeof *t;
    memcpy(p, t->dram, TDO_DRAM_SIZE); p += TDO_DRAM_SIZE;
    memcpy(p, t->vram, TDO_VRAM_SIZE); p += TDO_VRAM_SIZE;
    memcpy(p, t->nvram, TDO_NVRAM_SIZE);
    bool ok = hal_file_save(path, buf, size);
    free(buf);
    if (!ok)
        snprintf(err, errcap, "cannot write %s", path);
    return ok;
}

bool tdo_state_load(tdo_t *t, const char *path, char *err, size_t errcap)
{
    hal_file_t *f = hal_file_open(path, err, errcap);
    if (!f)
        return false;
    size_t size = 8 + sizeof(tdo_t) + TDO_DRAM_SIZE + TDO_VRAM_SIZE + TDO_NVRAM_SIZE;
    if (hal_file_size(f) != (s64)size) {
        hal_file_close(f);
        snprintf(err, errcap, "%s: not a state of this build", path);
        return false;
    }
    u8 *buf = malloc(size);
    if (!buf || !hal_file_read(f, 0, buf, size) || memcmp(buf, STATE_MAGIC, 8)) {
        free(buf);
        hal_file_close(f);
        snprintf(err, errcap, "%s: cannot read the state", path);
        return false;
    }
    hal_file_close(f);
    /* keep what belongs to this run: memory blocks, the disc, the options */
    u8 *dram = t->dram, *vram = t->vram, *rom = t->rom, *nvram = t->nvram;
    disc_t *disc = t->cd.disc;
    bool verbose = t->verbose, trace = t->trace;
    u16 pad = t->pad;
    const u8 *p = buf + 8;
    memcpy(t, p, sizeof *t); p += sizeof *t;
    t->dram = dram; t->vram = vram; t->rom = rom; t->nvram = nvram;
    t->cd.disc = disc;
    t->verbose = verbose; t->trace = trace; t->pad = pad;
    t->watch.len = 0;           /* a watch does not come back with a state */
    t->brk.on = t->brk.paused = t->brk.hit = false;
    memcpy(t->dram, p, TDO_DRAM_SIZE); p += TDO_DRAM_SIZE;
    memcpy(t->vram, p, TDO_VRAM_SIZE); p += TDO_VRAM_SIZE;
    memcpy(t->nvram, p, TDO_NVRAM_SIZE);
    free(buf);
    build_map(t);
    t->cpu.bus = (arm_bus_t){ .ctx = t, .read = bus_read, .write = bus_write, .map = t->map, .wmap = t->wmap };
    return true;
}
