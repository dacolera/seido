/* Seido: command line front end. */
#include "tdo.h"
#include "disc.h"
#include "hal.h"
#include "sound.h"
#include "control.h"
#include "png.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void usage(void)
{
    fputs(
        "Seido, experimental 3DO Interactive Multiplayer emulator\n"
        "\n"
        "  seido --bios FILE [options]        boot from a BIOS image (1 MB, FZ-1 or FZ-10)\n"
        "  seido --dasm FILE [HEXBASE]        disassemble a raw ARM binary (big-endian)\n"
        "  seido --disc-info FILE [--verify]  show a disc image (CHD, CUE/BIN, ISO)\n"
        "  seido --send DIR COMMAND...        send commands to an emulator in control mode\n"
        "                                     and print its answer (exit 2 on an anomaly)\n"
        "\n"
        "options:\n"
        "  --disc FILE  disc image to put in the drive (CHD, CUE/BIN or ISO); given more\n"
        "               than once, F2 in the window opens the tray and F2 again\n"
        "               closes it on the next one\n"
        "  --frames N   run until video frame N (default 600 without a window)\n"
        "  --window     open a window and play (Esc quits)\n"
        "               arrows, Enter = P, Z X C = A B C, A or Backspace = X, Q W = L R\n"
        "  --fullscreen like --window, covering the whole screen\n"
        "  --stall-exit N  quit when the picture has not changed for N seconds\n"
        "  --autoplay   press buttons without anyone at the keyboard: A and C in turns, P\n"
        "               now and then and whenever the picture stops\n"
        "  --nvram FILE keep the NVRAM (game saves) in FILE; with --window it is kept in\n"
        "               the user's data directory unless --no-nvram is given\n"
        "  --volume N   sound volume with --window, 0 to 100 (default 100, 0 = no sound)\n"
        "  --latency MS time between the console making a sound and the speaker playing it,\n"
        "               20 to 250 (default 60)\n"
        "  --pad F:HEX  from video frame F on, pad 1 reads HEX (active low, FFFF = idle);\n"
        "               may be given several times, in frame order\n"
        "  --ppm FILE   save the last complete frame as a PPM image\n"
        "  --png FILE   save the last complete frame as a PNG image\n"
        "  --state FILE start from a save state (made in control mode with save)\n"
        "  --wav FILE   record the sound output (44.1 kHz, 16 bit, stereo)\n"
        "  --trace      print every instruction run (with --frames, best kept small)\n"
        "  --verbose    log accesses to registers and addresses not emulated yet\n"
        "  --control DIR  control mode: wait for commands at DIR/seido.sock (see --send);\n"
        "               step N, hold BUTTONS, press BUTTONS [N], shot [FILE], peek ADDR LEN,\n"
        "               poke ADDR VALUE [SIZE], save [FILE], load [FILE], speed real|max,\n"
        "               watch ADDR [LEN] (a step stops when that memory changes and\n"
        "               says who changed it), hits, regs, break ADDR|off (a step stops\n"
        "               before the ARM runs ADDR), eject, disc FILE (change discs),\n"
        "               status, quit\n",
        stderr);
}

static u8 *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len < 0) { fclose(f); return NULL; }
    u8 *buf = malloc((size_t)len + 1);
    if (buf && fread(buf, 1, (size_t)len, f) != (size_t)len) { free(buf); buf = NULL; }
    fclose(f);
    *size = (size_t)len;
    return buf;
}

static int do_dasm(const char *path, u32 base)
{
    size_t size;
    u8 *buf = read_file(path, &size);
    if (!buf) { fprintf(stderr, "cannot read %s\n", path); return 1; }
    for (size_t i = 0; i + 3 < size; i += 4) {
        char text[128];
        u32 op = be_read(buf + i, 4);
        arm_dasm(base + (u32)i, op, text, sizeof text);
        printf("%08X: %08X  %s\n", (unsigned)(base + i), (unsigned)op, text);
    }
    free(buf);
    return 0;
}

static void wav_header(FILE *f, u32 frames)
{
    u8 h[44] = "RIFF....WAVEfmt ";
    u32 bytes = frames * 4;
    h[4] = (u8)(bytes + 36); h[5] = (u8)((bytes + 36) >> 8); h[6] = (u8)((bytes + 36) >> 16); h[7] = (u8)((bytes + 36) >> 24);
    h[16] = 16; h[20] = 1; h[22] = 2;
    h[24] = 0x44; h[25] = 0xAC;               /* 44100 */
    h[28] = 0x10; h[29] = 0xB1; h[30] = 0x02; /* 176400 bytes per second */
    h[32] = 4; h[34] = 16;
    memcpy(h + 36, "data", 4);
    h[40] = (u8)bytes; h[41] = (u8)(bytes >> 8); h[42] = (u8)(bytes >> 16); h[43] = (u8)(bytes >> 24);
    fseek(f, 0, SEEK_SET);
    fwrite(h, 1, sizeof h, f);
}

/* The volume header of a 3DO disc (Opera file system): a record of type 1
 * with five 0x5A bytes, then the volume's name. */
static bool disc_label(disc_t *d, char *out, size_t cap)
{
    u8 sec[DISC_SECTOR_SIZE];
    if (!disc_read_sector(d, 150, sec))
        return false;
    const u8 *p = sec + 16;
    if (p[0] != 1 || memcmp(p + 1, "\x5A\x5A\x5A\x5A\x5A", 5))
        return false;
    snprintf(out, cap, "%.32s", (const char *)p + 0x28);
    return true;
}

static int do_disc_info(const char *path, bool verify)
{
    char err[256] = "";
    disc_t *d = disc_open(path, err, sizeof err);
    if (!d) { fprintf(stderr, "%s: %s\n", path, err); return 1; }

    printf("%d tracks, lead-out at FAD %u\n", disc_track_count(d), (unsigned)disc_leadout_fad(d));
    for (int i = 0; i < disc_track_count(d); i++) {
        const disc_track_t *t = disc_track(d, i);
        printf("  track %2d  %-5s  FAD %6u  (%u sectors)\n", t->number, t->audio ? "audio" : "data",
               (unsigned)t->fad, (unsigned)t->frames);
    }
    char label[40];
    if (disc_label(d, label, sizeof label))
        printf("3DO volume \"%s\"\n", label);
    else
        printf("no 3DO volume header in the first sector\n");

    int rc = 0;
    if (verify) {
        u32 hunks = 0, unsupported = 0;
        long bad = disc_verify(d, &hunks, &unsupported);
        if (bad < 0) {
            printf("verify: only CHD images carry checksums\n");
        } else {
            printf("verify: %u hunks, %ld bad, %u skipped (codec not known)\n",
                   (unsigned)hunks, bad, (unsigned)unsupported);
            rc = bad ? 1 : 0;
        }
    }
    disc_close(d);
    return rc;
}

static int do_send(const char *dir, int n, char **cmds)
{
    char path[1024], req[16384];
    size_t len = 0;
    snprintf(path, sizeof path, "%s/seido.sock", dir);
    for (int i = 0; i < n && len < sizeof req - 2; i++)
        len += (size_t)snprintf(req + len, sizeof req - len, "%s\n", cmds[i]);
    if (len >= sizeof req)
        len = sizeof req - 1;
    char *reply = NULL;
    size_t rlen = 0;
    if (!hal_ctl_request(path, req, len, &reply, &rlen)) {
        fprintf(stderr, "nobody is listening at %s\n", path);
        return 3;
    }
    fwrite(reply, 1, rlen, stdout);
    int code = strstr(reply, "\"anomaly\": null") ? 0 : 2;
    free(reply);
    return code;
}

static u32 picture_hash(const tdo_t *t)
{
    u32 h = 2166136261u;
    for (int y = 0; y < t->out_h; y += 4)
        for (int x = 0; x < t->out_w; x += 4)
            h = (h ^ t->out[y * TDO_MAX_W + x]) * 16777619u;
    return h;
}

/* For play: the disc image goes into memory before the console runs on,
 * so that a seek of the drive never holds up a frame. */
static void preload_disc(disc_t *d)
{
    if (!d)
        return;
    struct timespec a, b;
    timespec_get(&a, TIME_UTC);
    s64 n = disc_preload(d);
    timespec_get(&b, TIME_UTC);
    if (n > 0)
        fprintf(stderr, "disc: %lld MB read into memory in %.1f s\n", (long long)(n >> 20),
                (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9);
}

int main(int argc, char **argv)
{
    if (!hal_platform_init()) {
        fprintf(stderr, "this platform cannot run the emulator\n");
        return 1;
    }
    const char *bios = NULL, *ppm = NULL, *png = NULL, *disc = NULL, *wav = NULL;
    const char *control_dir = NULL, *state_path = NULL, *nvram_arg = NULL;
    u64 frames = 0;
    bool trace = false, verbose = false, use_window = false, fullscreen = false, autoplay = false;
    bool no_nvram = false;
    int stall_exit = 0, volume = 100, latency = SOUND_LATENCY_MS;
    struct { u64 frame; u16 pad; } script[64];
    int nscript = 0, script_pos = 0;
    const char *discs[16];
    int ndiscs = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--send") && i + 1 < argc)
            return do_send(argv[i + 1], argc - i - 2, argv + i + 2);
        else if (!strcmp(argv[i], "--dasm") && i + 1 < argc)
            return do_dasm(argv[i + 1], i + 2 < argc ? (u32)strtoul(argv[i + 2], NULL, 16) : 0);
        else if (!strcmp(argv[i], "--disc-info") && i + 1 < argc)
            return do_disc_info(argv[i + 1], i + 2 < argc && !strcmp(argv[i + 2], "--verify"));
        else if (!strcmp(argv[i], "--control") && i + 1 < argc) control_dir = argv[++i];
        else if (!strcmp(argv[i], "--bios") && i + 1 < argc) bios = argv[++i];
        else if (!strcmp(argv[i], "--disc") && i + 1 < argc) {
            if (ndiscs < 16)
                discs[ndiscs++] = argv[i + 1];
            if (!disc)
                disc = argv[i + 1];
            i++;
        }
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) ppm = argv[++i];
        else if (!strcmp(argv[i], "--png") && i + 1 < argc) png = argv[++i];
        else if (!strcmp(argv[i], "--state") && i + 1 < argc) state_path = argv[++i];
        else if (!strcmp(argv[i], "--wav") && i + 1 < argc) wav = argv[++i];
        else if (!strcmp(argv[i], "--nvram") && i + 1 < argc) nvram_arg = argv[++i];
        else if (!strcmp(argv[i], "--no-nvram")) no_nvram = true;
        else if (!strcmp(argv[i], "--pad") && i + 1 < argc && nscript < 64) {
            char *sep = NULL;
            script[nscript].frame = strtoull(argv[++i], &sep, 0);
            script[nscript++].pad = (u16)(*sep == ':' ? strtoul(sep + 1, NULL, 16) : 0xFFFF);
        }
        else if (!strcmp(argv[i], "--trace")) trace = true;
        else if (!strcmp(argv[i], "--verbose")) verbose = true;
        else if (!strcmp(argv[i], "--window")) use_window = true;
        else if (!strcmp(argv[i], "--fullscreen")) use_window = fullscreen = true;
        else if (!strcmp(argv[i], "--stall-exit") && i + 1 < argc) stall_exit = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--autoplay")) autoplay = true;
        else if (!strcmp(argv[i], "--volume") && i + 1 < argc) volume = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--latency") && i + 1 < argc) latency = atoi(argv[++i]);
        else { usage(); return 1; }
    }
    if (!bios) { usage(); return 1; }

    size_t rom_size = 0;
    u8 *rom = read_file(bios, &rom_size);
    if (!rom || rom_size < 0x80000) {
        fprintf(stderr, "cannot load BIOS %s (need a 1 MB image)\n", bios);
        return 1;
    }
    char err[256] = "";
    tdo_t *t = tdo_create(rom, rom_size, err, sizeof err);
    free(rom);
    if (!t) { fprintf(stderr, "%s\n", err); return 1; }
    t->verbose = verbose;
    t->trace = trace;

    char label[40] = "";
    int disc_pos = 0;
    if (disc) {
        disc_t *d = disc_open(disc, err, sizeof err);
        if (!d) { fprintf(stderr, "%s: %s\n", disc, err); return 1; }
        disc_label(d, label, sizeof label);
        tdo_insert_disc(t, d);
    }

    /* The NVRAM lives on between runs when playing in a window, or when a
     * file is named. Runs that only make pictures start from an empty one,
     * so that they always give the same frames. */
    char nvram_path[1024] = "";
    static u8 nvram_saved[TDO_NVRAM_SIZE], nvram_seen[TDO_NVRAM_SIZE];
    if (!no_nvram && nvram_arg)
        snprintf(nvram_path, sizeof nvram_path, "%s", nvram_arg);
    else if (!no_nvram && use_window && !hal_data_path("nvram.bin", nvram_path, sizeof nvram_path))
        fprintf(stderr, "NVRAM: no data directory, saves are lost on exit\n");
    if (*nvram_path) {
        hal_file_t *f = hal_file_open(nvram_path, err, sizeof err);
        bool loaded = f && hal_file_size(f) == TDO_NVRAM_SIZE && hal_file_read(f, 0, t->nvram, TDO_NVRAM_SIZE);
        if (loaded && tdo_nvram_valid(t->nvram)) {
            fprintf(stderr, "NVRAM: %s\n", nvram_path);
        } else {
            /* a file the system never formatted (older versions of the
             * emulator left it blank) starts over as a factory one */
            tdo_nvram_format(t->nvram);
            fprintf(stderr, "NVRAM: %s (%s)\n", nvram_path, loaded ? "not formatted, formatted now" : "new");
        }
        if (f)
            hal_file_close(f);
        memcpy(nvram_saved, t->nvram, TDO_NVRAM_SIZE);
        memcpy(nvram_seen, t->nvram, TDO_NVRAM_SIZE);
    }

    if (state_path) {
        if (!tdo_state_load(t, state_path, err, sizeof err)) {
            fprintf(stderr, "%s\n", err);
            return 1;
        }
        fprintf(stderr, "state %s loaded, frame %llu\n", state_path, (unsigned long long)t->frame);
    }

    hal_video_t *win = NULL;
    if (use_window) {
        win = hal_video_open("Seido", 640, 480, fullscreen, err, sizeof err);
        if (!win) {
            fprintf(stderr, "cannot open a window: %s\n", err);
            return 1;
        }
        preload_disc(t->cd.disc);
    }
    if (!frames)
        frames = (win || control_dir) ? UINT64_MAX : 600;

    control_t *ctl = NULL;
    if (control_dir) {
        ctl = control_open(control_dir, win != NULL, err, sizeof err);
        if (!ctl) {
            fprintf(stderr, "control mode: %s\n", err);
            return 1;
        }
        if (label[0]) {
            for (char *p = label; *p; p++)
                if (*p < 32 || *p > 126 || *p == '"' || *p == '\\')
                    *p = '?'; /* it goes into JSON as it is */
            control_set_game(ctl, label, NULL);
        }
        fprintf(stderr, "control mode: waiting for commands at %s/seido.sock\n", control_dir);
    }

    hal_audio_t *audio = NULL;
    static sound_out_t sound;
    if (win && volume > 0) {
        if (latency < SOUND_LATENCY_MIN) latency = SOUND_LATENCY_MIN;
        if (latency > SOUND_LATENCY_MAX) latency = SOUND_LATENCY_MAX;
        audio = hal_audio_open("Seido", volume, latency, err, sizeof err);
        if (!audio)
            fprintf(stderr, "no sound: %s\n", err);
    }
    sound_out_init(&sound, audio);

    FILE *wav_file = NULL;
    u32 wav_frames = 0;
    if (wav) {
        wav_file = fopen(wav, "wb");
        if (!wav_file) {
            fprintf(stderr, "cannot write %s\n", wav);
            return 1;
        }
        wav_header(wav_file, 0);
    }

    u64 stall_since = 0, late_frames = 0;
    unsigned underruns_seen = 0;
    u32 stall_hash = 0;
    u16 script_pad = 0xFFFF;
    clock_t t0 = clock();

    while (t->frame < frames) {
        tdo_run_frame(t);
        u64 shown = t->frame;
        if (hal_quit_requested()) {
            fprintf(stderr, "asked to stop, quitting at frame %llu\n", (unsigned long long)shown);
            break;
        }
        if (wav_file) {
            fwrite(t->audio, 4, (size_t)t->audio_len, wav_file); /* little-endian host */
            wav_frames += (u32)t->audio_len;
        }
        if (!ctl || control_realtime(ctl))
            sound_out_push(&sound, t->audio, t->audio_len);
        t->audio_len = 0;

        /* saves are written in many small steps: the file is written once
         * the NVRAM has stayed the same for a second */
        if (*nvram_path && shown % 60 == 0 && memcmp(t->nvram, nvram_saved, TDO_NVRAM_SIZE)) {
            if (!memcmp(t->nvram, nvram_seen, TDO_NVRAM_SIZE)) {
                if (hal_file_save(nvram_path, t->nvram, TDO_NVRAM_SIZE))
                    memcpy(nvram_saved, t->nvram, TDO_NVRAM_SIZE);
                else
                    fprintf(stderr, "NVRAM: cannot write %s\n", nvram_path);
            }
            memcpy(nvram_seen, t->nvram, TDO_NVRAM_SIZE);
        }

        while (script_pos < nscript && script[script_pos].frame <= shown)
            script_pad = script[script_pos++].pad;
        hal_input_t in = { .keys = 0xFFFF, .all = 0xFFFF, .pad = { 0xFFFF, 0xFFFF } };
        if (win) {
            hal_video_present(win, t->out, TDO_MAX_W, t->out_w, t->out_h);
            if (!hal_input_poll(win, &in))
                break;
            if ((in.requests & HAL_REQ_DISC) && ndiscs > 0) {
                /* F2: the tray opens; F2 again closes it on the next disc */
                if (t->cd.disc) {
                    tdo_change_disc(t, NULL);
                    fprintf(stderr, "disc: tray open (F2 puts in the next disc)\n");
                } else {
                    disc_pos = (disc_pos + 1) % ndiscs;
                    disc_t *d = disc_open(discs[disc_pos], err, sizeof err);
                    if (d) {
                        preload_disc(d);
                        tdo_change_disc(t, d);
                        fprintf(stderr, "disc: %s\n", discs[disc_pos]);
                    } else {
                        fprintf(stderr, "disc: %s: %s\n", discs[disc_pos], err);
                    }
                }
            }
        }
        u16 keys = (u16)(in.keys & in.all & script_pad);
        if (autoplay) {
            u64 still = shown - stall_since;
            if (shown % 120 < 8)        keys &= (u16)~PAD_A;
            if ((shown + 60) % 120 < 8) keys &= (u16)~PAD_C;
            if ((shown < 5400 && shown % 300 >= 150 && shown % 300 < 158) ||
                (still >= 480 && still % 480 < 8))
                keys &= (u16)~PAD_P;
        }
        if (stall_exit || autoplay) {
            u32 h = picture_hash(t);
            if (h != stall_hash) { stall_hash = h; stall_since = shown; }
            if (stall_exit && shown - stall_since > (u64)stall_exit * 60) {
                printf("picture unchanged for %d seconds, stopping at frame %llu\n",
                       stall_exit, (unsigned long long)shown);
                break;
            }
        }
        t->pad = keys;
        if (ctl) {
            control_frame(ctl, t);
            while (control_paused(ctl) && !control_quit(ctl) && !hal_quit_requested()) {
                if (win) {
                    hal_video_present(win, t->out, TDO_MAX_W, t->out_w, t->out_h);
                    if (!hal_input_poll(win, &in))
                        goto window_closed;
                    keys = (u16)(in.keys & in.all & script_pad);
                }
                control_poll(ctl, t, 15);
            }
            if (control_quit(ctl))
                break;
            if (stall_since > t->frame)
                stall_since = t->frame;
            t->pad = (u16)(keys & control_pad(ctl));
        }
        if (win && (!ctl || control_realtime(ctl))) {
            /* NTSC fields: 59.94 a second */
            int64_t late = hal_video_wait_frame(win, 16683350L);
            if (late > 1000000)
                late_frames++;
            /* a hitch the player can feel: say when, by how much, and
             * whether the sound ran dry, so that it can be told apart
             * from a pause of the game itself */
            unsigned dry = hal_audio_underruns(audio);
            if (late > 50000000 || dry != underruns_seen) {
                time_t now = time(NULL);
                char hm[16];
                strftime(hm, sizeof hm, "%H:%M:%S", localtime(&now));
                fprintf(stderr, "pace: %s frame %llu late by %lld ms, sound ran dry %u times\n",
                        hm, (unsigned long long)t->frame, (long long)(late / 1000000),
                        dry - underruns_seen);
                underruns_seen = dry;
            }
        }
    }
    if (0) {
window_closed:
        fprintf(stderr, "window closed, quitting at frame %llu\n", (unsigned long long)t->frame);
    }
    control_close(ctl);
    hal_video_close(win);
    if (*nvram_path && memcmp(t->nvram, nvram_saved, TDO_NVRAM_SIZE) &&
        !hal_file_save(nvram_path, t->nvram, TDO_NVRAM_SIZE))
        fprintf(stderr, "NVRAM: cannot write %s\n", nvram_path);
    if (win)
        printf("pace: %llu of %llu frames late, sound ran dry %u times\n",
               (unsigned long long)late_frames, (unsigned long long)t->frame,
               hal_audio_underruns(audio));
    hal_audio_close(audio);
    if (wav_file) {
        wav_header(wav_file, wav_frames);
        fclose(wav_file);
        printf("saved %s (%.1f s)\n", wav, wav_frames / 44100.0);
    }
    double secs = (double)(clock() - t0) / CLOCKS_PER_SEC;

    const arm_t *a = &t->cpu;
    printf("ARM  PC=%08X CPSR=%08X", (unsigned)a->r[15], (unsigned)a->cpsr);
    for (int i = 0; i < 15; i++)
        printf("%s R%-2d=%08X", (i % 5) ? "" : "\n ", i, (unsigned)a->r[i]);
    printf("\nframe %llu, %llu cycles, %llu interrupts, %llu SWIs, %llu undefined, %llu unmapped accesses",
           (unsigned long long)t->frame, (unsigned long long)a->total, (unsigned long long)a->interrupts,
           (unsigned long long)a->swis, (unsigned long long)a->illegal, (unsigned long long)t->unmapped_count);
    if (secs > 0.01)
        printf(", %.0f%% of the console's speed", 100.0 * (double)a->total / secs / TDO_CPU_HZ);
    printf("\nClio irq0=%08X mask0=%08X irq1=%08X mask1=%08X; Madam VDL %08X, %llu CEL lists; CD %u commands\n",
           (unsigned)t->clio.irq0, (unsigned)t->clio.mask0, (unsigned)t->clio.irq1, (unsigned)t->clio.mask1,
           (unsigned)t->madam.regs[0x580 >> 2], (unsigned long long)t->cel.lists, (unsigned)t->cd.commands);
    fflush(stdout);
    tdo_unmapped_report(t, 12);

    if ((ppm || png) && (t->out_w <= 0 || t->out_h <= 0)) {
        fprintf(stderr, "no complete frame to save\n");
    } else {
        if (png) {
            if (png_save(png, t->out, TDO_MAX_W, t->out_w, t->out_h))
                printf("saved %s (%dx%d)\n", png, t->out_w, t->out_h);
            else
                fprintf(stderr, "cannot write %s\n", png);
        }
        if (ppm) {
            FILE *f = fopen(ppm, "wb");
            if (!f) {
                fprintf(stderr, "cannot write %s\n", ppm);
            } else {
                fprintf(f, "P6\n%d %d\n255\n", t->out_w, t->out_h);
                for (int y = 0; y < t->out_h; y++)
                    for (int x = 0; x < t->out_w; x++) {
                        u32 c = t->out[y * TDO_MAX_W + x];
                        u8 px[3] = { (u8)(c >> 16), (u8)(c >> 8), (u8)c };
                        fwrite(px, 1, 3, f);
                    }
                fclose(f);
                printf("saved %s (%dx%d)\n", ppm, t->out_w, t->out_h);
            }
        }
    }
    tdo_destroy(t);
    return 0;
}
