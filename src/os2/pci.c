/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * pci.c - PCI discovery, flat 32-bit BAR0 MMIO, IRQ entry, and KEE 32-bit context hook.
 */
#include "drv.h"

#define PCI_ADDR_PORT   0x0CF8
#define PCI_DATA_PORT   0x0CFC

#define PCI_CMD_MEM     0x0002
#define PCI_CMD_MASTER  0x0004
#define PCI_CMD_INTXDIS 0x0400

USHORT g_pci_bdf = 0xFFFF;
USHORT g_pci_ven, g_pci_dev, g_pci_subven, g_pci_subdev;
UCHAR  g_pci_rev, g_pci_irq, g_irq_force;
UCHAR  g_msi, g_msi_irq, g_nomsi;                      /* MSI vector obtained from ACPI.PSD; PROTOCOL.INI MSI = 0 turns it off */
USHORT g_psd_attach_rc = 0xFFFF, g_msi_stage;
long   g_msi_rc = -99;
ULONG  g_psd_tbl;
ULONG  g_bar0;
ULONG  g_bar_len = 0x00010000UL;

static volatile UCHAR *g_bar0_va;
USHORT g_nbarsel;                               /* 1 when BAR0 flat mapping is active       */
USHORT g_irq_hooked, g_irq_count, g_irq_spurious;
USHORT g_tmr_hooked, g_tmr_ticks, g_tmr_found, g_poll_chain;   /* timer-tick polling: only while no real interrupt has ever arrived */

/* ---- PCI configuration mechanism #1 ------------------------------------------------- */
static ULONG cfg_addr(USHORT bdf, UCHAR reg)
{
   return 0x80000000UL | ((ULONG)bdf << 8) | ((ULONG)(reg & 0xFC));
}

static ULONG cfg_rd(USHORT bdf, UCHAR reg)
{
   USHORT fl;
   ULONG  v;

   fl = rt_irq_save();
   dd_outpd(PCI_ADDR_PORT, cfg_addr(bdf, reg));
   v = dd_inpd(PCI_DATA_PORT);
   rt_irq_restore(fl);
   return v;
}

static void cfg_wr(USHORT bdf, UCHAR reg, ULONG v)
{
   USHORT fl;

   fl = rt_irq_save();
   dd_outpd(PCI_ADDR_PORT, cfg_addr(bdf, reg));
   dd_outpd(PCI_DATA_PORT, v);
   rt_irq_restore(fl);
}

ULONG  pci_cfg_rd32(UCHAR reg)          { return cfg_rd(g_pci_bdf, reg); }
void   pci_cfg_wr32(UCHAR reg, ULONG v) { cfg_wr(g_pci_bdf, reg, v); }

USHORT pci_cfg_rd16(UCHAR reg)
{
   ULONG v = cfg_rd(g_pci_bdf, reg);
   return (USHORT)((reg & 2) ? (v >> 16) : (v & 0xFFFFUL));
}

void pci_cfg_wr16(UCHAR reg, USHORT val)
{
   ULONG v = cfg_rd(g_pci_bdf, reg);
   if (reg & 2) v = (v & 0x0000FFFFUL) | ((ULONG)val << 16);
   else         v = (v & 0xFFFF0000UL) | (ULONG)val;
   cfg_wr(g_pci_bdf, reg, v);
}

int pci_find(void)
{
   USHORT bus, dev, fn, bdf;
   U32    id, r, sub;

   for (bus = 0; bus < 256; bus++)
      for (dev = 0; dev < 32; dev++)
         for (fn = 0; fn < 8; fn++) {
            bdf = (USHORT)((bus << 8) | (dev << 3) | fn);
            id.l = cfg_rd(bdf, 0x00);
            if (id.w[0] == 0xFFFF) {
               if (fn == 0) break;
               continue;
            }
            sub.l = cfg_rd(bdf, 0x2C);
            if (hw_pci_match(id.w[0], id.w[1], sub.w[0], sub.w[1])) {
               g_pci_bdf    = bdf;
               g_pci_ven    = id.w[0];
               g_pci_dev    = id.w[1];
               r.l          = cfg_rd(bdf, 0x08);
               g_pci_rev    = r.b[0];
               g_pci_subven = sub.w[0];
               g_pci_subdev = sub.w[1];
               r.l          = cfg_rd(bdf, 0x3C);
               g_pci_irq    = r.b[0];
               r.l          = cfg_rd(bdf, 0x10);
               g_bar0       = r.l & 0xFFFFFFF0UL;
               if ((r.b[0] & 0x06) == 0x04 && cfg_rd(bdf, 0x14) != 0UL) {
                  dd_err("BAR0 is above 4 GB, not reachable", cfg_rd(bdf, 0x14));
                  g_bar0 = 0;
               }
               return 0;
            }
            if (fn == 0) {
               r.l = cfg_rd(bdf, 0x0C);
               if (!(r.b[2] & 0x80)) break;
            }
         }
   return -1;
}

int pci_enable(void)
{
   USHORT cmd, st;
   UCHAR  cap;
   USHORT guard = 0;

   cmd = pci_cfg_rd16(0x04);
   cmd |= PCI_CMD_MEM | PCI_CMD_MASTER;
   cmd &= ~PCI_CMD_INTXDIS;
   pci_cfg_wr16(0x04, cmd);

   st = pci_cfg_rd16(0x06);
   if (!(st & 0x0010))
      return 0;
   cap = (UCHAR)(pci_cfg_rd16(0x34) & 0xFC);
   while (cap && guard++ < 48) {
      U32 c;

      c.l = pci_cfg_rd32(cap);
      if (c.b[0] == 0x10) {
         USHORT lc = pci_cfg_rd16((UCHAR)(cap + 0x10));

         pci_cfg_wr16((UCHAR)(cap + 0x10), (USHORT)(lc & ~0x0003));
         break;
      }
      cap = (UCHAR)(c.b[1] & 0xFC);
   }
   return 0;
}

/* ---- Flat 32-bit BAR0 MMIO ---------------------------------------------------------- */
int bar_map(void)
{
   if (g_bar0_va)
      return 0;
   if (!g_bar0)
      return -1;
   g_bar0_va = (volatile UCHAR *)phys_ioremap(g_bar0, g_bar_len ? g_bar_len : 0x10000UL);
   if (!g_bar0_va)
      return -2;
   g_nbarsel = 1;
   return 0;
}

ULONG mmio_rd(ULONG off)
{
   if (!g_bar0_va || off + 4 > g_bar_len)
      return 0xFFFFFFFFUL;
   return *(volatile ULONG *)(g_bar0_va + off);
}

void mmio_wr(ULONG off, ULONG v)
{
   if (!g_bar0_va || off + 4 > g_bar_len)
      return;
   *(volatile ULONG *)(g_bar0_va + off) = v;
}

void mmio_wr8(ULONG off, UCHAR v)
{
   if (!g_bar0_va || off >= g_bar_len)
      return;
   *(volatile UCHAR *)(g_bar0_va + off) = v;
}

/* ---- Native 32-bit KEE context hook ------------------------------------------------- */
static ULONG  g_hook;
static USHORT g_hook_ok;
USHORT        g_hook_runs, g_hook_armfail, g_lat_max, g_lat_n;
ULONG         g_lat_sum, g_busy_tot, g_busy_win, g_win_t;
USHORT        g_busy_max, g_in_hook;
static ULONG  g_irq_t;

int hook_init(void)
{
   USHORT rc;

   if (g_hook_ok)
      return 0;
   KernSerialize16BitDD();
   rc = dd_dh_alloc_ctxhook(dd_ctxhook_offset(), &g_hook);
   KernUnserialize16BitDD();
   if (rc != 0)
      return -1;
   g_hook_ok = 1;
   return 0;
}

void hook_arm(void)
{
   if (g_hook_ok && dd_dh_arm_ctxhook(0UL, g_hook) != 0)
      g_hook_armfail++;
}

/* Called from startup16.asm:ctxhook_entry_16 -> rt32.asm:CTXHOOK32_ (serialized 16-bit PDD context hook). */
void __cdecl dd_hook_c(void)
{
   USHORT d = (USHORT)(dd_ms() - g_irq_t);
   ULONG  t0, t1, w0;
   static USHORT g_chain, g_empty;

   if (d < 1000) {
      if (d > g_lat_max) g_lat_max = d;
      g_lat_sum += d;
      g_lat_n++;
   }
   g_hook_runs++;
   t0 = dd_ms();
   g_in_hook = 1;
   w0 = hw_work();
   hw_hook();
   g_in_hook = 0;
   ndis_hook_deliver();
   if (!g_irq_count) {                                 /* no interrupt on this machine: look again at once while frames keep coming (bounded) */
      if (hw_work() != w0) {
         g_chain = 1;
         g_empty = 0;
      } else if (g_chain) {
         g_empty++;
         g_chain++;
      }
      if (g_chain && g_empty < 100 && g_chain < 3000) {
         g_poll_chain++;
         hook_arm();
      } else
         g_chain = g_empty = 0;
   }
   t1 = dd_ms();
   g_busy_tot += t1 - t0;
   g_busy_win += t1 - t0;
   if ((long)(t1 - g_win_t) >= 1000L) {
      if (g_busy_win > g_busy_max && g_busy_win < 1000UL * 2)
         g_busy_max = (USHORT)g_busy_win;
      g_busy_win = 0;
      g_win_t = t1;
   }
}

/* Interrupt time (called from startup16.asm:irq_entry_16 -> rt32.asm:IRQ32_). */
USHORT __cdecl dd_irq_c(void)
{
   if (!g_bar0_va || !hw_irq()) {
      g_irq_spurious++;
      if (g_msi) {                                     /* an MSI vector is ours alone: always acknowledge it */
         dd_dh_eoi(g_pci_irq);
         return 1;
      }
      return 0;
   }
   g_irq_count++;
   g_irq_t = dd_ms();
   dd_dh_eoi(g_pci_irq);
   hook_arm();
   return 1;
}

/* Timer tick (DevHlp_SetTimer, about every 32 ms), interrupt time. On a machine where the device's interrupt line is never
 * delivered (the status shows IRQS=0000 while the PCI status has its interrupt bit set) this does what the IRQ handler
 * does: check CSR_INT, mask the device and arm the context hook. Idle once a real interrupt has been seen. */
void __cdecl dd_timer_c(void)
{
   g_tmr_ticks++;
   if (g_irq_count || !g_bar0_va)
      return;
   if (!hw_irq())
      return;
   g_tmr_found++;
   g_irq_t = dd_ms();
   hook_arm();
}

/* ---- MSI through ACPI.PSD (the interface OS/2's own AHCI/NVMe/e1000 drivers use: PsdMsiAlloc in Drv32) --------------
 * msi_init (INIT time) attaches the ACPICA$ IDC. msi_alloc (bring-up) fetches the PSD function table, negotiates the interface
 * version and asks function 0 for one MSI vector for our bus/device/function; the PSD programs the card's MSI capability. */
typedef int (__cdecl *PSDFN3)(void *addr, ULONG *count, UCHAR *irq);
typedef int (__cdecl *PSDFN1)(void *arg);
static UCHAR g_psd_ver[0x24];

void msi_init(void)
{
   g_psd_attach_rc = dd_dh_attach_psd();
}

static int msi_alloc(UCHAR *irq)
{
   ULONG  tbl, cnt = 1, req[2];
   USHORT addr[4];
   UCHAR  v = 0;
   int    rc;

   g_msi_stage = 1;
   if (g_psd_attach_rc)
      return -1;
   if (!g_psd_tbl) {
      KernSerialize16BitDD();
      tbl = dd_psd_call();
      KernUnserialize16BitDD();
      g_msi_stage = 2;
      if (!tbl || *(ULONG *)tbl != 0x8CUL)
         return -2;
      req[0] = 0x8DUL;
      req[1] = (ULONG)(void *)g_psd_ver;
      ((PSDFN1)(*(ULONG *)(tbl + 0x84)))(req);
      g_psd_tbl = tbl;
   }
   g_msi_stage = 3;
   addr[0] = 0;
   addr[1] = (USHORT)(g_pci_bdf >> 8);
   addr[2] = (USHORT)((g_pci_bdf >> 3) & 0x1F);
   addr[3] = (USHORT)(g_pci_bdf & 7);
   rc = ((PSDFN3)(*(ULONG *)(g_psd_tbl + 4)))(addr, &cnt, &v);
   g_msi_rc = rc;
   if (rc || !v)
      return -3;
   *irq = v;
   g_msi_stage = 4;
   return 0;
}

int irq_hook(void)
{
   USHORT rc;
   UCHAR  mv = 0;

   if (g_irq_force)                                    /* PROTOCOL.INI IRQ = n: the line the card really uses, when the PCI line register is wrong */
      g_pci_irq = g_irq_force;

   if (g_irq_hooked)
      return 0;
   if (!g_nomsi && !g_irq_force && (g_msi ? (mv = g_msi_irq, 0) : msi_alloc(&mv)) == 0) {
      KernSerialize16BitDD();
      rc = dd_dh_setirq(dd_irq_offset(), mv, 0);
      KernUnserialize16BitDD();
      if (rc == 0) {
         g_msi = 1;
         g_msi_irq = mv;
         g_pci_irq = mv;
         g_irq_hooked = 1;
         goto hooked;
      }
      g_msi_stage = 5;                                 /* vector allocated but SetIRQ refused: fall back to the legacy line */
   }
   if (g_pci_irq == 0 || g_pci_irq == 0xFF)
      return -1;
   KernSerialize16BitDD();
   rc = dd_dh_setirq(dd_irq_offset(), g_pci_irq, 1);
   KernUnserialize16BitDD();
   if (rc)
      return -2;
   g_irq_hooked = 1;
hooked:
   KernSerialize16BitDD();
   rc = dd_dh_settimer(dd_timer_offset());
   KernUnserialize16BitDD();
   g_tmr_hooked = (USHORT)(rc == 0);
   return 0;
}

void irq_unhook(void)
{
   if (g_irq_hooked) {
      KernSerialize16BitDD();
      if (g_tmr_hooked) {
         dd_dh_resettimer(dd_timer_offset());
         g_tmr_hooked = 0;
      }
      dd_dh_unsetirq(g_pci_irq);
      KernUnserialize16BitDD();
      g_irq_hooked = 0;
   }
}
