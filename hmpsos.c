/*
 * hmpsos.c - Play a Descent HMIMIDIP (.hmp) song through the REAL HMI driver.
 *
 * The HMI SOS song loader bundled with the SOS libs (HMI-MIDISONG / HMIMIDIP013195)
 * cannot parse Descent's HMIMIDIP files. So we parse the .hmp ourselves (the exact
 * DXX-Rebirth layout) and feed the resulting MIDI event stream straight to the real
 * HMIMDRV.386 via sosMIDISendMIDIData(). The driver still performs the byte-exact
 * MIDI->OPL3 synthesis; we just supply the Descent-correct events and timing.
 *
 * Run inside hmisandbox (which provides the DOS/4GW + OPL3-trap environment):
 *   hmisandbox -d ttyACM0 hmpsos.exe game12.hmp intmelo.bnk intdrum.bnk [-l]
 *
 * Build (Watcom, against the SOS4 headers/lib — driver init + send only):
 *   wcc386 -q -i=sos/include -bt=dos4g -dDPMI hmpsos.c
 *   wlink option quiet n hmpsos d all libp sos/lib libr sosw1cr f hmpsos system dos4g
 *
 * HMP parser logic mirrors descent-hmp-player/hmpplay.cpp (DXX-Rebirth-derived).
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>
#include <io.h>
#include <conio.h>
#include <i86.h>

#include "sos.h"
#include "sosm.h"

#define MAX_EVENTS  65536

typedef struct { unsigned long tick; long seq; unsigned char status, d1, d2, nd; } EVT;

static EVT           events[MAX_EVENTS];
static int           nevents = 0;
static int           g_nosound[128];   /* program -> 1 if the melodic bank slot is 'nosound' */
static int           g_mute[16];        /* per-channel mute (toggled live with keys) */
static int           g_extra[16];       /* channel whose program was 'nosound' (start muted) */

/* Mark which melodic-bank programs are the silent 'nosound' placeholder. Descent's
 * .hmp carries several device arrangements in one file; the OPL device's tracks use
 * real OPL instruments, while the GM/MT-32 tracks use programs that are 'nosound' in
 * the OPL bank. Those tracks are inaudible AND steal OPL voices, so we drop them. */
static void scan_nosound(unsigned char *bnk)
{
    unsigned short total = *(unsigned short *)(bnk + 10);
    unsigned long  name_off = *(unsigned long *)(bnk + 12);
    int i;
    for (i = 0; i < 128; i++) g_nosound[i] = 0;
    for (i = 0; i < 128 && i < (int)total; i++) {
        char nm[10]; memcpy(nm, bnk + name_off + i * 12 + 3, 9); nm[9] = 0;
        if (strcmp(nm, "nosound") == 0) g_nosound[i] = 1;
    }
}
static unsigned long g_tempo = 0;
static unsigned long g_tick  = 0;   /* playback position, advanced by the timer  */
static int           g_pos   = 0;   /* next event index                           */
static int           g_loop  = 1;   /* loop by default so auditioning never ends */
static HANDLE        hDriver;

/* Transport exit codes — the host returns these as its process status so
 * play_descent.sh can navigate the playlist. 1 is reserved for hard errors. */
#define RC_NEXT 0
#define RC_PREV 2
#define RC_QUIT 3

/* Read a whole file into a malloc'd buffer (caller keeps banks alive). */
static unsigned char *slurp(const char *name, long *outlen)
{
    int h; long sz, r; unsigned char *p;
    if ((h = open(name, O_RDONLY | O_BINARY)) == -1) {
        printf("  [slurp] open '%s' FAILED (h=%d)\n", name, h); return 0; }
    sz = lseek(h, 0, SEEK_END); lseek(h, 0, SEEK_SET);
    if ((p = (unsigned char *)malloc(sz)) == 0) {
        printf("  [slurp] malloc(%ld) FAILED for '%s'\n", sz, name); close(h); return 0; }
    r = read(h, p, sz);
    if (r != sz) {
        printf("  [slurp] read '%s': got %ld of %ld (h=%d)\n", name, r, sz, h);
        close(h); free(p); return 0; }
    close(h);
    if (outlen) *outlen = sz;
    return p;
}

/* HMI variable-length delta: little-endian, MSB-terminated (opposite of SMF). */
static int read_var(unsigned char *d, int len, unsigned long *out)
{
    unsigned long v = 0; int shift = 0; unsigned char *p = d;
    while (len > 0 && !(*p & 0x80)) { v += ((unsigned long)*p++) << shift; shift += 7; len--; }
    if (!len) return 0;
    v += ((unsigned long)(*p++ & 0x7f)) << shift;
    *out = v;
    return (int)(p - d);
}

/* Sort by tick, then by insertion order (stable) so that same-tick events keep
 * their original sequence: program-change/controller setup before note-on, and
 * note-off before a re-trigger of the same note. */
static int evt_cmp(const void *a, const void *b)
{
    const EVT *x = (const EVT *)a, *y = (const EVT *)b;
    if (x->tick != y->tick) return x->tick < y->tick ? -1 : 1;
    return x->seq < y->seq ? -1 : x->seq > y->seq ? 1 : 0;
}

/* Parse a Descent HMIMIDIP file into the time-sorted events[] array. */
static int parse_hmp(const char *name)
{
    long flen; unsigned char *f = slurp(name, &flen);
    unsigned long ntr; unsigned char *p; int i;
    if (!f) return -1;
    if (memcmp(f, "HMIMIDIP", 8) != 0) { free(f); return -2; }

    ntr     = *(unsigned long *)(f + 0x30);   /* track count */
    g_tempo = *(unsigned long *)(f + 0x38);   /* raw tempo; time_div = tempo*1.6 */
    p = f + 0x308;                            /* track table */

    for (i = 0; i < (int)ntr; i++) {
        unsigned long tlen_total = *(unsigned long *)(p + 4); /* incl 12-byte header */
        unsigned char *td = p + 12;
        int tlen = (int)tlen_total - 12;
        if (i >= 1 && tlen > 0) {             /* track 0 is the conductor; skip it */
            int tp = 0; unsigned long ctick = 0; unsigned char laststat = 0;
            int track_start = nevents;
            int track_prog = -1;
            int track_chan = -1;
            while (tp < tlen) {
                unsigned long delta; int c, cmd, nd; unsigned char st;
                c = read_var(td + tp, tlen - tp, &delta);
                if (c <= 0) break;
                tp += c; ctick += delta;
                if (tp >= tlen) break;
                st = td[tp];
                if (st == 0xFF) {             /* meta event — consume and skip */
                    unsigned long mlen = 0; int mt;
                    tp++; if (tp >= tlen) break; mt = td[tp++];
                    while (tp < tlen) { unsigned char b = td[tp++]; mlen = (mlen << 7) | (b & 0x7f); if (!(b & 0x80)) break; }
                    tp += (int)mlen;
                    if (mt == 0x2F) break;    /* end of track */
                    continue;
                }
                if (st & 0x80) { laststat = st; tp++; } else { st = laststat; }
                if (!laststat) break;
                cmd = (laststat >> 4) & 0x0F;
                if (cmd < 8) break;
                nd = (cmd == 0x0C || cmd == 0x0D) ? 1 : 2;  /* prog/chan-press = 1 */
                if (nevents < MAX_EVENTS) {
                    EVT *e = &events[nevents]; e->seq = nevents; nevents++;
                    e->tick = ctick; e->status = laststat; e->d1 = 0; e->d2 = 0;
                    e->nd = (unsigned char)nd;
                    if (nd >= 1 && tp < tlen) e->d1 = td[tp++];
                    if (nd >= 2 && tp < tlen) e->d2 = td[tp++];
                    if (cmd == 0x0C) track_prog = e->d1;   /* program change */
                    track_chan = laststat & 0x0F;
                } else {
                    if (nd >= 1 && tp < tlen) tp++;
                    if (nd >= 2 && tp < tlen) tp++;
                }
            }
            (void)track_start; (void)track_prog; (void)track_chan;
            /* (All tracks play; channels can still be muted live with keys for
             * debugging. The complete melodic bank means no track is silent.) */
        }
        p += tlen_total;
    }
    free(f);
    qsort(events, nevents, sizeof(EVT), evt_cmp);
    return 0;
}

/* All-notes-off on every channel (used on loop/restart). */
static void all_notes_off(void)
{
    unsigned char buf[3]; int ch;
    for (ch = 0; ch < 16; ch++) {
        buf[0] = (unsigned char)(0xB0 | ch); buf[1] = 0x7B; buf[2] = 0x00;
        sosMIDISendMIDIData(hDriver, (LPSTR)buf, 3);
    }
}

/* Send a short MIDI message to the driver. */
static void send3(unsigned char s, unsigned char a, unsigned char b, int len)
{
    unsigned char buf[3]; buf[0] = s; buf[1] = a; buf[2] = b;
    sosMIDISendMIDIData(hDriver, (LPSTR)buf, len);
}

/* Initialize all 16 channels the way Descent (DXX-Rebirth hmp.cpp) does before
 * playback: reset, then set a sane default volume/pan/etc. Without this, any
 * channel whose track never sends an explicit volume sits at the driver default
 * and is silent — which is exactly the "missing tracks" symptom. */
static void init_channels(void)
{
    int ch;
    for (ch = 0; ch < 16; ch++) {
        unsigned char B = (unsigned char)(0xB0 | ch);
        send3(B, 120, 0, 3);   /* all sounds off          */
        send3(B, 121, 0, 3);   /* reset all controllers   */
        send3(B, 123, 0, 3);   /* all notes off           */
        send3(B, 7,  100, 3);  /* channel volume = 100    */
        send3(B, 10,  64, 3);  /* pan = center            */
        send3(B, 91,  40, 3);  /* reverb                  */
        send3(B, 93,   0, 3);  /* chorus                  */
        send3(B, 0,    0, 3);  /* bank select MSB         */
        send3(B, 32,   0, 3);  /* bank select LSB         */
        send3((unsigned char)(0xC0 | ch), 0, 0, 2); /* program 0 */
    }
}

/* Timer event: advance one tick, fire every event due at/before now. */
static void tick_cb(void)
{
    g_tick++;
    while (g_pos < nevents && events[g_pos].tick <= g_tick) {
        unsigned char buf[3]; EVT *e = &events[g_pos];
        int ch = e->status & 0x0F, cmd = (e->status >> 4) & 0x0F;
        /* skip note-ons on muted channels (note-offs/controllers still pass) */
        if (!(g_mute[ch] && cmd == 0x09 && e->d2 > 0)) {
            buf[0] = e->status; buf[1] = e->d1; buf[2] = e->d2;
            sosMIDISendMIDIData(hDriver, (LPSTR)buf, e->nd + 1);
        }
        g_pos++;
    }
    if (g_pos >= nevents && g_loop) { all_notes_off(); g_pos = 0; g_tick = 0; }
}

int main(int argc, char **argv)
{
    _SOS_MIDI_DRIVER drv;
    W32 err, rate; HANDLE hEvent;
    unsigned char *mel, *drm;
    const char *song = 0, *bmel = 0, *bdrm = 0;
    int i, key, dump = 0, rc = RC_NEXT;

    printf("\nhmpsos - Descent HMIMIDIP via real HMI driver\n");
    printf("---------------------------------------------\n");

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-l")) g_loop = 1;
        else if (!strcmp(argv[i], "-v")) dump = 1;
        else if (!song) song = argv[i];
        else if (!bmel) bmel = argv[i];
        else if (!bdrm) bdrm = argv[i];
    }
    if (!song || !bmel || !bdrm) {
        printf("Usage: hmpsos song.hmp melodic.bnk drum.bnk [-l]\n");
        return 1;
    }

    if ((err = sosTIMERInitSystem(_TIMER_DOS_RATE, _SOS_DEBUG_NORMAL)) != 0)
        if (err != _ERR_INITIALIZED) { printf("timer init fail\n"); return 1; }

    sosMIDIInitSystem(_NULL, _SOS_DEBUG_NORMAL);
    memset(&drv, 0, sizeof(drv));
    drv.wID = _MIDI_OPL3;
    drv.sHardware.wPort = 0x388;
    if ((err = sosMIDIInitDriver(&drv, &hDriver)) != _ERR_NO_ERROR) {
        printf("driver init fail: %lu\n", (unsigned long)err);
        sosMIDIUnInitSystem(); return 1;
    }

    if ((mel = slurp(bmel, 0)) == 0) { printf("cannot load %s\n", bmel); return 1; }
    if ((drm = slurp(bdrm, 0)) == 0) { printf("cannot load %s\n", bdrm); return 1; }
    if (sosMIDISetInsData(hDriver, (LPSTR)mel, 0)) { printf("melodic bank fail\n"); return 1; }
    if (sosMIDISetInsData(hDriver, (LPSTR)drm, 1)) { printf("drum bank fail\n"); return 1; }

    scan_nosound(mel);   /* identify silent OPL programs to drop non-OPL tracks */
    if (parse_hmp(song) != 0) { printf("cannot parse %s\n", song); return 1; }

    /* tick rate (Hz) = tempo * 1.6 * 1e6 / 1605632  (DXX-Rebirth timing model) */
    rate = (W32)((double)g_tempo * 1.6 * 1000000.0 / 1605632.0 + 0.5);
    if (rate < 1) rate = 120;
    printf("Song: %s  tempo=%lu  events=%d  rate=%lu Hz%s\n",
           song, (unsigned long)g_tempo, nevents, (unsigned long)rate,
           g_loop ? "  [loop]" : "");
    if (dump) {
        int n = nevents < 24 ? nevents : 24;
        for (i = 0; i < n; i++)
            printf("  ev%2d tick=%lu  %02X %02X %02X\n", i,
                   (unsigned long)events[i].tick, events[i].status,
                   events[i].d1, events[i].d2);
    }
    printf("Playing (looping). Keys: [n/Space] next  [p] prev  [q/ESC] quit  "
           "[0-9 / a-f] mute channel\n");

    init_channels();                         /* sane per-channel defaults first */
    sosTIMERRegisterEvent(rate, tick_cb, &hEvent);

    rc = RC_QUIT;   /* default if stdin closes: stop the playlist rather than churn */
    for (;;) {
        int ch = -1;
        key = getch();
        /* Transport. The host maps the Left/Right arrow keys to 'p'/'n', so the
         * only thing that reaches us as ESC (27) is a real Escape press = quit. */
        if (key == 'q' || key == 'Q' || key == 27)        { rc = RC_QUIT; break; }
        if (key == 'n' || key == ' ' || key == '\n' || key == '\r') { rc = RC_NEXT; break; }
        if (key == 'p' || key == 'P')                     { rc = RC_PREV; break; }
        /* Live per-channel mute (does not leave the song). */
        if (key >= '0' && key <= '9') ch = key - '0';
        else if (key >= 'a' && key <= 'f') ch = 10 + (key - 'a');
        else if (key >= 'A' && key <= 'F') ch = 10 + (key - 'A');
        if (ch >= 0) {
            g_mute[ch] = !g_mute[ch];
            if (g_mute[ch]) {                 /* clear hanging notes when muting */
                unsigned char b[3]; b[0] = (unsigned char)(0xB0 | ch); b[1] = 0x7B; b[2] = 0;
                sosMIDISendMIDIData(hDriver, (LPSTR)b, 3);
            }
            printf("  ch%-2d %s\n", ch, g_mute[ch] ? "MUTED" : "ON");
        }
        /* any other key: ignored — the song keeps looping while auditioning */
    }

    sosTIMERRemoveEvent(hEvent);
    all_notes_off();
    sosMIDIUnInitDriver(hDriver, _TRUE);
    sosMIDIUnInitSystem();
    sosTIMERUnInitSystem(0);

    /* Terminate via DOS 21h/4Ch directly. Watcom's CRT exit path rewrites
     * main()'s return value (the host saw AL=42 regardless of `rc`), so we hand
     * the transport code (0=next, 2=prev, 3=quit) to the host ourselves. */
    {
        union REGS r;
        memset(&r, 0, sizeof r);
        r.h.ah = 0x4C;
        r.h.al = (unsigned char)rc;
        int386(0x21, &r, &r);
    }
    return rc;   /* not reached */
}
