/* The IOP's ROM modules in C: the trap mechanism that lets guest code call
 * them, SYSMEM, the IRX linker and module loader, and the boot sequence
 * (with the UDNL reboot from a disc's IOPRP image). The library functions
 * themselves are in iop_hle_lib.c (kernel modules), iop_thread.c
 * (THREADMAN) and iop_hle_sif.c (SIFMAN, SIFCMD, IOMAN, FILEIO, LOADFILE).
 *
 * How guest code reaches an HLE module: every function is a one-word stub
 * "BREAK code" in IOP RAM (code >= 0x10000); the CPU hands such a BREAK to
 * hle_trap(), which runs the C function (arguments in a0-a3 and on the
 * stack, result in v0) and returns to the caller (pc = ra). A library is a
 * genuine IRX export table (magic 0x41C00000, version, name, function
 * pointers) whose entries point at those stubs, registered like any other
 * module's exports, so a module loaded from a disc links its imports to the
 * HLE functions the same way as to another module's code.
 *
 * Sources: the public ps2sdk headers (library function numbers, structure
 * layouts), the IRX/ELF file format as documented publicly. No emulator or
 * firmware code was used.
 *
 * Replacement: a module in the disc's IOPRP image that has the name of a
 * replaceable HLE module (SIFMAN, SIFCMD, IOMAN, FILEIO, TIMEMANI) is run for
 * real instead and registers its own exports; the kernel-level modules
 * (SYSMEM, LOADCORE, EXCEPMAN, INTRMAN, SSBUSC, DMACMAN, SYSCLIB, HEAPLIB,
 * THREADMAN, VBLANK, STDIO, SECRMAN, MODLOAD, LOADFILE, ROMDRV) stay HLE
 * because their real versions need the ROM's private kernel structures. */
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include "iop_hle.h"
#include "ee.h"
#include "ps2_state.h"

#ifdef _MSC_VER
#define strcasecmp _stricmp
#define strncasecmp _strnicmp
#endif

#define KERNEL_END 0x1C000u
#define MAX_TRAPS 4096

typedef struct Trap { HleFn fn; const char *lib; int id; } Trap;
static Trap g_traps[MAX_TRAPS];
static int g_ntraps, g_cur_trap;
static uint32_t g_kptr;
static uint32_t g_noop_stub;
static int g_boots;                 /* how many times the IOP has booted (a reboot keeps the EE's half of the SIF) */

static uint32_t kz(uint32_t size, uint32_t mask) {   /* a zeroed piece of the kernel area, rounded up to a multiple of mask + 1 */
    size = (size + mask) & ~mask;
    if (g_kptr + size > KERNEL_END) { LOG("iop: kernel area full (kptr %X, asked %X, traps %d)", g_kptr, size, g_ntraps); return 0; }
    uint32_t a = g_kptr; g_kptr += size;
    memset(iop_ram() + a, 0, size);
    return a;
}
uint32_t sys_kzalloc(uint32_t size) { return kz(size, 15); }

/* ---- traps */
uint32_t hle_new_trap(HleFn fn) {
    if (g_ntraps >= MAX_TRAPS) return 0;
    uint32_t a = kz(4, 3);   /* one word: a stub is only the BREAK */
    g_traps[g_ntraps].fn = fn; g_traps[g_ntraps].lib = NULL; g_traps[g_ntraps].id = 0;
    WR32(a, ((IOP_BREAK_HLE + (uint32_t)g_ntraps) << 6) | 0x0D);
    g_ntraps++;
    return a;
}
uint32_t hle_noop(void) { return 0; }
static uint32_t h_unimplemented(void) {
    Trap *t = &g_traps[g_cur_trap];
    static uint32_t seen[128]; static int n;
    uint32_t key = (uint32_t)g_cur_trap;
    for (int i = 0; i < n; i++) if (seen[i] == key) return 0;
    if (n < 128) seen[n++] = key;
    LOG("iop: %s function %d is not implemented (a0=%08X a1=%08X): returns 0", t->lib ? t->lib : "?", t->id, g_iop.r[4], g_iop.r[5]);
    return 0;
}

int hle_trap(uint32_t code) {
    uint32_t idx = code - IOP_BREAK_HLE;
    if (idx >= (uint32_t)g_ntraps) { LOG("iop: bad HLE trap %X at %08X", code, g_iop.pc); hle_exception(9, 0); return 0; }
    g_cur_trap = (int)idx;
    uint32_t v = g_traps[idx].fn();
    if (v != HLE_NORET) { g_iop.r[2] = v; g_iop.pc = g_iop.r[31]; g_iop.npc = g_iop.pc + 4; }
    thr_post();
    return 1;
}

/* ---- libraries */
typedef struct Lib { char name[9]; uint16_t version; uint32_t table; int nfn; } Lib;
static Lib g_lib[96];
static int g_nlib;

uint32_t hle_lib(const char *name, int version, const HleExp *e) {
    int max = 3;
    hle_fn_table(name, e);
    for (const HleExp *p = e; p->fn; p++) if (p->id > max) max = p->id;
    uint32_t t = sys_kzalloc(20 + 4 * (uint32_t)(max + 2));
    if (!t) return 0;
    WR32(t, 0x41C00000u);
    iop_wr(t + 8, 2, (uint32_t)version);
    memcpy(iop_ram() + t + 12, name, strlen(name) > 8 ? 8 : strlen(name));
    for (int i = 0; i <= max; i++) {
        uint32_t addr = i < 3 ? g_noop_stub : 0;
        for (const HleExp *p = e; p->fn; p++) if (p->id == i) { addr = hle_new_trap(p->fn); g_traps[g_ntraps - 1].lib = name; g_traps[g_ntraps - 1].id = i; }
        if (!addr) { addr = hle_new_trap(h_unimplemented); g_traps[g_ntraps - 1].lib = name; g_traps[g_ntraps - 1].id = i; }
        WR32(t + 20 + 4 * (uint32_t)i, addr);
    }
    WR32(t + 20 + 4 * (uint32_t)(max + 1), 0);
    for (int i = 0; i < g_nlib; i++) if (!strncmp(g_lib[i].name, name, 8)) { g_lib[i].table = t; g_lib[i].version = (uint16_t)version; g_lib[i].nfn = max + 1; return t; }
    Lib *l = &g_lib[g_nlib++];
    memset(l, 0, sizeof *l); memcpy(l->name, name, strlen(name) > 8 ? 8 : strlen(name));
    l->version = (uint16_t)version; l->table = t; l->nfn = max + 1;
    return t;
}
uint32_t lib_fn(const char *lib, int id) {
    for (int i = 0; i < g_nlib; i++) if (!strncmp(g_lib[i].name, lib, 8) && id >= 0 && id < g_lib[i].nfn) return RD32(g_lib[i].table + 20 + 4u * (uint32_t)id);
    return 0;
}
int lib_register(uint32_t t) {
    if (RD32(t) != 0x41C00000u) return KE_ILLEGAL_OBJECT;
    char name[9] = { 0 };
    for (int i = 0; i < 8; i++) name[i] = (char)iop_rd(t + 12 + (uint32_t)i, 1);
    int n = 0;
    while (n < 512 && RD32(t + 20 + 4u * (uint32_t)n)) n++;
    for (int i = 0; i < g_nlib; i++) if (!strncmp(g_lib[i].name, name, 8)) { g_lib[i].table = t; g_lib[i].nfn = n; g_lib[i].version = (uint16_t)iop_rd(t + 8, 2); return 0; }
    if (g_nlib >= 96) return KE_NO_MEMORY;
    Lib *l = &g_lib[g_nlib++];
    memset(l, 0, sizeof *l); memcpy(l->name, name, 8); l->version = (uint16_t)iop_rd(t + 8, 2); l->table = t; l->nfn = n;
    return 0;
}
int lib_release(uint32_t t) {
    for (int i = 0; i < g_nlib; i++) if (g_lib[i].table == t) { memmove(&g_lib[i], &g_lib[i + 1], (size_t)(g_nlib - i - 1) * sizeof(Lib)); g_nlib--; return 0; }
    return KE_LIBRARY_NOTFOUND;
}

/* ---- SYSMEM: first fit from the bottom, from the top, or at an address; blocks are multiples of 64 bytes */
typedef struct Blk { uint32_t addr, size; int used; } Blk;
static Blk g_blk[256];
static int g_nblk;
static void blk_insert(int at, uint32_t a, uint32_t s, int used) {
    if (g_nblk >= 256) return;
    memmove(&g_blk[at + 1], &g_blk[at], (size_t)(g_nblk - at) * sizeof(Blk));
    g_blk[at].addr = a; g_blk[at].size = s; g_blk[at].used = used; g_nblk++;
}
static void blk_merge(void) {
    for (int i = 0; i + 1 < g_nblk;) {
        if (!g_blk[i].used && !g_blk[i + 1].used) { g_blk[i].size += g_blk[i + 1].size; memmove(&g_blk[i + 1], &g_blk[i + 2], (size_t)(g_nblk - i - 2) * sizeof(Blk)); g_nblk--; }
        else i++;
    }
}
static void sys_init(void) {
    g_nblk = 0;
    g_blk[g_nblk++] = (Blk){ 0, KERNEL_END, 1 };
    g_blk[g_nblk++] = (Blk){ KERNEL_END, IOP_RAM_SIZE - KERNEL_END, 0 };
}
uint32_t sys_alloc(uint32_t size, int mode, uint32_t addr) {
    size = (size + 63) & ~63u;
    if (!size) return 0;
    if (mode == 2) {
        for (int i = 0; i < g_nblk; i++) if (!g_blk[i].used && addr >= g_blk[i].addr && addr + size <= g_blk[i].addr + g_blk[i].size) {
            uint32_t a = g_blk[i].addr, s = g_blk[i].size;
            if (addr + size < a + s) blk_insert(i + 1, addr + size, a + s - addr - size, 0);
            if (addr > a) { g_blk[i].size = addr - a; blk_insert(i + 1, addr, size, 1); }
            else { g_blk[i].size = size; g_blk[i].used = 1; }
            return addr;
        }
        return 0;
    }
    if (mode == 1) {
        for (int i = g_nblk - 1; i >= 0; i--) if (!g_blk[i].used && g_blk[i].size >= size) {
            uint32_t a = g_blk[i].addr + g_blk[i].size - size;
            if (g_blk[i].size == size) { g_blk[i].used = 1; return a; }
            g_blk[i].size -= size; blk_insert(i + 1, a, size, 1);
            return a;
        }
        return 0;
    }
    for (int i = 0; i < g_nblk; i++) if (!g_blk[i].used && g_blk[i].size >= size) {
        uint32_t a = g_blk[i].addr;
        if (g_blk[i].size > size) blk_insert(i + 1, a + size, g_blk[i].size - size, 0);
        g_blk[i].size = size; g_blk[i].used = 1;
        return a;
    }
    return 0;
}
int sys_free(uint32_t addr) {
    for (int i = 0; i < g_nblk; i++) if (g_blk[i].used && g_blk[i].addr == addr && addr >= KERNEL_END) { g_blk[i].used = 0; blk_merge(); return 0; }
    return -1;
}
uint32_t sys_block_size(uint32_t addr) { for (int i = 0; i < g_nblk; i++) if (g_blk[i].used && g_blk[i].addr == addr) return g_blk[i].size; return 0; }
uint32_t sys_block_top(uint32_t a) { for (int i = 0; i < g_nblk; i++) if (g_blk[i].used && a >= g_blk[i].addr && a < g_blk[i].addr + g_blk[i].size) return g_blk[i].addr; return 0; }
uint32_t sys_total_free(void) { uint32_t n = 0; for (int i = 0; i < g_nblk; i++) if (!g_blk[i].used) n += g_blk[i].size; return n; }
uint32_t sys_max_free(void) { uint32_t n = 0; for (int i = 0; i < g_nblk; i++) if (!g_blk[i].used && g_blk[i].size > n) n = g_blk[i].size; return n; }

/* ---- formatted output for guest strings (Kprintf, printf, sprintf, prnt) */
int fmt_guest(char *out, int max, uint32_t fmt, int first_arg, uint32_t va) {
    int o = 0, argi = first_arg;
#define PUT(c) do { if (o < max - 1) out[o] = (char)(c); o++; } while (0)
#define NEXTARG() (va ? (va += 4, RD32(va - 4)) : ARG(argi++))
    for (uint32_t p = fmt;; p++) {
        int c = (int)iop_rd(p, 1);
        if (!c) break;
        if (c != '%') { PUT(c); continue; }
        int left = 0, zero = 0, plus = 0, space = 0, alt = 0, width = 0, prec = -1;
        for (;;) {
            c = (int)iop_rd(++p, 1);
            if (c == '-') left = 1; else if (c == '0') zero = 1; else if (c == '+') plus = 1; else if (c == ' ') space = 1; else if (c == '#') alt = 1; else break;
        }
        if (c == '*') { width = (int)NEXTARG(); if (width < 0) { left = 1; width = -width; } c = (int)iop_rd(++p, 1); }
        else while (c >= '0' && c <= '9') { width = width * 10 + c - '0'; c = (int)iop_rd(++p, 1); }
        if (c == '.') {
            prec = 0; c = (int)iop_rd(++p, 1);
            if (c == '*') { prec = (int)NEXTARG(); c = (int)iop_rd(++p, 1); }
            else while (c >= '0' && c <= '9') { prec = prec * 10 + c - '0'; c = (int)iop_rd(++p, 1); }
        }
        while (c == 'l' || c == 'h' || c == 'z' || c == 't') c = (int)iop_rd(++p, 1);
        char tmp[40]; int n = 0; const char *s = tmp; char sign = 0;
        uint32_t v;
        switch (c) {
        case 'd': case 'i': {
            int32_t sv = (int32_t)NEXTARG(); v = sv < 0 ? (uint32_t)-sv : (uint32_t)sv;
            sign = sv < 0 ? '-' : plus ? '+' : space ? ' ' : 0;
            char r[16]; int k = 0; do { r[k++] = (char)('0' + v % 10); v /= 10; } while (v);
            while (k) tmp[n++] = r[--k];
            break;
        }
        case 'u': case 'x': case 'X': case 'o': case 'p': {
            v = NEXTARG();
            unsigned base = c == 'u' ? 10 : c == 'o' ? 8 : 16;
            const char *dg = c == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
            if (c == 'p') alt = 1;
            char r[16]; int k = 0; do { r[k++] = dg[v % base]; v /= base; } while (v);
            while (k) tmp[n++] = r[--k];
            break;
        }
        case 'c': tmp[n++] = (char)NEXTARG(); break;
        case 's': {
            uint32_t sp = NEXTARG();
            static char sb[512];
            if (!sp) strcpy(sb, "(null)"); else iop_cstr(sp, sb, sizeof sb);
            s = sb; n = (int)strlen(sb);
            if (prec >= 0 && n > prec) n = prec;
            break;
        }
        case '%': PUT('%'); continue;
        case 0: p--; continue;
        default: PUT('%'); PUT(c); continue;
        }
        int num = c != 's' && c != 'c';
        if (num && prec >= 0 && n < prec) { memmove(tmp + (prec - n), tmp, (size_t)n); memset(tmp, '0', (size_t)(prec - n)); n = prec; zero = 0; }
        const char *pre = ""; int pl = 0;
        if (alt && (c == 'x' || c == 'X' || c == 'p')) { pre = c == 'X' ? "0X" : "0x"; pl = 2; }
        int total = n + pl + (sign ? 1 : 0);
        if (!left && !(zero && num)) for (int i = total; i < width; i++) PUT(' ');
        if (sign) PUT(sign);
        for (int i = 0; i < pl; i++) PUT(pre[i]);
        if (!left && zero && num) for (int i = total; i < width; i++) PUT('0');
        for (int i = 0; i < n; i++) PUT(s[i]);
        if (left) for (int i = total; i < width; i++) PUT(' ');
    }
    if (max > 0) out[o < max ? o : max - 1] = 0;
    return o;
}
void hle_console_put(const char *s) {
    char b[600]; int n = 0;
    for (; *s && n < 590; s++) if (*s != '\r') b[n++] = *s;
    while (n && b[n - 1] == '\n') n--;
    b[n] = 0;
    if (n) LOG("iop: %s", b);
}

/* ---- IRX modules: loading, linking, starting */
typedef struct Mod { int used; char name[32]; uint32_t version, base, size, entry, gp; int started, tid; } Mod;
static Mod g_mod[64];
const char *mod_name(int id) { return id > 0 && id < 64 && g_mod[id].used ? g_mod[id].name : ""; }
int mod_find(const char *name) { for (int i = 1; i < 64; i++) if (g_mod[i].used && !strncmp(g_mod[i].name, name, 31)) return i; return KE_UNKNOWN_MODULE; }
int mod_find_by_addr(uint32_t a) { for (int i = 1; i < 64; i++) if (g_mod[i].used && a >= g_mod[i].base && a < g_mod[i].base + g_mod[i].size) return i; return 0; }

static uint32_t rd_le32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint32_t rd_le16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

/* point every import stub of a module image at the export it names */
int link_imports(uint32_t base, uint32_t size, const char *who) {
    for (uint32_t a = base; a + 24 <= base + size; a += 4) {
        if (RD32(a) != 0x41E00000u || RD32(a + 4) != 0) continue;
        char name[9] = { 0 }; int ok = 1;
        for (int i = 0; i < 8; i++) { char c = (char)iop_rd(a + 12 + (uint32_t)i, 1); name[i] = c; if (c && (c < 32 || c > 126)) ok = 0; }
        if (!ok || !name[0]) continue;
        int found = 0;
        for (int i = 0; i < g_nlib; i++) if (!strncmp(g_lib[i].name, name, 8)) found = 1;
        if (!found) LOG("iop: %s imports library %s, which is not loaded: its functions return 0", who, name);
        for (uint32_t s = a + 20;; s += 8) {
            uint32_t w0 = RD32(s), w1 = RD32(s + 4);
            if (!w0 && !w1) break;
            if (w0 != 0x03E00008u || (w1 >> 16) != 0x2400) break;
            uint32_t fn = lib_fn(name, (int)(w1 & 0xFFFF));
            if (!fn) {
                if (found) LOG("iop: %s imports %s function %u, which the library does not export", who, name, w1 & 0xFFFF);
                fn = g_noop_stub;
            }
            WR32(s, 0x08000000u | ((fn >> 2) & 0x3FFFFFF)); WR32(s + 4, 0);
        }
    }
    return 0;
}

int mod_load_image(const uint8_t *img, uint32_t size, const char *path) {
    if (size < 0x34 || memcmp(img, "\x7F" "ELF", 4)) { LOG("iop: %s is not an ELF file", path); return KE_ILLEGAL_OBJECT; }
    uint32_t phoff = rd_le32(img + 0x1C), shoff = rd_le32(img + 0x20);
    uint32_t phnum = rd_le16(img + 0x2C), shnum = rd_le16(img + 0x30), phent = rd_le16(img + 0x2A), shent = rd_le16(img + 0x2E);
    if (rd_le16(img + 0x10) != 0xFF80 && rd_le16(img + 0x10) != 0xFF00) { LOG("iop: %s is not an IOP module", path); return KE_ILLEGAL_OBJECT; }
    uint32_t lo = 0, lf = 0, lm = 0, mi = 0; int have_load = 0;
    for (uint32_t i = 0; i < phnum; i++) {
        const uint8_t *ph = img + phoff + i * phent;
        if (phoff + (i + 1) * phent > size) break;
        uint32_t type = rd_le32(ph);
        if (type == 1 && !have_load) { lo = rd_le32(ph + 4); lf = rd_le32(ph + 16); lm = rd_le32(ph + 20); have_load = 1; }
        if (type == 0x70000080u) mi = rd_le32(ph + 4);
    }
    if (!have_load || !mi || (uint64_t)lo + lf > size || (uint64_t)mi + 28 > size) return KE_ILLEGAL_OBJECT;
    uint32_t entry = rd_le32(img + mi + 4), gp = rd_le32(img + mi + 8);
    uint32_t text = rd_le32(img + mi + 12), data = rd_le32(img + mi + 16), bss = rd_le32(img + mi + 20);
    uint32_t total = text + data + bss; if (total < lm) total = lm;
    uint32_t base = sys_alloc(total, 0, 0);
    if (!base) { LOG("iop: no memory for %s (%X bytes)", path, total); return KE_NO_MEMORY; }
    uint8_t *dst = iop_ram() + base;
    memset(dst, 0, total);
    memcpy(dst, img + lo, lf);
    /* relocations: SHT_REL sections; offsets are relative to the start of the loaded image */
    int ok = 1;
    for (uint32_t i = 0; i < shnum && ok; i++) {
        const uint8_t *sh = img + shoff + i * shent;
        if (shoff + (i + 1) * shent > size) break;
        if (rd_le32(sh + 4) != 9) continue;
        uint32_t off = rd_le32(sh + 16), sz = rd_le32(sh + 20), hi_at[64]; int nhi = 0;
        for (uint32_t k = 0; k + 8 <= sz && off + k + 8 <= size; k += 8) {
            uint32_t ro = rd_le32(img + off + k), type = rd_le32(img + off + k + 4) & 0xFF;
            if (ro + 4 > total) { ok = 0; break; }
            uint32_t w; memcpy(&w, dst + ro, 4);
            switch (type) {
            case 2: w += base; break;
            case 4: w = (w & 0xFC000000u) | (((w & 0x3FFFFFF) + (base >> 2)) & 0x3FFFFFF); break;
            case 5: if (nhi < 64) hi_at[nhi++] = ro; continue;
            case 6: {
                uint32_t ahl = 0;
                if (nhi) { uint32_t hw; memcpy(&hw, dst + hi_at[nhi - 1], 4); ahl = ((hw & 0xFFFF) << 16); }
                ahl += (uint32_t)(int32_t)(int16_t)(w & 0xFFFF);
                ahl += base;
                for (int j = 0; j < nhi; j++) {
                    uint32_t hw; memcpy(&hw, dst + hi_at[j], 4);
                    hw = (hw & 0xFFFF0000u) | (((ahl + 0x8000) >> 16) & 0xFFFF);
                    memcpy(dst + hi_at[j], &hw, 4);
                }
                nhi = 0;
                w = (w & 0xFFFF0000u) | (ahl & 0xFFFF);
                break;
            }
            case 0: break;
            default: LOG("iop: %s: relocation type %u not supported", path, type); ok = 0; break;
            }
            memcpy(dst + ro, &w, 4);
        }
    }
    if (!ok) { sys_free(base); return KE_ILLEGAL_OBJECT; }
    int id = 0;
    for (int i = 1; i < 64; i++) if (!g_mod[i].used) { id = i; break; }
    if (!id) { sys_free(base); return KE_NO_MEMORY; }
    Mod *m = &g_mod[id];
    memset(m, 0, sizeof *m);
    m->used = 1; m->base = base; m->size = total; m->entry = base + entry; m->gp = base + gp;
    m->version = rd_le16(img + mi + 24);
    for (int i = 0; i < 31 && img[mi + 26 + (uint32_t)i]; i++) m->name[i] = (char)img[mi + 26 + (uint32_t)i];
    link_imports(base, total, m->name);
    LOG("iop: module %s v%X loaded at %08X (%X bytes) from %s", m->name, m->version, base, total, path);
    return id;
}

typedef struct StartCtx { int modid; void (*done)(int, int, void *); void *ud; uint32_t argmem; } StartCtx;
static void start_exit(int tid, uint32_t ret, void *ud) {
    StartCtx c = *(StartCtx *)ud;
    free(ud);
    thr_delete(tid);
    if (c.argmem) sys_free(c.argmem);
    Mod *m = &g_mod[c.modid];
    int r = (int)ret;
    if (r == 1 || r < 0) {   /* NO_RESIDENT_END (or a failure): the module's memory and exports go */
        for (int i = g_nlib - 1; i >= 0; i--) if (g_lib[i].table >= m->base && g_lib[i].table < m->base + m->size) lib_release(g_lib[i].table);
        sys_free(m->base); m->used = 0;
    }
    if (c.done) c.done(c.modid, r, c.ud);
}
/* run the module's start function in a thread with argc/argv built from arglen bytes of NUL-separated arguments at guest address args */
int mod_start(int modid, uint32_t arglen, uint32_t args, void (*done)(int, int, void *), void *ud) {
    if (modid <= 0 || modid >= 64 || !g_mod[modid].used) return KE_UNKNOWN_MODULE;
    Mod *m = &g_mod[modid];
    uint32_t argc = 0, argv = 0;
    uint32_t nlen = (uint32_t)strlen(m->name) + 1;
    uint32_t argmem = sys_alloc(64 + nlen + arglen, 0, 0);
    if (argmem) {
        uint8_t *p = iop_ram() + argmem;
        argv = argmem; uint32_t sp = argmem + 64, n = 1;
        memcpy(p + 64, m->name, nlen); WR32(argv, sp); sp += nlen;
        if (arglen && args) {
            uint8_t *src = iop_ptr(args, arglen);
            if (src) { memcpy(p + 64 + nlen, src, arglen); for (uint32_t i = 0; i < arglen && n < 15;) { WR32(argv + 4 * n, sp + i); n++; i += (uint32_t)strlen((char *)src + i) + 1; } }
        }
        argc = n;
    }
    int tid = thr_create(m->entry, 0x20, 0x8000, 0, m->name);
    if (tid < 0) { if (argmem) sys_free(argmem); return tid; }
    StartCtx *c = calloc(1, sizeof *c);
    c->modid = modid; c->done = done; c->ud = ud; c->argmem = argmem;
    thr_set_exit_hook(tid, start_exit, c);
    thr_set_gp(tid, m->gp);
    m->started = 1; m->tid = tid;
    thr_start(tid, argc, argv);
    return 0;
}
int mod_stop_unload(int modid) {
    if (modid <= 0 || modid >= 64 || !g_mod[modid].used) return KE_UNKNOWN_MODULE;
    Mod *m = &g_mod[modid];
    for (int i = g_nlib - 1; i >= 0; i--) if (g_lib[i].table >= m->base && g_lib[i].table < m->base + m->size) lib_release(g_lib[i].table);
    sys_free(m->base); m->used = 0;
    return 0;
}

/* ---- the module image of a disc (IOPRP): a ROM directory of 16-byte entries (name[10], extinfo size u16, size u32), files follow in order */
static int g_img_n;
static struct { char name[16]; const uint8_t *data; uint32_t size; } g_img[48];
static uint8_t *g_img_buf;
static uint32_t g_img_size;
static void img_free(void) { free(g_img_buf); g_img_buf = NULL; g_img_n = 0; g_img_size = 0; }
static void img_parse(uint8_t *buf, uint32_t size) {
    img_free(); g_img_buf = buf; g_img_size = size;
    uint32_t pos = 0;
    int entries = 0;
    while ((uint32_t)(entries + 1) * 16 <= size && buf[entries * 16]) entries++;
    /* the first entry (RESET, size 0) and ROMDIR, EXTINFO: the file data starts at the first entry's offset 0 as for a ROM image */
    for (int e = 0; e < entries && g_img_n < 48; e++) {
        char n[11] = { 0 }; memcpy(n, buf + e * 16, 10);
        uint32_t sz = rd_le32(buf + e * 16 + 12);
        strncpy(g_img[g_img_n].name, n, 15);
        g_img[g_img_n].data = (uint64_t)pos + sz <= size ? buf + pos : NULL;
        g_img[g_img_n].size = sz;
        pos += (sz + 15) & ~15u;
        g_img_n++;
    }
}
static const uint8_t *img_file(const char *name, uint32_t *size) {
    for (int i = 0; i < g_img_n; i++) if (!strcasecmp(g_img[i].name, name) && g_img[i].data && g_img[i].size) { *size = g_img[i].size; return g_img[i].data; }
    return NULL;
}

static int boot_has(const char *name);
const uint8_t *rom_file_lookup(const char *name, uint32_t *size) {
    const uint8_t *f = img_file(name, size);
    if (!f) f = ps2_rom0_file(name, size);
    if (f) return f;
    /* the console's built-in modules exist as ROM files too; their contents are not used (they run as C), only their presence is */
    static const uint8_t blank[16];
    if (boot_has(name)) { *size = sizeof blank; return blank; }
    return NULL;
}
/* files for the module loader and FILEIO: rom0:, host:, cdrom0: */
int file_load_whole(const char *path, uint8_t **data, uint32_t *size) {
    *data = NULL; *size = 0;
    if (!strncasecmp(path, "rom0:", 5)) {
        uint32_t sz; const uint8_t *f = img_file(path + 5, &sz);
        if (!f) f = ps2_rom0_file(path + 5, &sz);
        if (!f) return KE_NOFILE;
        *data = malloc(sz ? sz : 1); memcpy(*data, f, sz); *size = sz;
        return 0;
    }
    if (!strncasecmp(path, "host:", 5) || !strncasecmp(path, "host0:", 6)) {
        FILE *f = fopen(path + (path[4] == ':' ? 5 : 6), "rb");
        if (!f) return KE_NOFILE;
        fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        *data = malloc((size_t)n + 1);
        if (fread(*data, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(*data); *data = NULL; return KE_FILEERR; }
        fclose(f); *size = (uint32_t)n;
        return 0;
    }
    if (!strncasecmp(path, "cdrom0:", 7) || !strncasecmp(path, "cdrom:", 6) || !strncasecmp(path, "cdfs:", 5)) {
        const char *p = strchr(path, ':') + 1;
        uint32_t lsn, sz;
        if (!ps2_disc_find(p, &lsn, &sz)) return KE_NOFILE;
        uint32_t secs = (sz + 2047) / 2048;
        uint8_t *buf = malloc((size_t)secs * 2048 + 1);
        if (!ps2_disc_read(lsn, (int)secs, buf)) { free(buf); return KE_FILEERR; }
        *data = buf; *size = sz;
        return 0;
    }
    return KE_NOFILE;
}

/* LoadModule + start from a path; done() is called when the start function has returned */
int mod_load_file_start(const char *path, uint32_t arglen, const char *args, void (*done)(int, int, void *), void *ud) {
    uint8_t *d; uint32_t sz;
    int r = file_load_whole(path, &d, &sz);
    if (r < 0) { LOG("iop: cannot load module %s (%d)", path, r); return r; }
    int id = mod_load_image(d, sz, path);
    free(d);
    if (id < 0) return id;
    uint32_t am = 0;
    if (arglen && args) { am = sys_alloc(arglen, 0, 0); if (am) memcpy(iop_ram() + am, args, arglen); }
    r = mod_start(id, arglen, am, done, ud);
    if (am) sys_free(am);   /* mod_start has copied the arguments */
    return r < 0 ? r : id;
}

/* ---- boot: the ROM module list and the UDNL reboot */
typedef struct BootEnt { const char *name; void (*init)(void); int replaceable; } BootEnt;
static void init_sysmem(void) { hle_lib("sysmem", 0x101, g_sysmem); }
static const BootEnt g_boot[] = {
    { "SYSMEM", init_sysmem, 0 }, { "LOADCORE", init_loadcore, 0 }, { "EXCEPMAN", init_excepman, 0 }, { "INTRMAN", init_intrman, 0 }, { "SSBUSC", init_ssbusc, 0 },
    { "DMACMAN", init_dmacman, 0 }, { "TIMEMANI", init_timeman, 1 }, { "SYSCLIB", init_sysclib, 0 }, { "HEAPLIB", init_heaplib, 0 }, { "THREADMAN", thr_register_libs, 0 },
    { "VBLANK", init_vblank, 0 }, { "STDIO", init_stdio, 0 }, { "SECRMAN", init_secrman, 0 }, { "SIFMAN", sif_init_sifman, 1 }, { "IOMAN", sif_init_ioman, 1 }, { "TTYDRV", sif_init_ttydrv, 0 },
    { "SIFCMD", sif_init_sifcmd, 1 }, { "FILEIO", sif_init_fileio, 1 }, { "CDVDMAN", NULL, 1 }, { "CDVDFSV", sif_init_cdvdstub, 1 }, { "MODLOAD", sif_init_modload, 0 }, { "LOADFILE", sif_init_loadfile, 0 }, { "ROMDRV", sif_init_romdrv, 0 },
};
#define NBOOT ((int)(sizeof g_boot / sizeof g_boot[0]))
static const char *const g_boot_extra[] = { "EESYNC" };   /* ROM modules a disc's image may supply that have no HLE version: started in this order */
static int g_boot_idx, g_eesync_ran;
static int boot_has(const char *name) { for (int i = 0; i < NBOOT; i++) if (!strcasecmp(g_boot[i].name, name)) return 1; return 0; }

static void boot_next(void);
static void boot_done(int modid, int ret, void *ud) {
    (void)ud;
    if (ret < 0 || ret > 2) LOG("iop: module %s returned %d from its start function", mod_name(modid), ret);
    boot_next();
}
static void boot_next(void) {
    while (g_boot_idx < NBOOT + 1) {
        int i = g_boot_idx++;
        const char *name = i < NBOOT ? g_boot[i].name : g_boot_extra[i - NBOOT];
        uint32_t sz; const uint8_t *f = img_file(name, &sz);
        if (f && (i >= NBOOT || g_boot[i].replaceable)) {
            char path[32]; snprintf(path, sizeof path, "image:%s", name);
            int id = mod_load_image(f, sz, path);
            if (id > 0 && mod_start(id, 0, 0, boot_done, NULL) == 0) { if (!strcmp(name, "EESYNC")) g_eesync_ran = 1; return; }
            LOG("iop: the image's %s could not be run: using the built-in module", name);
        } else if (f) LOG("iop: the image's %s is a kernel module: the built-in module is kept", name);
        if (i < NBOOT && g_boot[i].init) g_boot[i].init();
    }
    hle_boot_callbacks();
    if (!g_eesync_ran) sif_reg_wr(1, 0x30, 0x40000);   /* BOOTEND, what EESYNC does */
    LOG("iop: boot finished");
}

void iop_boot_begin(const char *img_path) {
    g_boots++;
    uint32_t mscom = sif_reg_rd(0, 0x00), msflg = sif_reg_rd(0, 0x20);
    iop_cpu_reset(); iop_dev_reset(); sif_reset();
    if (g_boots > 1) { sif_reg_wr(0, 0x00, mscom); sif_reg_wr(0, 0x20, msflg | 0x10000); }   /* a reboot: the EE's half of the SIF stays as it was (the new SIFMAN waits for its SIFINIT flag in MSFLG) */
    g_nlib = 0; g_ntraps = 0; g_kptr = 0x1000; g_cur_trap = 0; g_eesync_ran = 0;
    memset(g_mod, 0, sizeof g_mod);
    sys_init(); intr_reset(); thr_reset(); hle_libs_reset();
    g_noop_stub = hle_new_trap(hle_noop);
    thr_init_stub();
    img_free();
    if (img_path && *img_path) {
        uint8_t *d; uint32_t sz;
        if (file_load_whole(img_path, &d, &sz) == 0) { img_parse(d, sz); LOG("iop: module image %s: %d files", img_path, g_img_n); }
        else LOG("iop: module image %s cannot be read: booting from the ROM modules only", img_path);
    }
    g_boot_idx = 0;
    boot_next();
}

/* ---- save states */
/* Every C function a trap can run, by table: the libraries' export tables (hle_lib) and the files' other trap
 * functions. A process boots the ROM modules before any state is saved or loaded, so every table is known. */
static struct { const char *name; const HleExp *e; } g_fntab[64];
static int g_nfntab;
static const HleExp k_hle_fns[] = { { 1, hle_noop }, { 2, h_unimplemented }, { 0, NULL } };
void hle_fn_table(const char *name, const HleExp *e) {
    for (int i = 0; i < g_nfntab; i++) if (!strcmp(g_fntab[i].name, name)) { g_fntab[i].e = e; return; }
    if (g_nfntab < 64) { g_fntab[g_nfntab].name = name; g_fntab[g_nfntab].e = e; g_nfntab++; }
}
typedef struct { char tab[12]; int32_t id; } FnRef;
static int fn_enc(HleFn fn, FnRef *r) {
    memset(r, 0, sizeof *r);
    for (int i = 0; i < g_nfntab; i++)
        for (const HleExp *p = g_fntab[i].e; p->fn; p++)
            if (p->fn == fn) { strncpy(r->tab, g_fntab[i].name, sizeof r->tab - 1); r->id = p->id; return 1; }
    return 0;
}
static int fntab_find(const char *name) {
    for (int i = 0; i < g_nfntab; i++) if (!strncmp(g_fntab[i].name, name, 11)) return i;
    return -1;
}
static HleFn fn_dec(const FnRef *r) {
    int t = fntab_find(r->tab);
    if (t < 0) return NULL;
    for (const HleExp *p = g_fntab[t].e; p->fn; p++) if (p->id == r->id) return p->fn;
    return NULL;
}

/* a module's start thread ends: start_exit with a StartCtx */
int hle_exit_hook_enc(void (*fn)(int, uint32_t, void *), void *ud, int32_t out[4]) {
    memset(out, 0, 4 * sizeof *out);
    if (!fn) return 1;
    if (fn != start_exit || !ud) return 0;
    const StartCtx *c = ud;
    if (c->ud) return 0;
    out[0] = 1; out[1] = c->modid; out[3] = (int32_t)c->argmem;
    if (!c->done) out[2] = 0;
    else if (c->done == boot_done) out[2] = 1;
    else if (c->done == sif_lf_done_fn()) out[2] = 2;
    else return 0;
    return 1;
}
void hle_exit_hook_dec(const int32_t in[4], void (**fn)(int, uint32_t, void *), void **ud) {
    *fn = NULL; *ud = NULL;
    if (in[0] != 1) return;
    StartCtx *c = calloc(1, sizeof *c);
    if (!c) return;
    c->modid = in[1]; c->argmem = (uint32_t)in[3];
    c->done = in[2] == 1 ? boot_done : in[2] == 2 ? sif_lf_done_fn() : NULL;
    *fn = start_exit; *ud = c;
}
void hle_exit_hook_free(void (*fn)(int, uint32_t, void *), void *ud) { if (fn == start_exit) free(ud); }

/* traps by function reference, libraries, SYSMEM, modules, the boot position and the disc's module image */
void iop_hle_state(StIO *s) {
    hle_fn_table("hle", k_hle_fns);
    thr_fn_tables();
    sif_hle_fn_tables();
    ST(s, g_ntraps);
    if (g_ntraps < 0 || g_ntraps > MAX_TRAPS) { st_fail(s, "bad trap count"); return; }
    for (int i = 0; i < g_ntraps && !s->err; i++) {
        Trap *t = &g_traps[i];
        FnRef fr; char lib[12] = { 0 };
        if (!st_loading(s)) {
            if (!fn_enc(t->fn, &fr)) { LOG("state: IOP trap %d (%s function %d) runs a C function that has no name", i, t->lib ? t->lib : "-", t->id); st_fail(s, "an IOP trap cannot be stored"); return; }
            if (t->lib) strncpy(lib, t->lib, sizeof lib - 1);
        }
        ST(s, fr); ST(s, lib); ST(s, t->id);
        if (st_loading(s) && !s->err) {
            int k = lib[0] ? fntab_find(lib) : -1;
            t->fn = fn_dec(&fr);
            t->lib = k >= 0 ? g_fntab[k].name : NULL;
            if (!t->fn || (lib[0] && k < 0)) { LOG("state: IOP trap %d needs %.12s function %d, which this build does not have", i, fr.tab, fr.id); st_fail(s, "an IOP trap cannot be restored"); return; }
        }
    }
    ST(s, g_cur_trap); ST(s, g_kptr); ST(s, g_noop_stub); ST(s, g_boots);
    ST(s, g_lib); ST(s, g_nlib); ST(s, g_blk); ST(s, g_nblk); ST(s, g_mod); ST(s, g_boot_idx); ST(s, g_eesync_ran);
    /* the module image: its bytes, and each entry as an offset into them */
    {
        uint32_t size = g_img_size;
        ST(s, size);
        if (st_loading(s)) {
            if (s->err) return;
            img_free();
            if (size) {
                g_img_buf = malloc(size);
                if (!g_img_buf) { st_fail(s, "out of memory"); return; }
                g_img_size = size;
            }
        }
        if (size) st_io(s, g_img_buf, size);
        ST(s, g_img_n);
        for (int i = 0; i < 48; i++) {
            int32_t off = g_img[i].data ? (int32_t)(g_img[i].data - g_img_buf) : -1;
            ST(s, g_img[i].name); ST(s, g_img[i].size); ST(s, off);
            if (st_loading(s)) g_img[i].data = off >= 0 && (uint32_t)off < g_img_size ? g_img_buf + off : NULL;
        }
    }
}
