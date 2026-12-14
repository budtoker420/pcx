/* PS2 save states: the file format and the order of the sections. See ps2_state.h and docs/ps2-hardware.md
 * ("Save states").
 *
 * File: a 64-byte header (magic "PCXSTATE", format version, the PCX version that wrote it, the game's serial,
 * the frame), then one section per module: an 8-byte tag, the byte count, the bytes. A state is refused when
 * the magic, format version, PCX version or serial differ, or when a section is missing or does not have the
 * size its module reads (the build's structures changed). Loading first keeps a copy of the running machine in
 * memory; a refused state puts that copy back, so a failed F7 changes nothing.
 *
 * A state is taken at a frame boundary (host_present): no guest callback is running on either CPU, the GS
 * worker has been drained (gs_sync) and every block cache is dropped after a load. Never includes psx.h. */
#include <stdlib.h>
#include <string.h>
#include "host.h"
#include "recomp.h"      /* g_game */
#include "version.h"
#include "ps2_state.h"

#define STATE_MAGIC "PCXSTATE"
#define STATE_FORMAT 1   /* bump when a saved structure changes */

void gs_sync(void);

void st_fail(StIO *s, const char *why) {
    if (!s->err) LOG("state: %s", why);
    s->err = 1;
}

void st_io(StIO *s, void *p, size_t n) {
    if (s->err) return;
    if (!s->load) {
        if (s->len + n > s->cap) {
            size_t cap = s->cap ? s->cap : (64u << 20);
            while (cap < s->len + n) cap *= 2;
            uint8_t *b = realloc(s->buf, cap);
            if (!b) { st_fail(s, "out of memory"); return; }
            s->buf = b; s->cap = cap;
        }
        memcpy(s->buf + s->len, p, n);
        s->len += n;
    } else {
        if (s->pos + n > s->end) { st_fail(s, "a section is shorter than this build expects"); return; }
        memcpy(p, s->buf + s->pos, n);
        s->pos += n;
    }
}

typedef struct { char tag[8]; void (*fn)(StIO *); } Section;
static const Section k_sections[] = {
    { "CORE", ps2_core_state }, { "EECPU", ee_cpu_state }, { "EEMEM", ee_mem_state }, { "EEKERN", ee_kernel_state },
    { "DMAC", ee_dmac_state }, { "TIMER", ee_timer_state }, { "EESIF", ee_sif_state }, { "GIF", gif_state },
    { "GSPRIV", gs_priv_state }, { "GSMEM", gs_mem_state }, { "GSDRAW", gs_draw_state }, { "VU", vu_state },
    { "VIF", vif_state }, { "IPU", ipu_state }, { "IOP", iop_state }, { "IOPCPU", iop_cpu_state },
    { "IOPMEM", iop_mem_state }, { "IOPSIF", iop_sif_state }, { "IOPHLE", iop_hle_state }, { "HLELIB", iop_hle_lib_state },
    { "HLESIF", iop_hle_sif_state }, { "IOPTHR", iop_thread_state }, { "CDVD", cdvd_state }, { "SIO2", sio2_state },
    { "MCARD", mc_state }, { "SPU2", spu2_state },
};
#define NSEC ((int)(sizeof k_sections / sizeof k_sections[0]))

typedef struct Header {
    char magic[8];
    uint32_t format, frame;
    char pcx[16];
    char serial[24];
    uint32_t nsec, reserved;
} Header;

/* the whole machine into s (saving) */
static void save_all(StIO *s) {
    Header h;
    gs_sync();
    memset(&h, 0, sizeof h);
    memcpy(h.magic, STATE_MAGIC, 8);
    h.format = STATE_FORMAT; h.frame = (uint32_t)g_frame_no; h.nsec = NSEC;
    snprintf(h.pcx, sizeof h.pcx, "%s", PCX_VERSION);
    snprintf(h.serial, sizeof h.serial, "%s", g_game ? g_game_id : "");
    ST(s, h);
    for (int i = 0; i < NSEC && !s->err; i++) {
        size_t at;
        uint32_t size = 0;
        st_io(s, (void *)k_sections[i].tag, 8);
        at = s->len;
        ST(s, size);
        k_sections[i].fn(s);
        if (s->err) break;
        size = (uint32_t)(s->len - at - 4);
        memcpy(s->buf + at, &size, 4);
    }
}

/* the machine from the bytes of a state; 0 (and a log line) if they are not a state this build can use */
static int check_header(const uint8_t *b, size_t n, const char *what) {
    Header h;
    if (n < sizeof h) { LOG("state: %s is not a save state", what); return 0; }
    memcpy(&h, b, sizeof h);
    h.pcx[sizeof h.pcx - 1] = 0; h.serial[sizeof h.serial - 1] = 0;
    if (memcmp(h.magic, STATE_MAGIC, 8)) { LOG("state: %s is not a save state", what); return 0; }
    if (h.format != STATE_FORMAT || strcmp(h.pcx, PCX_VERSION)) {
        LOG("state: %s was saved by PCX %s (state format %u); this is PCX %s (format %u): refused", what, h.pcx, h.format, PCX_VERSION, STATE_FORMAT);
        return 0;
    }
    if (!g_game || strcmp(h.serial, g_game_id)) {
        LOG("state: %s belongs to %s, not to the running game %s: refused", what, h.serial, g_game ? g_game_id : "(none)");
        return 0;
    }
    if (h.nsec != NSEC) { LOG("state: %s has %u sections, this build %d: refused", what, h.nsec, NSEC); return 0; }
    return 1;
}
static int load_all(uint8_t *b, size_t n) {
    StIO s;
    Header h;
    memset(&s, 0, sizeof s);
    s.load = 1; s.buf = b; s.end = n;
    ST(&s, h);
    gs_sync();
    for (int i = 0; i < NSEC && !s.err; i++) {
        char tag[8];
        uint32_t size;
        st_io(&s, tag, 8);
        ST(&s, size);
        if (s.err) break;
        if (memcmp(tag, k_sections[i].tag, 8)) { LOG("state: section %.8s found where %.8s was expected", tag, k_sections[i].tag); s.err = 1; break; }
        if (s.pos + size > n) { st_fail(&s, "the file is cut short"); break; }
        s.end = s.pos + size;
        k_sections[i].fn(&s);
        if (!s.err && s.pos != s.end) {
            LOG("state: section %.8s has %u bytes, this build reads %u: the build's structures differ", tag, size, (unsigned)(s.pos - (s.end - size)));
            s.err = 1;
        }
        s.end = n;
    }
    gs_sync();
    return !s.err;   /* the frame counter came back with the host's state (CORE section) */
}

static uint8_t *read_file(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    uint8_t *b;
    long sz;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); sz = ftell(f); fseek(f, 0, SEEK_SET);
    b = sz > 0 ? malloc((size_t)sz) : NULL;
    if (!b || fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); fclose(f); return NULL; }
    fclose(f);
    *n = (size_t)sz;
    return b;
}

static void roundtrip_check(const StIO *a) {
    StIO b;
    size_t pa = sizeof(Header), pb = sizeof(Header);
    int bad = 0;
    uint8_t *copy = malloc(a->len);
    if (!copy) return;
    memcpy(copy, a->buf, a->len);
    if (!load_all(copy, a->len)) { LOG("state check: the state does not load back"); free(copy); return; }
    memset(&b, 0, sizeof b);
    save_all(&b);
    for (int i = 0; i < NSEC && pa + 12 <= a->len && pb + 12 <= b.len; i++) {
        uint32_t na, nb;
        memcpy(&na, a->buf + pa + 8, 4); memcpy(&nb, b.buf + pb + 8, 4);
        if (na != nb) { LOG("state check: %.8s: %u bytes, then %u", k_sections[i].tag, na, nb); bad++; }
        else for (uint32_t k = 0; k < na; k++)
            if (a->buf[pa + 12 + k] != b.buf[pb + 12 + k]) { LOG("state check: %.8s differs at byte %u (%02X, then %02X)", k_sections[i].tag, k, a->buf[pa + 12 + k], b.buf[pb + 12 + k]); bad++; break; }
        pa += 12 + na; pb += 12 + nb;
    }
    LOG("state check: %s", bad ? "the state does not come back the same" : "every section comes back the same");
    free(b.buf); free(copy);
}

int ps2_state_save(const char *path) {
    StIO s;
    FILE *f;
    int ok;
    memset(&s, 0, sizeof s);
    save_all(&s);
    if (s.err) { free(s.buf); LOG("state: not saved"); return 0; }
    {   /* PCX_STATE_CHECK=1: load the state back and save again; every section must come out the same */
        const char *e = getenv("PCX_STATE_CHECK");
        if (e && *e == '1') roundtrip_check(&s);
    }
    f = fopen(path, "wb");
    ok = f && fwrite(s.buf, 1, s.len, f) == s.len;
    if (f && fclose(f)) ok = 0;
    free(s.buf);
    if (!ok) { LOG("state: cannot write %s", path); return 0; }
    LOG("state: frame %d saved to %s (%u KB)", g_frame_no, path, (unsigned)(s.len >> 10));
    return 1;
}

int ps2_state_load(const char *path) {
    size_t n = 0;
    uint8_t *b = read_file(path, &n);
    StIO backup;
    if (!b) { LOG("state: cannot read %s", path); return 0; }
    if (!check_header(b, n, path)) { free(b); return 0; }
    memset(&backup, 0, sizeof backup);
    save_all(&backup);                 /* the machine as it is, in case the state turns out to be unusable */
    if (!load_all(b, n)) {
        LOG("state: %s could not be loaded: the machine carries on as before", path);
        if (backup.err || !load_all(backup.buf, backup.len)) host_fatal("A save state failed to load and the machine could not be put back.");
        free(backup.buf); free(b);
        return 0;
    }
    free(backup.buf); free(b);
    LOG("state: frame %d loaded from %s", g_frame_no, path);
    return 1;
}
