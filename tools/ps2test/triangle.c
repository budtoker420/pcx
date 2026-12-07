/* PCX PS2 test: a Gouraud triangle on a cleared background.
 * Sets up the display with SetGsCrt and the privileged registers, then sends
 * a GIF packet with DMA channel 2 (default) or with plain 128-bit stores to
 * the GIF FIFO (build with -DUSE_FIFO). Own code, MIT licence. */
#include <kernel.h>
#include <stdio.h>
#include <string.h>

typedef unsigned char u8; typedef unsigned int u32; typedef unsigned long u64;
typedef unsigned int u128 __attribute__((mode(TI)));

#define GS_PMODE     ((volatile u64 *)0x12000000)
#define GS_DISPFB1   ((volatile u64 *)0x12000070)
#define GS_DISPLAY1  ((volatile u64 *)0x12000080)
#define GS_BGCOLOR   ((volatile u64 *)0x120000E0)
#define GS_CSR       ((volatile u64 *)0x12001000)
#define D2_CHCR      ((volatile u32 *)0x1000A000)
#define D2_MADR      ((volatile u32 *)0x1000A010)
#define D2_QWC       ((volatile u32 *)0x1000A020)
#define D_CTRL       ((volatile u32 *)0x1000E000)
#define GIF_FIFO     ((volatile u128 *)0x10006000)

#define W 640
#define H 224

static u64 buf[512] __attribute__((aligned(64)));
static int n;   /* quadwords in buf */

static void qw(u64 lo, u64 hi) { buf[2 * n] = lo; buf[2 * n + 1] = hi; n++; }
static void ad(u32 reg, u64 v) { qw(v, reg); }
/* GIFtag: NLOOP, EOP, PRE+PRIM, FLG=0 (PACKED), NREG, descriptors */
static void tag(u32 nloop, int eop, int pre, u32 prim, u32 nreg, u64 regs) {
    qw((u64)nloop | ((u64)eop << 15) | ((u64)pre << 46) | ((u64)prim << 47) | ((u64)nreg << 60), regs);
}
static void rgbaq(u32 r, u32 g, u32 b, u32 a) { qw((u64)r | ((u64)g << 32), (u64)b | ((u64)a << 32)); }
static void xyz(u32 x, u32 y, u32 z) { qw((u64)(x << 4) | ((u64)(y << 4) << 32), z); }   /* in the 4-bit fraction of the primitive area */

static void send(void) {
    FlushCache(0);
#ifdef USE_FIFO
    for (int i = 0; i < n; i++) GIF_FIFO[0] = *(volatile u128 *)&buf[2 * i];
#else
    *D_CTRL = 1;
    *D2_MADR = (u32)buf; *D2_QWC = n; *D2_CHCR = 0x101;
    while (*D2_CHCR & 0x100) ;
#endif
}

static void vsync(void) { *GS_CSR = 8; while (!(*GS_CSR & 8)) ; }

int main(void) {
    SetGsCrt(0, 2, 1);                       /* non-interlaced NTSC, frame mode */
    *GS_CSR = 0x200;                         /* GS reset */
    *GS_PMODE = 1 | (1 << 2) | (1 << 5) | (0xFFull << 8);   /* circuit 1, ALP from the register */
    *GS_BGCOLOR = 0;
    *GS_DISPFB1 = 0 | (10 << 9);             /* FBP 0, 640 wide, PSMCT32 */
    *GS_DISPLAY1 = 652 | (25 << 12) | (3ull << 23) | (0ull << 27) | (2559ull << 32) | ((u64)(H - 1) << 44);

    n = 0;
    tag(8, 1, 0, 0, 1, 0xE);                 /* 8 A+D registers */
    ad(0x4C, 0 | (10ull << 16) | (0ull << 24));                          /* FRAME_1: FBP 0, FBW 10, PSMCT32 */
    ad(0x4E, 0x8C | (0x30ull << 24) | (1ull << 32));                     /* ZBUF_1: off, ZMSK */
    ad(0x18, ((u64)(2048 - W / 2) << 4) | ((u64)(2048 - H / 2) << 4 << 32));   /* XYOFFSET_1: origin at the centre */
    ad(0x40, (u64)(W - 1) << 16 | ((u64)(H - 1) << 48));                 /* SCISSOR_1 */
    ad(0x1A, 1);                             /* PRMODECONT: PRIM register */
    ad(0x46, 1);                             /* COLCLAMP */
    ad(0x47, 0);                             /* TEST_1: no tests */
    ad(0x00, 0);                             /* PRIM */
    send();

    /* clear to dark blue with a sprite (xyz in pixels, origin at the centre) */
    n = 0;
    tag(1, 0, 1, 6, 3, 0x551ull);            /* PRE PRIM=sprite; RGBAQ, XYZ2, XYZ2 */
    rgbaq(0x10, 0x20, 0x60, 0x80);
    xyz(2048 - W / 2, 2048 - H / 2, 0);
    xyz(2048 + W / 2, 2048 + H / 2, 0);
    send();

    /* the triangle: PRIM triangle with Gouraud shading */
    n = 0;
    tag(3, 1, 1, 3 | 8, 2, 0x51ull);         /* PRE PRIM=triangle|IIP; RGBAQ, XYZ2 */
    rgbaq(0xFF, 0x00, 0x00, 0x80); xyz(2048 - 120, 2048 + 80, 0);
    rgbaq(0x00, 0xFF, 0x00, 0x80); xyz(2048 + 120, 2048 + 80, 0);
    rgbaq(0x00, 0x00, 0xFF, 0x80); xyz(2048, 2048 - 80, 0);
    send();

    printf("triangle sent, CSR %08x\n", (u32)*GS_CSR);
    for (int i = 0; i < 100; i++) vsync();
    printf("triangle done\n");
    return 0;
}
