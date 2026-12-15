/* What the GIF, the GS privileged registers/PCRTC and the kernel share
 * beyond the R3 contract in ps2_hw.h (owner: the GIF/GS-registers agent). */
#pragma once
#include <stdint.h>

/* GS side, used by gif.c */
int gs_priv_stalled(void);                  /* a second SIGNAL is waiting for CSR.SIGNAL to be cleared: the GIF holds its data */
void gs_priv_busdir(int v);                 /* BUSDIR was written (GIF_STAT transfer direction) */

/* GIF side, used by gs_priv.c */
void gif_resume(void);                      /* the stall ended: carry on with the queued data */

/* VIF1 MSKPATH3 (R4 will call it): 1 = PATH3 masked by VIF1 */
void gif_set_vif_path3_mask(int masked);
int gif_paths_busy(int mask);              /* a GIF path still has data in flight: bits 1 PATH1, 2 PATH2, 4 PATH3 (VIF FLUSH, FLUSHA, MSCALF, DIRECTHL) */

/* the GS interrupt: raised CSR events reach the kernel (the core calls it every sub-step); a scanline passed (HSINT) */
void gs_priv_irq(void);
void gs_priv_hsync(void);

/* the kernel's SetGsCrt (syscall 0x02) */
extern int g_gs_vmode;                     /* SetGsCrt video mode: 2 NTSC, 3 PAL, others (VESA/DTV) */
void gs_set_crt(int interlaced, int mode, int frame);
