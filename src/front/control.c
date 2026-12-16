/* Control mode, see control.h. */
#include "control.h"
#include "hal.h"
#include "png.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQ_MAX  (64 * 1024)
#define OUT_MAX  (1024 * 1024)
#define NO_IRQ_FRAMES 600

struct control {
    hal_ctl_t *ch;
    char dir[512];
    bool realtime, quit;

    char req[REQ_MAX];
    char *next;                 /* the next line of the request, NULL = none running */
    bool running;
    int  left;                  /* frames the current command still runs */
    u16  held, pressed;         /* buttons, PAD_* bits set = pressed */
    u64  start_frame;

    char out[OUT_MAX];          /* what the commands printed, as JSON strings */
    size_t outlen;
    char anomaly[256];
    char game[128];             /* "id" and "needs" of the disc, as JSON */

    /* watchdog */
    u32  hash;
    u64  still_since;
    bool black;
    u64  irq_count, irq_frame;
    u64  illegal_seen;
    unsigned watch_seen;        /* watch hits already reported */
};

static void out_add(control_t *c, const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);

    size_t need = strlen(line) * 2 + 8;
    if (c->outlen + need >= OUT_MAX)
        return;
    char *o = c->out + c->outlen;
    if (c->outlen)
        *o++ = ',';
    *o++ = '"';
    for (const char *s = line; *s; s++) {
        if (*s == '"' || *s == '\\')
            *o++ = '\\';
        *o++ = (*s == '\n' || *s == '\t') ? ' ' : *s;
    }
    *o++ = '"';
    *o = 0;
    c->outlen = (size_t)(o - c->out);
}

control_t *control_open(const char *dir, bool realtime, char *err, size_t errcap)
{
    control_t *c = calloc(1, sizeof *c);
    if (!c) {
        snprintf(err, errcap, "out of memory");
        return NULL;
    }
    snprintf(c->dir, sizeof c->dir, "%s", dir);
    char path[600];
    snprintf(path, sizeof path, "%s/seido.sock", dir);
    c->ch = hal_ctl_open(path, err, errcap);
    if (!c->ch) {
        free(c);
        return NULL;
    }
    c->realtime = realtime;
    return c;
}

void control_close(control_t *c)
{
    if (!c)
        return;
    hal_ctl_close(c->ch);
    free(c);
}

bool control_paused(const control_t *c) { return !c->running; }
bool control_realtime(const control_t *c) { return c->realtime; }
bool control_quit(const control_t *c) { return c->quit; }

u16 control_pad(const control_t *c)
{
    return (u16)~(c->held | c->pressed);
}

/* Button names to pad bits (set = pressed). "start" is P, "stop" is X. */
static bool parse_buttons(const char *s, u16 *mask)
{
    static const struct { const char *name; u16 bit; } names[] = {
        { "right", PAD_RIGHT }, { "left", PAD_LEFT }, { "down", PAD_DOWN }, { "up", PAD_UP },
        { "p", PAD_P }, { "start", PAD_P }, { "a", PAD_A }, { "b", PAD_B }, { "c", PAD_C },
        { "x", PAD_X }, { "stop", PAD_X }, { "l", PAD_L }, { "r", PAD_R },
    };
    *mask = 0;
    if (!strcmp(s, "none"))
        return true;
    while (*s) {
        size_t n = strcspn(s, "+,");
        bool found = false;
        for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
            if (strlen(names[i].name) == n && !strncmp(s, names[i].name, n)) {
                *mask |= names[i].bit;
                found = true;
            }
        if (!found)
            return false;
        s += n;
        if (*s)
            s++;
    }
    return true;
}

static void file_path(const control_t *c, const char *name, char *out, size_t cap)
{
    if (name[0] == '/')
        snprintf(out, cap, "%s", name);
    else
        snprintf(out, cap, "%s/%s", c->dir, name);
}

static bool shot(control_t *c, tdo_t *t, const char *name)
{
    char path[1024];
    file_path(c, name, path, sizeof path);
    if (t->out_w <= 0 || t->out_h <= 0) {
        out_add(c, "shot: no complete frame yet");
        return false;
    }
    if (!png_save(path, t->out, TDO_MAX_W, t->out_w, t->out_h)) {
        out_add(c, "shot: cannot write %s", path);
        return false;
    }
    out_add(c, "shot %s %dx%d", path, t->out_w, t->out_h);
    return true;
}

static void send_reply(control_t *c, tdo_t *t)
{
    static char reply[OUT_MAX + 4096];
    const arm_t *a = &t->cpu;
    char anomaly[300];
    if (c->anomaly[0])
        snprintf(anomaly, sizeof anomaly, "\"%s\"", c->anomaly);
    else
        snprintf(anomaly, sizeof anomaly, "null");
    int n = snprintf(reply, sizeof reply,
        "{\"frame\": %llu, \"ran\": %llu, \"anomaly\": %s,\n"
        " \"picture\": {\"width\": %d, \"height\": %d, \"still_frames\": %llu, \"black\": %s},\n"
        " \"cpu\": {\"pc\": \"%08X\", \"lr\": \"%08X\", \"cpsr\": \"%08X\", \"interrupts\": %llu, "
        "\"illegal\": %llu, \"swi\": %llu, \"last_swi\": \"%06X\"},\n"
        " \"clio\": {\"irq0\": \"%08X\", \"mask0\": \"%08X\", \"irq1\": \"%08X\", \"mask1\": \"%08X\"},\n"
        " \"madam\": {\"vdl\": \"%08X\", \"cel_lists\": %llu, \"cels\": %llu},\n"
        " \"cd\": {\"status\": \"%02X\", \"commands\": %u, \"last_command\": \"%02X\", \"fad\": %u},\n"
        " \"unmapped\": %llu, \"unmapped_last\": \"%08X\", \"held\": \"%04X\",\n"
        " \"game\": %s,\n"
        " \"out\": [%s]}\n",
        (unsigned long long)t->frame, (unsigned long long)(t->frame - c->start_frame), anomaly,
        t->out_w, t->out_h, (unsigned long long)(t->frame - c->still_since),
        c->black ? "true" : "false",
        (unsigned)(a->r[15]), (unsigned)a->r[14], (unsigned)a->cpsr, (unsigned long long)a->interrupts,
        (unsigned long long)a->illegal, (unsigned long long)a->swis, (unsigned)a->last_swi,
        (unsigned)t->clio.irq0, (unsigned)t->clio.mask0, (unsigned)t->clio.irq1, (unsigned)t->clio.mask1,
        (unsigned)t->madam.regs[0x580 >> 2], (unsigned long long)t->cel.lists, (unsigned long long)t->cel.cels,
        t->cd.drive_status, (unsigned)t->cd.commands, t->cd.last_command, (unsigned)t->cd.read_fad,
        (unsigned long long)t->unmapped_count, (unsigned)t->unmapped_last,
        (unsigned)(c->held | c->pressed), c->game[0] ? c->game : "null", c->out);
    if (n < 0)
        n = 0;
    if ((size_t)n >= sizeof reply)
        n = (int)sizeof reply - 1;
    hal_ctl_reply(c->ch, reply, (size_t)n);
    c->running = false;
    c->next = NULL;
    c->left = 0;
    c->pressed = 0;
}

/* lists the watch hits from FROM on, as "frame line source pc addr old>new" */
static void report_hits(control_t *c, tdo_t *t, unsigned from)
{
    unsigned n = t->watch.nhits < TDO_WATCH_HITS ? t->watch.nhits : TDO_WATCH_HITS;
    for (unsigned i = from; i < n; i++) {
        const tdo_watch_hit_t *h = &t->watch.hits[i];
        out_add(c, "frame %llu line %d %s pc %08X: %08X %02X>%02X", (unsigned long long)h->frame, h->line,
                tdo_watch_source(h->source), (unsigned)h->pc, (unsigned)h->addr, h->old, h->now);
    }
    if (t->watch.nhits > n && from <= n)
        out_add(c, "and %u more", t->watch.nhits - n);
}

/* Runs commands until one needs frames to go by, or the request ends. */
static void advance(control_t *c, tdo_t *t)
{
    while (c->running && c->left == 0) {
        c->pressed = 0;
        if (!c->next || !*c->next) {
            send_reply(c, t);
            return;
        }
        char *line = c->next;
        size_t len = strcspn(line, "\n;");
        c->next = line[len] ? line + len + 1 : line + len;
        line[len] = 0;

        char cmd[32] = "", a1[600] = "", a2[64] = "", a3[16] = "";
        int k = sscanf(line, " %31s %599s %63s %15s", cmd, a1, a2, a3);
        if (k <= 0 || cmd[0] == '#')
            continue;
        for (char *p = cmd; *p; p++)
            if (*p >= 'A' && *p <= 'Z') *p = (char)(*p + 32);
        for (char *p = a1; *p && (!strcmp(cmd, "hold") || !strcmp(cmd, "press") || !strcmp(cmd, "speed")); p++)
            if (*p >= 'A' && *p <= 'Z') *p = (char)(*p + 32);

        if (!strcmp(cmd, "step")) {
            c->left = k >= 2 ? atoi(a1) : 1;
        } else if (!strcmp(cmd, "hold")) {
            if (k < 2 || !parse_buttons(a1, &c->held)) {
                out_add(c, "hold: unknown buttons '%s'", a1);
                c->next = NULL;
            }
        } else if (!strcmp(cmd, "press")) {
            u16 mask;
            if (k < 2 || !parse_buttons(a1, &mask)) {
                out_add(c, "press: unknown buttons '%s'", a1);
                c->next = NULL;
            } else {
                c->left = k >= 3 ? atoi(a2) : 6;
                c->pressed = mask;
            }
        } else if (!strcmp(cmd, "shot")) {
            shot(c, t, k >= 2 ? a1 : "screen.png");
        } else if (!strcmp(cmd, "peek") && k >= 3) {
            u32 addr = (u32)strtoul(a1, NULL, 16);
            unsigned n = (unsigned)strtoul(a2, NULL, 0);
            if (n > 4096) n = 4096;
            for (unsigned i = 0; i < n; i += 16) {
                char hex[64];
                int h = 0;
                for (unsigned j = i; j < n && j < i + 16; j++)
                    h += snprintf(hex + h, sizeof hex - (size_t)h, "%02X", tdo_read(t, addr + j, 1) & 0xFF);
                out_add(c, "%08X %s", (unsigned)(addr + i), hex);
            }
        } else if (!strcmp(cmd, "poke") && k >= 3) {
            unsigned size = k >= 4 ? (unsigned)atoi(a3) : 1;
            if (size != 1 && size != 2 && size != 4) size = 1;
            tdo_write(t, (u32)strtoul(a1, NULL, 16), (u32)strtoul(a2, NULL, 16), size);
        } else if (!strcmp(cmd, "save") || !strcmp(cmd, "load")) {
            char path[1024], err[256] = "";
            file_path(c, k >= 2 ? a1 : "state", path, sizeof path);
            bool save = cmd[0] == 's';
            if (save ? tdo_state_save(t, path, err, sizeof err)
                     : tdo_state_load(t, path, err, sizeof err)) {
                out_add(c, "%s %s", save ? "saved" : "loaded", path);
                if (!save) {
                    c->still_since = t->frame;
                    c->irq_count = t->cpu.interrupts;
                    c->irq_frame = t->frame;
                    c->illegal_seen = t->cpu.illegal;
                    c->start_frame = t->frame;
                }
            } else {
                out_add(c, "%s: %s", cmd, err);
                c->next = NULL;
            }
        } else if (!strcmp(cmd, "watch") && k >= 2) {
            u32 len = k >= 3 ? (u32)strtoul(a2, NULL, 0) : 4;
            tdo_watch(t, (u32)strtoul(a1, NULL, 16), len);
            c->watch_seen = 0;
            if (t->watch.len)
                out_add(c, "watching %08X, %u bytes", (unsigned)t->watch.addr, (unsigned)t->watch.len);
            else
                out_add(c, "not watching");
        } else if (!strcmp(cmd, "break") && k >= 2) {
            bool off = !strcmp(a1, "off");
            tdo_break(t, !off, off ? 0 : (u32)strtoul(a1, NULL, 16));
            out_add(c, off ? "no breakpoint" : "breakpoint at %08X", (unsigned)t->brk.pc);
        } else if (!strcmp(cmd, "eject")) {
            tdo_change_disc(t, NULL);
            out_add(c, "tray open, no disc");
        } else if (!strcmp(cmd, "disc") && k >= 2) {
            /* the rest of the line is the path, spaces and all */
            char *path = line + strspn(line, " \t") + 4;
            path += strspn(path, " \t");
            char err[256] = "";
            disc_t *d = disc_open(path, err, sizeof err);
            if (d) {
                tdo_change_disc(t, d);
                out_add(c, "disc %s", path);
            } else {
                out_add(c, "disc: %s: %s", path, err);
                c->next = NULL;
            }
        } else if (!strcmp(cmd, "regs")) {
            const arm_t *r = &t->cpu;
            for (int i = 0; i < 16; i += 4)
                out_add(c, "R%-2d=%08X R%-2d=%08X R%-2d=%08X R%-2d=%08X", i, (unsigned)r->r[i], i + 1,
                        (unsigned)r->r[i + 1], i + 2, (unsigned)r->r[i + 2], i + 3, (unsigned)r->r[i + 3]);
            out_add(c, "CPSR=%08X", (unsigned)r->cpsr);
        } else if (!strcmp(cmd, "hits")) {
            report_hits(c, t, 0);
        } else if (!strcmp(cmd, "speed") && k >= 2) {
            c->realtime = strcmp(a1, "max") != 0;
        } else if (!strcmp(cmd, "status")) {
            /* the answer has it */
        } else if (!strcmp(cmd, "quit")) {
            c->quit = true;
            send_reply(c, t);
            return;
        } else {
            out_add(c, "unknown command: %s", line);
            c->next = NULL;
        }
    }
}

void control_poll(control_t *c, tdo_t *t, int timeout_ms)
{
    if (c->running)
        return;
    int n = hal_ctl_wait(c->ch, c->req, sizeof c->req, timeout_ms);
    if (n < 0)
        return;
    c->next = c->req;
    c->running = true;
    c->left = 0;
    c->outlen = 0;
    c->out[0] = 0;
    c->anomaly[0] = 0;
    c->start_frame = t->frame;
    advance(c, t);
}

static bool in_memory(const tdo_t *t, u32 pc)
{
    return pc < t->vram_end || (pc >= 0x03000000 && pc < 0x03100000);
}

static void watchdog(control_t *c, tdo_t *t)
{
    u32 h = 2166136261u;
    bool black = true;
    for (int y = 0; y < t->out_h; y += 4)
        for (int x = 0; x < t->out_w; x += 4) {
            u32 p = t->out[y * TDO_MAX_W + x];
            h = (h ^ p) * 16777619u;
            black &= p == 0;
        }
    if (h != c->hash) {
        c->hash = h;
        c->still_since = t->frame;
    }
    c->black = black;

    if (t->cpu.interrupts != c->irq_count) {
        c->irq_count = t->cpu.interrupts;
        c->irq_frame = t->frame;
    }
    if (c->anomaly[0])
        return;
    if (t->cpu.illegal != c->illegal_seen) {
        c->illegal_seen = t->cpu.illegal;
        snprintf(c->anomaly, sizeof c->anomaly, "ARM ran an undefined instruction at %08X (%08X)",
                 (unsigned)t->cpu.illegal_pc, (unsigned)t->cpu.illegal_op);
        return;
    }
    u32 pc = t->cpu.r[15];
    if (!in_memory(t, pc)) {
        snprintf(c->anomaly, sizeof c->anomaly, "ARM runs outside memory, PC %08X", (unsigned)pc);
        return;
    }
    if (t->frame - c->irq_frame == NO_IRQ_FRAMES)
        snprintf(c->anomaly, sizeof c->anomaly, "ARM took no interrupt for %d frames, PC %08X",
                 NO_IRQ_FRAMES, (unsigned)pc);
}

void control_frame(control_t *c, tdo_t *t)
{
    if (t->brk.hit) {
        /* the frame stopped at the breakpoint: say where, end the step */
        const arm_t *r = &t->cpu;
        out_add(c, "break at %08X, frame %llu line %d", (unsigned)r->r[15], (unsigned long long)t->frame, t->line);
        for (int i = 0; i < 16; i += 4)
            out_add(c, "R%-2d=%08X R%-2d=%08X R%-2d=%08X R%-2d=%08X", i, (unsigned)r->r[i], i + 1,
                    (unsigned)r->r[i + 1], i + 2, (unsigned)r->r[i + 2], i + 3, (unsigned)r->r[i + 3]);
        t->brk.hit = false;
        if (c->running) {
            c->left = 0;
            c->next = NULL;
            send_reply(c, t);
        }
        return;
    }
    bool had = c->anomaly[0] != 0;
    watchdog(c, t);
    if (!c->running)
        return;
    if (!had && c->anomaly[0]) {
        shot(c, t, "anomaly.png");
        char path[1024], err[256];
        file_path(c, "anomaly.state", path, sizeof path);
        if (tdo_state_save(t, path, err, sizeof err))
            out_add(c, "saved %s", path);
        send_reply(c, t);
        return;
    }
    if (t->watch.len && t->watch.nhits > c->watch_seen && c->left > 0) {
        /* a change to the watched memory ends the step */
        report_hits(c, t, c->watch_seen);
        /* start over, so a long watch never runs out of room */
        t->watch.nhits = 0;
        c->watch_seen = 0;
        c->left = 0;
        c->next = NULL;
        send_reply(c, t);
        return;
    }
    if (c->left > 0 && --c->left == 0)
        advance(c, t);
}

void control_set_game(control_t *c, const char *id, const char *needs)
{
    char n[64] = "null";
    if (needs)
        snprintf(n, sizeof n, "\"%.60s\"", needs);
    snprintf(c->game, sizeof c->game, "{\"id\": \"%.24s\", \"needs\": %s}", id, n);
}
