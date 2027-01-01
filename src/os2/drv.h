/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * drv.h - OS/2 services shared by every module of the mixed 16/32-bit iwlwifi driver.
 */
#ifndef DRV_H
#define DRV_H

#include "os2dd.h"

#define DRV_NAME        "IWLWIFI"
#define DRV_VERSION     "0.0.2"
#define DRV_BUILD       "mixed16/32"
#define DRV_NIF         "IWLWIFI_NIF"
#define DRV_NIF_LC      "iwlwifi_nif"
#define DRV_NIF_FILE    "IWLWIFI.NIF"

#ifndef TRACE
#define TRACE 1
#endif

/* ---- little helpers ---------------------------------------------------------------------------- */
typedef union { ULONG l; USHORT w[2]; UCHAR b[4]; } U32;
#define LO16(x)         ((USHORT)(x))
#define HI16(x)         ((USHORT)(((ULONG)(x)) >> 16))

ULONG  u32_div(ULONG n, ULONG d);
void   put16(UCHAR *p, USHORT v);
void   put32(UCHAR *p, ULONG v);
USHORT get16(UCHAR *p);
ULONG  get32(UCHAR *p);
void   fmemcpy(UCHAR *d, const UCHAR *s, USHORT n);
void   fmemset(UCHAR *d, UCHAR c, USHORT n);
int    fmemeq(UCHAR *a, UCHAR *b, USHORT n);

/* ---- trace (dbg.c) ----------------------------------------------------------------------------- */
#if TRACE
#define tcom(c) tcom_always(c)
#else
#define tcom(c) ((void)(c))
#endif
void   tstr(const char *s);
void   th8(UCHAR b);
void   th16(USHORT w);
void   th32(ULONG v);
void   tnl(void);
void   dd_err(const char *what, ULONG v);
extern ULONG g_last_err;
extern char *g_last_err_txt;

void   dd_step(USHORT n);

/* ---- time (strat.c) ---------------------------------------------------------------------------- */
ULONG  dd_ms(void);
void   dd_msleep(USHORT ms);
#define dd_udelay(us) dd_iodelay(us)

/* ---- PCI and MMIO (pci.c) ---------------------------------------------------------------------- */
extern USHORT g_pci_bdf;
extern USHORT g_pci_ven, g_pci_dev, g_pci_subven, g_pci_subdev;
extern UCHAR  g_pci_rev, g_pci_irq;
extern ULONG  g_bar0;
extern ULONG  g_bar_len;
int    pci_find(void);
ULONG  pci_cfg_rd32(UCHAR reg);
void   pci_cfg_wr32(UCHAR reg, ULONG v);
USHORT pci_cfg_rd16(UCHAR reg);
void   pci_cfg_wr16(UCHAR reg, USHORT v);
int    pci_enable(void);
int    bar_map(void);
ULONG  mmio_rd(ULONG off);
void   mmio_wr(ULONG off, ULONG v);
void   mmio_wr8(ULONG off, UCHAR v);
int    irq_hook(void);
void   irq_unhook(void);
void   hook_arm(void);
int    hook_init(void);
extern USHORT g_irq_hooked, g_irq_count, g_irq_spurious, g_nbarsel;
extern USHORT g_tmr_hooked, g_tmr_ticks, g_tmr_found, g_poll_chain, g_hook_armfail;

/* ---- Flat 32-bit DMA & Physical Memory (mem.c) ------------------------------------------------- */
typedef struct {
   UCHAR *va;                                   /* flat 32-bit virtual address                      */
   ULONG  phys;                                 /* 32-bit physical (= device DMA) address           */
} DMA;
#define DPTR(d)         ((d).va)

int    mem_init(void);
int    dma_get(USHORT size, DMA *d);
int    dma_get_al(USHORT size, USHORT align, DMA *d);
USHORT dma_free_bytes(void);
USHORT dma_nchunks(void);
USHORT dma_chunk_free(USHORT c);
int    dma_big_alloc(ULONG size, USHORT align, DMA *d);
void   dma_big_free(DMA *d);
void  *phys_ioremap(ULONG phys, ULONG size);    /* task-time temporary physical mapping (KernVMAlloc) */
void   phys_iounmap(void *va);

/* GDT selectors reserved at INIT for 16-bit NDIS interoperability */
extern USHORT g_ndis_rx_sel[4];                 /* 4 x 64 KB NDIS ReceiveChain buffers              */
extern USHORT g_scr_tx_sel;                     /* 1 interrupt-safe scratch selector for ptrType==0 */

/* Firmware blob (up to 4 MB in flat 64 KB KernVMAlloc blocks) */
#define BLOB_MAXBLK  64
typedef struct {
   ULONG  len;
   USHORT nblk;
   USHORT done;
   UCHAR *blk[BLOB_MAXBLK];
} BLOB;
extern BLOB g_fwblob;
extern BLOB g_pnvmblob;
int    blob_write(BLOB *b, ULONG src_phys, USHORT n);
int    blob_write_flat(BLOB *b, const UCHAR *src, USHORT n);
int    blob_read(BLOB *b, ULONG off, UCHAR *dst, USHORT n);
ULONG  blob_rd32(BLOB *b, ULONG off);
void   blob_reset(BLOB *b);

/* ---- NDIS and GenMAC (ndis.c, genmac.c) -------------------------------------------------------- */
extern USHORT g_lannum;
extern UCHAR  g_mymac[6];
extern UCHAR  g_cfgmac;
extern UCHAR  g_irq_force;
extern UCHAR  g_msi, g_msi_irq, g_nomsi, g_norm;
extern USHORT g_psd_attach_rc, g_msi_stage;
extern long   g_msi_rc;
extern ULONG  g_psd_tbl;
void   msi_init(void);
void   rm_register(void);
void   rm_irq_register(UCHAR level, UCHAR shared);
extern USHORT g_rm_stage;
extern UCHAR  g_pci_pin;
extern long   g_rm_rc, g_rm_irq_rc;
void   ndis_setup_16(USHORT data16_sel, USHORT off_ndis16);
void   ndis_set_irq(UCHAR irq);
void   ndis_set_registered(USHORT ok);
int    ndis_set_mac(UCHAR *m);
UCHAR *ndis_rx_get(USHORT *handle);
void   ndis_rx_free(USHORT handle);
void   ndis_rx_put(USHORT h, USHORT len);
void   ndis_hook_deliver(void);
void   dd_genmac_ioctl(RP_GENIOCTL *rp);
void   dd_shutdown(void);
void   nic_lock(void);
void   nic_unlock(void);

/* ---- boot-time firmware loading & CMD_INITCOMPLETE bring-up (strat.c) -------------------------- */
extern USHORT g_opt_f;
extern USHORT g_boot_fw_open_rc, g_boot_fw_err;
extern USHORT g_boot_pnvm_open_rc, g_boot_pnvm_err;
extern USHORT g_boot_up_rc;
extern USHORT g_boot_defer_irq, g_irq_deferred;
extern UCHAR  g_boot_mac_set;
void   boot_attach_irq(void);

/* ---- device read/write (dbg.c) ---------------------------------------------------------------- */
void   dd_dev_open(USHORT sfn);
void   dd_dev_close(USHORT sfn);
void   dd_dev_write(USHORT sfn, ULONG phys, USHORT n);
USHORT dd_dev_read(USHORT sfn, ULONG phys, USHORT n);

/* ---- interrupt / context hook glue (pci.c) ----------------------------------------------------- */
USHORT __cdecl dd_irq_c(void);
void   __cdecl dd_hook_c(void);

#include "hw.h"
#include "wlan.h"

#endif

extern USHORT g_msi_sirq, g_irq_calls, g_msi_ar;
