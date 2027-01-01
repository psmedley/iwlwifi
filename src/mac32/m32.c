/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * m32.c - the MAC32 face of the iwlwifi driver (OS2TCPIP's 32-bit MAC interface, mac32.h).
 *
 * This file replaces everything the 16/32-bit build had around the chip core: the NDIS 2 tables and calls
 * (ndis.c, ndis16.asm), the 16-bit device header and INIT (startup16.asm), the interrupt, timer and context-hook
 * thunks (rt32.asm), PCI configuration access (pci.c) and the INIT/INITCOMPLETE logic (strat.c). The 16-bit code a
 * MAC32 driver needs is the template mac32hdr.asm; PROTMAN carries the rest as services (struct mac32_svc).
 *
 * What the chip core still calls keeps its old names, so iwl/ and wlan/ are unchanged apart from the receive
 * buffer handle: ndis_rx_get / ndis_rx_put / ndis_set_mac / hook_init / hook_arm / irq_hook / bar_map / pci_cfg_*
 * / mmio_* are implemented here on top of svc.
 *
 * Calling rules (mac32.h Notes): the stack's calls (rx_put, rx_deliver, tx_ready, link, get_*) are made at task
 * time only: from the defer function, from poll, or inside an op. The interrupt handler and the timer function
 * only arm the defer. One defer function runs on one CPU at a time (g_dfr).
 */
#include "drv.h"
#include "mac32.h"
#include "kee.h"

/* ---- the card ----------------------------------------------------------------------------------- */
static void     MAC32_CALL m32_defer(struct mac32 *m);
static int      MAC32_CALL m32_open(struct mac32 *m);
static void     MAC32_CALL m32_close(struct mac32 *m);
static int      MAC32_CALL m32_transmit(struct mac32 *m, const void *frame, unsigned len);
static void     MAC32_CALL m32_poll(struct mac32 *m);

static const struct mac32_ops g_ops = {
   m32_open, m32_close, NULL, m32_transmit, NULL, NULL, m32_poll
};

static int MAC32_CALL m32_fw_name(struct mac32 *m, unsigned i, char *name, unsigned len);

/* The module name is the DriverName of the [IWLWIF32_NIF] section of PROTOCOL.INI (and the GenMAC device). */
struct mac32 MAC32_CALL mac32_card = {
   sizeof(struct mac32), MAC32_VERSION, "WRND32$", &g_ops,
   .fw_name = m32_fw_name
};

#define M    (&mac32_card)
#define SVC  (mac32_card.svc)

/* ---- state the rest of the driver reads --------------------------------------------------------- */
UCHAR  g_irq_force;
UCHAR  g_cfgmac;
USHORT g_lannum = 1;
USHORT g_opt_f = 3;                             /* /F0../F3, /NOFW: boot-time firmware (default /F3: load and bring up at INITCOMPLETE) */
USHORT g_boot_fw_open_rc, g_boot_fw_err, g_boot_pnvm_open_rc, g_boot_pnvm_err, g_boot_up_rc;
USHORT g_boot_defer_irq, g_irq_deferred;
UCHAR  g_boot_mac_set;

USHORT g_pci_bdf = 0xFFFF;
USHORT g_pci_ven, g_pci_dev, g_pci_subven, g_pci_subdev;
UCHAR  g_pci_rev, g_pci_irq, g_pci_pin;
ULONG  g_bar0;
ULONG  g_bar_len = 0x00010000UL;
USHORT g_nbarsel;
USHORT g_irq_hooked, g_irq_count, g_irq_spurious;
USHORT g_tmr_hooked, g_tmr_ticks, g_tmr_found, g_poll_chain;
/* Profile (status text PROF): processor cycles spent in the pieces of the receive and transmit path. */
#pragma aux m32_rdtsc = ".586" "rdtsc" value [edx eax] modify exact [edx eax];
extern unsigned __int64 m32_rdtsc(void);
unsigned __int64 g_pf_hook, g_pf_svc, g_pf_dlv, g_pf_tx, g_pf_t0;
ULONG  g_pf_ms0, g_pf_ndlv, g_pf_nfr;
typedef union { unsigned __int64 q; struct { ULONG lo, hi; } w; } PFQ;

/* One counter in millions of cycles: 0 hook, 1 rx_get/rx_put calls, 2 rx_deliver, 3 transmit, 4 elapsed since the first pass. */
ULONG m32_pf_mcycles(USHORT which)
{
   PFQ v;

   v.q = which == 0 ? g_pf_hook : which == 1 ? g_pf_svc : which == 2 ? g_pf_dlv : which == 3 ? g_pf_tx : (g_pf_t0 ? m32_rdtsc() - g_pf_t0 : 0);
   return (v.w.hi << 12) | (v.w.lo >> 20);
}                    /* start: ms; rx_deliver calls and the frames they carried */
USHORT g_hook_runs, g_hook_armfail, g_lat_max, g_lat_n, g_busy_max, g_in_hook;
ULONG  g_lat_sum, g_busy_tot, g_busy_win, g_win_t;

static volatile UCHAR *g_bar0_va;
ULONG                  g_pci_loc;
static ULONG           g_irq_t;
extern USHORT g_tx_ok, g_tx_fail, g_rx_crc, g_rx_decfail;
USHORT g_txwait_slow;                                   /* defer passes that found the TX queue still full */
static USHORT          g_txwait_mark, g_rxcrc_last, g_rxerr_last;
extern USHORT g_txa_ba, g_txa_resp1;                    /* aggregated transmit: completions that free ring room (block-ack / single-frame response, not A-MPDU TX_RSP) */
static USHORT txdone_mark(void) { return (USHORT)(g_tx_ok + g_tx_fail + g_txa_ba + g_txa_resp1); }
static USHORT          g_opened, g_dfr, g_redo, g_linkpend, g_link_up, g_link_known, g_txwait;
static SpinLock_t      g_stlk;                          /* KEE spinlock (interrupts off): m->stats and g_txwait */
static USHORT          g_stlk_ok;

static USHORT st_lock(void)
{
   USHORT fl = rt_irq_save();

   if (g_stlk_ok)
      KernAcquireSpinLock(&g_stlk);
   return fl;
}

static void st_unlock(USHORT fl)
{
   if (g_stlk_ok)
      KernReleaseSpinLock(&g_stlk);
   rt_irq_restore(fl);
}
#define M32_RXMAX  256
static USHORT          g_rxpend, g_in_deliver;
static UCHAR          *g_rx_last;
static unsigned        g_defid;
static USHORT          g_defer_ok;
static USHORT          g_opt_v, g_opt_q;

/* ---- log ------------------------------------------------------------------------------------------ */
#define LOG0(s)        do { if (!g_opt_q && SVC) SVC->log(M, "%s", (s)); } while (0)

/* ---- PCI configuration (svc) ---------------------------------------------------------------------- */
ULONG pci_cfg_rd32(UCHAR reg)
{
   uint32_t v = 0xFFFFFFFFUL;

   SVC->pci_read(M, g_pci_loc, reg, 4, &v);
   return v;
}

void pci_cfg_wr32(UCHAR reg, ULONG v)
{
   SVC->pci_write(M, g_pci_loc, reg, 4, v);
}

USHORT pci_cfg_rd16(UCHAR reg)
{
   uint32_t v = 0xFFFFUL;

   SVC->pci_read(M, g_pci_loc, reg, 2, &v);
   return (USHORT)v;
}

void pci_cfg_wr16(UCHAR reg, USHORT v)
{
   SVC->pci_write(M, g_pci_loc, reg, 2, v);
}

#define PCI_CMD_MEM     0x0002
#define PCI_CMD_MASTER  0x0004
#define PCI_CMD_INTXDIS 0x0400

/* The adapter: every device id the back end knows, taking the requested instance (1-based: INSTANCE in
 * PROTOCOL.INI, or the trailing digit before '$' in m->name for a second card e.g. WRND322$). */
static long ini_num(const char *key);

int pci_find(void)
{
   USHORT i, want = 1, seen = 0;
   UCHAR  idx;
   long   w;

   if (mac32_card.name[6] >= '2' && mac32_card.name[6] <= '9')
      want = (USHORT)(mac32_card.name[6] - '0');
   if ((w = ini_num("INSTANCE")) >= 1 && w <= 8)
      want = (USHORT)w;

   for (i = 0;; i++) {
      USHORT dev = hw_pci_dev_id(i);

      if (!dev)
         break;
      for (idx = 0; idx < 8; idx++) {
         uint32_t loc, sub, rev, ir, b0, b1;

         if (SVC->pci_find(M, 0x8086, dev, idx, &loc) != 0)
            break;
         sub = 0;
         SVC->pci_read(M, loc, 0x2C, 4, &sub);
         if (!hw_pci_match(0x8086, dev, (USHORT)(sub & 0xFFFFUL), (USHORT)(sub >> 16)))
            continue;
         if (++seen < want)
            continue;
         g_pci_loc    = loc;
         g_pci_bdf    = (USHORT)loc;
         g_pci_ven    = 0x8086;
         g_pci_dev    = dev;
         g_pci_subven = (USHORT)(sub & 0xFFFFUL);
         g_pci_subdev = (USHORT)(sub >> 16);
         rev = ir = b0 = b1 = 0;
         SVC->pci_read(M, loc, 0x08, 4, &rev);
         SVC->pci_read(M, loc, 0x3C, 4, &ir);
         SVC->pci_read(M, loc, 0x10, 4, &b0);
         g_pci_rev = (UCHAR)(rev & 0xFF);
         g_pci_irq = (UCHAR)(ir & 0xFF);
         g_pci_pin = (UCHAR)((ir >> 8) & 0xFF);
         if (b0 & 1UL) {                                /* I/O BAR: not MMIO */
            g_bar0 = 0;
         } else {
            g_bar0 = b0 & 0xFFFFFFF0UL;
            if ((b0 & 0x06UL) == 0x04UL) {
               SVC->pci_read(M, loc, 0x14, 4, &b1);
               if (b1 != 0UL) {
                  dd_err("BAR0 is above 4 GB, not reachable", b1);
                  g_bar0 = 0;
               }
            }
         }
         return 0;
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
      if (c.b[0] == 0x10) {                              /* PCI Express: L0s and L1 off (unstable on these devices) */
         USHORT lc = pci_cfg_rd16((UCHAR)(cap + 0x10));

         pci_cfg_wr16((UCHAR)(cap + 0x10), (USHORT)(lc & ~0x0003));
         break;
      }
      cap = (UCHAR)(c.b[1] & 0xFC);
   }
   return 0;
}

/* ---- registers (svc->mmio_map) -------------------------------------------------------------------- */
int bar_map(void)
{
   if (g_bar0_va)
      return 0;
   if (!g_bar0)
      return -1;
   g_bar0_va = (volatile UCHAR *)SVC->mmio_map(M, g_bar0, g_bar_len ? g_bar_len : 0x10000UL);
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

/* A short-lived mapping of the physical pages of a read/write request (mem.c's phys_ioremap on svc). */
#define NMAP 4
static struct { UCHAR *va; UCHAR *base; ULONG len; } g_map[NMAP];

void *phys_ioremap(ULONG phys, ULONG size)
{
   ULONG  off  = phys & 0xFFFUL;
   ULONG  len  = (size + off + 0xFFFUL) & ~0xFFFUL;
   UCHAR *base;
   USHORT i;

   if (!len)
      len = 4096UL;
   base = (UCHAR *)SVC->mmio_map(M, phys & ~0xFFFUL, len);
   if (!base)
      return NULL;
   for (i = 0; i < NMAP; i++)
      if (!g_map[i].va) {
         g_map[i].va = base + off;
         g_map[i].base = base;
         g_map[i].len = len;
         return base + off;
      }
   SVC->mmio_unmap(M, base, len);
   return NULL;
}

void phys_iounmap(void *va)
{
   USHORT i;

   for (i = 0; i < NMAP; i++)
      if (g_map[i].va == (UCHAR *)va) {
         SVC->mmio_unmap(M, g_map[i].base, g_map[i].len);
         g_map[i].va = NULL;
         return;
      }
}

/* ---- interrupt, timer, defer (svc) ---------------------------------------------------------------- */
int hook_init(void)
{
   if (g_defer_ok)
      return 0;
   if (SVC->defer_add(M, m32_defer, &g_defid) != 0)
      return -1;
   g_defer_ok = 1;
   return 0;
}

void hook_arm(void)
{
   if (g_defer_ok)
      SVC->defer(M, g_defid);                           /* any time, interrupt time too */
   else
      g_hook_armfail++;
}

/* Interrupt time. hw_irq() reads and masks the device's interrupt cause; our code (PROTMAN) sends the EOI. */
static int MAC32_CALL m32_isr(struct mac32 *m)
{
   (void)m;
   if (!g_bar0_va || !hw_irq()) {
      g_irq_spurious++;
      return 0;
   }
   g_irq_count++;
   g_irq_t = dd_ms();
   hook_arm();
   return 1;
}

/* Timer tick (32 ms), interrupt time. Rescues both machines where the interrupt line is never delivered
 * (g_irq_count == 0) and machines where a shared legacy PCI IRQ stalls with CSR_INT pending (>= 64 ms quiet). */
static void MAC32_CALL m32_timer(struct mac32 *m)
{
   extern USHORT g_irq_masked;

   (void)m;
   g_tmr_ticks++;
   if (!g_bar0_va || g_in_hook || g_irq_masked)
      return;
   if (g_irq_count && (long)(dd_ms() - g_irq_t) < 64L)
      return;
   if (!hw_irq())
      return;
   g_tmr_found++;
   g_irq_t = dd_ms();
   hook_arm();
}

extern UCHAR g_msi, g_msi_irq, g_nomsi;
extern USHORT g_msi_stage;

int irq_hook(void)
{
   if (g_irq_force)                                     /* PROTOCOL.INI IRQ = n */
      g_pci_irq = g_irq_force;
   if (g_irq_hooked)
      return 0;
   if (!g_nomsi && !g_irq_force) {                      /* MSI through ACPI.PSD (m32ext.c), the legacy line if refused */
      if (MAC32_HAS(M, irq_attach_msi)) {               /* interface 1.1: PROTMAN gets the vector from ACPI.PSD and sets the card up */
         if (SVC->irq_attach_msi(M, g_pci_loc, m32_isr) == 0) {
            g_msi = 1;
            g_msi_stage = 4;
            g_irq_hooked = 1;
            g_tmr_hooked = (USHORT)(SVC->timer(M, 32, m32_timer) == 0);
            return 0;
         }
         g_msi_stage = 5;                               /* none (card, system or ACPI.PSD): the legacy line, as before */
      } else
         g_msi_stage = 1;                               /* a PROTMAN of 1.0 */
   }
   if (g_pci_irq == 0 || g_pci_irq == 0xFF)
      return -1;
   if (SVC->irq_attach(M, g_pci_irq, m32_isr) != 0)
      return -2;
   g_irq_hooked = 1;
   g_tmr_hooked = (USHORT)(SVC->timer(M, 32, m32_timer) == 0);
   return 0;
}

void irq_unhook(void)
{
   if (g_irq_hooked) {
      if (g_tmr_hooked) {
         SVC->timer(M, 0, NULL);
         g_tmr_hooked = 0;
      }
      SVC->irq_detach(M);
      g_irq_hooked = 0;
   }
}

void boot_attach_irq(void)
{
   if (!g_irq_deferred || !g_hw_ready)
      return;
   g_irq_deferred = 0;
   hw_attach_irq_deferred();
}

/* ---- receive: the stack's buffers, one copy ------------------------------------------------------- */
UCHAR *ndis_rx_get(void **h)
{
   unsigned __int64 c0;
   UCHAR *p;

   if (!g_opened)
      return NULL;
   c0 = m32_rdtsc();
   p = (UCHAR *)SVC->rx_get(M, h);
   g_pf_svc += m32_rdtsc() - c0;
   if (!p) {
      USHORT fl = st_lock();

      mac32_card.stats.rx_nobuf++;
      st_unlock(fl);
   }
   g_rx_last = p;
   return p;
}

void ndis_rx_put(void *h, USHORT len)
{
   struct mac32_stats *s = &mac32_card.stats;
   USHORT fl = st_lock();

   s->rx_frames++;
   s->rx_bytes += len;
   if (g_rx_last && (g_rx_last[0] & 1)) {
      if (g_rx_last[0] == 0xFF && g_rx_last[1] == 0xFF && g_rx_last[2] == 0xFF &&
          g_rx_last[3] == 0xFF && g_rx_last[4] == 0xFF && g_rx_last[5] == 0xFF)
         s->rx_bcast++;
      else
         s->rx_mcast++;
   }
   st_unlock(fl);
   {
      unsigned __int64 c0 = m32_rdtsc();

      SVC->rx_put(M, h, len);
      g_pf_svc += m32_rdtsc() - c0;
   }
   if (++g_rxpend >= M32_RXMAX)
      m32_rx_flush();                                   /* safety net: rx_service bounds passes to 128 buffers so m32_finish flushes */
}

void ndis_rx_free(void *h)
{
   SVC->rx_free(M, h);
}

void m32_rx_flush(void)
{
   if (!g_rxpend || g_in_deliver)
      return;
   g_in_deliver = 1;
   g_pf_nfr += g_rxpend;
   g_pf_ndlv++;
   g_rxpend = 0;
   {
      unsigned __int64 c0 = m32_rdtsc();

      SVC->rx_deliver(M);
      g_pf_dlv += m32_rdtsc() - c0;
   }
   g_in_deliver = 0;
}

/* The adapter's address, once known (NVM / OTP after the firmware runs). NETADDRESS stays the address in use. */
int ndis_set_mac(UCHAR *a)
{
   USHORT i;

   for (i = 0; i < 6; i++) {
      mac32_card.perm_addr[i] = a[i];
      mac32_card.cur_addr[i]  = a[i];
   }
   if (g_cfgmac)
      for (i = 0; i < 6; i++)
         mac32_card.cur_addr[i] = g_mymac[i];
   return 0;
}

void ndis_set_irq(UCHAR irq)
{
   (void)irq;
}

/* ---- link, transmit-ready -------------------------------------------------------------------------- */
/* The negotiated best rate in bit/s (what other systems show as the link speed): per stream, short guard interval, the highest MCS
 * of the mode: VHT80 MCS 9 433.3 Mbit/s, HT40 MCS 7 150, HT20 MCS 7 72.2; without HT the 54 Mbit/s of OFDM. A card reports no rate
 * to the host before data has flowed, and the real rate changes by the frame, so this is the ceiling of the link, not the current rate. */
static unsigned long long link_bps(void)
{
   ULONG  per;
   USHORT n = g_jnss ? g_jnss : 1;

   if (!g_jht)
      return 54000000ULL;
   per = g_j80 ? 433300000UL : g_j40 ? 150000000UL : 72200000UL;
   return (unsigned long long)(per * (ULONG)(n > 4 ? 4 : n));      /* at most 1.73 Gbit/s: fits 32 bits (no 64-bit multiply in the runtime) */
}

static void link_check(void)
{
   USHORT up;

   if (!g_opened)
      return;
   up = (USHORT)(g_hw_ready && g_joined && (g_open_net || g_ptk_on));
   if (g_link_known && up == g_link_up)
      return;
   g_link_known = 1;
   g_link_up = up;
   SVC->link(M, up, up ? link_bps() : 0ULL);
}

/* After a pass of service work: hand frames to the stack, sync RX error counters, link state, room to send. Task time, no locks held. */
static void m32_finish(void)
{
   USHORT fl, ready = 0, dcrc, derr;

   m32_rx_flush();
   if (g_linkpend) {
      g_linkpend = 0;
      g_link_known = 0;
   }
   link_check();
   fl = st_lock();
   dcrc = (USHORT)(g_rx_crc - g_rxcrc_last);
   if (dcrc) {
      g_rxcrc_last = g_rx_crc;
      mac32_card.stats.rx_crc_err += dcrc;
   }
   derr = (USHORT)(g_rx_decfail - g_rxerr_last);
   if (derr) {
      g_rxerr_last = g_rx_decfail;
      mac32_card.stats.rx_err += derr;
   }
   if (g_txwait) {
      if ((USHORT)(txdone_mark() - g_txwait_mark) != 0 || hw_tx_has_room()) {
         g_txwait = 0;
         ready = 1;
      } else if ((++g_txwait_slow & 63) == 0) {         /* safety net for aged-out GEN2 slots */
         g_txwait = 0;
         ready = 1;
      }
   }
   st_unlock(fl);
   if (ready)
      SVC->tx_ready(M);
}

/* The same after a strategy request: shares the defer's guard so that two CPUs never deliver at once. */
static void m32_finish_req(void)
{
   if (rt_lock_try(&g_dfr, 3)) {
      g_redo = 1;                                       /* the defer is running: it will do it */
      hook_arm();
      return;
   }
   m32_finish();
   rt_lock_release(&g_dfr);
}

/* The context hook / defer function (task time, outside interrupt time). */
/* A defer pass drains the receive ring as it was at its start (at most one ring: 256 buffers, 64 on the 3945), with rx_deliver
 * after every 16 frames, so the stack never holds more than 16 of ours; the loop below is what a flood could keep going. */
#define M32_MAXPASS  8

static void MAC32_CALL m32_defer(struct mac32 *m)
{
   USHORT d, pass = 0;
   ULONG  t0, t1, w0;
   static USHORT g_chain, g_empty;

   (void)m;
   if (rt_lock_try(&g_dfr, 1)) {                        /* the defer is running on the other CPU: it will look again */
      g_redo = 1;
      return;
   }
   do {
      g_redo = 0;
      d = (USHORT)(dd_ms() - g_irq_t);
      if (d < 1000) {
         if (d > g_lat_max) g_lat_max = d;
         g_lat_sum += d;
         g_lat_n++;
      }
      g_hook_runs++;
      t0 = dd_ms();
      g_in_hook = 1;
      w0 = hw_work();
      {
         unsigned __int64 c0 = m32_rdtsc();

         if (!g_pf_t0) { g_pf_t0 = c0; g_pf_ms0 = dd_ms(); }
         hw_hook();
         g_pf_hook += m32_rdtsc() - c0;
      }
      g_in_hook = 0;
      m32_finish();
      if (g_rx_more)                                    /* rx_service hit its 128-buffer bound; drain next batch (card still masked) */
         g_redo = 1;
      if (!g_irq_count) {                               /* no interrupt on this machine: look again at once while frames keep coming (bounded) */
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
   } while (g_redo && ++pass < M32_MAXPASS);          /* a flood re-arms the defer for ever: bound the loop (mac32.h Notes) */
   rt_lock_release(&g_dfr);
   if (g_redo)
      hook_arm();                                       /* and come back as a new defer, after the other work */
}

/* ---- ops ------------------------------------------------------------------------------------------ */
static int MAC32_CALL m32_open(struct mac32 *m)
{
   (void)m;
   g_opened = 1;
   g_linkpend = 1;                                      /* the link, once, from the defer: task time, after open */
   if (hook_init() == 0)
      hook_arm();
   return 0;
}

static void MAC32_CALL m32_close(struct mac32 *m)
{
   (void)m;
   g_opened = 0;
   g_link_known = 0;
}

static void m32_txerr(struct mac32_stats *s)
{
   USHORT fl = st_lock();

   s->tx_err++;
   st_unlock(fl);
}

static int MAC32_CALL m32_transmit(struct mac32 *m, const void *frame, unsigned len)
{
   struct mac32_stats *s = &m->stats;
   const UCHAR        *f = (const UCHAR *)frame;
   USHORT              mark;
   int                 r;

   if (!g_opened || !g_hw_ready || !g_joined) {
      m32_txerr(s);
      return MAC32_NOLINK;
   }
   if (len < 14 || len > 1514) {
      m32_txerr(s);
      return MAC32_OK;                                  /* dropped, counted */
   }
   mark = txdone_mark();                                /* sample before sta_tx so a concurrent completion cannot be missed */
   {
      unsigned __int64 c0 = m32_rdtsc();

      r = sta_tx(f, (USHORT)len);
      g_pf_tx += m32_rdtsc() - c0;
   }
   if (!g_irq_count && !g_in_hook)                      /* no interrupts: reap received frames / transmit results now */
      hook_arm();
   if (r == 0) {
      USHORT fl = st_lock();

      s->tx_frames++;
      s->tx_bytes += len;
      if (f[0] & 1) {
         if (f[0] == 0xFF && f[1] == 0xFF && f[2] == 0xFF && f[3] == 0xFF && f[4] == 0xFF && f[5] == 0xFF)
            s->tx_bcast++;
         else
            s->tx_mcast++;
      }
      st_unlock(fl);
      return MAC32_OK;
   }
   if (r == -2) {
      USHORT fl = st_lock();
      USHORT room;

      g_txwait_mark = mark;
      g_txwait = 1;                                     /* tx_ready after a freeing TX completion or when room is open */
      room = (USHORT)((USHORT)(txdone_mark() - mark) != 0 || hw_tx_has_room());
      st_unlock(fl);
      if (room && !g_in_hook)                           /* re-entry BUSY or completion raced: wake defer to call tx_ready */
         hook_arm();
      return MAC32_BUSY;
   }
   m32_txerr(s);
   return MAC32_NOLINK;
}

static void MAC32_CALL m32_poll(struct mac32 *m)
{
   (void)m;
   if (!g_hw_ready)
      return;
   if (rt_lock_try(&g_dfr, 2))
      return;
   hw_service();
   sta_poll();
   m32_finish();
   rt_lock_release(&g_dfr);
}

extern UCHAR g_promisc, g_scancck, g_addbawin, g_rxch, g_dvmjoin, g_wpigkey, g_teoff, g_phyre, g_btmode, g_mgmt24;

/* ---- PROTOCOL.INI (svc->ini_get) ------------------------------------------------------------------ */
static int ini_val(const char *key, char *val, unsigned len)
{
   return SVC->ini_get(M, key, val, len);
}

/* The first decimal number in the keyword's value; -1 when the keyword is absent. */
static long ini_num(const char *key)
{
   char s[24];
   int  n, i;
   long w = 0;

   n = ini_val(key, s, sizeof(s));
   if (n < 0)
      return -1L;
   for (i = 0; i < n && s[i] && (s[i] < '0' || s[i] > '9'); i++)
      ;
   if (i >= n || !s[i])
      return 0L;
   while (i < n && s[i] >= '0' && s[i] <= '9' && w < 100000L)
      w = w * 10 + (s[i++] - '0');
   return w;
}

/* The first digit character of the keyword's value as 0..9, -1 when absent or no digit. */
static int ini_dig(const char *key)
{
   char s[24];
   int  n, i;

   n = ini_val(key, s, sizeof(s));
   if (n < 0)
      return -1;
   for (i = 0; i < n && s[i]; i++)
      if (s[i] >= '0' && s[i] <= '9')
         return s[i] - '0';
   return -1;
}

UCHAR g_nomsi, g_norm;                                  /* PROTOCOL.INI MSI = 0, RM = 0 */

void load_ini(void)
{
   long w;
   int  d;
   char s[40];
   int  n, i, k = 0;
   UCHAR a[6];

   if ((w = ini_num("MAXWIDTH")) >= 0)   g_maxw = (UCHAR)(w >= 80 ? 2 : (w >= 40 ? 1 : 0));
   if ((d = ini_dig("AMPDU")) >= 0)      g_ampdu = (UCHAR)(d == 0 ? 0 : 1);
   if ((d = ini_dig("AGGTX")) >= 0)      g_aggtx = (UCHAR)(d == 0 ? 0 : 1);
   if ((d = ini_dig("POWERSAVE")) >= 0)  g_powersave = (UCHAR)(d == 1 ? 1 : 0);
   if ((d = ini_dig("RATEADAPT")) >= 0)  g_rateadapt = (UCHAR)(d == 0 ? 0 : 1);
   if ((d = ini_dig("AX200GTK")) >= 0)   g_ax_gtk = (UCHAR)(d == 0 ? 0 : (d == 1 ? 1 : (d == 3 ? 3 : 2)));
   if ((d = ini_dig("AX200BA")) >= 0)    g_ax_ba = (UCHAR)(d == 1 ? 1 : (d == 2 ? 2 : 0));
   if ((d = ini_dig("AX200QOS")) >= 0)   g_ax_qos = (UCHAR)(d == 0 ? 0 : 1);
   if ((w = ini_num("MQBUFS")) >= 0) {
      if (w < 64) w = 64;
      if (w > 480) w = 480;
      g_cfg_mqbufs = (USHORT)(w & ~15L);
   }
   if ((w = ini_num("INTCOAL")) >= 0) {
      if (w > 255) w = 255;
      g_int_coal = (UCHAR)w;
   }
   if ((d = ini_dig("AX200MGMT")) >= 0)  g_ax_mgmt = (UCHAR)(d == 1 ? 1 : 0);
   if ((d = ini_dig("AX200TLC")) >= 0)   g_ax_tlc = (UCHAR)(d == 0 ? 0 : 1);
   if ((d = ini_dig("STREAMS")) >= 0)    g_maxnss = (UCHAR)(d == 1 ? 1 : 2);
   if ((d = ini_dig("PROMISC")) >= 0)    g_promisc = (UCHAR)(d == 1);
   if ((d = ini_dig("PROBETEST")) >= 0)  g_probetest = (UCHAR)d;
   if ((d = ini_dig("SCANCCK")) >= 0)    g_scancck = (UCHAR)(d == 1);
   if ((w = ini_num("ADDBAWIN")) >= 0)   g_addbawin = (UCHAR)(w > 64 ? 64 : w);
   if ((d = ini_dig("RXCH")) >= 0)       g_rxch = (UCHAR)d;
   if ((w = ini_num("DVMJOIN")) >= 0)    g_dvmjoin = (UCHAR)w;
   if ((d = ini_dig("WPIGKEY")) >= 0)    g_wpigkey = (UCHAR)d;
   if ((d = ini_dig("TEOFF")) >= 0)      g_teoff = (UCHAR)(d == 1);
   if ((d = ini_dig("PHYRE")) >= 0)      g_phyre = (UCHAR)d;
   if ((d = ini_dig("BTCOEX")) >= 0)     g_btmode = (UCHAR)d;
   if ((d = ini_dig("MGMT24")) >= 0)     g_mgmt24 = (UCHAR)d;
   if ((d = ini_dig("MSI")) >= 0)        g_nomsi = (UCHAR)(d == 0);
   if ((d = ini_dig("RM")) >= 0)         g_norm = (UCHAR)(d == 0);
   if ((w = ini_num("IRQ")) >= 0)        g_irq_force = (UCHAR)(w > 0 && w < 24 ? w : 0);
   if ((w = ini_num("CHANNEL")) >= 0)    g_forcech = (UCHAR)(w < 255 ? w : 0);
   if ((w = ini_num("BAND")) >= 0)       g_forceband = (UCHAR)(w == 5 ? 5 : w == 2 ? 2 : 0);   /* 5 = 5 GHz only, 2 = 2.4 GHz only */

   n = ini_val("NETADDRESS", s, sizeof(s));
   if (n > 0) {
      for (i = 0; i < n && s[i] && k < 12; i++) {
         char c = s[i];

         if (c >= '0' && c <= '9') c = (char)(c - '0');
         else if (c >= 'a' && c <= 'f') c = (char)(c - 'a' + 10);
         else if (c >= 'A' && c <= 'F') c = (char)(c - 'A' + 10);
         else continue;
         if (k & 1) a[k >> 1] = (UCHAR)((a[k >> 1] << 4) | c);
         else       a[k >> 1] = (UCHAR)c;
         k++;
      }
      if (k == 12 && !(a[0] & 1)) {
         for (i = 0; i < 6; i++)
            g_mymac[i] = a[i];
         g_cfgmac = 1;
         for (i = 0; i < 6; i++)
            mac32_card.cur_addr[i] = g_mymac[i];     /* the address in use; perm_addr is the adapter's own, known later */
      }
   }
}

/* ---- DEVICE= arguments ---------------------------------------------------------------------------- */
static void parse_args(const char *p)
{
   if (!p)
      return;
   for (; *p; p++)
      if (*p == '/') {
         char c = (char)(p[1] & 0xDF);

         if (c == 'V')      g_opt_v = 1;
         else if (c == 'Q') g_opt_q = 1;
         else if (c == 'F') {
            if (p[2] >= '0' && p[2] <= '3')
               g_opt_f = (USHORT)(p[2] - '0');
         } else if (c == 'N' && (p[2] & 0xDF) == 'O' && (p[3] & 0xDF) == 'F' && (p[4] & 0xDF) == 'W')
            g_opt_f = 0;
      }
}

/* ---- firmware files (interface 1.2) ---------------------------------------------------------------- */
/* The template reads the files fw_name names, at INIT, and PROTMAN keeps them; mac32_init takes them with file_get (flat memory,
 * not contiguous: copied into the firmware blob blocks) and gives them back. Names are relative to the folder of IWLWIF32.OS2, so
 * IWLWIFI\x.ucode is \IBMCOM\MACS\IWLWIFI\x.ucode as ever. PROTOCOL.INI BOOTFW = 0 asks for no file. */
#define FW_DIR  "IWLWIFI\\"

static USHORT g_fw_probed, g_fw_off;

/* MAC32 draft 0.8: read-only probe of CSR_HW_REV (0x028) and CSR_HW_RF_ID (0x09C) at INIT so fw_name()
 * selects the exact firmware from silicon revision / CNVi RF module (AX101 HR1 vs AX201 HR2 vs JF vs GF,
 * QuZ vs Qu C0, 7265D vs 7265 B/C) without writing to the card. Unmaps before returning. */
static void m32_probe_hw_id(void)
{
   volatile ULONG *reg;
   ULONG rev, rfid;

   if (!g_bar0)
      return;
   reg = (volatile ULONG *)SVC->mmio_map(M, g_bar0, 4096UL);
   if (!reg)
      return;
   rev  = reg[0x028 / 4];                               /* CSR_HW_REV   (read-only identification) */
   rfid = reg[0x09C / 4];                               /* CSR_HW_RF_ID (read-only identification) */
   SVC->mmio_unmap(M, (void *)reg, 4096UL);
   hw_refine_cfg(rev, rfid);
}

static void fw_full(char *dst, unsigned len, const char *f)
{
   unsigned i = 0, j = 0;

   while (FW_DIR[i] && i + 1 < len) { dst[i] = FW_DIR[i]; i++; }
   while (f && f[j] && i + 1 < len) dst[i++] = f[j++];
   dst[i] = 0;
}

/* The files, in the order they are named: the firmware, its PNVM file if the card has one, and the older firmware that
 * is named only when the first one did not come (file i is read before name i + 1 is asked for). */
static int MAC32_CALL m32_fw_name(struct mac32 *m, unsigned i, char *name, unsigned len)
{
   const char *list[3];
   char        full[96];
   unsigned    n = 0;
   int         alt_at = -1;
   const char *p;

   (void)m;
   if (!g_fw_probed) {
      char v[8];

      g_fw_probed = 1;
      v[0] = 0;
      if (SVC->ini_get(M, "BOOTFW", v, sizeof(v)) >= 0 && v[0] == '0')
         g_fw_off = 1;
      else if (pci_find())
         g_fw_off = 1;                                  /* no adapter: no files; mac32_init says so */
      else
         m32_probe_hw_id();
   }
   if (g_fw_off)
      return -1;
   if ((p = hw_fw_name()) != NULL && p[0])      list[n++] = p;
   if ((p = hw_pnvm_name()) != NULL && p[0])    list[n++] = p;
   if ((p = hw_fw_alt_name()) != NULL && p[0]) { alt_at = (int)n; list[n++] = p; }
   if (i >= n)
      return -1;
   if ((int)i == alt_at) {
      fw_full(full, sizeof(full), list[0]);
      if (SVC->file_get(M, full, NULL) != NULL)
         return -1;                                     /* the first one came: no older one */
   }
   fw_full(name, len, list[i]);
   return 0;
}

/* One file into a blob (64 KB blocks) and back to PROTMAN. */
static int fw_take(BLOB *b, const char *f)
{
   char           full[96];
   uint32_t       n = 0, off = 0;
   const UCHAR   *d;

   fw_full(full, sizeof(full), f);
   d = (const UCHAR *)SVC->file_get(M, full, &n);
   if (!d || !n)
      return 0;
   blob_reset(b);
   while (off < n) {
      uint32_t c = n - off > 32768UL ? 32768UL : n - off;

      if (blob_write_flat(b, d + off, (USHORT)c)) {
         blob_reset(b);
         SVC->file_free(M, full);
         return 0;
      }
      off += c;
   }
   b->done = 1;
   SVC->file_free(M, full);
   return 1;
}

static void fw_boot_load(void)
{
   const char *p;

   if (!g_opt_f || g_fw_off || !MAC32_HAS(M, file_get) || g_fwblob.done)
      return;
   if ((p = hw_fw_name()) != NULL && p[0] && !fw_take(&g_fwblob, p)) {
      p = hw_fw_alt_name();
      if (p && p[0])
         fw_take(&g_fwblob, p);
   }
   if ((p = hw_pnvm_name()) != NULL && p[0])
      fw_take(&g_pnvmblob, p);
}

/* ---- INITCOMPLETE (template -> mac32_init) -------------------------------------------------------- */
int MAC32_CALL mac32_init(struct mac32 *m, const char *args)
{
   if (!g_stlk_ok) {
      KernAllocSpinLock(&g_stlk);
      g_stlk_ok = 1;
   }
   parse_args(args);
   load_ini();
   m->max_frame = 1514;
   m->media = MAC32_MEDIA_WIFI;
   m->caps = 0;

   if (mem_init()) {
      SVC->log(M, "IWLWIFI: could not be loaded: no memory for DMA buffers");
      return 1;
   }
   if (dma_nchunks() < dma_want())
      SVC->log(M, "IWLWIFI: only %u of %u DMA blocks of 64 KB were available", (unsigned)dma_nchunks(), (unsigned)dma_want());
   if (g_pci_bdf == 0xFFFF) {
      if (pci_find()) {
         SVC->log(M, "IWLWIFI: could not be loaded: no supported Intel wireless adapter found (%s)", hw_name());
         mem_free_all();                                /* unregister does not give dma_alloc memory back */
         return 1;
      }
      m32_probe_hw_id();
   }
   if (!g_bar0) {
      SVC->log(M, "IWLWIFI: could not be loaded: the adapter's registers are above 4 GB (BAR0)");
      mem_free_all();
      return 1;
   }
   if (hook_init()) {
      SVC->log(M, "IWLWIFI: could not be loaded: no defer (context hook)");
      mem_free_all();
      return 1;
   }
   fw_boot_load();
   if (g_opt_f >= 2 && !g_hw_ready && !g_hw_failed &&
       g_fwblob.done && (!hw_pnvm_name() || g_pnvmblob.done)) {
      nic_lock();
      g_boot_defer_irq = (USHORT)(g_opt_f == 2 ? 1 : 0);
      g_boot_up_rc = (USHORT)hw_up();
      g_boot_defer_irq = 0;
      nic_unlock();
   }
   if (!g_opt_q) {
      SVC->log(M, "IWLWIFI: %s, MAC32 build " DRV_VERSION ", IRQ %u", hw_name(), (unsigned)g_pci_irq);
      if (g_fwblob.done)
         SVC->log(M, "IWLWIFI: firmware %s loaded at boot%s", hw_fw_name(), g_hw_ready ? ", adapter up" : ", bring-up failed (see the status text)");
      else
         SVC->log(M, "IWLWIFI: no firmware read at boot: copy %s to \\DEV\\%s (STARTUP.CMD)", hw_fw_name(), m->name);
      if (!g_cfgmac && !g_hw_ready)
         SVC->log(M, "IWLWIFI: the adapter's address is known only after the firmware runs: set NETADDRESS in PROTOCOL.INI (IWLMAC.CMD)");
   }
   return 0;
}

/* ---- every other request packet (flat) ------------------------------------------------------------ */
unsigned MAC32_CALL mac32_strategy(struct mac32 *m, void *rp)
{
   RPH *h = (RPH *)rp;

   (void)m;
   h->Status = 0;
   switch (h->Cmd) {
   case CMD_OPEN:
      dd_dev_open(((RP_OPENCLOSE *)rp)->sfn);
      h->Status |= STDON;
      break;
   case CMD_CLOSE:
      dd_dev_close(((RP_OPENCLOSE *)rp)->sfn);
      h->Status |= STDON;
      m32_finish_req();
      break;
   case CMD_WRITE: {
      RP_RW *rw = (RP_RW *)rp;

      dd_dev_write(rw->sfn, rw->Xfer, rw->Count);
      h->Status |= STDON;
      break;
   }
   case CMD_READ: {
      RP_RW *rw = (RP_RW *)rp;

      rw->Count = dd_dev_read(rw->sfn, rw->Xfer, rw->Count);
      h->Status |= STDON;
      break;
   }
   case CMD_GENIOCTL:
      dd_genmac_ioctl((RP_GENIOCTL *)rp);
      h->Status |= STDON;
      m32_finish_req();
      break;
   case CMD_SHUTDOWN:
      dd_shutdown();
      h->Status |= STDON;
      break;
   default:
      h->Status |= STDON;
      break;
   }
   return h->Status;
}
