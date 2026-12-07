/* Game library: find the user's disc images, identify them, let the user
 * pick one. Any PlayStation disc can be played; nothing about a game is built
 * into the exe.
 *
 * Folders searched: [library] folders in pcx.ini (';'-separated,
 * default: none) and <exe dir>\games, each with one level of
 * subfolders, plus discs remembered from earlier runs. A disc is identified by
 * its boot executable (path from SYSTEM.CNF, SHA-1 of the file); the serial
 * comes from the boot file name (SCES_021.04 -> SCES-02104). An optional
 * profile (profiles\*.ini, matched by SHA-1) adds title and hints.
 * Identification results are cached per image path, size and modification
 * time.
 *
 * The platform comes from SYSTEM.CNF, not the folder: a BOOT2 line is a
 * PlayStation 2 disc, a BOOT line a PlayStation disc. Images: .cue/.bin (raw
 * 2352-byte sectors), .iso (2048-byte sectors, e.g. PS2 DVDs). PS2 discs are
 * listed but cannot be played yet; identifying one reads only SYSTEM.CNF and
 * directory records, never the game's files.
 *
 * Identification goes through a per-platform hook, so platforms share the
 * library and the picker. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include "psx.h"
#include "version.h"

#pragma comment(lib, "bcrypt.lib")

static GameInfo g_running;
GameInfo *g_game;

#define MAX_DISCS 256
typedef struct Disc {
    char path[MAX_PATH];
    GameInfo info;
} Disc;
static Disc discs[MAX_DISCS];
static int ndiscs;

/* ----------------------------------------------------------- profiles */
#define MAX_PROFILES 256
typedef struct Profile { char id[64], title[128], release[128], sha1[41]; int need_sbi; } Profile;
static Profile profiles[MAX_PROFILES];
static int nprofiles;

static void load_profiles(void) {
    /* profiles compiled into the exe; *.ini files in profiles\ next to the
     * exe (optional, for testing) come first and so take precedence */
    char pat[MAX_PATH];
    WIN32_FIND_DATAA fd;
    snprintf(pat, sizeof pat, "%s\\profiles\\*.ini", host_exe_dir());
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (nprofiles >= MAX_PROFILES) break;
        char f[MAX_PATH], buf[32];
        snprintf(f, sizeof f, "%s\\profiles\\%s", host_exe_dir(), fd.cFileName);
        Profile *p = &profiles[nprofiles];
        GetPrivateProfileStringA("game", "exe_sha1", "", p->sha1, sizeof p->sha1, f);
        if (!p->sha1[0]) continue;
        GetPrivateProfileStringA("game", "id", "", p->id, sizeof p->id, f);
        GetPrivateProfileStringA("game", "title", "", p->title, sizeof p->title, f);
        GetPrivateProfileStringA("game", "release", "", p->release, sizeof p->release, f);
        GetPrivateProfileStringA("game", "require_sbi", "no", buf, sizeof buf, f);
        p->need_sbi = !_stricmp(buf, "yes") || !strcmp(buf, "1") || !_stricmp(buf, "true");
        nprofiles++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

static void use_profile(GameInfo *g, const char *id, const char *title, const char *release, int need_sbi) {
    snprintf(g->profile_id, sizeof g->profile_id, "%s", id);
    snprintf(g->title, sizeof g->title, "%s", title[0] ? title : g->serial);
    snprintf(g->release, sizeof g->release, "%s", release);
    g->need_sbi = need_sbi;
}

static void apply_profile(GameInfo *g, const char *image) {
    for (int i = 0; i < nprofiles; i++)                         /* profiles\*.ini override */
        if (!_stricmp(profiles[i].sha1, g->sha1)) {
            use_profile(g, profiles[i].id, profiles[i].title, profiles[i].release, profiles[i].need_sbi);
            return;
        }
    for (int i = 0; i < g_embedded_profile_count; i++) {         /* compiled into the exe */
        const EmbeddedProfile *e = &g_embedded_profiles[i];
        if (!_stricmp(e->sha1, g->sha1)) { use_profile(g, e->id, e->title, e->release, e->need_sbi); return; }
    }
    /* no profile: the image's file name is the best title we have */
    const char *f = strrchr(image, '\\');
    f = f ? f + 1 : image;
    snprintf(g->title, sizeof g->title, "%s", f);
    char *dot = strrchr(g->title, '.');
    if (dot) *dot = 0;
    snprintf(g->release, sizeof g->release, "%s", g->serial);
}

/* ---------------------------------------------------------- disc reading */
/* sector size of the image opened last: 2048 (.iso) or 2352 (raw CD) */
static int g_secsize = 2352;

static int read_user(FILE *f, uint32_t lba, uint8_t *out) {
    uint8_t raw[2352];
    if (g_secsize == 2048)
        return !_fseeki64(f, (int64_t)lba * 2048, SEEK_SET) && fread(out, 1, 2048, f) == 2048;
    if (_fseeki64(f, (int64_t)lba * 2352, SEEK_SET) || fread(raw, 1, 2352, f) != 2352) return 0;
    memcpy(out, raw + (raw[15] == 2 ? 24 : 16), 2048);
    return 1;
}

/* open an image and work out its sector size from the volume descriptor at
 * sector 16 (the first descriptor is the primary one; a DVD9 dump may carry a
 * second volume for layer 1, which is not needed and not read) */
static FILE *open_disc(const char *path) {
    FILE *f = fopen(path, "rb");
    uint8_t b[8];
    if (!f) return NULL;
    static const struct { int secsize, off; } probe[] = { { 2048, 1 }, { 2352, 25 }, { 2352, 17 } };
    for (int i = 0; i < 3; i++) {
        if (!_fseeki64(f, (int64_t)16 * probe[i].secsize + probe[i].off, SEEK_SET) &&
            fread(b, 1, 5, f) == 5 && !memcmp(b, "CD001", 5)) {
            g_secsize = probe[i].secsize;
            return f;
        }
    }
    fclose(f);
    return NULL;
}

/* find a file (path with \ separated folders) in the ISO9660 tree */
static int iso_lookup(FILE *f, const char *path, uint32_t *lba, uint32_t *size) {
    uint8_t s[2048];
    if (!read_user(f, 16, s) || memcmp(s + 1, "CD001", 5)) return 0;
    uint32_t dl, ds;
    memcpy(&dl, s + 158, 4); memcpy(&ds, s + 166, 4);
    char part[64];
    while (*path) {
        int n = 0;
        while (*path && *path != '\\' && n < 63) part[n++] = *path++;
        part[n] = 0;
        if (*path == '\\') path++;
        int found = 0;
        for (uint32_t k = 0; k < (ds + 2047) / 2048 && !found; k++) {
            if (!read_user(f, dl + k, s)) return 0;
            for (int i = 0; i < 2048 && s[i];) {
                int len = s[i], nl = s[i + 32];
                char nm[64];
                memcpy(nm, s + i + 33, nl < 63 ? nl : 63); nm[nl < 63 ? nl : 63] = 0;
                char *semi = strchr(nm, ';'); if (semi) *semi = 0;
                if (!_stricmp(nm, part)) {
                    memcpy(&dl, s + i + 2, 4); memcpy(&ds, s + i + 10, 4);
                    found = 1; break;
                }
                i += len;
            }
        }
        if (!found) return 0;
    }
    *lba = dl; *size = ds;
    return 1;
}

static uint8_t *iso_read(FILE *f, uint32_t lba, uint32_t size) {
    uint8_t *b = malloc(size + 2048);
    for (uint32_t k = 0; k * 2048 < size; k++)
        if (!read_user(f, lba + k, b + k * 2048)) { free(b); return NULL; }
    return b;
}

static void sha1_hex(const uint8_t *d, uint32_t n, char out[41]) {
    BCRYPT_ALG_HANDLE alg;
    uint8_t h[20] = { 0 };
    out[0] = 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, NULL, 0)) return;
    BCryptHash(alg, NULL, 0, (PUCHAR)d, n, h, 20);
    BCryptCloseAlgorithmProvider(alg, 0);
    for (int i = 0; i < 20; i++) sprintf(out + i * 2, "%02x", h[i]);
}

/* the data track's file: first FILE of a cue sheet, or the image itself */
static int data_file(const char *image, char *bin, int n) {
    const char *ext = strrchr(image, '.');
    if (!ext || _stricmp(ext, ".cue")) { snprintf(bin, n, "%s", image); return 1; }
    FILE *c = fopen(image, "r");
    char line[1024];
    if (!c) return 0;
    int ok = 0;
    while (fgets(line, sizeof line, c)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        char *q1 = strchr(s, '"'), *q2 = q1 ? strchr(q1 + 1, '"') : NULL;
        if (!strncmp(s, "FILE", 4) && q1 && q2) {
            *q2 = 0;
            snprintf(bin, n, "%s", image);
            char *sl = strrchr(bin, '\\');
            snprintf(sl ? sl + 1 : bin, n - (sl ? (int)(sl + 1 - bin) : 0), "%s", q1 + 1);
            ok = 1;
            break;
        }
    }
    fclose(c);
    return ok;
}

/* SCES_021.04 -> SCES-02104; anything else -> its name without dots */
static void make_serial(const char *boot, const char *sha1, char *out, int n) {
    const char *b = strrchr(boot, '\\');
    b = b ? b + 1 : boot;
    char letters[16] = "", digits[16] = "";
    int nl = 0, nd = 0;
    for (const char *p = b; *p && nl < 15 && nd < 15; p++) {
        if (isalpha((unsigned char)*p) && !nd) letters[nl++] = (char)toupper((unsigned char)*p);
        else if (isdigit((unsigned char)*p)) digits[nd++] = *p;
    }
    letters[nl] = 0; digits[nd] = 0;
    if (nl >= 3 && nd >= 4 && _stricmp(b, "PSX.EXE")) snprintf(out, n, "%s-%s", letters, digits);
    else snprintf(out, n, "PSX-%.8s", sha1);          /* PSX.EXE and other unnamed boot files */
}

/* Identification: platform from SYSTEM.CNF (BOOT2 = PS2, BOOT = PS1), boot
 * path, serial. PS1 also gets the boot executable's SHA-1 and the stack. */
static int identify_disc(const char *image, GameInfo *g) {
    char bin[MAX_PATH];
    memset(g, 0, sizeof *g);
    g->platform = PLATFORM_PS1;
    if (!data_file(image, bin, sizeof bin)) return 0;
    FILE *f = open_disc(bin);
    if (!f) return 0;
    uint32_t lba, size;
    int ok = 0;
    if (iso_lookup(f, "SYSTEM.CNF", &lba, &size) && size < 4096) {
        uint8_t *cnf = iso_read(f, lba, size);
        if (cnf) {
            cnf[size] = 0;
            char *b = strstr((char *)cnf, "BOOT2");
            if (b) g->platform = PLATFORM_PS2;
            else b = strstr((char *)cnf, "BOOT");
            if (b) {
                char *p = strchr(b, ':');                    /* cdrom:\DIR\NAME.EXE;1, cdrom0:\NAME;1 */
                p = p ? p + 1 : b + 4;
                while (*p == '\\' || *p == ' ' || *p == '=') p++;
                int n = 0;
                while (p[n] && p[n] != ';' && p[n] != '\r' && p[n] != '\n' && p[n] != ' ' && n < (int)sizeof g->boot - 1) { g->boot[n] = p[n]; n++; }
                g->boot[n] = 0;
            }
            char *st = strstr((char *)cnf, "STACK");
            if (st && (st = strchr(st, '=')) != NULL) g->stack = (uint32_t)strtoul(st + 1, NULL, 16);
            free(cnf);
        }
    } else if (iso_lookup(f, "PSX.EXE", &lba, &size)) {
        strcpy(g->boot, "PSX.EXE");
    }
    uint32_t el, es;
    if (g->platform == PLATFORM_PS2) {
        /* directory record only: the boot file must exist, its data is not read */
        g->stack = 0;
        if (g->boot[0] && iso_lookup(f, g->boot, &el, &es)) {
            const char *b = strrchr(g->boot, '\\');
            b = b ? b + 1 : g->boot;
            make_serial(g->boot, "", g->serial, sizeof g->serial);
            ok = strncmp(g->serial, "PSX-", 4) != 0 && _stricmp(b, "PSX.EXE") != 0;
        }
    } else if (g->boot[0] && iso_lookup(f, g->boot, &el, &es)) {
        uint8_t *exe = iso_read(f, el, es);
        if (exe) {
            if (es >= 0x800 && !memcmp(exe, "PS-X EXE", 8)) {
                sha1_hex(exe, es, g->sha1);
                make_serial(g->boot, g->sha1, g->serial, sizeof g->serial);
                ok = 1;
            }
            free(exe);
        }
    }
    fclose(f);
    return ok;
}

int library_read_boot(const char *image, uint8_t **out, uint32_t *size) {
    char bin[MAX_PATH];
    uint32_t lba;
    *out = NULL;
    if (!data_file(image, bin, sizeof bin)) return 0;
    FILE *f = open_disc(bin);
    if (!f) return 0;
    if (iso_lookup(f, g_game->boot, &lba, size)) *out = iso_read(f, lba, *size);
    fclose(f);
    return *out != NULL;
}

/* A bare PS-X EXE (homebrew, test programs), run without a disc. The region
 * text in the header ("... North America area", "... Europe area") picks
 * NTSC or PAL timing; without one it is NTSC. Logs go to logs\<serial>\
 * with serial SLUS-EXE, SLPS-EXE or SLES-EXE. Returns 0 if the file is not
 * a PS-X EXE (it is then treated as a disc image). */
int library_open_exe(const char *path, uint8_t **out, uint32_t *size) {
    *out = NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = n >= 0x800 && n <= 0x200800 ? malloc((size_t)n) : NULL;
    if (d && fread(d, 1, (size_t)n, f) != (size_t)n) { free(d); d = NULL; }
    fclose(f);
    if (!d || memcmp(d, "PS-X EXE", 8)) { free(d); return 0; }
    char region[64];
    memcpy(region, d + 0x4C, sizeof region - 1);
    region[sizeof region - 1] = 0;
    memset(&g_running, 0, sizeof g_running);
    g_running.platform = PLATFORM_PS1;
    snprintf(g_running.serial, sizeof g_running.serial, "%s",
             strstr(region, "Europe") ? "SLES-EXE" : strstr(region, "Japan") ? "SLPS-EXE" : "SLUS-EXE");
    const char *base = strrchr(path, '\\'), *base2 = strrchr(path, '/');
    if (base2 > base) base = base2;
    base = base ? base + 1 : path;
    snprintf(g_running.title, sizeof g_running.title, "%s", base);
    snprintf(g_running.release, sizeof g_running.release, "PS-X EXE");
    snprintf(g_running.boot, sizeof g_running.boot, "%s", base);
    sha1_hex(d, (uint32_t)n, g_running.sha1);
    g_game = &g_running;
    *out = d;
    *size = (uint32_t)n;
    return 1;
}

/* ---------------------------------------------------------- scanning */
/* cached identification: [discs] path = size,mtime,serial,stack,sha1,boot */
static int identify_cached(const char *path, GameInfo *g) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    char key[64], cached[512];
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &a)) return 0;
    snprintf(key, sizeof key, "%lu,%lu", a.nFileSizeLow, a.ftLastWriteTime.dwLowDateTime);
    GetPrivateProfileStringA("discs", path, "", cached, sizeof cached, host_ini_path());
    size_t kl = strlen(key);
    int ok = 0;
    if (!strncmp(cached, key, kl) && cached[kl] == ',') {
        memset(g, 0, sizeof *g);
        g->platform = PLATFORM_PS1;
        char *s = cached + kl + 1;
        if (!strcmp(s, "-")) return 0;                  /* known: not a PlayStation disc */
        unsigned st = 0;
        if (sscanf(s, "%23[^,],%x,%40[^,],%95[^\n]", g->serial, &st, g->sha1, g->boot) == 4) {
            g->stack = st; ok = 1;
            if (!strcmp(g->sha1, "ps2")) { g->platform = PLATFORM_PS2; g->sha1[0] = 0; }   /* PS2: no executable hash */
        }
    }
    if (!ok) {
        ok = identify_disc(path, g);
        char val[512];
        if (ok) snprintf(val, sizeof val, "%s,%s,%X,%s,%s", key, g->serial, g->stack,
                         g->platform == PLATFORM_PS2 ? "ps2" : g->sha1, g->boot);
        else snprintf(val, sizeof val, "%s,-", key);
        WritePrivateProfileStringA("discs", path, val, host_ini_path());
    }
    if (ok) apply_profile(g, path);
    return ok;
}

static int listed_by_cue(const char *bin) {
    char dir[MAX_PATH], pat[MAX_PATH], other[MAX_PATH];
    snprintf(dir, sizeof dir, "%s", bin);
    char *sl = strrchr(dir, '\\');
    if (!sl) return 0;
    *sl = 0;
    snprintf(pat, sizeof pat, "%s\\*.cue", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int found = 0;
    do {
        char cue[MAX_PATH], line[1024];
        snprintf(cue, sizeof cue, "%s\\%s", dir, fd.cFileName);
        FILE *c = fopen(cue, "r");
        if (!c) continue;
        while (!found && fgets(line, sizeof line, c)) {
            char *q1 = strchr(line, '"'), *q2 = q1 ? strchr(q1 + 1, '"') : NULL;
            if (q1 && q2) { *q2 = 0; snprintf(other, sizeof other, "%s\\%s", dir, q1 + 1); if (!_stricmp(other, bin)) found = 1; }
        }
        fclose(c);
    } while (!found && FindNextFileA(h, &fd));
    FindClose(h);
    return found;
}

static void add_disc(const char *path) {
    if (ndiscs >= MAX_DISCS) return;
    for (int i = 0; i < ndiscs; i++) if (!_stricmp(discs[i].path, path)) return;
    Disc *d = &discs[ndiscs];
    snprintf(d->path, sizeof d->path, "%s", path);
    if (identify_cached(path, &d->info)) ndiscs++;   /* PlayStation and PlayStation 2 discs only */
}

static void scan_dir(const char *dir, int depth) {
    char pat[MAX_PATH];
    WIN32_FIND_DATAA fd;
    snprintf(pat, sizeof pat, "%s\\*", dir);
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.cFileName[0] == '.') continue;
        char full[MAX_PATH];
        snprintf(full, sizeof full, "%s\\%s", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (depth > 0) scan_dir(full, depth - 1);
            continue;
        }
        const char *ext = strrchr(fd.cFileName, '.');
        if (!ext) continue;
        if (!_stricmp(ext, ".cue") || !_stricmp(ext, ".iso") || (!_stricmp(ext, ".bin") && !listed_by_cue(full))) add_disc(full);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

static void scan_library(void) {
    char folders[2048], gdir[MAX_PATH], sections[8192];
    /* games\ps1\ and games\ps2\ next to the exe (the platform is decided by
     * the disc's SYSTEM.CNF, not by the folder) */
    snprintf(gdir, sizeof gdir, "%s\\games\\ps1", host_exe_dir());
    scan_dir(gdir, 2);
    snprintf(gdir, sizeof gdir, "%s\\games\\ps2", host_exe_dir());
    scan_dir(gdir, 2);
    /* optional extra folders, [library] folders = a;b;c */
    GetPrivateProfileStringA("library", "folders", "", folders, sizeof folders, host_ini_path());
    for (char *tok = strtok(folders, ";"); tok; tok = strtok(NULL, ";")) {
        while (*tok == ' ') tok++;
        if (*tok) scan_dir(tok, 2);
    }
    /* discs remembered from earlier runs or builds ([game.<x>] disc) */
    GetPrivateProfileSectionNamesA(sections, sizeof sections, host_ini_path());
    for (char *s = sections; *s; s += strlen(s) + 1) {
        if (_strnicmp(s, "game.", 5)) continue;
        char p[MAX_PATH];
        GetPrivateProfileStringA(s, "disc", "", p, sizeof p, host_ini_path());
        if (p[0] && GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) add_disc(p);
    }
}

/* ------------------------------------------------------------ picker */
static int pick_result = -1;
static HWND pick_list;
static int pick_map[MAX_DISCS];

static void pick_start(HWND w) {
    int sel = (int)SendMessageA(pick_list, LB_GETCURSEL, 0, 0);
    if (sel < 0) return;
    pick_result = pick_map[sel];
    DestroyWindow(w);
}

static LRESULT CALLBACK pick_proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_COMMAND:
        if (LOWORD(wp) == 1 && HIWORD(wp) == LBN_DBLCLK) pick_start(w);
        if (LOWORD(wp) == 2) pick_start(w);
        return 0;
    case WM_CLOSE: DestroyWindow(w); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcA(w, m, wp, lp);
}

static int cmp_disc(const void *a, const void *b) {
    return _stricmp(discs[*(const int *)a].info.title, discs[*(const int *)b].info.title);
}

static int picker_list(const int *idx, int count, int preselect, const char *caption);

static int picker(int preselect) {
    int order[MAX_DISCS];
    for (int i = 0; i < ndiscs; i++) order[i] = i;
    qsort(order, ndiscs, sizeof order[0], cmp_disc);
    return picker_list(order, ndiscs, preselect, "PCX v" PCX_VERSION " - choose a game");
}

/* A list of discs (indices into discs[]) in a small window; returns the
 * chosen index, or -1 if the window was closed or Esc pressed. */
static int picker_list(const int *idx, int count, int preselect, const char *caption) {
    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = pick_proc; wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1); wc.lpszClassName = "PCXPicker";
    RegisterClassA(&wc);
    DWORD style = (WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME & ~WS_MAXIMIZEBOX) | WS_VISIBLE;
    RECT r = { 0, 0, 560, 340 };
    AdjustWindowRect(&r, style, FALSE);
    pick_result = -1;
    HWND w = CreateWindowA("PCXPicker", caption, style,
                           CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    pick_list = CreateWindowA("LISTBOX", NULL, WS_CHILD | WS_VISIBLE | WS_BORDER | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                              10, 10, 540, 280, w, (HMENU)1, wc.hInstance, NULL);
    HWND btn = CreateWindowA("BUTTON", "Play", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 450, 300, 100, 28, w, (HMENU)2, wc.hInstance, NULL);
    SendMessageA(pick_list, WM_SETFONT, (WPARAM)font, TRUE);
    SendMessageA(btn, WM_SETFONT, (WPARAM)font, TRUE);
    int sel = 0;
    const int *order = idx;
    for (int k = 0; k < count; k++) {
        const GameInfo *g = &discs[order[k]].info;
        char text[512];
        if (g->platform == PLATFORM_PS2) snprintf(text, sizeof text, "%s  -  %s  -  PS2 (not supported yet)", g->title, g->serial);
        else if (g->release[0] && strcmp(g->release, g->serial)) snprintf(text, sizeof text, "%s  -  %s", g->title, g->release);
        else snprintf(text, sizeof text, "%s  -  %s", g->title, g->serial);
        SendMessageA(pick_list, LB_ADDSTRING, 0, (LPARAM)text);
        if (order[k] == preselect) sel = k;
        pick_map[k] = order[k];
    }
    SendMessageA(pick_list, LB_SETCURSEL, sel, 0);
    SetFocus(pick_list);
    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN) { pick_start(w); continue; }
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) { DestroyWindow(w); continue; }
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return pick_result;
}

/* ------------------------------------------------------------- choose */
static int use(int i, char *disc_out, int n) {
    g_running = discs[i].info;
    g_game = &g_running;
    snprintf(disc_out, n, "%s", discs[i].path);
    char sec[96];
    snprintf(sec, sizeof sec, "game.%s", g_game->serial);
    WritePrivateProfileStringA(sec, "disc", disc_out, host_ini_path());
    WritePrivateProfileStringA("library", "last", g_game->serial, host_ini_path());
    return 1;
}

/* A PS2 disc was chosen: say so (log, stderr, and a message box when the
 * user picked it interactively) instead of booting. */
static void ps2_unsupported(int i, int show) {
    const GameInfo *g = &discs[i].info;
    char msg[512];
    snprintf(msg, sizeof msg, "%s (%s) is a PlayStation 2 disc.\n\nPlayStation 2 games are recognized but cannot run yet.",
             g->title, g->serial);
    g_running = *g;
    g_game = &g_running;
    LOG("game: %s (%s): PlayStation 2 disc, not supported yet; not started", g->title, g->serial);
    fprintf(stderr, "%s\n", msg);
    if (show) MessageBoxA(NULL, msg, "PCX", MB_ICONINFORMATION);
}

/* --game list: print the library (serial, platform, title, image) and exit */
static void print_library(void) {
    for (int i = 0; i < ndiscs; i++) {
        const GameInfo *g = &discs[i].info;
        printf("%s\t%s\t%s\t%s\n", g->serial, g->platform == PLATFORM_PS2 ? "PS2 (not supported yet)" : "PS1",
               g->title, discs[i].path);
    }
    fflush(stdout);
}

int library_choose(const char *disc_arg, const char *game_arg, char *disc_out, int n) {
    load_profiles();
    if (disc_arg) {                                   /* a disc on the command line */
        char full[MAX_PATH];
        GetFullPathNameA(disc_arg, sizeof full, full, NULL);
        add_disc(full);
        for (int i = 0; i < ndiscs; i++)
            if (!_stricmp(discs[i].path, full)) {
                if (discs[i].info.platform == PLATFORM_PS2) { ps2_unsupported(i, 0); return 0; }
                return use(i, disc_out, n);
            }
        char msg[512];
        snprintf(msg, sizeof msg, "%s\n\nis not a PlayStation or PlayStation 2 disc image this program can read (.cue/.bin with raw 2352-byte sectors, or .iso).", full);
        MessageBoxA(NULL, msg, "PCX", MB_ICONERROR);
        return 0;
    }
    scan_library();
    if (game_arg && !_stricmp(game_arg, "list")) { print_library(); return 0; }
    if (game_arg) {                                   /* --game <serial or profile id> */
        for (int i = 0; i < ndiscs; i++)
            if (!_stricmp(discs[i].info.serial, game_arg) || (discs[i].info.profile_id[0] && !_stricmp(discs[i].info.profile_id, game_arg))) {
                if (discs[i].info.platform == PLATFORM_PS2) { ps2_unsupported(i, 0); return 0; }
                return use(i, disc_out, n);
            }
        char msg[256];
        snprintf(msg, sizeof msg, "No disc image for \"%s\" was found in the library folders.", game_arg);
        MessageBoxA(NULL, msg, "PCX", MB_ICONERROR);
        return 0;
    }
    if (ndiscs == 0) {
        char msg[1600];
        snprintf(msg, sizeof msg,
                 "No PlayStation disc image was found.\n\n"
                 "Put your disc images (.cue + .bin, and the .sbi for discs that need one) in\n  %s\\games\\ps1\\\n"
                 "one folder per game, e.g. games\\ps1\\Tekken 3\\. Other folders can be added\n"
                 "under [library] folders in pcx.ini.",
                 host_exe_dir());
        MessageBoxA(NULL, msg, "PCX", MB_ICONINFORMATION);
        return 0;
    }
    char last[64];
    int pre = 0;
    GetPrivateProfileStringA("library", "last", "", last, sizeof last, host_ini_path());
    for (int i = 0; i < ndiscs; i++) if (!_stricmp(discs[i].info.serial, last)) pre = i;
    for (;;) {
        int i = pre;
        if (ndiscs > 1) i = picker(pre);
        if (i < 0) return 0;
        if (discs[i].info.platform != PLATFORM_PS2) return use(i, disc_out, n);
        ps2_unsupported(i, 1);
        if (ndiscs == 1) return 0;
        pre = i;                                       /* back to the picker */
    }
}

/* ---------------------------------------------------------- disc swap */
/* The name without its "(Disc N)" / "(CD N)" part and extension, lower
 * case: "Resident Evil 2 (Europe) (Disc 2).cue" -> "resident evil 2 (europe)". */
static void disc_set_name(const char *name, char *out, int n) {
    char b[MAX_PATH];
    snprintf(b, sizeof b, "%s", name);
    char *dot = strrchr(b, '.');
    if (dot && (!_stricmp(dot, ".cue") || !_stricmp(dot, ".bin"))) *dot = 0;
    int o = 0;
    for (char *p = b; *p && o < n - 1;) {
        if (*p == '(' || *p == '[') {
            char close = *p == '(' ? ')' : ']';
            char *e = strchr(p, close);
            const char *q = p + 1;
            while (*q == ' ') q++;
            if (e && (!_strnicmp(q, "disc", 4) || !_strnicmp(q, "disk", 4) || !_strnicmp(q, "cd", 2))) {
                p = e + 1;
                continue;
            }
        }
        out[o++] = (char)tolower((unsigned char)*p++);
    }
    while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '-' || out[o - 1] == '_')) o--;
    out[o] = 0;
}

static void split_path(const char *path, char *dir_name, char *file_name, int n) {
    char b[MAX_PATH];
    snprintf(b, sizeof b, "%s", path);
    char *sl = strrchr(b, '\\');
    snprintf(file_name, n, "%s", sl ? sl + 1 : b);
    if (sl) { *sl = 0; sl = strrchr(b, '\\'); snprintf(dir_name, n, "%s", sl ? sl + 1 : b); }
    else dir_name[0] = 0;
}

static int same_game(const char *a, const char *b) {
    char da[MAX_PATH], fa[MAX_PATH], db[MAX_PATH], fb[MAX_PATH], x[MAX_PATH], y[MAX_PATH];
    split_path(a, da, fa, MAX_PATH);
    split_path(b, db, fb, MAX_PATH);
    disc_set_name(fa, x, MAX_PATH); disc_set_name(fb, y, MAX_PATH);
    if (x[0] && !strcmp(x, y)) return 1;
    disc_set_name(da, x, MAX_PATH); disc_set_name(db, y, MAX_PATH);
    return x[0] && strcmp(da, db) && !strcmp(x, y);     /* folders "Game (Disc 1)", "Game (Disc 2)" */
}

/* Offer the other discs of the running game (same name or folder name once
 * "(Disc N)" is removed, plus extra, e.g. --disc2). Returns 1 with the
 * chosen image in out, 0 if there is none or the user cancelled. */
int library_pick_disc(const char *current, const char *extra, int show, char *out, int n) {
    static int scanned;
    if (!scanned) { scanned = 1; load_profiles(); scan_library(); }
    int cand[MAX_DISCS], nc = 0;
    if (extra && extra[0]) {
        char full[MAX_PATH];
        GetFullPathNameA(extra, sizeof full, full, NULL);
        add_disc(full);
        for (int i = 0; i < ndiscs; i++)
            if (!_stricmp(discs[i].path, full) && _stricmp(full, current) && discs[i].info.platform != PLATFORM_PS2) cand[nc++] = i;
    }
    for (int i = 0; i < ndiscs && nc < MAX_DISCS; i++) {
        if (!_stricmp(discs[i].path, current) || (nc && cand[0] == i) || discs[i].info.platform == PLATFORM_PS2) continue;
        if (same_game(current, discs[i].path)) cand[nc++] = i;
    }
    if (!nc) {
        if (show)
            MessageBoxA(NULL, "No other disc of this game was found.\n\n"
                        "Keep all discs of a game in one folder (or in folders named like \"Game (Disc 2)\"), "
                        "or start with --disc2 <disc image>.", "PCX v" PCX_VERSION " - change disc", MB_ICONINFORMATION);
        return 0;
    }
    int k = 0;
    if (show) {
        int c = picker_list(cand, nc, cand[0], "PCX v" PCX_VERSION " - insert which disc?");
        if (c < 0) return 0;
        k = -1;
        for (int i = 0; i < nc; i++) if (cand[i] == c) k = i;
        if (k < 0) return 0;
    }
    snprintf(out, n, "%s", discs[cand[k]].path);
    return 1;
}
