/* CD-ROM controller reading straight from the user's BIN/CUE image.
 * Includes XA-ADPCM decoding and LibCrypt subchannel data from the SBI file. */
#include "psx.h"
#include <math.h>

#define SECTOR_RATE_1X (CPU_HZ / 75)   /* = CPU clock * 930h / 4 / 44100 Hz, as documented */

/* Response timings in CPU cycles: the documented averages, measured on a
 * PAL PSone. The first response (INT3) comes this long after the command
 * is written; most commands answer like Getstat. */
#define T_FIRST       0xC4E1     /* Getstat, motor on */
#define T_FIRST_STOP  0x5CF4     /* Getstat, motor stopped */
#define T_FIRST_INIT  75086      /* Init (and ReadTOC, documented as similar) initialise first. Fitted: the
                                  * ps1-tests console averages 75086 over 100 Inits (psx-spx: 0x13CCE) */
/* Second responses (INT2), counted from the first */
#define T_GETID       0x4A00
/* Pause while reading, fitted to the ps1-tests console (documented: 0x21181C
 * and 0x10BD93 on a PAL PSone): 2060494 and 1036816 cycles, about 4.6 sectors */
#define T_PAUSE_1X    2060494
#define T_PAUSE_2X    1036816
#define T_PAUSE_IDLE  0x1DF2     /* already paused */
#define T_STOP_1X     0xD38ACA
#define T_STOP_2X     0x18A6076
#define T_STOP_IDLE   0x1D7B     /* already stopped */
/* Init's second response depends on spin-up and seek time, which are not
 * documented. Fitted to the ps1-tests cdrom/timing console log: 100 Inits
 * in a row at the start of the disc complete after 476300 cycles on average
 * (138448..600632). */
#define T_INIT_DONE   476300
/* Spin-up: stat bit 1 reads 0 while the motor spins up (psx-spx "Status
 * code"), after the lid is closed or when a command needs the motor after
 * Stop. The time is not documented (psx-spx: spin-up can push a second
 * response past a second); half a second is an estimate, not a fit. */
#define T_SPINUP      (CPU_HZ / 2)

/* Seek times are not documented (psx-spx: the drive splits a seek into
 * coarse and fine steps and some take over a second). The model:
 * - a fixed part, from the ps1-tests console's cdrom/timing log: a ReadN
 *   about 100 sectors back takes on average 784104 cycles at single speed
 *   and 865245 at double speed until its first sector, one sector period of
 *   which is the read itself;
 * - plus a part for the head's travel across the disc. The radius grows
 *   from 25 mm at 00:02:00 to 58 mm at 74:00:00 with the square root of the
 *   sector number (constant linear velocity). The cdrom/getloc log shows
 *   the console still seeking about 4M cycles after a ReadN from 00:02 to
 *   40:00 (21 mm); 250000 cycles per mm makes that seek 5.6M cycles and a
 *   full stroke about 8.6M (0.26 s).
 * Where the console varies from run to run, these are averages. */
#define T_SEEK_1X     332520     /* 784104 - one sector at single speed */
#define T_SEEK_2X     639453     /* 865245 - one sector at double speed */
#define T_SEEK_MM     250000
/* After SeekL / SeekP the drive stays near the target: GetlocP reads N-8..N
 * (SeekL) or N-9..N-1 (SeekP) at single speed, N-5..N+2 and N-2..N at
 * double speed (psx-spx). The middle of each range is used. After Init the
 * console reports 00:01:67-00:01:68 (cdrom/getloc), before 00:02:00. */
#define PARK_SEEKL_1X (-4)
#define PARK_SEEKL_2X (-2)
#define PARK_SEEKP_1X (-5)
#define PARK_SEEKP_2X (-1)
#define PARK_INIT     (-8)
/* While the drive holds its position after a Pause or an Init, it keeps
 * decoding headers around that position, and GetlocL reports one a few
 * sectors back: the ps1-tests console shows 40:00:13 after reading
 * 40:00:16 and pausing, and 00:01:72 after an Init (which goes to 00:02:00).
 * Fitted to those two results; the first GetlocL after power-on still fails
 * (no header has been read yet). */
#define HOLD_HDR      (-3)

static FILE *disc;
static uint32_t disc_sectors;

/* SBI (LibCrypt) subchannel Q overrides */
typedef struct SbiEntry { uint32_t lba; uint8_t q[10]; } SbiEntry;
static SbiEntry sbi[64];
static int sbi_count;

static int bcd2i(uint8_t b) { return (b >> 4) * 10 + (b & 15); }
static int bcd_ok(uint8_t b) { return (b & 15) <= 9 && (b >> 4) <= 9; }
static uint8_t i2bcd(int i) { return (uint8_t)(((i / 10) << 4) | (i % 10)); }
static uint32_t msf2lba(int m, int s, int f) { return (uint32_t)((m * 60 + s) * 75 + f - 150); }

/* ---------------------------------------------------------- controller */
static uint8_t index_reg, ie, iflag;
static uint8_t params[16]; static int nparams;
static uint8_t resp[16]; static int nresp, resp_pos;
static uint8_t stat = 0x02;    /* motor on */
static uint8_t mode;
static int busy;
static uint8_t pending_cmd;        /* last command written (logging) */
/* A command's first response comes after first_response_delay; some
 * commands send a second one later. Both can be pending at once: a Getstat
 * sent while a SeekL is running does not cancel the SeekL's INT2. */
static int ack_pending, done_pending;
static uint8_t ack_cmd, done_cmd;
static uint64_t ack_at, done_at;

/* Spindle motor: stat bit 1, changed after a delay (spin-up / spin-down) */
static int motor_change;           /* +1 spinning up, -1 spinning down, 0 settled */
static uint64_t motor_at;
static void motor_update(void) {
    if (motor_change && g_cpu.cyc >= motor_at) {
        if (motor_change > 0) stat |= 0x02; else stat &= ~0x02;
        motor_change = 0;
    }
}
/* A command that needs the disc turning (Read, Seek, Play, Init, MotorOn)
 * starts the motor (psx-spx: "almost any command will restart it").
 * Returns the cycles until it is up to speed. */
static uint64_t spin_up(void) {
    motor_update();
    if (stat & 0x02) { motor_change = 0; return 0; }   /* on (a pending spin-down is cancelled) */
    if (motor_change > 0) return motor_at - g_cpu.cyc;
    motor_change = 1; motor_at = g_cpu.cyc + T_SPINUP;
    return T_SPINUP;
}
static void spin_down(uint64_t delay) { motor_change = -1; motor_at = g_cpu.cyc + delay; }

static uint32_t seek_target, cur_lba;
static uint32_t last_lba;          /* most recently received sector (Read resumes here after Pause) */
static int have_last;              /* last_lba is valid: no Setloc/seek since */
static int seek_pending;
static int seek_failed;            /* the running SeekL/SeekP target is outside the disc */
static int park_ofs;               /* idle after a seek or Init: GetlocP is this many sectors from cur_lba */
static int shell_open;             /* the lid is open (no disc can be read) */
static uint8_t size_mode;          /* mode bit 5 as last set without the ignore bit (bit 4) */
static int reading, playing_xa;
static int playing, play_dir, play_track;   /* CD-DA playback (see play_event) */
static void q_for_lba(uint32_t lba, uint8_t *q);
static uint8_t filter_file, filter_chan;
static int session_bad;            /* SetSession to a session the disc does not have */
static int muted;

static uint8_t sector[2352];       /* last read sector */
static uint8_t data_fifo[2352];
static int fifo_pos, fifo_len;
static int sector_ready;
static uint8_t last_header[8];
static int header_valid;           /* a sector header has been read since power-on / disc change */

/* Interrupt queue: a response waits while the previous IRQ is unacked. */
typedef struct Resp { uint8_t irq; uint8_t n; uint8_t b[16]; } Resp;
static Resp queue[4];
static int queue_len;

static void deliver(const Resp *r) {
    memcpy(resp, r->b, r->n);
    nresp = r->n; resp_pos = 0;
    iflag = r->irq;
    if (iflag & ie & 0x1F) irq_raise(IRQ_CDROM);
}

static void push_resp(uint8_t irq, const uint8_t *b, int n) {
    Resp r; r.irq = irq; r.n = (uint8_t)n; memcpy(r.b, b, n);
    { extern int g_frame_no, iot_from_, iot_to_;
      if (g_frame_no >= iot_from_ && g_frame_no <= iot_to_)
          LOG("CD INT%d [%02X..] cmd %02X lba %u cyc %llu%s", irq, b[0], pending_cmd, cur_lba, (unsigned long long)g_cpu.cyc,
              ((iflag & 7) || queue_len) ? " (queued)" : ""); }
    if ((iflag & 7) == 0 && queue_len == 0) deliver(&r);
    else if (queue_len < 4) queue[queue_len++] = r;
}

static void queue_pump(void) {
    if ((iflag & 7) == 0 && queue_len > 0) {
        Resp r = queue[0];
        memmove(queue, queue + 1, sizeof(Resp) * (queue_len - 1));
        queue_len--;
        deliver(&r);
    }
}

static void resp1(uint8_t irq, uint8_t a) { push_resp(irq, &a, 1); }
static void resp_err(uint8_t code) { uint8_t b[2] = { (uint8_t)(stat | 1), code }; push_resp(5, b, 2); }
/* Seek error (second response): INT5 with stat bit 2 and error 04h. The
 * drive stops its motor (the console then reports stat 04h); bit 2 stays
 * until the next Getstat, seek, read or play. */
static void resp_seek_err(void) {
    stat = (uint8_t)((stat & ~0xE2) | 0x04);
    uint8_t b[2] = { stat, 0x04 };
    push_resp(5, b, 2);
}

/* ---------------------------------------------------------- disc i/o */
/* A disc image is one or more BIN files (a cue sheet may give each track
 * its own file). Absolute sector numbers run through the files in order;
 * each track starts at its INDEX 01 (the INDEX 00 pregap is in the file). */
#define MAX_TRACKS 99
typedef struct DFile { FILE *f; uint32_t start, count; } DFile;
typedef struct Track { uint32_t start; int audio; } Track;
static DFile dfiles[MAX_TRACKS];
static int ndfiles;
static Track tracks[MAX_TRACKS + 1];   /* 1-based */
static int ntracks;

int cdrom_read_raw_sector(uint32_t lba, uint8_t *out) {
    for (int i = 0; i < ndfiles; i++) {
        DFile *d = &dfiles[i];
        if (lba < d->start || lba >= d->start + d->count) continue;
        _fseeki64(d->f, (int64_t)(lba - d->start) * 2352, SEEK_SET);
        return fread(out, 1, 2352, d->f) == 2352;
    }
    memset(out, 0, 2352);
    return 0;
}

static int track_of(uint32_t lba) {
    int t = 1;
    for (int i = 1; i <= ntracks; i++) if (tracks[i].start <= lba) t = i;
    return t;
}

/* A seek target outside the disc: at or past the lead-out (the end of the
 * image). Sectors before 00:02:00 (track 1 pregap, negative here) are on
 * the disc and are not an error. */
static int seek_out_of_disc(uint32_t lba) { return lba < 0x80000000u && lba >= disc_sectors; }

/* Seek commands (SeekL/SeekP) are accepted into the lead-out up to 74:00:00
 * even when the image ends earlier (the ps1-tests console seeks a 70:25 disc
 * to 74:00:00 and fails at 74:30:00); ReadN/ReadS still fail at the lead-out. */
#define SEEK_LIMIT_LBA (74u * 4500u - 150u)
static int seek_cmd_out_of_disc(uint32_t lba) {
    return seek_out_of_disc(lba) && lba > SEEK_LIMIT_LBA && lba > disc_sectors;
}

static int add_file(const char *path) {
    if (ndfiles >= MAX_TRACKS) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) { LOG("disc: cannot open %s", path); return 0; }
    _fseeki64(f, 0, SEEK_END);
    DFile *d = &dfiles[ndfiles++];
    d->f = f; d->start = disc_sectors; d->count = (uint32_t)(_ftelli64(f) / 2352);
    disc_sectors += d->count;
    if (!disc) disc = f;
    return 1;
}

static void load_sbi(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    uint8_t hdr[4];
    if (fread(hdr, 1, 4, f) == 4 && memcmp(hdr, "SBI", 3) == 0) {
        uint8_t e[4];
        while (sbi_count < 64 && fread(e, 1, 4, f) == 4) {
            SbiEntry *s = &sbi[sbi_count];
            s->lba = msf2lba(bcd2i(e[0]), bcd2i(e[1]), bcd2i(e[2]));
            int n = (e[3] == 1) ? 10 : 3;
            uint8_t d[10] = { 0 };
            if (fread(d, 1, n, f) != (size_t)n) break;
            if (e[3] == 1) { memcpy(s->q, d, 10); sbi_count++; }
        }
    }
    fclose(f);
    LOG("SBI: %d LibCrypt sectors loaded from %s", sbi_count, path);
}

static void sbi_try(const char *path) {
    char base[1024];
    strncpy(base, path, sizeof base - 5); base[sizeof base - 5] = 0;
    char *dot = strrchr(base, '.'), *sl = strrchr(base, '\\'), *sl2 = strrchr(base, '/');
    if (sl2 > sl) sl = sl2;
    if (dot && (!sl || dot > sl)) strcpy(dot, ".sbi"); else strcat(base, ".sbi");
    if (!sbi_count) load_sbi(base);
}

/* Take the disc out: close its files and forget its TOC and SBI data. */
static void close_disc(void) {
    for (int i = 0; i < ndfiles; i++) if (dfiles[i].f) fclose(dfiles[i].f);
    memset(dfiles, 0, sizeof dfiles);
    memset(tracks, 0, sizeof tracks);
    ndfiles = ntracks = 0;
    disc = NULL; disc_sectors = 0;
    sbi_count = 0;
}

static void detect_region(void);

int cdrom_open(const char *path) {
    char first_bin[1024] = "";
    close_disc();
    const char *ext = strrchr(path, '.');
    if (ext && _stricmp(ext, ".cue") == 0) {
        FILE *c = fopen(path, "r");
        char line[1024];
        if (!c) { close_disc(); return 0; }
        int cur = 0, file_has_index = 0;   /* an INDEX has come since the last FILE line */
        while (fgets(line, sizeof line, c)) {
            char *s = line;
            while (*s == ' ' || *s == '\t') s++;
            char *q1 = strchr(s, '"'), *q2 = q1 ? strchr(q1 + 1, '"') : 0;
            if (strncmp(s, "FILE", 4) == 0 && q1 && q2) {
                char bin[1024];
                *q2 = 0;
                const char *slash = strrchr(path, '\\'), *slash2 = strrchr(path, '/');
                if (slash2 > slash) slash = slash2;
                if (slash) { int n = (int)(slash - path + 1); memcpy(bin, path, n); strcpy(bin + n, q1 + 1); }
                else strcpy(bin, q1 + 1);
                if (!add_file(bin)) { fclose(c); close_disc(); return 0; }
                if (!first_bin[0]) strcpy(first_bin, bin);
                file_has_index = 0;
            } else if (strncmp(s, "TRACK", 5) == 0) {
                int n = atoi(s + 5);
                if (n >= 1 && n <= MAX_TRACKS) {
                    cur = n;
                    if (n > ntracks) ntracks = n;
                    tracks[n].audio = strstr(s, "AUDIO") != NULL;
                    tracks[n].start = ndfiles ? dfiles[ndfiles - 1].start : 0;
                }
            } else if (strncmp(s, "INDEX", 5) == 0 && cur) {
                int idx = 0, m = 0, sec = 0, f = 0;
                file_has_index = 1;
                if (sscanf(s + 5, "%d %d:%d:%d", &idx, &m, &sec, &f) == 4 && idx == 1 && ndfiles)
                    tracks[cur].start = dfiles[ndfiles - 1].start + (uint32_t)((m * 60 + sec) * 75 + f);
            } else if (strncmp(s, "PREGAP", 6) == 0) {
                /* PREGAP mm:ss:ff: silence that is on the disc but not in the file. It moves the
                 * track (and the files after it) up by its length; reads of it give zeros. Only
                 * for a track that starts its own file: inside a file it would need a gap in the
                 * sector map, and track 1's 2 s lead-in is not part of the absolute numbers. */
                int m = 0, sec = 0, f = 0;
                if (sscanf(s + 6, " %d:%d:%d", &m, &sec, &f) != 3 || !cur) continue;
                uint32_t n = (uint32_t)((m * 60 + sec) * 75 + f);
                if (cur > 1 && ndfiles && tracks[cur].start == dfiles[ndfiles - 1].start && !file_has_index) {
                    dfiles[ndfiles - 1].start += n; disc_sectors += n;
                    tracks[cur].start = dfiles[ndfiles - 1].start;
                    LOG("disc: track %d: PREGAP of %u sectors", cur, n);
                } else LOG("disc: PREGAP in the cue sheet is not supported here (track %d)", cur);
            }
        }
        fclose(c);
    } else {
        if (!add_file(path)) { close_disc(); return 0; }
        strcpy(first_bin, path);
    }
    if (!ndfiles) { close_disc(); return 0; }
    if (!ntracks) { ntracks = 1; tracks[1].start = 0; tracks[1].audio = 0; }
    sbi_try(path);          /* <cue name>.sbi, else <first bin name>.sbi */
    sbi_try(first_bin);
    if (sbi_count == 0 && g_game_need_sbi)
        LOG("SBI: no .sbi next to the disc image. Dump the subchannel data from your own "
            "disc (e.g. with a disc-dumping tool that writes .sbi) and put it next to the .bin.");
    LOG("disc: %s (%u sectors, %d file%s, %d track%s)", first_bin, disc_sectors, ndfiles, ndfiles == 1 ? "" : "s",
        ntracks, ntracks == 1 ? "" : "s");
    for (int t = 1; t <= ntracks; t++)
        LOGN(2, "  track %d: %s at sector %u", t, tracks[t].audio ? "audio" : "data", tracks[t].start);
    detect_region();
    return 1;
}

/* ------------------------------------------------------- disc identity */
/* What GetID reports. The drive reads the "SCEx" string from the disc's
 * wobble, which an image does not contain; the same region is written in
 * the licence text in sector 4 (system area), and the boot file's serial
 * prefix also gives it. */
static int disc_audio;          /* track 1 is CD-DA (an audio CD) */
static uint8_t disc_type;       /* 20h Mode2, 00h Mode1/audio (TOC point A0h) */
static char disc_region;        /* 'E', 'A', 'I', or 0 = unlicensed */

static char region_from_serial(const char *s) {
    static const struct { const char *p; char r; } t[] = {
        { "SCES", 'E' }, { "SLES", 'E' }, { "SCED", 'E' }, { "SLED", 'E' },
        { "SCUS", 'A' }, { "SLUS", 'A' }, { "PAPX", 'I' },
        { "SCPS", 'I' }, { "SLPS", 'I' }, { "SLPM", 'I' }, { "SCPM", 'I' }, { "SIPS", 'I' },
        { "SCZS", 'I' }, { "SLKA", 'I' }, { "SCKA", 'I' }, { "ESPM", 'I' }, { "SCAJ", 'I' },
    };
    for (size_t i = 0; s && i < sizeof t / sizeof t[0]; i++)
        if (!_strnicmp(s, t[i].p, 4)) return t[i].r;
    return 0;
}

static void detect_region(void) {
    uint8_t s[2352];
    disc_audio = ntracks >= 1 && tracks[1].audio;
    disc_type = 0; disc_region = 0;
    if (disc_audio) { LOG("disc: audio CD"); return; }
    if (cdrom_read_raw_sector(16, s)) disc_type = s[15] == 2 ? 0x20 : 0x00;
    if (cdrom_read_raw_sector(4, s)) {
        const char *lic = (const char *)s + (s[15] == 2 ? 24 : 16);
        if (!memcmp(lic, "          Licensed  by          ", 32) && !memcmp(lic + 32, "Sony Computer Entertainment ", 28)) {
            if (!memcmp(lic + 60, "Euro", 4)) disc_region = 'E';
            else if (!memcmp(lic + 60, "Amer", 4)) disc_region = 'A';
            else if (!memcmp(lic + 60, "Inc.", 4)) disc_region = 'I';
        }
    }
    const char *how = "licence sector";
    if (!disc_region) { disc_region = region_from_serial(g_game ? g_game->serial : NULL); how = "serial"; }
    if (disc_region) LOG("disc: region SCE%c (from the %s)", disc_region, how);
    else LOG("disc: no licence string, GetID reports an unlicensed disc");
}

/* ------------------------------------------------------------ XA audio */
#define XA_RING 65536
static int16_t xa_ring[XA_RING][2];
static uint32_t xa_w, xa_r;
static int32_t xa_hist[2][2];
static int16_t atv_ll = 0x80, atv_lr = 0, atv_rr = 0x80, atv_rl = 0;
static int16_t atv_pend[4] = { 0x80, 0, 0x80, 0 };

static const int K0[4] = { 0, 60, 115, 98 }, K1[4] = { 0, 0, -52, -55 };
static int xa_adpcm_mute;          /* ADPCTL bit 0: XA-ADPCM muted (CD-DA still plays) */

static void ring_put(int16_t l, int16_t r) {
    if (xa_w - xa_r < XA_RING) { xa_ring[xa_w & (XA_RING - 1)][0] = l; xa_ring[xa_w & (XA_RING - 1)][1] = r; xa_w++; }
}

/* CD-DA is already 44.1 kHz and goes straight to the output. */
static void xa_push(int16_t l, int16_t r, int rate) { (void)rate; ring_put(l, r); }

/* XA-ADPCM resampling from 37.8 kHz to 44.1 kHz (7 outputs per 6 inputs)
 * with the drive's 29-tap zigzag interpolation (tables from the public
 * hardware documentation). 18.9 kHz audio is fed in twice per sample. */
static const int16_t zigzag[7][29] = {
    { 0, 0, 0, 0, 0, -0x0002, 0x000A, -0x0022, 0x0041, -0x0054, 0x0034, 0x0009, -0x010A, 0x0400, -0x0A78,
      0x234C, 0x6794, -0x1780, 0x0BCD, -0x0623, 0x0350, -0x016D, 0x006B, 0x000A, -0x0010, 0x0011, -0x0008, 0x0003, -0x0001 },
    { 0, 0, 0, -0x0002, 0, 0x0003, -0x0013, 0x003C, -0x004B, 0x00A2, -0x00E3, 0x0132, -0x0043, -0x0267, 0x0C9D,
      0x74BB, -0x11B4, 0x09B8, -0x05BF, 0x0372, -0x01A8, 0x00A6, -0x001B, 0x0005, 0x0006, -0x0008, 0x0003, -0x0001, 0 },
    { 0, 0, -0x0001, 0x0003, -0x0002, -0x0005, 0x001F, -0x004A, 0x00B3, -0x0192, 0x02B1, -0x039E, 0x04F8, -0x05A6, 0x7939,
      -0x05A6, 0x04F8, -0x039E, 0x02B1, -0x0192, 0x00B3, -0x004A, 0x001F, -0x0005, -0x0002, 0x0003, -0x0001, 0, 0 },
    { 0, -0x0001, 0x0003, -0x0008, 0x0006, 0x0005, -0x001B, 0x00A6, -0x01A8, 0x0372, -0x05BF, 0x09B8, -0x11B4, 0x74BB, 0x0C9D,
      -0x0267, -0x0043, 0x0132, -0x00E3, 0x00A2, -0x004B, 0x003C, -0x0013, 0x0003, 0, -0x0002, 0, 0, 0 },
    { -0x0001, 0x0003, -0x0008, 0x0011, -0x0010, 0x000A, 0x006B, -0x016D, 0x0350, -0x0623, 0x0BCD, -0x1780, 0x6794, 0x234C, -0x0A78,
      0x0400, -0x010A, 0x0009, 0x0034, -0x0054, 0x0041, -0x0022, 0x000A, -0x0001, 0, 0x0001, 0, 0, 0 },
    { 0x0002, -0x0008, 0x0010, -0x0023, 0x002B, 0x001A, -0x00EB, 0x027B, -0x0548, 0x0AFA, -0x16FA, 0x53E0, 0x3C07, -0x1249, 0x080E,
      -0x0347, 0x015B, -0x0044, -0x0017, 0x0046, -0x0023, 0x0011, -0x0005, 0, 0, 0, 0, 0, 0 },
    { -0x0005, 0x0011, -0x0023, 0x0046, -0x0017, -0x0044, 0x015B, -0x0347, 0x080E, -0x1249, 0x3C07, 0x53E0, -0x16FA, 0x0AFA, -0x0548,
      0x027B, -0x00EB, 0x001A, 0x002B, -0x0023, 0x0010, -0x0008, 0x0002, 0, 0, 0, 0, 0, 0 },
};
static int16_t zz_ring[2][32];
static unsigned zz_p;
static int zz_six = 6;

static int16_t zz_interp(int ch, const int16_t *t) {
    int32_t sum = 0;
    for (int i = 1; i <= 29; i++) sum += (zz_ring[ch][(zz_p - i) & 31] * t[i - 1]) / 0x8000;
    return (int16_t)(sum > 32767 ? 32767 : (sum < -32768 ? -32768 : sum));
}

static void xa_push37800(int16_t l, int16_t r) {
    zz_ring[0][zz_p & 31] = l; zz_ring[1][zz_p & 31] = r;
    zz_p++;
    if (--zz_six == 0) {
        zz_six = 6;
        for (int k = 0; k < 7; k++) ring_put(zz_interp(0, zigzag[k]), zz_interp(1, zigzag[k]));
    }
}

int g_xa_sectors, g_xa_skipped;
static void xa_decode_sector(const uint8_t *s) {
    g_xa_sectors++;
    uint8_t coding = s[19];
    int stereo = (coding & 3) == 1;
    int rate = ((coding >> 2) & 3) ? 18900 : 37800;
    int bits8 = ((coding >> 4) & 3) == 1;
    const uint8_t *data = s + 24;
    static int16_t outl[4032], outr[4032];
    int nl = 0, nr = 0;
    for (int g = 0; g < 18; g++) {
        const uint8_t *grp = data + g * 128;
        int units = bits8 ? 4 : 8;
        for (int u = 0; u < units; u++) {
            uint8_t param = grp[4 + u];
            int shift = param & 15, filt = (param >> 4) & 3;
            if (shift > 12) shift = 9;
            int ch = stereo ? (u & 1) : 0;
            int32_t *h = xa_hist[ch];
            for (int j = 0; j < 28; j++) {
                int32_t smp;
                if (bits8) smp = (int32_t)(int8_t)grp[16 + j * 4 + u] << 8;
                else {
                    uint8_t b = grp[16 + j * 4 + (u >> 1)];
                    smp = (int32_t)(int16_t)(((u & 1) ? (b >> 4) : (b & 15)) << 12);
                }
                smp >>= shift;
                smp += (h[0] * K0[filt] + h[1] * K1[filt] + 32) / 64;
                if (smp > 32767) smp = 32767;
                if (smp < -32768) smp = -32768;
                h[1] = h[0]; h[0] = smp;
                if (!stereo || ch == 0) outl[nl++] = (int16_t)smp;
                else outr[nr++] = (int16_t)smp;
            }
        }
    }
    for (int i = 0; i < nl; i++) {
        int16_t l = outl[i], r = stereo ? (i < nr ? outr[i] : 0) : outl[i];
        if (xa_adpcm_mute) l = r = 0;
        xa_push37800(l, r);
        if (rate == 18900) xa_push37800(l, r);
    }
}

int g_xa_peak_in, g_xa_peak_out;
void cdrom_mix_audio(int16_t *out, int frames) {
    for (int i = 0; i < frames; i++) {
        int32_t l = 0, r = 0;
        if (xa_r != xa_w) {
            int16_t *p = xa_ring[xa_r & (XA_RING - 1)];
            xa_r++;
            {   /* PSX_CD_RAW=1: record the CD audio stream before mute/volume (testing) */
                static int on = -1; static FILE *f;
                if (on < 0) { const char *e = getenv("PSX_CD_RAW"); on = e && *e == '1'; }
                if (on && playing && !play_dir) {
                    if (!f) f = fopen(host_data_path("cd_audio.raw"), "wb");
                    if (f) fwrite(p, 2, 2, f);
                }
            }
            { int a = p[0] < 0 ? -p[0] : p[0]; if (a > g_xa_peak_in) g_xa_peak_in = a; }
            if (!muted) {
                l = (p[0] * atv_ll + p[1] * atv_rl) >> 7;
                r = (p[1] * atv_rr + p[0] * atv_lr) >> 7;
            }
        }
        { int a = l < 0 ? -l : l; if (a > g_xa_peak_out) g_xa_peak_out = a; }
        out[i * 2] = (int16_t)(l > 32767 ? 32767 : (l < -32768 ? -32768 : l));
        out[i * 2 + 1] = (int16_t)(r > 32767 ? 32767 : (r < -32768 ? -32768 : r));
    }
}

/* ------------------------------------------------------------ reading */
static uint32_t sector_period(void) { return (mode & 0x80) ? SECTOR_RATE_1X / 2 : SECTOR_RATE_1X; }

/* Radius of the track holding sector lba, in mm (see T_SEEK_MM) */
static double track_radius(uint32_t lba) {
    double n = (double)(int32_t)lba + 150;
    if (n < 0) n = 0;
    return sqrt(25.0 * 25.0 + n * (58.0 * 58.0 - 25.0 * 25.0) / (74.0 * 60 * 75));
}

/* Head travel time between two sectors, without the fixed part */
static uint64_t travel_time(uint32_t from, uint32_t to) {
    return (uint64_t)(fabs(track_radius(to) - track_radius(from)) * T_SEEK_MM);
}

/* Time from the start of a seek until the drive is at the target */
static uint64_t seek_time(uint32_t from, uint32_t to) {
    return ((mode & 0x80) ? T_SEEK_2X : T_SEEK_1X) + travel_time(from, to);
}

static void read_event(uint64_t when);

static void start_reading(uint64_t delay) {
    playing = 0; play_dir = 0; park_ofs = 0;
    reading = 1;
    sched_set(EV_CDREAD, g_cpu.cyc + delay, read_event);
}

static void read_event(uint64_t when) {
    if (!reading) return;
    static uint8_t tmp[2352];
    if (seek_pending) {
        seek_pending = 0;
        if (seek_out_of_disc(seek_target)) {
            /* ReadN/ReadS to a position past the lead-out: the seek fails
             * (INT5 stat+4, 04h) instead of the first INT1 */
            reading = 0;
            resp_seek_err();
            LOGN(2, "CD read: seek to sector %u past the lead-out (%u), error 04h", seek_target, disc_sectors);
            return;
        }
        cur_lba = seek_target;
    }
    /* the drive reports "reading" whenever the head is reading, including
     * while XA audio sectors are streamed to the SPU */
    stat = (stat & ~0xE0) | 0x20 | 0x02;
    cdrom_read_raw_sector(cur_lba, tmp);
    int cdda = tracks[track_of(cur_lba)].audio;
    if (cdda && !(mode & 0x01)) {
        /* CD-DA sectors can only be read with Setmode bit 0 (CDDA) */
        reading = 0;
        stat &= ~0xE0;
        resp_err(0x40);
        LOGN(2, "CD read of audio sector %u without CDDA mode", cur_lba);
        return;
    }
    uint8_t submode = cdda ? 0 : tmp[18];
    /* XA-ADPCM goes to the SPU only for Mode2 sectors with submode audio +
     * real-time (bits 2 and 6) */
    int is_audio = tmp[15] == 2 && (submode & 0x04) && (submode & 0x40);
    int to_xa = (mode & 0x40) && is_audio;
    if (to_xa && (mode & 0x08) && !(tmp[16] == filter_file && tmp[17] == filter_chan)) to_xa = 0;
    /* with the filter on, audio+real-time sectors are never delivered as data */
    int is_data = !to_xa && !((mode & 0x08) && is_audio);
    if (is_data && ((iflag & 7) || queue_len)) {
        /* host has not consumed the previous sector yet: hold the head */
        sched_set(EV_CDREAD, when + 2000, read_event);
        return;
    }
    memcpy(last_header, tmp + 12, 4);
    memcpy(last_header + 4, tmp + 16, 4);
    header_valid = 1;
    last_lba = cur_lba; have_last = 1;
    cur_lba++;
    sched_set(EV_CDREAD, when + sector_period(), read_event);
    if (!is_data) {
        if (to_xa) xa_decode_sector(tmp);
        else g_xa_skipped++;
        return;
    }
    memcpy(sector, tmp, 2352);
    sector_ready = cdda ? 2 : 1;
    stat = (stat & ~0xC0) | 0x20 | 0x02;
    resp1(1, (uint8_t)(stat | ((mode & 0x10) ? 0x08 : 0)));   /* ignore bit: INT1 stat bit 3 */
}

/* ------------------------------------------------------- CD-DA playback */
/* Play streams audio sectors (2352 bytes = 588 stereo 16-bit samples at
 * 44.1 kHz) into the same CD audio path as XA (mute, CD volume matrix).
 * Mode bit 1 = auto pause at the end of the track (INT4), bit 2 = position
 * reports (INT1) while playing. Forward/Backward skip through the track. */
static void play_event(uint64_t when) {
    if (!playing) return;
    static uint8_t s[2352];
    stat = (stat & ~0xE0) | 0x80 | 0x02;             /* the seek is over: playing */
    if (play_dir) {                                  /* fast forward / rewind */
        int64_t to = (int64_t)cur_lba + play_dir * 30;
        cur_lba = to < 0 ? 0 : (uint32_t)to;
    } else {
        cdrom_read_raw_sector(cur_lba, s);
        int peak = 0, peak_r = 0;
        if (tracks[track_of(cur_lba)].audio) {
            for (int i = 0; i < 588; i++) {
                int16_t l = (int16_t)(s[i * 4] | (s[i * 4 + 1] << 8)), r = (int16_t)(s[i * 4 + 2] | (s[i * 4 + 3] << 8));
                xa_push(l, r, 44100);
                int al = l < 0 ? -l : l, ar = r < 0 ? -r : r;
                if (al > peak) peak = al;
                if (ar > peak_r) peak_r = ar;
            }
        }
        cur_lba++;
        if ((mode & 0x04) && cur_lba % 10 == 0) {    /* position report */
            uint8_t q[10], b[8];
            q_for_lba(cur_lba, q);
            int absolute = (cur_lba & 31) < 16;      /* reports alternate absolute / relative time */
            b[0] = stat; b[1] = q[1]; b[2] = q[2];
            if (absolute) { b[3] = q[7]; b[4] = q[8]; b[5] = q[9]; }
            else { b[3] = q[3]; b[4] = (uint8_t)(q[4] | 0x80); b[5] = q[5]; }
            int pk = (cur_lba & 1) ? peak_r : peak;  /* peak of one channel, bit 15 = right */
            b[6] = (uint8_t)pk; b[7] = (uint8_t)(((pk >> 8) & 0x7F) | ((cur_lba & 1) ? 0x80 : 0));
            push_resp(1, b, 8);
        }
    }
    int t = track_of(cur_lba);
    int end = cur_lba >= disc_sectors || (int64_t)cur_lba < 0 ||
              ((mode & 0x02) && t != play_track && !play_dir);       /* auto pause at the track end */
    if (end) {
        playing = 0; play_dir = 0;
        stat &= ~0xE0;
        resp1(4, stat);                              /* INT4: data end */
        return;
    }
    sched_set(EV_CDREAD, when + sector_period(), play_event);
}

static void start_play(uint32_t lba, int dir) {
    reading = 0; have_last = 0;
    sched_cancel(EV_CDREAD);
    uint64_t seek = spin_up() + seek_time(cur_lba, lba);
    cur_lba = lba; park_ofs = 0;
    play_track = track_of(lba);
    playing = 1; play_dir = dir;
    stat = (stat & ~0xE4) | 0x40;                    /* seeking (only the seek bit) */
    sched_set(EV_CDREAD, g_cpu.cyc + seek + sector_period(), play_event);
    LOGN(2, "CD play from sector %u (track %d)", lba, play_track);
}

/* PSX_CDDA_TEST=track,frame[,seconds]: start playing a track (at an offset)
 * at a given frame (testing). */
void cdrom_debug_frame(int frame) {
    static int trk = -1, at, secs;
    if (trk < 0) {
        const char *e = getenv("PSX_CDDA_TEST");
        trk = 0;
        if (e) sscanf(e, "%d,%d,%d", &trk, &at, &secs);
    }
    if (trk && frame == at && trk <= ntracks) {
        start_play(tracks[trk].start + (uint32_t)secs * 75, 0);
        LOG("CD-DA test: playing track %d from %d s", trk, secs);
    }
}

/* ------------------------------------------------------------ commands */
static void cmd_event(uint64_t when);

/* EV_CDROM fires at the earlier of the pending first and second responses */
static void cmd_schedule(void) {
    if (ack_pending && (!done_pending || ack_at <= done_at)) sched_set(EV_CDROM, ack_at, cmd_event);
    else if (done_pending) sched_set(EV_CDROM, done_at, cmd_event);
    else sched_cancel(EV_CDROM);
}

/* The command being executed (ack_cmd) sends its second response later */
static void second_response_later(uint64_t delay) {
    done_pending = 1; done_cmd = ack_cmd; done_at = g_cpu.cyc + delay;
    cmd_schedule();
}

/* Commands that start, stop or redirect the drive (or send a second
 * response of their own) replace a pending second response; the others
 * (Getstat, Setloc, Setmode, Getparam, GetlocL/P, GetTN/TD, ...) leave it
 * running. A pending Stop's second response is dropped by any command
 * (psx-spx "BUSYSTS flag"). */
static int replaces_second_response(uint8_t c) {
    switch (c) {
    case 0x03: case 0x06: case 0x07: case 0x08: case 0x09: case 0x0A: case 0x12:
    case 0x15: case 0x16: case 0x1A: case 0x1B: case 0x1C: case 0x1E: return 1;
    }
    return done_cmd == 0x08;
}

/* Header GetlocL reports: the sector's own header, or for sectors outside
 * the image (the track 1 pregap) a Mode 2 header with their position. */
static void header_at(uint32_t lba) {
    uint8_t s[2352];
    if (lba < 0x80000000u && tracks[track_of(lba)].audio) return;
    if (cdrom_read_raw_sector(lba, s)) {
        memcpy(last_header, s + 12, 4);
        memcpy(last_header + 4, s + 16, 4);
    } else {
        uint32_t ab = lba + 150;
        memset(last_header, 0, sizeof last_header);
        last_header[0] = i2bcd(ab / 4500); last_header[1] = i2bcd((ab / 75) % 60); last_header[2] = i2bcd(ab % 75);
        last_header[3] = 2;
    }
    header_valid = 1;
}

static int is_sbi(uint32_t lba) {
    for (int i = 0; i < sbi_count; i++) if (sbi[i].lba == lba) return 1;
    return 0;
}

/* Subchannel Q as reported by GetlocP. LibCrypt sectors carry corrupted Q
 * data with a failing CRC; the drive discards those and keeps reporting the
 * last valid Q, which is what the protection check looks for. */
static void q_for_lba(uint32_t lba, uint8_t *q) {
    while (lba > 0 && lba < 0x80000000u && is_sbi(lba)) lba--;
    if (lba < 0x80000000u && lba >= disc_sectors && disc_sectors) {   /* lead-out: track AAh */
        uint32_t rel = lba - disc_sectors, ab = lba + 150;
        q[0] = 0x41; q[1] = 0xAA; q[2] = 0x01;
        q[3] = i2bcd(rel / 4500); q[4] = i2bcd((rel / 75) % 60); q[5] = i2bcd(rel % 75);
        q[6] = 0;
        q[7] = i2bcd(ab / 4500); q[8] = i2bcd((ab / 75) % 60); q[9] = i2bcd(ab % 75);
        return;
    }
    int t = lba >= 0x80000000u ? 1 : track_of(lba);     /* before 00:02:00: track 1's pregap */
    /* within a track: relative time from INDEX 01; in the pregap before it
     * (INDEX 00) the relative time counts down to the track start */
    int pregap = (int32_t)lba < (int32_t)tracks[t].start;
    if (t < ntracks && lba >= tracks[t + 1].start - 150 && lba < tracks[t + 1].start && tracks[t + 1].audio) { t++; pregap = 1; }
    /* in the pregap the relative time counts down to 00:00:00 at its last sector */
    uint32_t rel = pregap ? tracks[t].start - lba - 1 : lba - tracks[t].start, ab = lba + 150;
    q[0] = tracks[t].audio ? 0x01 : 0x41; q[1] = i2bcd(t); q[2] = pregap ? 0x00 : 0x01;
    q[3] = i2bcd(rel / 4500); q[4] = i2bcd((rel / 75) % 60); q[5] = i2bcd(rel % 75);
    q[6] = 0;
    q[7] = i2bcd(ab / 4500); q[8] = i2bcd((ab / 75) % 60); q[9] = i2bcd(ab % 75);
}

/* Number of parameters a command takes: -1 any, -2 none or one (Play),
 * -3 one or more (Test). A wrong count fails with error 20h. */
static int param_count(uint8_t c) {
    switch (c) {
    case 0x02: return 3;
    case 0x03: return -2;
    case 0x0D: return 2;
    case 0x0E: case 0x12: case 0x14: return 1;
    case 0x19: return -3;
    case 0x01: case 0x04: case 0x05: case 0x06: case 0x07: case 0x08: case 0x09: case 0x0A:
    case 0x0B: case 0x0C: case 0x0F: case 0x10: case 0x11: case 0x13: case 0x15: case 0x16:
    case 0x1A: case 0x1B: case 0x1E: return 0;
    }
    return -1;
}

/* commands that fail with error 80h ("cannot respond yet") without a
 * readable disc: 02h-09h, 0Bh-0Dh, 10h-16h, 1Bh, 1Dh */
static int needs_disc(uint8_t c) {
    return (c >= 0x02 && c <= 0x09) || (c >= 0x0B && c <= 0x0D) || (c >= 0x10 && c <= 0x16) || c == 0x1B || c == 0x1D;
}

static int disc_readable(void) { return !shell_open && ndfiles > 0; }

static void exec_command(uint8_t c) {
    uint8_t b[16];
    int want = param_count(c);
    motor_update();
    /* a new Init while one is running is dropped without any response (psx-spx) */
    if (c == 0x0A && done_pending && done_cmd == 0x0A) { LOGN(2, "CD Init while Init runs: dropped"); return; }
    if ((want >= 0 && nparams != want) || (want == -2 && nparams > 1) || (want == -3 && nparams < 1)) {
        LOGN(2, "CD cmd %02X: %d parameters, error 20h", c, nparams);
        resp_err(0x20);
        return;
    }
    if (!disc_readable() && needs_disc(c)) { resp_err(0x80); return; }
    if (done_pending && replaces_second_response(c)) done_pending = 0;
    switch (c) {
    case 0x01:                                                          /* Getstat (Nop) */
        resp1(3, stat);
        if (!shell_open) stat &= ~0x10;          /* shell-open flag clears once the lid is closed */
        stat &= ~0x04;                           /* and the seek error flag */
        break;
    case 0x02:                                                          /* Setloc */
        /* packed BCD with ss < 60h and ff < 75h, else INT5(stat,10h) */
        if (!bcd_ok(params[0]) || !bcd_ok(params[1]) || !bcd_ok(params[2]) || params[1] >= 0x60 || params[2] >= 0x75) {
            LOGN(2, "CD Setloc %02X:%02X:%02X invalid, error 10h", params[0], params[1], params[2]);
            resp_err(0x10);
            break;
        }
        seek_target = msf2lba(bcd2i(params[0]), bcd2i(params[1]), bcd2i(params[2]));
        seek_pending = 1;
        resp1(3, stat);
        break;
    case 0x06: case 0x1B:                                               /* ReadN/ReadS */
        resp1(3, stat);
        {
            /* a new target, or a resume after Pause (the drive finds the
             * last sector again), is a seek; a Read while reading, or right
             * after SeekL/SeekP to the same place, starts at once */
            int resume = !seek_pending && !reading && have_last;
            uint64_t motor = spin_up();
            uint32_t from = cur_lba, to = seek_pending ? seek_target : resume ? last_lba : cur_lba;
            if (seek_out_of_disc(to)) to = disc_sectors;
            if (resume) cur_lba = last_lba;                 /* last sector once more */
            uint64_t seek = (seek_pending || resume || motor) ? seek_time(from, to) : 20000;
            /* during the seek only the seek bit is set; read_event sets the
             * read bit when the first sector arrives */
            stat = (stat & ~0xE4) | 0x40;
            start_reading(motor + seek + sector_period());
        }
        break;
    case 0x07:                                                          /* MotorOn */
        /* works only with the motor off, else INT5(stat,20h) (psx-spx) */
        if ((stat & 0x02) || motor_change > 0) { resp_err(0x20); break; }
        resp1(3, stat);
        second_response_later(spin_up());
        break;
    case 0x08: {                                                        /* Stop */
        int spinning = (stat & 0x02) || motor_change > 0;
        have_last = 0; reading = 0; playing = 0; play_dir = 0; sched_cancel(EV_CDREAD);
        stat &= ~0xE0;                           /* the first response already shows reading off */
        resp1(3, stat);
        /* the motor bit clears with the second response (psx-spx) */
        uint64_t t = !spinning ? T_STOP_IDLE : (mode & 0x80) ? T_STOP_2X : T_STOP_1X;
        if (spinning) spin_down(t); else motor_change = 0;
        second_response_later(t);
        break;
    }
    case 0x09: {                                                        /* Pause */
        int active = reading || playing;
        resp1(3, stat);
        if (reading && have_last) header_at(last_lba + HOLD_HDR);     /* see HOLD_HDR */
        reading = 0; playing = 0; play_dir = 0; sched_cancel(EV_CDREAD);
        stat &= ~0xE0;
        second_response_later(!active ? T_PAUSE_IDLE : (mode & 0x80) ? T_PAUSE_2X : T_PAUSE_1X);
        break;
    }
    case 0x0A: {                                                        /* Init */
        resp1(3, stat);
        reading = 0; playing = 0; play_dir = 0; sched_cancel(EV_CDREAD);
        /* mode 20h (psx-spx), motor on, abort all commands */
        mode = 0x20; size_mode = 0x20; stat = shell_open ? 0x10 : (uint8_t)(stat & 0x12);
        /* the head goes back to the start of the disc */
        uint64_t motor = shell_open ? 0 : spin_up();
        second_response_later(motor + T_INIT_DONE + travel_time(cur_lba, 0));
        cur_lba = 0; have_last = 0; park_ofs = PARK_INIT;
        if (header_valid) header_at((uint32_t)HOLD_HDR);              /* see HOLD_HDR */
        break;
    }
    case 0x0B: muted = 1; LOGN(2, "CD mute"); resp1(3, stat); break;
    case 0x0C: muted = 0; resp1(3, stat); break;
    case 0x0D: filter_file = params[0]; filter_chan = params[1]; resp1(3, stat); break;
    case 0x0E:                                                          /* Setmode */
        mode = params[0];
        if (!(mode & 0x10)) size_mode = mode & 0x20;   /* ignore bit: keep the previous sector size */
        resp1(3, stat);
        break;
    case 0x0F: b[0] = stat; b[1] = mode; b[2] = 0; b[3] = filter_file; b[4] = filter_chan; push_resp(3, b, 5); break;
    case 0x10:                                                          /* GetlocL */
        /* error 80h until a header has been read, during a seek (only
         * subchannel data is decoded then), while playing CD-DA and with
         * the disc spun down */
        if (!header_valid || (stat & 0x40) || playing || !(stat & 0x02)) { resp_err(0x80); break; }
        push_resp(3, last_header, 8);
        break;
    case 0x11: {                                                        /* GetlocP */
        uint8_t q[10];
        if (!(stat & 0x02)) { resp_err(0x80); break; }                  /* disc spun down */
        /* reading: the sector just read; paused: the last sector read
         * (the drive holds that position); after a seek: near the target */
        uint32_t lba = reading ? (cur_lba > 0 ? cur_lba - 1 : 0)
                     : (!playing && have_last) ? last_lba : (uint32_t)((int32_t)cur_lba + park_ofs);
        q_for_lba(lba, q);
        b[0] = q[1]; b[1] = q[2]; b[2] = q[3]; b[3] = q[4]; b[4] = q[5]; b[5] = q[7]; b[6] = q[8]; b[7] = q[9];
        LOGN(2, "GetlocP lba=%u -> %02X %02X %02X:%02X:%02X %02X:%02X:%02X", lba, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
        push_resp(3, b, 8);
        break;
    }
    case 0x12:                                                          /* SetSession */
        /* session 0: INT5(stat,10h); the disc has one session, so 2 and
         * up fail after INT3 with two INT5(06h,40h) (psx-spx) */
        if (params[0] == 0) { resp_err(0x10); break; }
        if (reading || playing) { resp_err(0x80); break; }
        resp1(3, stat);
        stat = (stat & ~0xE0) | 0x40;
        session_bad = params[0] > 1;
        second_response_later(spin_up() + 30000);
        break;
    case 0x13: b[0] = stat; b[1] = 0x01; b[2] = i2bcd(ntracks); push_resp(3, b, 3); break; /* GetTN */
    case 0x14: {                                                        /* GetTD */
        int n = bcd2i(params[0]);
        if (!bcd_ok(params[0]) || n > ntracks) { resp_err(0x10); break; }
        uint32_t t = (n == 0 ? disc_sectors : tracks[n].start) + 150;   /* 0 = lead-out */
        b[0] = stat; b[1] = i2bcd(t / 4500); b[2] = i2bcd((t / 75) % 60);
        push_resp(3, b, 3);
        break;
    }
    case 0x15: case 0x16:                                               /* SeekL/SeekP */
        resp1(3, stat);
        reading = 0; playing = 0; play_dir = 0; sched_cancel(EV_CDREAD);
        have_last = 0;
        seek_failed = 0; park_ofs = 0;
        {
            uint64_t motor = spin_up();
            uint64_t seek = seek_time(cur_lba, cur_lba);
            stat = (stat & ~0xE4) | 0x40;
            if (seek_pending) {
                seek_pending = 0;
                if (seek_cmd_out_of_disc(seek_target)) {
                    seek_failed = 1;
                    seek = seek_time(cur_lba, disc_sectors);
                    LOGN(2, "CD seek to sector %u past the lead-out (%u), error 04h", seek_target, disc_sectors);
                } else { seek = seek_time(cur_lba, seek_target); cur_lba = seek_target; }
            }
            second_response_later(motor + seek);
        }
        break;
    case 0x19:                                                          /* Test */
        if (params[0] == 0x20) { b[0] = 0x97; b[1] = 0x01; b[2] = 0x10; b[3] = 0xC2; push_resp(3, b, 4); }
        else resp1(3, stat);
        break;
    case 0x1A:                                                          /* GetID */
        if (shell_open) { b[0] = 0x11; b[1] = 0x80; push_resp(5, b, 2); break; }
        if (motor_change > 0) { b[0] = 0x01; b[1] = 0x80; push_resp(5, b, 2); break; }   /* spin-up */
        resp1(3, stat); second_response_later(T_GETID);
        break;
    case 0x1C:                                                          /* Reset */
        /* INT3(stat) with any number of parameters; aborts reading and
         * playing; no second response (psx-spx) */
        resp1(3, stat);
        reading = 0; playing = 0; play_dir = 0; sched_cancel(EV_CDREAD);
        stat &= ~0xE0;
        break;
    case 0x1E: resp1(3, stat); second_response_later(200000); break;   /* ReadTOC */
    case 0x03: {                                                        /* Play [track] */
        int n = nparams > 0 ? bcd2i(params[0]) : 0;
        uint32_t to = cur_lba;
        if (n >= 1 && n <= ntracks) { to = tracks[n].start; seek_pending = 0; }
        else if (seek_pending) { to = seek_target; seek_pending = 0; }
        resp1(3, stat);
        start_play(to, 0);
        break;
    }
    case 0x04: case 0x05:                                               /* Forward / Backward */
        if (!(stat & 0x02)) { resp_err(0x80); break; }                  /* disc spun down */
        resp1(3, stat);
        if (playing) play_dir = c == 0x04 ? 1 : -1;
        break;
    default:
        LOG("CDROM: unknown command %02X", c);
        resp_err(0x40);
        break;
    }
}

/* When the first response to a command arrives (see the timing table). */
static uint64_t first_response_delay(uint8_t c) {
    motor_update();
    if (c == 0x0A || c == 0x1E) return T_FIRST_INIT;
    return (stat & 0x02) ? T_FIRST : T_FIRST_STOP;
}

static void second_response(uint8_t c) {
    if (shell_open) return;                      /* the lid was opened: the command was aborted */
    motor_update();
    uint8_t b[8];
    switch (c) {
    case 0x1A:
        /* stat, flags (bit7 denied/audio, bit6 missing, bit4 audio), disc
         * type, ATIP, "SCEx"; errors arrive as INT5 */
        memset(b, 0, sizeof b);
        if (!ndfiles) { b[0] = 0x08; b[1] = 0x40; push_resp(5, b, 8); }
        else if (disc_audio) { b[0] = 0x0A; b[1] = 0x90; push_resp(5, b, 8); }
        else if (!disc_region) { b[0] = 0x0A; b[1] = 0x80; b[2] = disc_type; push_resp(5, b, 8); }
        else {
            b[0] = 0x02; b[1] = 0x00; b[2] = disc_type; b[3] = 0x00;
            b[4] = 'S'; b[5] = 'C'; b[6] = 'E'; b[7] = (uint8_t)disc_region;
            push_resp(2, b, 8);
        }
        break;
    case 0x15: case 0x16:
        stat &= ~0x40;
        if (seek_failed) { seek_failed = 0; resp_seek_err(); break; }   /* INT5(stat+4, 04h) */
        if (c == 0x15) {                                                /* SeekL finds the data header */
            /* outside the image (pregap, lead-out) the console reports the sector before the target */
            int outside = cur_lba >= 0x80000000u || cur_lba >= disc_sectors;
            header_at(outside ? cur_lba - 1 : cur_lba);
        }
        park_ofs = c == 0x15 ? ((mode & 0x80) ? PARK_SEEKL_2X : PARK_SEEKL_1X)
                             : ((mode & 0x80) ? PARK_SEEKP_2X : PARK_SEEKP_1X);
        resp1(2, stat);
        break;
    case 0x12:
        stat &= ~0x40;
        if (session_bad) {                       /* no such session: two INT5(06h,40h), motor stops */
            session_bad = 0;
            b[0] = 0x06; b[1] = 0x40;
            push_resp(5, b, 2); push_resp(5, b, 2);
            stat &= ~0x02; motor_change = 0;
            break;
        }
        resp1(2, stat);
        break;
    default:
        resp1(2, stat);
        break;
    }
}

static void cmd_event(uint64_t when) {
    if (ack_pending && when >= ack_at) {
        ack_pending = 0;
        busy = 0;
        exec_command(ack_cmd);
        nparams = 0;
    }
    if (done_pending && when >= done_at) {
        done_pending = 0;
        second_response(done_cmd);
    }
    cmd_schedule();
}

/* ------------------------------------------------------------ disc swap */
/* Opening the lid aborts reading and playing; the drive reports INT5 with
 * error 08h whether or not a command was running, and stat bit 4 stays set
 * until a Getstat after the lid is closed again. The ps1-tests console
 * (cdrom/disc-swap) sends INT5 with stat 01h, then Getstat reads 12h (the
 * motor still turns), 10h once it has stopped, and 00h after the lid is
 * closed, while the disc spins up. psx-spx says stat 11h; the console log is
 * followed. The motor runs down in the time Stop takes. */
int cdrom_shell_is_open(void) { return shell_open; }

void cdrom_open_shell(void) {
    if (shell_open) return;
    shell_open = 1;
    reading = 0; playing = 0; play_dir = 0; seek_pending = 0; have_last = 0;
    sched_cancel(EV_CDREAD);
    done_pending = 0; cmd_schedule();
    sector_ready = 0; fifo_len = fifo_pos = 0;
    motor_update();
    stat = (uint8_t)(0x10 | (stat & 0x02));
    if (stat & 0x02) spin_down((mode & 0x80) ? T_STOP_2X : T_STOP_1X); else motor_change = 0;
    uint8_t b[2] = { 0x01, 0x08 };
    push_resp(5, b, 2);
    LOG("CD: shell opened");
}

/* Close the lid with the disc image at path (NULL: leave the drive empty).
 * Returns 0 if the image could not be opened (the drive is then empty). */
int cdrom_close_shell(const char *path) {
    int ok = 1;
    if (path) ok = cdrom_open(path);
    else close_disc();
    shell_open = 0;
    cur_lba = 0; last_lba = 0; header_valid = 0; park_ofs = 0;
    memset(xa_hist, 0, sizeof xa_hist);
    stat &= 0x10;                                /* bit 4 until Getstat; motor off */
    motor_change = 0;
    if (ndfiles) { motor_change = 1; motor_at = g_cpu.cyc + T_SPINUP; }   /* spins up (see T_SPINUP) */
    LOG("CD: shell closed, %s", ndfiles ? "disc inserted" : "no disc");
    return ok;
}

void cdrom_state(char *out, int n) {   /* debugging (PSX_IO_TRACE) */
    snprintf(out, n, "cd: reading %d playing %d stat %02X iflag %02X ie %02X queue %d busy %d ack %d done %d cmd %02X lba %u sector_ready %d",
             reading, playing, stat, iflag, ie, queue_len, busy, ack_pending, done_pending, pending_cmd, cur_lba, sector_ready);
}

uint8_t cdrom_read(uint32_t reg) {
    switch (reg) {
    case 0: {
        uint8_t s = index_reg & 3;
        if (nparams == 0) s |= 0x08;
        if (nparams < 16) s |= 0x10;
        if (resp_pos < nresp) s |= 0x20;
        if (fifo_pos < fifo_len) s |= 0x40;
        if (busy) s |= 0x80;
        return s;
    }
    case 1: return resp_pos < nresp ? resp[resp_pos++] : 0;
    case 2: return fifo_pos < fifo_len ? data_fifo[fifo_pos++] : 0;
    case 3:
        if (index_reg & 1) return iflag | 0xE0;
        return ie | 0xE0;
    }
    return 0;
}

static void load_data_fifo(void) {
    if (!sector_ready) { fifo_len = fifo_pos = 0; return; }
    if (sector_ready == 2) {             /* CD-DA sector (mode bit 0): raw audio, no header */
        fifo_len = (size_mode & 0x20) ? 0x924 : 0x800;
        memcpy(data_fifo, sector, fifo_len);
    } else if (size_mode & 0x20) { memcpy(data_fifo, sector + 12, 0x924); fifo_len = 0x924; }
    else { memcpy(data_fifo, sector + 24, 0x800); fifo_len = 0x800; }
    fifo_pos = 0;
    LOGN(3, "CD fifo: sector %02X:%02X:%02X mode %02X, %d bytes (head now at %u)", sector[12], sector[13], sector[14],
         mode, fifo_len, cur_lba);
}

void cdrom_write(uint32_t reg, uint8_t v) {
    switch (reg) {
    case 0: index_reg = v & 3; return;
    case 1:
        switch (index_reg) {
        case 0:
            pending_cmd = v;
            { extern int g_frame_no; LOGN(2, "CD cmd %02X params %d [%02X %02X %02X] lba=%u (frame %d, cyc %llu)", v, nparams, params[0], params[1], params[2], cur_lba, g_frame_no, (unsigned long long)g_cpu.cyc); }
            busy = 1;
            nresp = resp_pos = 0;
            ack_pending = 1; ack_cmd = v; ack_at = g_cpu.cyc + first_response_delay(v);
            cmd_schedule();
            break;
        case 3: atv_pend[2] = v; break;   /* right -> right */
        }
        return;
    case 2:
        switch (index_reg) {
        case 0: if (nparams < 16) params[nparams++] = v; break;
        case 1: ie = v & 0x1F; if (iflag & ie) irq_raise(IRQ_CDROM); break;   /* pending answer fires once enabled */
        case 2: atv_pend[0] = v; break;   /* left -> left */
        case 3: atv_pend[3] = v; break;   /* right -> left */
        }
        return;
    case 3:
        switch (index_reg) {
        case 0:
            if (v & 0x80) { if (fifo_pos >= fifo_len) load_data_fifo(); }
            else { fifo_len = fifo_pos = 0; }
            break;
        case 1:
            iflag &= ~(v & 0x1F);
            if (v & 0x40) nparams = 0;
            if ((iflag & 7) == 0) queue_pump();
            break;
        case 2: atv_pend[1] = v; break;   /* left -> right */
        case 3:
            xa_adpcm_mute = v & 1;
            if (v & 0x20) { LOGN(2, "CD ATV apply %02X %02X %02X %02X", atv_pend[0], atv_pend[1], atv_pend[2], atv_pend[3]); atv_ll = atv_pend[0]; atv_lr = atv_pend[1]; atv_rr = atv_pend[2]; atv_rl = atv_pend[3]; }
            break;
        }
        return;
    }
}

uint32_t cdrom_dma_read(void) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        uint8_t b = fifo_pos < fifo_len ? data_fifo[fifo_pos++] : 0;
        v |= (uint32_t)b << (i * 8);
    }
    return v;
}

void cdrom_init(void) {
    stat = 0x02;
    mode = 0;
    /* The BIOS boots the game from the CD and leaves all CD interrupts
     * enabled. Games rely on that: a PAL disc with LibCrypt protection's first command (Getstat) waits
     * for the interrupt and otherwise sits out a ~15 s library timeout. */
    ie = 0x1F;
    nparams = nresp = resp_pos = 0;
    queue_len = 0;
    header_valid = 0;
}
