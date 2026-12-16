/* The PlayStation 2 disc image and the rom0 data files. Contract in
 * ps2_hw.h. Written from public documentation only (ECMA-119 / ISO 9660,
 * ps2tek, the layout of raw CD sectors).
 *
 * An image is a file of 2048-byte sectors (.iso) or of raw 2352-byte
 * sectors (.bin, found through a .cue sheet or given directly; mode 1 and
 * mode 2 form 1). Either way the rest of the emulator sees user data only:
 * logical sector n is the n-th 2048 bytes of data, LSN 16 holds the ISO 9660
 * primary volume descriptor. The file stays open and is read with 64-bit
 * offsets (DVD images are over 4 GB). */
#include <ctype.h>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ee.h"
#include "ps2_hw.h"

static FILE *g_f;
static int g_secsize, g_off;         /* bytes per sector in the file, offset of the user data inside one */
static uint32_t g_sectors, g_layer1;
static int g_dvd;

int ps2_disc_is_open(void) { return g_f != NULL; }
uint32_t ps2_disc_sectors(void) { return g_f ? g_sectors : 0; }
int ps2_disc_is_dvd(void) { return g_f && g_dvd; }
uint32_t ps2_disc_layer1_start(void) { return g_f ? g_layer1 : 0; }

void ps2_disc_close(void) {
    if (g_f) fclose(g_f);
    g_f = NULL; g_sectors = g_layer1 = 0; g_dvd = 0;
}

int ps2_disc_read(uint32_t lsn, int count, uint8_t *out) {
    if (!g_f || count < 0 || (uint64_t)lsn + (uint64_t)count > g_sectors) return 0;
    if (g_secsize == 2048)
        return _fseeki64(g_f, (int64_t)lsn * 2048, SEEK_SET) == 0 && fread(out, 1, (size_t)count * 2048, g_f) == (size_t)count * 2048;
    uint8_t raw[2352];
    for (int i = 0; i < count; i++) {
        if (_fseeki64(g_f, (int64_t)(lsn + i) * 2352, SEEK_SET) || fread(raw, 1, 2352, g_f) != 2352) return 0;
        memcpy(out + (size_t)i * 2048, raw + g_off, 2048);
    }
    return 1;
}

/* the data file of a cue sheet (its first FILE line, next to the sheet), or the path itself */
static int data_file(const char *path, char *out, int n) {
    const char *ext = strrchr(path, '.');
    if (!ext || _stricmp(ext, ".cue")) { snprintf(out, n, "%s", path); return 1; }
    FILE *c = fopen(path, "r");
    char line[1024];
    int ok = 0;
    if (!c) return 0;
    while (fgets(line, sizeof line, c)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        char *q1 = strchr(s, '"'), *q2 = q1 ? strchr(q1 + 1, '"') : NULL;
        if (!_strnicmp(s, "FILE", 4) && q1 && q2) {
            *q2 = 0;
            const char *sl = strrchr(path, '\\'), *sl2 = strrchr(path, '/');
            if (sl2 > sl) sl = sl2;
            int dir = sl ? (int)(sl + 1 - path) : 0;
            if (strchr(q1 + 1, ':') || q1[1] == '\\' || q1[1] == '/') snprintf(out, n, "%s", q1 + 1);   /* absolute name */
            else snprintf(out, n, "%.*s%s", dir, path, q1 + 1);
            ok = 1;
            break;
        }
    }
    fclose(c);
    return ok;
}

int ps2_disc_open(const char *path) {
    char bin[512];
    uint8_t b[8], s[2048];
    ps2_disc_close();
    if (!path || !data_file(path, bin, sizeof bin)) return 0;
    g_f = fopen(bin, "rb");
    if (!g_f) return 0;
    /* sector size and user-data offset from where "CD001" sits in sector 16 */
    static const struct { int size, off; } probe[] = { { 2048, 0 }, { 2352, 24 }, { 2352, 16 } };
    int found = 0;
    for (int i = 0; i < 3 && !found; i++)
        if (!_fseeki64(g_f, (int64_t)16 * probe[i].size + probe[i].off + 1, SEEK_SET) && fread(b, 1, 5, g_f) == 5 && !memcmp(b, "CD001", 5)) {
            g_secsize = probe[i].size; g_off = probe[i].off; found = 1;
        }
    if (!found) { ps2_disc_close(); return 0; }
    int64_t len = _filelengthi64(_fileno(g_f));
    g_sectors = (uint32_t)(len / g_secsize);
    g_layer1 = 0;
    /* CD or DVD: raw 2352-byte sectors only come from CDs; of the .iso files, anything above
     * the 80-minute CD size (360000 sectors) is a DVD, a smaller one is taken for a CD */
    g_dvd = g_secsize == 2048 && g_sectors > 360000;
    /* a dual-layer image holds both layers: the first volume descriptor gives the size V of
     * layer 0, and layer 1 (which starts at LSN V) carries a descriptor of its own at V + 16 */
    if (ps2_disc_read(16, 1, s)) {
        uint32_t v;
        memcpy(&v, s + 80, 4);
        if (g_dvd && v > 16 && v < g_sectors && ps2_disc_read(v + 16, 1, s) && !memcmp(s + 1, "CD001", 5)) g_layer1 = v;
    }
    LOG("disc: %s, %u sectors (%s%s), layer 1 at %u", bin, g_sectors, g_dvd ? "DVD" : "CD", g_secsize == 2352 ? ", raw" : "", g_layer1);
    return 1;
}

/* ISO 9660: walk "\DIR\FILE.EXT;1" from the root directory record in the primary volume descriptor */
int ps2_disc_find(const char *path, uint32_t *lsn, uint32_t *size) {
    uint8_t s[2048];
    *lsn = *size = 0;
    if (!g_f || !path || !ps2_disc_read(16, 1, s) || memcmp(s + 1, "CD001", 5)) return 0;
    uint32_t dl, ds;
    memcpy(&dl, s + 158, 4); memcpy(&ds, s + 166, 4);
    const char *p = path;
    const char *colon = strchr(p, ':');          /* "cdrom0:\..." */
    if (colon) p = colon + 1;
    while (*p == '\\' || *p == '/') p++;
    while (*p) {
        char part[64];
        int n = 0;
        while (*p && *p != '\\' && *p != '/' && n < 63) part[n++] = *p++;
        part[n] = 0;
        while (*p == '\\' || *p == '/') p++;
        char *semi = strchr(part, ';');          /* ";1" is optional */
        if (semi) *semi = 0;
        if (!part[0]) continue;
        int found = 0;
        for (uint32_t k = 0; k < (ds + 2047) / 2048 && !found; k++) {
            if (!ps2_disc_read(dl + k, 1, s)) return 0;
            for (int i = 0; i < 2048 && s[i];) {
                int len = s[i], nl = s[i + 32];
                if (len < 34 || i + len > 2048) break;
                char nm[64];
                int c = nl < 63 ? nl : 63;
                memcpy(nm, s + i + 33, c); nm[c] = 0;
                char *sm = strchr(nm, ';');
                if (sm) *sm = 0;
                if (!_stricmp(nm, part)) {
                    memcpy(&dl, s + i + 2, 4); memcpy(&ds, s + i + 10, 4);
                    found = 1;
                    break;
                }
                i += len;
            }
        }
        if (!found) return 0;
    }
    *lsn = dl; *size = ds;
    return 1;
}

/* ------------------------------------------------------------ rom0 data
 * There is no console ROM here; the few non-module files programs read from it get values of
 * a late retail console (SCPH-7000x class) of the disc's region (ps2_set_region). Only the shape of
 * these is documented publicly; the values are plausible, not copied from a dump. */
/* ROMVER: 4 digits version (2.20), region letter (A = North America, E = Europe, J = Japan),
 * type (C = console), the ROM date YYYYMMDD, then CR LF: 16 bytes. ps2sdk's libgraph
 * (graph_get_region) picks PAL when the letter is 'E' and NTSC otherwise. */
static uint8_t k_romver[16] = { '0', '2', '2', '0', 'A', 'C', '2', '0', '0', '5', '0', '6', '2', '0', 0x0D, 0x0A };

void ps2_set_region(char r) { k_romver[4] = (uint8_t)(r == 'E' || r == 'J' ? r : 'A'); }
char ps2_region(void) { return (char)k_romver[4]; }
/* EXTINFO: the extension information of the ROM image: date (BCD, little endian) and
 * version (BCD) of the build, the rest zero */
static const uint8_t k_extinfo[16] = { 0x20, 0x06, 0x05, 0x20, 0x20, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

const uint8_t *ps2_rom0_file(const char *name, uint32_t *size) {
    if (name) {
        while (*name == '/' || *name == '\\') name++;
        if (!_stricmp(name, "ROMVER")) { *size = sizeof k_romver; return k_romver; }
        if (!_stricmp(name, "EXTINFO")) { *size = sizeof k_extinfo; return k_extinfo; }
    }
    *size = 0;
    return NULL;
}
