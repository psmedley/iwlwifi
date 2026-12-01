/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * stage1_stubs.c - Minimal Stage 1 stubs for wlan/ and iwl/ hardware bring-up.
 *
 * Keeps Stage 1 focused on verifying the mixed 16/32-bit LX PHYSDEVICE infrastructure on
 * real OS/2 / ArcaOS hardware (Ring-3->Ring-0 INIT bounce, KernVMLock, KernVMAlloc DMA,
 * real PCI matching via iwl/iwl_cfg.c, PROTOCOL.INI parsing, PROTMAN$ registration & bind,
 * flat BAR0 MMIO read, GenMAC IOCTL KernCopyIn/Out, and \DEV\WRND32$ status output).
 *
 * Replaced by wlan/sta.c and the iwl back-end sources in Stages 2-3.
 */
#include "drv.h"

/* ---- wlan/sta.c globals ------------------------------------------------------------- */
net_t  g_net[NET_MAX];
USHORT g_nnet;
USHORT g_joined, g_authorized, g_ptk_on, g_open_net;
UCHAR  g_jbssid[6], g_jssid[32], g_jslen, g_jch;
USHORT g_jfail;
UCHAR  g_jreq[200], g_jres[160];
USHORT g_jreqlen, g_jreslen, g_jcaps, g_jaid, g_jbcn, g_jdtim;
UCHAR  g_jht, g_j80, g_jcf0, g_jvrx[2], g_jvsgi80, g_jvexp;
UCHAR  g_j40, g_jsco, g_jnss;
UCHAR  g_jht_mcs[2], g_jrates[12];
USHORT g_jnrates;
UCHAR  g_forcech;
UCHAR  g_maxnss = 2;
UCHAR  g_maxw = 2;
USHORT g_link_lost;
net_t *g_jnet;

UCHAR  g_powersave;
USHORT g_cfg_mqbufs = 256;
UCHAR  g_ax_gtk = 2;
UCHAR  g_ax_ba = 1;
UCHAR  g_ax_qos = 1;
UCHAR  g_ax_tlc = 1;
UCHAR  g_rateadapt = 1;
UCHAR  g_aggtx = 1;
UCHAR  g_ampdu = 1;

/* ---- iwl hardware state globals ----------------------------------------------------- */
USHORT g_hw_ready, g_hw_failed, g_hw_state;
UCHAR  g_hw_mac[6];
UCHAR  g_hw_nss = 2;

static ULONG g_stage1_hwrev;

/* ---- wlan stubs --------------------------------------------------------------------- */
void   sta_age(void) {}
void   sta_set_want(UCHAR *ssid, UCHAR len, USHORT open) { (void)ssid; (void)len; (void)open; }
int    sta_join(UCHAR *want_bssid, USHORT any) { (void)want_bssid; (void)any; return -1; }
void   sta_leave(void) {}
void   sta_poll(void) {}
short  sta_rssi(void) { return -99; }
int    sta_key_add(UCHAR *key, USHORT klen, USHORT pairwise, UCHAR idx) { (void)key; (void)klen; (void)pairwise; (void)idx; return -1; }
int    sta_key_remove(USHORT pairwise, UCHAR idx) { (void)pairwise; (void)idx; return 0; }
int    sta_tx(UCHAR *eth, USHORT len) { (void)eth; (void)len; return -1; }
int    sta_eapol_tx(UCHAR *eth, USHORT len) { (void)eth; (void)len; return -1; }
USHORT sta_eapol_count(void) { return 0; }
USHORT sta_eapol_get(UCHAR *dst, USHORT max) { (void)dst; (void)max; return 0; }
USHORT sta_net_sec(USHORT i) { (void)i; return 0; }

/* ---- hw stubs (Stage 1 smoke test of flat BAR0 MMIO + KEE context hook) ------------- */
int hw_up(void)
{
   g_hw_state = 3;
   pci_enable();
   if (bar_map() != 0) {
      dd_err("stage1 bar_map failed", g_bar0);
      g_hw_failed = 1;
      return -1;
   }
   g_hw_state = 4;
   g_stage1_hwrev = mmio_rd(0x28UL);            /* CSR_HW_REV */
   tstr("[stage1 BAR0 mapped, CSR_HW_REV="); th32(g_stage1_hwrev); tcom(']'); tnl();
   if (hook_init() != 0)
      dd_err("stage1 hook_init failed", 0);
   g_hw_failed = 1;                             /* full firmware bring-up is Stage 2/3 */
   return -1;
}

void   hw_down(void) {}
void   hw_service(void) {}
USHORT hw_irq(void) { return 0; }
void   hw_hook(void) {}
int    hw_scan(void) { return -1; }

void hw_status(void (*ps)(const char *), void (*ph)(ULONG v, USHORT digits), void (*nl)(void))
{
   ps("STAGE1=mixed 16/32 skeleton active (echo r 28 > \\DEV\\WRND32$ tests flat MMIO)"); nl();
   if (g_stage1_hwrev) {
      ps("STAGE1_HWREV="); ph(g_stage1_hwrev, 8); nl();
   }
}
