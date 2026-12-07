/* PCX PS2 test: prints how CSR, SIGNAL, FINISH, LABEL, SIGLBLID, IMR and
 * GIF_STAT behave, for comparison with the documentation. Packets go to the
 * GIF FIFO with plain 128-bit stores. Own code, MIT licence. */
#include <kernel.h>
#include <stdio.h>

typedef unsigned int u32; typedef unsigned long u64;
typedef unsigned int u128 __attribute__((mode(TI)));

#define GS_CSR      ((volatile u64 *)0x12001000)
#define GS_IMR      ((volatile u64 *)0x12001010)
#define GS_SIGLBLID ((volatile u64 *)0x12001080)
#define GIF_STAT    ((volatile u32 *)0x10003020)
#define GIF_FIFO    ((volatile u128 *)0x10006000)

static u64 buf[8] __attribute__((aligned(16)));

/* one A+D packet: reg <- value */
static void ad(u32 reg, u64 v) {
    buf[0] = 1 | (1ull << 15) | (1ull << 60); buf[1] = 0xE;
    buf[2] = v; buf[3] = reg;
    GIF_FIFO[0] = *(volatile u128 *)&buf[0];
    GIF_FIFO[0] = *(volatile u128 *)&buf[2];
}
static void show(const char *what) {
    printf("%-34s CSR=%08x SIGLBLID=%016lx GIF_STAT=%08x\n", what, (u32)*GS_CSR, *GS_SIGLBLID, *GIF_STAT);
}

int main(void) {
    printf("-- TEST BEGIN\n");
    show("power-on");
    *GS_CSR = 0x1F;                              /* clear every flag */
    printf("IMR=%08x, GsPutIMR(0x7F00) returns %08x\n", (u32)*GS_IMR, (u32)GsPutIMR(0x7F00));
    printf("GsGetIMR=%08x\n", (u32)GsGetIMR());

    *GS_SIGLBLID = 0x7654321000000000ull;
    ad(0x60, 0xF0F0ull << 0 | (0xF0ull << 32) | 0);   /* SIGNAL id 0xF0, mask 0xF0 */
    show("SIGNAL(F0,F0)");
    *GS_SIGLBLID = 0x3333333333333333ull;
    ad(0x60, 0x00ull | (0xF0ull << 32));
    show("2nd SIGNAL(00,F0), CSR.SIGNAL set");
    *GS_CSR = 1;
    show("after clearing CSR.SIGNAL");

    ad(0x61, 0);
    show("FINISH");
    *GS_CSR = 2;
    show("FINISH cleared");

    *GS_SIGLBLID = 0x76543210ull;
    ad(0x62, 0xF0ull | (0xF0ull << 32));
    show("LABEL(F0,F0)");
    *GS_SIGLBLID = 0x3333333333333333ull;
    ad(0x62, 0x00ull | (0xF0ull << 32));
    show("LABEL(00,F0)");

    *GS_CSR = 8;
    while (!(*GS_CSR & 8)) ;
    u32 c1 = (u32)*GS_CSR;
    *GS_CSR = 8;
    while (!(*GS_CSR & 8)) ;
    u32 c2 = (u32)*GS_CSR;
    printf("VSINT seen, FIELD bits: %u then %u\n", (c1 >> 13) & 1, (c2 >> 13) & 1);
    printf("CSR rev/id byte pair: %02x %02x\n", (c2 >> 16) & 0xFF, (c2 >> 24) & 0xFF);
    printf("-- TEST END\n");
    return 0;
}
