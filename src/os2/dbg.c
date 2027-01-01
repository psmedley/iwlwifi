/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * dbg.c - COM1 trace, helpers, firmware upload, debug commands, and \DEV\WRND32$ status text.
 */
#include "drv.h"
#include "mac32.h"
extern struct mac32 MAC32_CALL mac32_card;

extern ULONG  g_authmode, g_encstat;
USHORT sta_net_sec(USHORT i);

ULONG g_last_err;
char *g_last_err_txt = "";

/* ---- helpers (native 32-bit) -------------------------------------------------------- */
ULONG  u32_div(ULONG n, ULONG d)            { return d ? (n / d) : 0UL; }
void   put16(UCHAR *p, USHORT v)            { p[0] = (UCHAR)v; p[1] = (UCHAR)(v >> 8); }
void   put32(UCHAR *p, ULONG v)             { p[0] = (UCHAR)v; p[1] = (UCHAR)(v >> 8); p[2] = (UCHAR)(v >> 16); p[3] = (UCHAR)(v >> 24); }
USHORT get16(UCHAR *p)                      { return (USHORT)(p[0] | ((USHORT)p[1] << 8)); }
ULONG  get32(UCHAR *p)                      { return (ULONG)p[0] | ((ULONG)p[1] << 8) | ((ULONG)p[2] << 16) | ((ULONG)p[3] << 24); }

void fmemcpy(UCHAR *d, const UCHAR *s, USHORT n) { if (n) rt_movmem(d, s, n); }
void fmemset(UCHAR *d, UCHAR c, USHORT n)   { if (n) rt_setmem(d, c, n); }

int fmemeq(UCHAR *a, UCHAR *b, USHORT n)
{
   while (n--)
      if (*a++ != *b++)
         return 0;
   return 1;
}

/* ---- trace -------------------------------------------------------------------------- */
void tstr(const char *s)
{
   while (*s)
      tcom(*s++);
}

void th8(UCHAR b)
{
   static const char hx[] = "0123456789ABCDEF";

   tcom(hx[(b >> 4) & 0x0F]);
   tcom(hx[b & 0x0F]);
}

void th16(USHORT w) { th8((UCHAR)(w >> 8)); th8((UCHAR)w); }
void th32(ULONG v)  { th16((USHORT)(v >> 16)); th16((USHORT)v); }
void tnl(void)      { tcom(13); tcom(10); }

void dd_err(const char *what, ULONG v)
{
   g_last_err_txt = (char *)what;
   g_last_err = v;
   tstr("[" DRV_NAME ": ");
   tstr(what);
   tcom(' ');
   th32(v);
   tcom(']');
   tnl();
}

/* ---- upload / command stream -------------------------------------------------------- */
#define K_NONE  0
#define K_FW    1
#define K_PNVM  2
#define K_TEXT  3

static USHORT g_wr_sfn = 0xFFFF, g_wr_kind, g_wr_err;
static char   g_cmd[82];
static USHORT g_cmdn;
static USHORT g_rd_sfn = 0xFFFF, g_rd_done;
static ULONG  g_dbg_val, g_dbg_addr;
static USHORT g_dbg_n;

static ULONG hexval(const char *p)
{
   ULONG v = 0;

   while (*p == ' ') p++;
   for (;; p++) {
      char c = *p;
      USHORT d;

      if (c >= '0' && c <= '9') d = (USHORT)(c - '0');
      else if (c >= 'a' && c <= 'f') d = (USHORT)(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') d = (USHORT)(c - 'A' + 10);
      else break;
      v = (v << 4) | d;
   }
   return v;
}

static void run_cmd(void)
{
   char *c = g_cmd;

   while (*c == ' ') c++;
   if (c[0] == 'u' && c[1] == 'p') {
      if (!g_hw_ready) { g_hw_failed = 0; hw_up(); }
   } else if (c[0] == 's' && c[1] == 'c') {
      if (g_hw_ready) hw_scan();
   } else if (c[0] == 'j' && c[1] == 'o') {
      if (g_hw_ready) {
         char *q = c + 2;
         UCHAR n = 0;

         while (*q == ' ') q++;
         while (q[n] && n < 32) n++;
         sta_set_want((UCHAR *)q, n, 1);
         tstr("[join rc "); th16((USHORT)(sta_join(NULL, 1) & 0xFFFF)); tstr(" fail "); th16(g_jfail); tcom(']'); tnl();
      }
   } else if (c[0] == 'l' && c[1] == 'e') {
      if (g_hw_ready) sta_leave();
   } else if (c[0] == 'r' && c[1] == ' ') {
      if (bar_map() == 0) {
         ULONG a = hexval(c + 2);

         g_dbg_addr = a;
         g_dbg_val = mmio_rd(a);
         g_dbg_n++;
         tstr("[r "); th32(a); tcom('='); th32(g_dbg_val); tcom(']'); tnl();
      }
   }
}

void dd_dev_open(USHORT sfn)
{
   (void)sfn;
}

void dd_dev_close(USHORT sfn)
{
   if (sfn == g_rd_sfn)
      g_rd_sfn = 0xFFFF;
   if (sfn != g_wr_sfn)
      return;
   nic_lock();
   if (g_wr_kind == K_FW) {
      if (!g_hw_ready)
         g_fwblob.done = (USHORT)(g_wr_err ? 0 : 1);
      tstr("[fw ");
      th32(g_fwblob.len);
      tstr(g_wr_err ? " FAILED]" : " loaded]");
      tnl();
      if (!g_wr_err && !g_hw_ready && !g_hw_failed && (!hw_pnvm_name() || g_pnvmblob.done))
         hw_up();
   } else if (g_wr_kind == K_PNVM) {
      if (!g_hw_ready)
         g_pnvmblob.done = (USHORT)(g_wr_err ? 0 : 1);
      tstr("[pnvm ");
      th32(g_pnvmblob.len);
      tstr(g_wr_err ? " FAILED]" : " loaded]");
      tnl();
      if (!g_wr_err && !g_hw_ready && !g_hw_failed && g_fwblob.done)
         hw_up();
   } else if (g_wr_kind == K_TEXT && g_cmdn) {
      g_cmd[g_cmdn] = 0;
      run_cmd();
   }
   g_wr_sfn = 0xFFFF;
   g_wr_kind = K_NONE;
   g_cmdn = 0;
   nic_unlock();
}

void dd_dev_write(USHORT sfn, ULONG phys, USHORT n)
{
   UCHAR *va;
   USHORT i;

   if (!n)
      return;
   nic_lock();
   if (g_hw_ready)
      boot_attach_irq();
   if (sfn != g_wr_sfn) {
      UCHAR  head[32];
      USHORT k = (n < sizeof(head)) ? n : (USHORT)sizeof(head);

      g_wr_sfn = sfn;
      g_wr_err = 0;
      g_cmdn = 0;
      rt_setmem(head, 0, sizeof(head));
      va = (UCHAR *)phys_ioremap(phys, k);
      if (va) {
         rt_movmem(head, va, k);
         phys_iounmap(va);
      }
      g_wr_kind = hw_fw_is_mine(head, k) ? K_FW : (hw_pnvm_is_mine(head, k) ? K_PNVM : K_TEXT);
      if (g_wr_kind == K_FW || g_wr_kind == K_PNVM) {
         if (g_hw_ready) {
            tstr("[upload ignored: the adapter is running]");
            g_wr_err = 1;
         } else
            blob_reset(g_wr_kind == K_FW ? &g_fwblob : &g_pnvmblob);
      }
   }
   if (g_wr_kind == K_FW) {
      if (!g_wr_err && blob_write(&g_fwblob, phys, n))
         g_wr_err = 1;
   } else if (g_wr_kind == K_PNVM) {
      if (!g_wr_err && blob_write(&g_pnvmblob, phys, n))
         g_wr_err = 1;
   } else {
      va = (UCHAR *)phys_ioremap(phys, n);
      if (va) {
         for (i = 0; i < n; i++) {
            char c = (char)va[i];

            if (c == '\r' || c == '\n') {
               if (g_cmdn) {
                  g_cmd[g_cmdn] = 0;
                  run_cmd();
                  g_cmdn = 0;
               }
            } else if (g_cmdn < sizeof(g_cmd) - 1)
               g_cmd[g_cmdn++] = c;
         }
         phys_iounmap(va);
      }
   }
   nic_unlock();
}

/* ---- status text (16 KB in flat DATA32) --------------------------------------------- */
static char   g_txt[16384];
static USHORT g_tn;

static void ps(const char *s) { while (*s && g_tn < sizeof(g_txt) - 1) g_txt[g_tn++] = *s++; }
static void pfs(char *s, USHORT max) { while (max-- && *s && g_tn < sizeof(g_txt) - 1) g_txt[g_tn++] = *s++; }
static void ph(ULONG v, USHORT digits)
{
   static const char hx[] = "0123456789ABCDEF";
   USHORT i;

   for (i = digits; i > 0; i--) {
      USHORT d = (USHORT)((v >> ((i - 1) * 4)) & 0x0FUL);

      if (g_tn < sizeof(g_txt) - 1) g_txt[g_tn++] = hx[d];
   }
}
static void nl(void) { ps("\r\n"); }

extern USHORT g_hook_runs, g_lat_max, g_lat_n, g_busy_max;
extern ULONG  g_lat_sum, g_busy_tot;
extern ULONG  g_oidlog[], g_oidlog_st[];
extern UCHAR  g_oidlog_set[];
extern USHORT g_oidlog_n, g_ioctl_n, g_bad_n, g_bad_cf;

static void build_status(void)
{
   USHORT i;

   g_tn = 0;
   ps("DRIVER=" DRV_NAME " " DRV_VERSION " " DRV_BUILD " built " __DATE__ " " __TIME__); nl();
   ps("MAC32 pure 32-bit, MAC32 interface "); ph(mac32_card.version, 4);
   ps(" DMACHUNKS="); ph(dma_nchunks(), 2); nl();
   ps("ADAPTER="); ps(hw_name()); nl();
   ps("PCI="); ph(g_pci_bdf, 4); ps(" ID="); ph(g_pci_ven, 4); ps(":"); ph(g_pci_dev, 4);
   ps(" SUB="); ph(g_pci_subven, 4); ps(":"); ph(g_pci_subdev, 4);
   ps(" REV="); ph(g_pci_rev, 2); ps(" IRQ="); ph(g_pci_irq, 2); ps(" BAR0="); ph(g_bar0, 8); nl();
   ps("FWFILE="); ps(hw_fw_name()); ps(" LEN="); ph(g_fwblob.len, 8); ps(g_fwblob.done ? " loaded" : " missing"); nl();
   if (hw_pnvm_name() || g_pnvmblob.len) {
      ps("PNVMFILE="); ps(hw_pnvm_name() ? hw_pnvm_name() : "(none)");
      ps(" LEN="); ph(g_pnvmblob.len, 8); ps(g_pnvmblob.done ? " loaded" : " missing"); nl();
   }
   ps("BOOTFW="); ph(g_opt_f, 1);
   ps(" fw="); ph(g_boot_fw_open_rc, 4); ps("/"); ph(g_boot_fw_err, 4); ps("/"); ph(g_fwblob.len, 8);
   if (hw_pnvm_name() || g_pnvmblob.len) {
      ps(" pnvm="); ph(g_boot_pnvm_open_rc, 4); ps("/"); ph(g_boot_pnvm_err, 4); ps("/"); ph(g_pnvmblob.len, 8);
   }
   ps(" up="); ph(g_boot_up_rc, 4); ps(" irqpend="); ph(g_irq_deferred, 1); nl();
   ps("STATE="); ph(g_hw_state, 4); ps(g_hw_ready ? " READY" : (g_hw_failed ? " FAILED" : " DOWN")); nl();
   ps("MAC=");
   for (i = 0; i < 6; i++) { ph(g_mymac[i], 2); if (i < 5) ps(":"); }
   ps(g_cfgmac ? " (PROTOCOL.INI NETADDRESS)"
               : (g_boot_mac_set ? " (firmware at boot)" : " (firmware; set NETADDRESS in PROTOCOL.INI)"));
   ps(" HWMAC=");
   for (i = 0; i < 6; i++) { ph(g_hw_mac[i], 2); if (i < 5) ps(":"); }
   nl();
   ps("NETS="); ph(g_nnet, 4); ps(" IRQS="); ph(g_irq_count, 4); ps(" SPUR="); ph(g_irq_spurious, 4);
   ps(" HOOK="); ph(g_hook_runs, 4); ps(" IRQHOOKED="); ph(g_irq_hooked, 1); ps(" TIMERPOLL="); ph(g_tmr_hooked, 1); ps("/"); ph(g_tmr_ticks, 4); ps("/"); ph(g_tmr_found, 4); ps("/"); ph(g_poll_chain, 4); ps(" armfail="); ph(g_hook_armfail, 4); ps(" PIN="); ph(g_pci_pin, 1); ps(" BARWIN="); ph(g_nbarsel, 2); nl();
   ps("IOCTLS="); ph(g_ioctl_n, 4); ps(" OTHER="); ph(g_bad_n, 4); ps(" LASTOTHER(cat/func)="); ph(g_bad_cf, 4);
   ps(" LANNUM="); ph(g_lannum, 2); nl();
   {
      USHORT n = g_oidlog_n, first = (n > 16) ? (USHORT)(n - 16) : 0, k;

      for (k = first; k < n; k++) {
         ps(g_oidlog_set[k % 16] ? "SET " : "GET "); ph(g_oidlog[k % 16], 8);
         ps(" -> "); ph(g_oidlog_st[k % 16], 8); nl();
      }
   }
   ps("LASTERR="); ps(g_last_err_txt); ps(" "); ph(g_last_err, 8); nl();
   ps("DBG=");  ph(g_dbg_n, 4); ps(" ADDR="); ph(g_dbg_addr, 8); ps(" VAL="); ph(g_dbg_val, 8); nl();
   ps("LINK="); ps(g_joined ? "JOINED " : "none "); ph(g_jch, 2); ps(" AID="); ph(g_jaid, 4);
   ps(" JFAIL="); ph(g_jfail, 2); ps(g_open_net ? " OPEN" : " RSN"); ps(g_ptk_on ? " PTK" : " nokey");
   ps(g_authorized ? " AUTHORIZED" : ""); ps(g_jht ? (g_j80 ? " VHT80" : (g_j40 ? " HT40" : " HT20")) : " legacy"); ps(" NSS="); ph(g_jnss, 1); ps(" SCO="); ph(g_jsco, 1);
   { USHORT q; ps(" BSSID="); for (q = 0; q < 6; q++) ph(g_jbssid[q], 2); ps(" rssi(256-dBm)="); ph((ULONG)(UCHAR)sta_rssi(), 2); }
   nl();
   ps("SEC authmode="); ph(g_authmode, 8); ps(" encstat="); ph(g_encstat, 8); ps(" (a join needs 7/6 = WPA2-PSK CCMP, or 0 or 2 / 1 = open)"); nl();
   {
      extern ULONG g_seclog[12]; extern USHORT g_seclog_n;
      USHORT k, m = g_seclog_n > 12 ? 12 : g_seclog_n;

      ps("SECLOG (18 = auth mode, 05 = encryption, oldest first) n="); ph(g_seclog_n, 4);
      for (k = 0; k < m; k++) { ps(" "); ph(g_seclog[(g_seclog_n > 12 ? g_seclog_n + k : k) % 12], 8); }
      nl();
   }
   {
      extern USHORT g_lost_reason; extern UCHAR g_lost_fc;
      extern ULONG g_lost_ms, g_join_ms;

      ps("LOST last deauth(C0)/disassoc(A0) from the AP: frame="); ph(g_lost_fc, 2); ps(" reason="); ph(g_lost_reason, 4);
      ps(" ms_after_join="); ph(g_lost_ms - g_join_ms, 8); nl();
   }
   {
      extern ULONG g_dlog_ms[8], g_join_ms;
      extern UCHAR g_dlog_fc[8];
      extern USHORT g_dlog_rs[8], g_dlog_n;
      USHORT k, m = g_dlog_n > 8 ? 8 : g_dlog_n;

      ps("DEAUTHLOG n="); ph(g_dlog_n, 4); ps(" fc/reason/ms (oldest first), now="); ph(dd_ms(), 8); ps(" lastjoin="); ph(g_join_ms, 8); ps(":");
      for (k = 0; k < m; k++) {
         USHORT j = (USHORT)((g_dlog_n > 8 ? g_dlog_n + k : k) & 7);

         ps(" "); ph(g_dlog_fc[j], 2); ps("/"); ph(g_dlog_rs[j], 2); ps("/"); ph(g_dlog_ms[j], 8);
      }
      nl();
   }
   ps("WIDTH maxwidth="); ph(g_maxw, 1);
   if (g_jnet) {
      ps(" ap: vhtcaps="); ph(g_jnet->vht, 1); ps(" vht80="); ph(g_jnet->vhtw, 1); ps(" centre="); ph(g_jnet->vcf0, 2);
      ps(" ht40="); ph(g_jnet->ht40, 1); ph(g_jnet->htw, 1); ps(" sco="); ph(g_jnet->sco, 1);
      ps(" nvm80="); ph(hw_chan_vht80(g_jnet->ch), 1); ps(" nvm40="); ph(hw_chan_ht40(g_jnet->ch), 1);
   }
   nl();
   {
      extern ULONG g_jt[10];
      extern USHORT g_jt_ret[10];

      ps("JOINT(ms at the end of each authentication wait, hw_wait result): ");
      for (i = 0; i < 10; i++) { ph(g_jt[i], 4); ps("/"); ph(g_jt_ret[i], 4); ps(" "); }
      nl();
   }
   ps("DATA rx="); ph(g_rx_data, 4); ps(" ndis="); ph(g_rx_ndis, 4); ps(" eapol="); ph(g_rx_eapol, 4);
   ps(" nobuf="); ph(g_rx_nobuf, 4); ps(" drop="); for (i = 0; i < 8; i++) { ph(g_rx_drop[i], 4); ps(i < 7 ? "," : ""); }
   ps(" swdec="); ph(g_rx_swdec, 4); ps("/"); ph(g_rx_swdecfail, 4);
   ps(" 8023 rx="); ph(g_rx_8023, 4); ps(" 8023 tx="); ph(g_tx_8023, 4); ps(" tx="); ph(g_tx_data, 4); ps(" txbusy="); ph(g_tx_busy, 4); ps(" EAPOLQ="); ph(sta_eapol_count(), 2); nl();
   {
      extern UCHAR g_msi, g_msi_irq;
      extern USHORT g_msi_stage, g_rm_stage;
      extern long g_msi_rc, g_rm_rc, g_rm_irq_rc;

      ps("MSI="); ph(g_msi, 1); ps(" vec="); ph(g_msi_irq, 2); ps(" stage="); ph(g_msi_stage, 3); ps(" rc="); ph((ULONG)g_msi_rc, 8);
      ps(" RM stage="); ph(g_rm_stage, 3); ps(" rc="); ph((ULONG)g_rm_rc, 8); ps("/"); ph((ULONG)g_rm_irq_rc, 8); nl();
   }
   {
      struct mac32_stats *st = &mac32_card.stats;

      {
         extern ULONG g_pf_ms0, g_pf_ndlv, g_pf_nfr, m32_pf_mcycles(USHORT which);
         ULONG ems = dd_ms() - g_pf_ms0;

         ps("PROF Mcycles: elapsed="); ph(m32_pf_mcycles(4), 8); ps(" (="); ph(ems, 8); ps("ms) hook="); ph(m32_pf_mcycles(0), 8);
         ps(" rx_get+put calls="); ph(m32_pf_mcycles(1), 8); ps(" rx_deliver="); ph(m32_pf_mcycles(2), 8);
         ps(" transmit="); ph(m32_pf_mcycles(3), 8); ps(" deliveries="); ph(g_pf_ndlv, 8); ps(" frames="); ph(g_pf_nfr, 8); nl();
      }
      { extern USHORT g_txwait_slow; ps("MAC32 txwait-slow="); ph(g_txwait_slow, 4); nl(); }
      ps("MAC32 rx="); ph((ULONG)st->rx_frames, 8); ps(" rxbytes="); ph((ULONG)st->rx_bytes, 8);
      ps(" nobuf="); ph((ULONG)st->rx_nobuf, 4); ps(" tx="); ph((ULONG)st->tx_frames, 8);
      ps(" txbytes="); ph((ULONG)st->tx_bytes, 8); ps(" txerr="); ph((ULONG)st->tx_err, 4); nl();
   }
   ps("MGMTRX(from the AP, subtype 0-15; 1 assoc resp, 11 auth, 12 deauth, 10 disassoc, 13 action)=");
   for (i = 0; i < 16; i++) { ph(g_rx_mgmt[i], 2); ps(i < 15 ? "," : ""); }
   nl();
   ps("JOINRX all="); ph(g_jcap_all, 4); ps(" beacons="); ph(g_jcap_bcn, 4); ps(" other="); ph(g_jcap_n, 4); ps(" ackstous="); ph(g_jcap_ctl, 4); ps(" tous="); ph(g_jcap_tous, 4); ps(" prsp24="); ph(g_prsp24, 4); ps(" prsp5="); ph(g_prsp5, 4); ps(" PROBETEST="); ph(g_probetest, 1); ps(" prspjoin="); ph(g_pjoin, 4); ps(" offchan="); ph(g_joff, 4); ps(" unicastothers="); ph(g_juni, 4);
   ps(" (fc0 fc1 chan rssi len a1 a2, oldest first):");
   for (i = 0; i < 8 && i < (int)g_jcap_n; i++) {
      UCHAR *c = (UCHAR *)g_jcap[(g_jcap_n > 8 ? g_jcap_n + i : i) & 7];
      int k;

      ps(" "); ph(c[0], 2); ph(c[1], 2); ps("/"); ph(c[2], 2); ps("/"); ph(c[3], 2); ps("/"); ph(c[4] | (c[5] << 8), 4); ps("/");
      for (k = 0; k < 6; k++) ph(c[6 + k], 2);
      ps(">");
      for (k = 0; k < 6; k++) ph(c[12 + k], 2);
   }
   nl();
   ps("BA(rx aggregation) sessions="); ph(g_ba_started, 4); ps(" refused="); ph(g_ba_refused, 4); ps(" ended="); ph(g_ba_stopped, 4);
   ps(" direct="); ph(g_ba_direct, 4); ps(" reordered="); ph(g_ba_rel, 4); ps(" old="); ph(g_ba_old, 4);
   ps(" dup="); ph(g_ba_dup, 4); ps(" timeouts="); ph(g_ba_to, 4); ps(" maxheld="); ph(g_ba_max, 2);
   ps(" refusedwhy(nobuf,hw)="); ph(g_ba_why_nobuf, 2); ps(","); ph(g_ba_why_hw, 2); nl();
   ps("TXBA(tx aggregation) qosframes="); ph(g_tx_qos, 4); ps(" addba="); ph(g_atx_req, 4); { extern USHORT g_atx_txfail; ps(" (no slot: "); ph(g_atx_txfail, 4); ps(")"); } ps(" accepted="); ph(g_atx_ok, 4);
   ps(" refused="); ph(g_atx_refused, 4); ps(" timeouts="); ph(g_atx_timeout, 4); ps(" delba="); ph(g_atx_delba, 4); nl();
   { extern UCHAR g_addba_dump[33], g_actlog[8][4], g_addbawin; extern USHORT g_actlog_n; USHORT an = g_actlog_n > 8 ? 8 : g_actlog_n, ak; ps("ADDBAREQ "); for (i = 0; i < 33; i++) ph(g_addba_dump[i], 2); ps(" win="); ph(g_addbawin, 2); nl(); ps("ACTRX n="); ph(g_actlog_n, 4); ps(" cat/act/b0/len (oldest first):"); for (ak = 0; ak < an; ak++) { USHORT q = (USHORT)((g_actlog_n > 8 ? g_actlog_n + ak : ak) & 7); ps(" "); ph(g_actlog[q][0], 2); ph(g_actlog[q][1], 2); ps("/"); ph(g_actlog[q][2], 2); ps("/"); ph(g_actlog[q][3], 2); } nl(); }
   ps("LAT irq2hook max="); ph(g_lat_max, 4); ps("ms n="); ph(g_lat_n, 4);
   ps(" avg="); ph(g_lat_n ? u32_div(g_lat_sum, g_lat_n) : 0, 4); ps("ms service busy total="); ph(g_busy_tot, 8);
   ps("ms worst-second="); ph(g_busy_max, 4); ps("ms hooks="); ph(g_hook_runs, 4); ps(" irqs="); ph(g_irq_count, 4); nl();
   hw_status(ps, ph, nl);
   for (i = 0; i < g_nnet; i++) {
      ps("NET="); ph(g_net[i].ch, 2); ps(" ");
      ph((ULONG)(UCHAR)g_net[i].rssi, 2); ps(g_net[i].htc ? " HT " : " -- ");
      pfs(g_net[i].ssid, g_net[i].len);
      ps(" sec="); ph(sta_net_sec(i), 1); ps(" ielen="); ph(g_net[i].ielen, 3);
      { USHORT q; ps(" bssid="); for (q = 0; q < 6; q++) ph(g_net[i].bssid[q], 2); }
      nl();
   }
}

USHORT dd_dev_read(USHORT sfn, ULONG phys, USHORT n)
{
   UCHAR *va;
   USHORT k;

   if (sfn == g_rd_sfn && g_rd_done)
      return 0;
   g_rd_sfn  = sfn;
   g_rd_done = 1;
   nic_lock();
   if (g_hw_ready)
      boot_attach_irq();
   build_status();
   k = (g_tn < n) ? g_tn : n;
   va = (UCHAR *)phys_ioremap(phys, k ? k : 1);
   if (va) {
      if (k)
         rt_movmem(va, g_txt, k);
      phys_iounmap(va);
   } else {
      k = 0;
   }
   nic_unlock();
   return k;
}
