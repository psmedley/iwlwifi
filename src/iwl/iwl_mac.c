/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * iwl_mac.c - what a station join needs from the firmware (MAC context, binding, station entry, session
 * protection, rate table, smart FIFO, power, quotas), keys, and the data path (transmit commands, received
 * MPDUs, transmit responses).
 *
 * Port of OpenBSD if_iwm.c (ISC): iwm_auth, iwm_run, iwm_run_stop, iwm_deauth, iwm_mac_ctxt_cmd*, iwm_ack_rates,
 * iwm_binding_cmd, iwm_add_sta_cmd, iwm_rm_sta_cmd, iwm_protect_session, iwm_set_rate_table, iwm_setrates,
 * iwm_power_build_cmd, iwm_allow_mcast, iwm_tx, iwm_tx_fill_cmd, iwm_rx_mpdu, iwm_get_signal_strength,
 * iwm_rx_tx_cmd. Group keys are installed in the firmware as Linux mvm does (iwl_mvm_send_sta_key) because this
 * driver has no software CCMP; received frames are decrypted by the firmware (RX_MPDU status MIC_OK), and the
 * transmit side builds the CCMP header and hands the key in the transmit command, as iwm and Linux do.
 *
 * Phase 1 limits (see docs/ARCHITECTURE.md): 20 MHz only, no A-MPDU (block-ack requests are refused by the
 * station), no rate scaling beyond the firmware's retry chain through the rate table, no power save.
 */
#include "iwl.h"

USHORT g_tx_ok, g_tx_fail, g_rx_mpdu, g_rx_crc, g_rx_decfail, g_rx_nophy, g_rx_phybig;
USHORT g_tx_last_st, g_tx_last_fail, g_tx_st_hist[4];
ULONG  g_tx_last_rate;

static int two_streams(void);

UCHAR g_phy_on;                                 /* AX200: the PHY context exists (removed again when the link ends, as iwx does) */
static USHORT g_mac_on, g_bind_on, g_sta_on, g_te_on, g_assoc_on;
static ULONG  g_te_uid;
ULONG g_telog[8][3], g_telog_n, g_te_add_ms;       /* time event notifications: ms since the add, action, status */
static UCHAR  g_ptk[16];
static ULONG  g_pn_lo;                          /* CCMP packet number (low 32 bits; the high 16 stay 0)    */
UCHAR g_mgmt24, g_promisc, g_phyre, g_rxch, g_teoff;
ULONG  g_mgmt_rate;                      /* rate_n_flags of management frames (lowest basic rate)   */
static UCHAR  g_basic_cck, g_basic_ofdm;        /* basic-rate bitmaps: CCK 1,2,5.5,11; OFDM 6..54           */
static UCHAR  g_ap_rates_cck, g_ap_rates_ofdm;  /* every rate the AP supports                               */
static UCHAR  g_ap_ht_sgi20, g_ap_ht_sgi40;
static UCHAR  g_ap_ht_ldpc, g_ap_ht_stbc, g_ap_vht_ldpc, g_ap_vht_stbc;
static rx_phy_info_t g_phy;
static USHORT g_phy_ok;

/* legacy rates: 802.11 units (500 kb/s), firmware PLCP code. Index 0-3 CCK, 4-11 OFDM (iwm_rates order) */
static const UCHAR g_rate_val[12]  = { 2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108 };
static const UCHAR g_rate_plcp[12] = { 10, 20, 55, 110, 13, 15, 5, 7, 9, 11, 1, 3 };

static int rate_idx(UCHAR v)
{
   int i;

   v &= 0x7F;
   for (i = 0; i < 12; i++)
      if (g_rate_val[i] == v)
         return i;
   return -1;
}

/* First valid single TX antenna mask (Antenna A if valid, else Antenna B for 1x1 cards wired to B). */
static ULONG first_tx_ant_msk(void)
{
   UCHAR a = iwl_valid_tx_ant();

   return (a & 1) ? RATE_MCS_ANT_A_MSK : ((a & 2) ? RATE_MCS_ANT_B_MSK : RATE_MCS_ANT_A_MSK);
}

static ULONG rate_code(int i)
{
   ULONG ant = first_tx_ant_msk();

   if (g_cmdver[CV_TXN] >= 7)                      /* rate_n_flags version 2: modulation type in bits 8-10 (CCK 0, legacy OFDM 1), rate index in bits 0-2 */
      return ant | (i < 4 ? (ULONG)i : (0x100UL | (ULONG)(i - 4)));
   return (ULONG)g_rate_plcp[i] | ant | (i < 4 ? RATE_MCS_CCK_MSK : 0UL);
}

void iwl_mac_reset(void)
{
   g_mac_on = g_bind_on = g_sta_on = g_te_on = g_assoc_on = 0;
}

/* The AP's rates from a block of elements (beacon or association response) */
static void scan_rates(UCHAR FAR *ie, USHORT len, UCHAR hi)
{
   USHORT pos = 0, i;
   int    k;

   g_basic_cck = g_basic_ofdm = g_ap_rates_cck = g_ap_rates_ofdm = 0;
   g_ap_ht_sgi20 = g_ap_ht_sgi40 = g_ap_ht_ldpc = g_ap_ht_stbc = 0;
   g_ap_vht_ldpc = g_ap_vht_stbc = 0;
   while ((USHORT)(pos + 2) <= len) {
      UCHAR id = ie[pos], l = ie[pos + 1];

      if ((USHORT)(pos + 2 + l) > len)
         break;
      if (id == 1 || id == 50)
         for (i = 0; i < l; i++) {
            k = rate_idx(ie[pos + 2 + i]);
            if (k < 0 || (hi && k < 4))
               continue;
            if (k < 4) {
               g_ap_rates_cck |= (UCHAR)(1 << k);
               if (ie[pos + 2 + i] & 0x80) g_basic_cck |= (UCHAR)(1 << k);
            } else {
               g_ap_rates_ofdm |= (UCHAR)(1 << (k - 4));
               if (ie[pos + 2 + i] & 0x80) g_basic_ofdm |= (UCHAR)(1 << (k - 4));
            }
         }
      if (id == 45 && l >= 26)
      {
         USHORT htc = get16(ie + pos + 2);

         g_ap_ht_ldpc  = (UCHAR)((htc & 0x0001) != 0);
         g_ap_ht_sgi20 = (UCHAR)((htc & 0x0020) != 0);
         g_ap_ht_sgi40 = (UCHAR)((htc & 0x0040) != 0);
         g_ap_ht_stbc  = (UCHAR)((htc & 0x0300) != 0);
      }
      if (id == 191 && l >= 12) {
         ULONG vhtc = get32(ie + pos + 2);

         g_ap_vht_ldpc = (UCHAR)((vhtc & 0x00000010UL) != 0);
         g_ap_vht_stbc = (UCHAR)((vhtc & 0x00000700UL) != 0);
      }
      pos = (USHORT)(pos + 2 + l);
   }
   /* the lowest basic rate sends management frames */
   if (!hi && g_basic_cck) {
      for (k = 0; k < 4 && !(g_basic_cck & (1 << k)); k++) ;
      g_mgmt_rate = rate_code((g_mgmt24 & 1) ? 4 : k);      /* MGMT24 = 1: OFDM 6M instead of CCK (diagnostic)              */
   } else {
      for (k = 0; k < 8 && !(g_basic_ofdm & (1 << k)); k++) ;
      g_mgmt_rate = rate_code(k < 8 ? 4 + k : 4);
   }
   if (!hi && (g_mgmt24 & 2))
      g_mgmt_rate = (g_mgmt_rate & ~RATE_MCS_ANT_A_MSK) | RATE_MCS_ANT_B_MSK;   /* MGMT24 = 2: antenna B */
}

/* iwm_ack_rates: the basic rates plus the mandatory rates below the lowest basic one */
static void ack_rates(UCHAR hi, ULONG *cck, ULONG *ofdm)
{
   int lc = -1, lo = -1, i;
   UCHAR c = 0, o = 0;

   if (!hi)
      for (i = 0; i < 4; i++)
         if (g_basic_cck & (1 << i)) { c |= (UCHAR)(1 << i); if (lc < 0) lc = i; }
   for (i = 0; i < 8; i++)
      if (g_basic_ofdm & (1 << i)) { o |= (UCHAR)(1 << i); if (lo < 0) lo = i + 4; }
   if (8 < lo) o |= 0x10;                          /* 24M (index 8)                                         */
   if (6 < lo) o |= 0x04;                          /* 12M (index 6)                                         */
   o |= 0x01;                                      /* 6M                                                    */
   if (3 < lc) c |= 0x08;
   if (2 < lc) c |= 0x04;
   if (1 < lc) c |= 0x02;
   c |= 0x01;
   *cck = c;
   *ofdm = o;
}

/* ---- MAC context ------------------------------------------------------------------------------------------ */
static int mac_ctxt(ULONG action, USHORT assoc)
{
   static mac_ctx_cmd_t c;
   static const UCHAR ecwmin[4] = { 4, 4, 3, 2 }, ecwmax[4] = { 10, 10, 4, 3 }, aifsn[4] = { 3, 7, 2, 2 };
   static const USHORT txop[4] = { 0, 0, 94, 47 };   /* 802.11 default EDCA (BE, BK, VI, VO), 32 us units */
   static const UCHAR fifo[4] = { TX_FIFO_BE, TX_FIFO_BK, TX_FIFO_VI, TX_FIFO_VO };
   net_t *n = g_jnet;
   UCHAR hi = (UCHAR)(g_jch > 14);
   USHORT i, cap;

   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   c.id_and_color = ID_AND_COLOR(0, 0);
   c.action = action;
   c.mac_type = FW_MAC_TYPE_BSS_STA;
   c.tsf_id = TSF_ID_A;
   fmemcpy((UCHAR FAR *)c.node_addr, (UCHAR FAR *)g_mymac, 6);
   fmemcpy((UCHAR FAR *)c.bssid_addr, (UCHAR FAR *)g_jbssid, 6);
   ack_rates(hi, &c.cck_rates, &c.ofdm_rates);
   cap = n ? get16((UCHAR FAR *)n->ie + 10) : 0;
   c.cck_short_preamble = (cap & 0x0020) ? MAC_FLG_SHORT_PREAMBLE : 0UL;
   c.short_slot = (hi || (cap & 0x0400)) ? MAC_FLG_SHORT_SLOT : 0UL;
   for (i = 0; i < 4; i++) {
      ac_qos_t *a = &c.ac[fifo[i]];

      a->cw_min = (USHORT)((1 << ecwmin[i]) - 1);
      a->cw_max = (USHORT)((1 << ecwmax[i]) - 1);
      a->aifsn = aifsn[i];
      a->fifos_mask = (UCHAR)(1 << fifo[i]);
      a->edca_txop = (USHORT)(txop[i] << 5);
   }
   if (n && n->wmm)
      c.qos_flags |= MAC_QOS_FLG_UPDATE_EDCA;
   if (g_jht)
      c.qos_flags |= MAC_QOS_FLG_TGN;
   c.filter_flags = MAC_FILTER_ACCEPT_GRP;
   if (g_promisc)
      c.filter_flags |= 0x03UL;                     /* PROMISC=1 diagnostic: IN_PROMISC | IN_CONTROL_AND_MGMT */
   {
      ULONG dp = g_jdtim ? (ULONG)g_jdtim : 1UL, bi = g_jbcn ? (ULONG)g_jbcn : 100UL;   /* the intervals are needed before association too (firmware 77 divides by them for session protection) */
      ULONG di0 = (ULONG)rt_imul16((int)bi, (int)dp);

      c.u.sta.bi = bi;
      c.u.sta.bi_reciprocal = u32_div(0xFFFFFFFFUL, bi);
      c.u.sta.dtim_interval = di0;
      c.u.sta.dtim_reciprocal = u32_div(0xFFFFFFFFUL, di0);
      c.u.sta.listen_interval = 10;
   }
   if (!assoc || !g_jaid || !n) {
      c.filter_flags |= MAC_FILTER_IN_BEACON;      /* beacons pass while not associated                    */
   } else {
      USHORT pos, dcount = 0;
      ULONG  off, di;

      for (pos = 12; (USHORT)(pos + 2) <= n->ielen; pos = (USHORT)(pos + 2 + n->ie[pos + 1])) {
         if ((USHORT)(pos + 2 + n->ie[pos + 1]) > n->ielen)
            break;
         if (n->ie[pos] == 5 && n->ie[pos + 1] >= 2)
            dcount = n->ie[pos + 2];               /* TIM: DTIM count of that beacon                        */
      }
      off = (ULONG)rt_imul16((int)dcount, (int)g_jbcn) << 10;   /* TUs -> microseconds (x 1024)             */
      di = (ULONG)rt_imul16((int)g_jbcn, (int)g_jdtim);
      c.u.sta.is_assoc = 1;
      c.u.sta.dtim_time = n->rx_time + off;
      c.u.sta.dtim_tsf_lo = n->tsf_lo + off;
      c.u.sta.dtim_tsf_hi = n->tsf_hi + ((c.u.sta.dtim_tsf_lo < off) ? 1UL : 0UL);
      c.u.sta.bi = g_jbcn;
      c.u.sta.bi_reciprocal = u32_div(0xFFFFFFFFUL, (ULONG)g_jbcn);
      c.u.sta.dtim_interval = di;
      c.u.sta.dtim_reciprocal = u32_div(0xFFFFFFFFUL, di);
      c.u.sta.listen_interval = 10;
      c.u.sta.assoc_id = g_jaid;
      c.u.sta.assoc_beacon_arrive_time = n->rx_time;
   }
   if (g_cmdver[CV_PROT]) {                        /* firmware 77: the reciprocals are reserved fields now (a non-zero value made the firmware assert, UMAC 0x12A) */
      c.u.sta.bi_reciprocal = 0;
      c.u.sta.dtim_reciprocal = 0;
   }
   return iwl_cmd1(CMD_MAC_CONTEXT, (UCHAR FAR *)&c, sizeof(c));
}

int iwl_mac_probe_add(void)
{
   return mac_ctxt(FW_CTXT_ACTION_ADD, 0);
}

static int binding(ULONG action)
{
   static binding_cmd_t c;
   ULONG st = 0;
   int   rc;

   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   c.id_and_color = ID_AND_COLOR(0, 0);
   c.action = action;
   c.macs[0] = ID_AND_COLOR(0, 0);
   c.macs[1] = c.macs[2] = FW_CTXT_INVALID;
   c.phy = ID_AND_COLOR(0, 0);
   c.lmac_id = (g_jch > 14 && FW_CAPA(CAPA_CDB_SUPPORT)) ? 1UL : 0UL;
   rc = iwl_cmd_status(CMD_BINDING_CONTEXT, (UCHAR FAR *)&c,
                       (USHORT)((FW_CAPA(CAPA_BINDING_CDB_SUPPORT) || IWL_IS_GEN2(g_cfg->family)) ? sizeof(c) : 24), &st);
   return (rc == 0 && st != 0UL) ? -10 : rc;
}

static int add_sta(USHORT update)
{
   static add_sta_cmd_t c;
   ULONG st = ADD_STA_SUCCESS, m = 0;
   USHORT q0 = (USHORT)(FW_CAPA(CAPA_DQA_SUPPORT) ? DQA_MIN_MGMT_QUEUE : 0), i;
   int   rc;

   for (i = 0; i < 4; i++)
      m |= (ULONG)(1U << (q0 + i));               /* the four access-category queues (q0 + i < 16)          */
   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   c.sta_id = STATION_ID;
   if (FW_API(API_STA_TYPE))
      c.station_type = STA_LINK;
   c.mac_id_n_color = ID_AND_COLOR(0, 0);
   c.tfd_queue_msk = m;
   if (!update)
      fmemcpy((UCHAR FAR *)c.addr, (UCHAR FAR *)g_jbssid, 6);
   c.add_modify = (UCHAR)(update ? 1 : 0);
   c.station_flags_msk = STA_FLG_FAT_EN_MSK | STA_FLG_MIMO_EN_MSK;
   if (update) {
      c.modify_mask = STA_MODIFY_QUEUES | STA_MODIFY_TID_DISABLE_TX;
      if (g_jaid)
         c.assoc_id = g_jaid;                      /* VHT PLCP partial AID (Linux mvm/sta.c)                 */
   }
   c.tid_disable_tx = 0xFFFF;                      /* no transmit aggregation                                 */
   if (update && g_jht) {
      c.station_flags_msk |= STA_FLG_MAX_AGG_SIZE_MSK | STA_FLG_AGG_MPDU_DENS_MSK;
      if (two_streams())
         c.station_flags |= STA_FLG_MIMO_EN_MIMO2;
      if (g_j80)
         c.station_flags |= STA_FLG_FAT_EN_80MHZ;
      else if (g_j40)
         c.station_flags |= STA_FLG_FAT_EN_40MHZ;
      c.station_flags |= (ULONG)(g_j80 ? g_jvexp : (g_ampdu_par & 3)) << STA_FLG_MAX_AGG_SIZE_SHIFT;
      c.station_flags |= (ULONG)((g_ampdu_par >> 2) & 7) << STA_FLG_AGG_MPDU_DENS_SHIFT;
   }
   if (g_cmdver[CV_SCD]) {                         /* firmware 77: iwx leaves every TID enabled (a disabled TID 15 would stop the management frames) */
      c.tid_disable_tx = 0;
      c.modify_mask &= (USHORT)~STA_MODIFY_TID_DISABLE_TX;
   }
   if (IWL_IS_GEN2(g_cfg->family)) {              /* gen2/gen3: the queue is created by SCD_QUEUE_CFG, so no queue mask; the TIDs stay disabled for aggregation (all ones, as Linux) until a BA agreement exists */
      c.tfd_queue_msk = 0;
      c.modify_mask &= (USHORT)~STA_MODIFY_QUEUES;
   }
   rc = iwl_cmd_status(CMD_ADD_STA, (UCHAR FAR *)&c, (USHORT)(FW_API(API_STA_TYPE) ? sizeof(c) : ADD_STA_CMD_V7_SIZE), &st);
   if (rc == 0 && (st & 0xFFUL) != ADD_STA_SUCCESS)
      rc = -11;
   return rc;
}

static int rm_sta(void)
{
   static rm_sta_cmd_t c;

   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   c.sta_id = STATION_ID;
   return iwl_cmd1(CMD_REMOVE_STA, (UCHAR FAR *)&c, sizeof(c));
}

/* ---- session protection (stay on the AP's channel during authentication and association) ------------------ */
static int time_event(USHORT add, USHORT duration, USHORT max_delay)
{
   static time_event_cmd_t c;
   int rc;

   if (g_cmdver[CV_PROT]) {                        /* firmware 77: SESSION_PROTECTION_CMD (MAC_CONF_GROUP 3, 5): without it the firmware gives an unassociated station no air time; it ends by itself */
      static UCHAR sp[24];

      if (!add)
         return 0;
      fmemset((UCHAR FAR *)sp, 0, sizeof(sp));
      put32((UCHAR FAR *)sp, ID_AND_COLOR(0, 0));
      put32((UCHAR FAR *)sp + 4, (ULONG)FW_CTXT_ACTION_ADD);
      put32((UCHAR FAR *)sp + 12, 1900UL);         /* conf_id ASSOC (0), duration_tu */
      return iwl_cmd1(WIDE_ID(3, 5), (UCHAR FAR *)sp, 24);
   }
   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   c.id_and_color = ID_AND_COLOR(0, 0);
   if (add) {
      c.action = FW_CTXT_ACTION_ADD;
      c.id = TE_BSS_STA_AGGRESSIVE_ASSOC;
      c.max_frags = TE_V2_FRAG_NONE;
      c.max_delay = max_delay;
      c.interval = 1;
      c.duration = duration;
      c.repeat = 1;
      c.policy = TE_V2_NOTIF_HOST_EVENT_START | TE_V2_NOTIF_HOST_EVENT_END | T2_V2_START_IMMEDIATELY;
   } else {
      c.action = FW_CTXT_ACTION_REMOVE;
      c.id = g_te_uid;
   }
   if (add) { g_telog_n = 0; g_te_add_ms = dd_ms(); }
   rc = iwl_cmd(CMD_TIME_EVENT, (UCHAR FAR *)&c, sizeof(c), (UCHAR FAR *)0, 0, CMDF_WANT_RESP);
   if (rc)
      return rc;
   if (g_resp_len < sizeof(time_event_resp_t) || get32(g_resp) != 0UL)
      return -12;
   if (add)
      g_te_uid = get32(g_resp + 8);                /* unique_id                                             */
   return 0;
}

void iwl_te_notif(UCHAR FAR *p, USHORT len)
{
   if (len < sizeof(time_event_notif_t))
      return;
   if (g_telog_n < 8) {
      g_telog[g_telog_n][0] = dd_ms() - g_te_add_ms;
      g_telog[g_telog_n][1] = get32(p + 16);
      g_telog[g_telog_n][2] = get32(p + 20);
      g_telog_n++;
   }
   if (get32(p + 8) == g_te_uid && (get32(p + 16) & TE_V2_NOTIF_HOST_EVENT_END))
      g_te_on = 0;
}

/* ---- rate table: the firmware walks it on retries (iwm_set_rate_table, without iwm's rate adaptation) ----- */
/* The AP receives two streams, the radio has two chains and PROTOCOL.INI (STREAMS) allows it */
static int vht_max_mcs(USHORT nss);

static int two_streams(void)
{
   if (g_j80)
      return g_hw_nss >= 2 && g_maxnss >= 2 && vht_max_mcs(2) >= 0;
   return g_jht && g_hw_nss >= 2 && g_maxnss >= 2 && g_jht_mcs[1] != 0;
}

/* Every rate of the ladder runs on the link's whole channel width, with the short guard interval the AP allows. */
static ULONG ht_flags(void)
{
   ULONG f = 0;

   if (g_j40) {
      f |= RATE_MCS_CHAN_WIDTH_40 | RATE_MCS_RTS_REQUIRED_MSK;
      if (g_ap_ht_sgi40)
         f |= RATE_MCS_SGI_MSK;
   } else if (g_ap_ht_sgi20)
      f |= RATE_MCS_SGI_MSK;
   return f;
}

/* VHT: the highest MCS the AP receives with n streams (0-7, 0-8 or 0-9), -1 when none (VHT MCS map, 2 bits per stream). */
static int vht_max_mcs(USHORT nss)
{
   UCHAR v = (UCHAR)((g_jvrx[0] >> ((nss - 1) * 2)) & 3);

   return v == 3 ? -1 : 7 + v;
}

static ULONG vht_flags(void)
{
   ULONG f = RATE_MCS_CHAN_WIDTH_80 | RATE_MCS_RTS_REQUIRED_MSK;

   if (g_jvsgi80)
      f |= RATE_MCS_SGI_MSK;
   return f;
}

/* ---- rate ladder and adaptation ---------------------------------------------------------------------------
 * The firmware has no rate scaling of its own for this device (iwm and Linux do it in the host): LQ_CMD holds a
 * table of 16 rates that the firmware walks on retries, always starting at the first. The driver keeps a ladder of
 * rates from fastest to slowest (two streams, then one) and sends the 16 entries starting at the "rung" it
 * currently trusts. Every 200 ms the transmit results (acknowledged against failed attempts) move the rung: down
 * when too much is lost, up (a probe, taken back when it does not hold) when everything went through. */
#define LAD_MAX 20
static ULONG  g_lad[LAD_MAX];
static USHORT g_lad_n, g_lad_delim;               /* rungs; the first single-stream rung                         */
static USHORT g_rs_cur, g_rs_good, g_rs_bad, g_rs_probe;
static ULONG  g_rs_t, g_rs_block, g_rs_hold = 3000UL;   /* how long a rate that failed stays blocked: doubles on each failed probe */
USHORT g_rs_up, g_rs_down, g_rs_pct;

static void ladder_build(void)
{
   USHORT m, k;
   int    i, top;
   UCHAR  hi = (UCHAR)(g_jch > 14);

   g_lad_n = g_lad_delim = 0;
   if (g_jht && g_j80) {                           /* VHT: two streams MCS 9..3, then one stream MCS 8..0       */
      ULONG fl = vht_flags();

      top = (g_hw_nss >= 2 && g_maxnss >= 2) ? vht_max_mcs(2) : -1;
      for (k = 0; top >= 0 && k < 7 && top - (int)k >= 3; k++)
         g_lad[g_lad_n++] = (ULONG)(top - (int)k) | ((ULONG)1 << RATE_VHT_MCS_NSS_POS) | RATE_MCS_VHT_MSK |
                            RATE_MCS_ANT_AB_MSK | fl;
      g_lad_delim = g_lad_n;
      top = vht_max_mcs(1);
      if (top > 8)
         top = 8;
      for (k = 0; top >= 0 && (int)k <= top && g_lad_n < LAD_MAX; k++)
         g_lad[g_lad_n++] = (ULONG)(top - (int)k) | RATE_MCS_VHT_MSK | first_tx_ant_msk() | fl;
   } else if (g_jht) {
      ULONG fl = ht_flags();

      if (two_streams()) {                         /* two streams first: MCS 15 .. 8, then the single-stream ones */
         for (m = 8; m-- > 0 && g_lad_n < LAD_MAX; )
            if (g_jht_mcs[1] & (1 << m))
               g_lad[g_lad_n++] = (ULONG)(8 + m) | RATE_MCS_HT_MSK | RATE_MCS_ANT_AB_MSK | fl;
         g_lad_delim = g_lad_n;
      }
      for (m = 8; m-- > 0 && g_lad_n < LAD_MAX; )
         if (g_jht_mcs[0] & (1 << m))
            g_lad[g_lad_n++] = (ULONG)m | RATE_MCS_HT_MSK | first_tx_ant_msk() | fl;
   } else {                                        /* the AP's legacy rates, fastest first                     */
      for (i = 11; i >= 0 && g_lad_n < LAD_MAX; i--) {
         if (i < 4 && (hi || !(g_ap_rates_cck & (1 << i))))
            continue;
         if (i >= 4 && !(g_ap_rates_ofdm & (1 << (i - 4))))
            continue;
         g_lad[g_lad_n++] = rate_code(i);
      }
   }
}

/* The rate_n_flags of a data frame on a device without LQ_CMD (AX200): the rung the rate control trusts. */
ULONG rs_rate(void)
{
   return g_rs_cur < g_lad_n ? g_lad[g_rs_cur] : g_mgmt_rate;
}

/* LQ_CMD for the ladder starting at rung r (async: from the service path). */
static int lq_send(USHORT r, USHORT async)
{
   static lq_cmd_t c;
   USHORT k;
   int    i, lowest = -1;
   UCHAR  hi = (UCHAR)(g_jch > 14);

   if (IWL_IS_GEN2(g_cfg->family))                /* the rate goes into every TX command instead              */
      return 0;

   for (i = 0; i < 12; i++)                        /* the rest of the table: the lowest basic rate              */
      if ((i < 4 && !hi && (g_basic_cck & (1 << i))) || (i >= 4 && (g_basic_ofdm & (1 << (i - 4))))) {
         lowest = i;
         break;
      }
   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   c.sta_id = STATION_ID;
   c.single_stream_ant_msk = ANT_A;
   c.dual_stream_ant_msk = ANT_AB;
   c.agg_time_limit = 4000;
   c.agg_disable_start_th = 3;
   c.agg_frame_cnt_limit = 0x3F;
   for (k = 0; k < 16; k++)
      c.rs_table[k] = (USHORT)(r + k) < g_lad_n ? g_lad[r + k] : (lowest >= 0 ? rate_code(lowest) : g_mgmt_rate);
   c.mimo_delim = (UCHAR)(g_lad_delim > r ? g_lad_delim - r : 0);
   if (async)
      return iwl_cmd_async(CMD_LQ, (UCHAR FAR *)&c, sizeof(c));
   return iwl_cmd1(CMD_LQ, (UCHAR FAR *)&c, sizeof(c));
}

static int send_lq(void)
{
   ladder_build();
   g_rs_cur = g_rs_good = g_rs_bad = g_rs_probe = 0;
   g_rs_block = 0;
   g_rs_hold = 3000UL;
   g_rs_t = dd_ms();
   return lq_send(0, 0);
}

static ULONG mul100(USHORT g)
{
   ULONG a = g, a4 = a + a, a8, a16, a32, a64;

   a4 += a4;
   a8 = a4 + a4;
   a16 = a8 + a8;
   a32 = a16 + a16;
   a64 = a32 + a32;
   return a64 + a32 + a4;
}

void rs_resp(UCHAR failed_attempts)               /* a transmit response: one success, failed_attempts losses  */
{
   if (g_rs_good < 0xFF00)
      g_rs_good++;
   if (g_rs_bad < 0xFF00)
      g_rs_bad = (USHORT)(g_rs_bad + failed_attempts);
}

void rs_ba(UCHAR txed, UCHAR done)                /* a block ack: done of txed subframes arrived                */
{
   if (done > txed)
      done = txed;
   g_rs_good = (USHORT)(g_rs_good + done);
   g_rs_bad = (USHORT)(g_rs_bad + (txed - done));
}

void rs_tick(void)                                /* service path, after every run                              */
{
   ULONG  now;
   USHORT tot, pct, last, old;

   if (!g_cfg || IWL_IS_3945(g_cfg->family))
      return;
   if (IWL_IS_DVM(g_cfg->family)) {
      iwl6_rs_tick();
      return;
   }
   if (!g_rateadapt || !g_assoc_on || g_lad_n < 2)
      return;
   now = dd_ms();
   if ((long)(now - g_rs_t) < 200L)
      return;
   tot = (USHORT)(g_rs_good + g_rs_bad);
   if (tot < 24)                                   /* too little to judge: keep counting                          */
      return;
   g_rs_t = now;
   pct = (USHORT)u32_div(mul100(g_rs_good), (ULONG)tot);
   g_rs_pct = pct;
   g_rs_good = g_rs_bad = 0;
   last = (USHORT)(g_lad_n - 1);
   old = g_rs_cur;
   if (pct < 55 && g_rs_cur < last) {              /* too much lost: a slower rate                                 */
      g_rs_cur = (USHORT)(g_rs_cur + ((pct < 30 && g_rs_cur + 1 < last) ? 2 : 1));
      g_rs_block = now + 3000UL;
      g_rs_probe = 0;
      g_rs_down++;
   } else if (g_rs_probe && pct < 75) {            /* the probe of a faster rate did not hold                      */
      g_rs_cur++;
      g_rs_hold += g_rs_hold;                      /* the faster rate does not hold: try it less often           */
      if (g_rs_hold > 30000UL)
         g_rs_hold = 30000UL;
      g_rs_block = now + g_rs_hold;
      g_rs_probe = 0;
      g_rs_down++;
   } else if (pct >= 92 && g_rs_cur > 0 && (long)(now - g_rs_block) >= 0L) {
      g_rs_cur--;                                  /* all went through: try a faster one                           */
      g_rs_probe = 1;
      g_rs_up++;
   } else if (pct >= 75)
      g_rs_probe = 0;
   if (g_rs_cur != old)
      lq_send(g_rs_cur, 1);
}

void rs_status(void (*ps)(const char *), void (*ph)(ULONG v, USHORT digits), void (*nl)(void))
{
   ps("RATE adapt="); ph(g_rateadapt, 1); ps(" rung="); ph(g_rs_cur, 2); ps("/"); ph(g_lad_n, 2);
   ps(" first="); ph(g_lad[g_rs_cur < LAD_MAX ? g_rs_cur : 0], 8); ps(" up="); ph(g_rs_up, 4); ps(" down="); ph(g_rs_down, 4);
   ps(" lastok%="); ph(g_rs_pct, 3); nl();
}

static int send_mac_power(void)
{
   static mac_power_cmd_t c;
   ULONG ka = (ULONG)rt_imul16((int)g_jdtim, (int)g_jbcn);   /* DTIM period in TUs (~ ms)                     */
   USHORT secs = 25;                               /* IWM_POWER_KEEP_ALIVE_PERIOD_SEC                          */

   if (ka > 8333UL)                                /* at least 3 DTIM periods                                  */
      secs = (USHORT)(u32_div(ka + ka + ka + 999UL, 1000UL));
   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   c.id_and_color = ID_AND_COLOR(0, 0);
   c.keep_alive_seconds = secs;
   c.flags = 0;                                    /* no power save (constantly awake)                         */
   if (g_powersave) {                              /* iwm_power_build_cmd / Linux iwl_mvm_power_build_cmd (no U-APSD, no snooze) */
      c.flags = POWER_FLAGS_POWER_SAVE_ENA_MSK | POWER_FLAGS_POWER_MANAGEMENT_ENA_MSK;
      c.rx_data_timeout = PS_DATA_TIMEOUT_US;
      c.tx_data_timeout = PS_DATA_TIMEOUT_US;
   }
   return iwl_cmd1(CMD_MAC_PM_POWER_TABLE, (UCHAR FAR *)&c, sizeof(c));
}

static int allow_mcast(void)
{
   static mcast_filter_cmd_t c;

   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   c.filter_own = 1;
   c.pass_all = 1;
   fmemcpy((UCHAR FAR *)c.bssid, (UCHAR FAR *)g_jbssid, 6);
   return iwl_cmd1(CMD_MCAST_FILTER, (UCHAR FAR *)&c, sizeof(c));
}

/* ---- join ------------------------------------------------------------------------------------------------- */
int hw_join_prepare(net_t *n)
{
   UCHAR hi = (UCHAR)(n->ch > 14);
   UCHAR rcn = (UCHAR)(g_rxch ? g_rxch : 1);

   if (!g_hw_ready)
      return -1;
   if (IWL_IS_3945(g_cfg->family))
      return iwl39_join_prepare(n);
   if (IWL_IS_DVM(g_cfg->family))
      return iwl6_join_prepare(n);
   scan_rates((UCHAR FAR *)n->ie + 12, (USHORT)(n->ielen > 12 ? n->ielen - 12 : 0), hi);
   if (g_phyre == 1 && !IWL_IS_GEN2(g_cfg->family)) {      /* PHYRE = 1 diagnostic: recreate the PHY context instead of modifying it */
      iwl_send_phy_ctxt((USHORT)FW_CTXT_ACTION_REMOVE, n->ch, rcn, rcn, 0, 0);
      if (iwl_send_phy_ctxt((USHORT)FW_CTXT_ACTION_ADD, n->ch, rcn, rcn, 0, 0))
         return -2;
   } else {
      if (g_phyre == 2 && !hi && !IWL_IS_GEN2(g_cfg->family))   /* PHYRE = 2 diagnostic: tune a 5 GHz channel first so the band changes */
         iwl_send_phy_ctxt((USHORT)FW_CTXT_ACTION_MODIFY, 36, 1, 1, 0, 0);
      if (iwl_send_phy_ctxt((USHORT)((IWL_IS_GEN2(g_cfg->family) && !g_phy_on) ? FW_CTXT_ACTION_ADD : FW_CTXT_ACTION_MODIFY), n->ch, rcn, rcn, 0, 0))
         return -2;
   }
   g_phy_on = 1;
   if (mac_ctxt(FW_CTXT_ACTION_ADD, 0))
      return -3;
   g_mac_on = 1;
   if (binding(FW_CTXT_ACTION_ADD))
      return -4;
   g_bind_on = 1;
   if (add_sta(0))
      return -5;
   g_sta_on = 1;
   g_pn_lo = 0;
   if (IWL_IS_GEN2(g_cfg->family) && iwl22_dataq_create(STATION_ID))
      return -6;
   /* stay on the channel for association: up to about two seconds (Linux uses up to 1000 TU here; 10 authentication tries need 1.5 s) */
   if (!g_teoff && time_event(1, 2000, (USHORT)(g_jbcn / 2)) == 0)
      g_te_on = 1;
   return 0;
}

/* The channel the link runs on: width and the position of the primary channel in it (Linux iwl_mvm_get_ctrl_pos). */
static UCHAR join_width(void)
{
   return (UCHAR)(g_j80 ? PHY_VHT_CHANNEL_MODE80 : (g_j40 ? PHY_VHT_CHANNEL_MODE40 : PHY_VHT_CHANNEL_MODE20));
}

static UCHAR join_ctrl(void)
{
   if (g_j80) {
      int d = (int)g_jch - (int)g_jcf0;              /* channel numbers are 5 MHz apart: -6 = 30 MHz below the centre */

      return (UCHAR)(d <= -6 ? PHY_VHT_CTRL_POS_2_BELOW : (d < 0 ? PHY_VHT_CTRL_POS_1_BELOW :
                     (d < 6 ? PHY_VHT_CTRL_POS_1_ABOVE : PHY_VHT_CTRL_POS_2_ABOVE)));
   }
   if (g_j40)
      return (UCHAR)(g_jsco == 3 ? PHY_VHT_CTRL_POS_1_ABOVE : PHY_VHT_CTRL_POS_1_BELOW);
   return PHY_VHT_CTRL_POS_1_BELOW;
}

/* AX200: the firmware's own rate scaling (TLC_MNG_CONFIG_CMD v3, iwx_rs_init_v3): what the AP supports, the width, the chains. */
static ULONG mcs_mask(int max)
{
   ULONG m = 0;
   int   k;

   for (k = 0; k <= max; k++)
      m = (m << 1) | 1UL;
   return m;
}

static int send_tlc(void)
{
   static UCHAR c[28];                            /* TLC_MNG_CONFIG_CMD_API_S_VER_2 (firmware 50): 24 bytes; VER_4 (firmware 77): 28 bytes */
   USHORT i, nh = 0, mpdu, v4 = (USHORT)(g_cmdver[CV_TLC] >= 4), o1 = (USHORT)(v4 ? 12 : 12), o2 = (USHORT)(v4 ? 18 : 16);

   fmemset((UCHAR FAR *)c, 0, sizeof(c));
   c[0] = STATION_ID;
   for (i = 0; i < 4; i++)
      if (g_ap_rates_cck & (1 << i))
         nh |= (USHORT)(1 << i);
   for (i = 4; i < 12; i++)
      if (g_ap_rates_ofdm & (1 << (i - 4)))
         nh |= (USHORT)(1 << i);
   put16((UCHAR FAR *)c + 10, nh);                 /* non_ht_rates                                              */
   if (g_jht && g_j80) {
      c[5] = 2;                                    /* mode: VHT                                                 */
      put16((UCHAR FAR *)c + o1, (USHORT)mcs_mask(vht_max_mcs(1)));
      if (two_streams())
         put16((UCHAR FAR *)c + o2, (USHORT)mcs_mask(vht_max_mcs(2)));
   } else if (g_jht) {
      c[5] = 1;                                    /* mode: HT                                                  */
      put16((UCHAR FAR *)c + o1, (USHORT)g_jht_mcs[0]);
      if (two_streams())
         put16((UCHAR FAR *)c + o2, (USHORT)g_jht_mcs[1]);
   }
   c[4] = (UCHAR)(g_j80 ? 2 : (g_j40 ? 1 : 0));    /* max_ch_width                                              */
   {
      UCHAR a = (UCHAR)(iwl_valid_tx_ant() & 3);

      c[6] = (UCHAR)((g_jht && two_streams()) ? a : ((a & 1) ? 1 : (a ? a : 1)));   /* active TX chains */
   }
   {
      USHORT fl = 0;

      if (g_jht && two_streams() && (g_j80 ? g_ap_vht_stbc : g_ap_ht_stbc))
         fl |= 0x0001;                             /* IWL_TLC_MNG_CFG_FLAGS_STBC_MSK                            */
      if (g_jht && (g_ap_ht_ldpc || (g_j80 && g_ap_vht_ldpc)))
         fl |= 0x0002;                             /* IWL_TLC_MNG_CFG_FLAGS_LDPC_MSK                            */
      put16((UCHAR FAR *)c + 8, fl);
   }
   mpdu = (USHORT)(g_jht ? (g_j80 ? 3895 : 3839) : 2304);
   {
      USHORT mo = (USHORT)(v4 ? 24 : 20), so = (USHORT)(v4 ? 7 : 22);

      put16((UCHAR FAR *)c + mo, mpdu);            /* max_mpdu_len                                              */
      if (g_jht && g_ap_ht_sgi20) c[so] |= 1;
      if (g_jht && g_ap_ht_sgi40) c[so] |= 2;
      if (g_jht && g_j80 && g_jvsgi80) c[so] |= 4;
   }
   return iwl_cmd_async(WIDE_ID(DATA_PATH_GROUP, 0x0F), (UCHAR FAR *)c, (USHORT)(v4 ? 28 : 24));
}

extern ULONG g_join_ms, g_crash_after;

int hw_join_complete(void)
{
   UCHAR ch = (UCHAR)(two_streams() ? 2 : 1);

   if (IWL_IS_3945(g_cfg->family))
      return iwl39_join_complete();
   if (IWL_IS_DVM(g_cfg->family))
      return iwl6_join_complete();

   g_join_ms = dd_ms() | 1UL;                      /* never 0 */
   g_crash_after = 0xFFFFFFFFUL;
   scan_rates((UCHAR FAR *)g_jres, g_jreslen, (UCHAR)(g_jch > 14));
   g_jnss = (UCHAR)(two_streams() ? 2 : 1);
   if (g_jht && iwl_send_phy_ctxt((USHORT)FW_CTXT_ACTION_MODIFY, g_jch, ch, ch, join_width(), join_ctrl()))
      return -1;
   if (add_sta(1))
      return -2;
   if (mac_ctxt(FW_CTXT_ACTION_MODIFY, 1))
      return -3;
   g_assoc_on = 1;
   if (iwl_send_sf(SF_FULL_ON, 1) || allow_mcast() || iwl_send_power() || send_mac_power() || iwl_send_quota(1))
      return -4;
   if (IWL_IS_GEN2(g_cfg->family)) {
      if (g_ax_tlc) {
         g_lad_n = 0;                              /* the firmware scales the rate; no host ladder           */
         if (send_tlc())
            return -5;
      } else {                                     /* AX200TLC=0: rates from the host ladder in every TX command */
         ladder_build();
         g_rs_cur = g_rs_good = g_rs_bad = g_rs_probe = 0;
         if (g_lad_delim && g_lad_delim < g_lad_n)
            g_rs_cur = g_lad_delim;                /* start at the fastest single-stream rate; the adaptation climbs */
         g_rs_block = 0;
         g_rs_hold = 3000UL;
         g_rs_t = dd_ms();
      }
   } else if (send_lq())
      return -5;
   if (g_te_on && time_event(0, 0, 0) == 0)        /* associated: the session protection can go               */
      g_te_on = 0;
   return 0;
}

void hw_leave(void)
{
   txa_reset();
   if (IWL_IS_3945(g_cfg->family)) {
      iwl39_leave();
      return;
   }
   if (IWL_IS_DVM(g_cfg->family)) {
      iwl6_leave();
      return;
   }
   if (IWL_IS_GEN2(g_cfg->family)) {              /* a clean restart instead of the removal commands */
      hw_ax200_reset();
      return;
   }
   if (g_assoc_on) {
      iwl_send_sf(SF_INIT_OFF, 0);
      iwl_send_quota(0);
      mac_ctxt(FW_CTXT_ACTION_MODIFY, 0);
      g_assoc_on = 0;
   }
   if (g_te_on) {
      time_event(0, 0, 0);
      g_te_on = 0;
   }
   if (g_sta_on) {
      if (IWL_IS_GEN2(g_cfg->family)) {           /* iwx: flush the station's transmit path first; the queue goes with the station (no explicit queue removal for this API) */
         static UCHAR fl[8];

         fmemset((UCHAR FAR *)fl, 0, sizeof(fl));
         fl[0] = STATION_ID;
         fl[4] = 0xFF;
         fl[5] = 0xFF;                             /* all TIDs                                                   */
         iwl_cmd1(0x1E, (UCHAR FAR *)fl, 8);       /* TXPATH_FLUSH                                               */
      }
      rm_sta();
      if (IWL_IS_GEN2(g_cfg->family))
         iwl22_dataq_destroy(STATION_ID);
      g_sta_on = 0;
   }
   if (g_bind_on) {
      binding(FW_CTXT_ACTION_REMOVE);
      g_bind_on = 0;
   }
   if (g_mac_on) {
      mac_ctxt(FW_CTXT_ACTION_REMOVE, 0);
      g_mac_on = 0;
   }
   if (IWL_IS_GEN2(g_cfg->family)) {              /* iwx_deauth: the PHY context is removed with the link */
      iwl_send_phy_ctxt((USHORT)FW_CTXT_ACTION_REMOVE, g_nvm_nchan ? g_nvm_chan[0] : 1, 1, 1, 0, 0);
      g_phy_on = 0;
   } else
      iwl_send_phy_ctxt((USHORT)FW_CTXT_ACTION_MODIFY, g_nvm_nchan ? g_nvm_chan[0] : 1, 1, 1, 0, 0);
}

/* ---- receive aggregation -------------------------------------------------------------------------------------
 * iwm_sta_rx_agg / Linux iwl_mvm_sta_rx_agg for firmware without multi-queue receive: a modifying ADD_STA that adds
 * (or removes) an "immediate BA" for a TID. The firmware then answers the AP's aggregates with block acks; the
 * reordering of the frames is the host's job (wlan/sta.c). */
static int ba_cmd(UCHAR tid, USHORT ssn, USHORT win, USHORT start)
{
   static add_sta_cmd_t c;                         /* static: the receive path calls this, one at a time    */

   if (!g_sta_on || !g_assoc_on)
      return -1;
   if (g_cmdver[CV_BAID]) {                        /* firmware 77: RX_BAID_ALLOCATION_CONFIG_CMD (DATA_PATH_GROUP 0x16): action (ADD 0, REMOVE 2), sta mask, tid, ssn, window */
      static UCHAR bc[16];

      fmemset((UCHAR FAR *)bc, 0, sizeof(bc));
      put32((UCHAR FAR *)bc, start ? 0UL : 2UL);
      put32((UCHAR FAR *)bc + 4, 1UL << STATION_ID);
      if (start) {
         bc[8] = tid;
         put16((UCHAR FAR *)bc + 12, ssn);
         put16((UCHAR FAR *)bc + 14, win);
      } else
         put32((UCHAR FAR *)bc + 8, (ULONG)tid);   /* REMOVE (v2): sta mask, tid (32 bits)                    */
      return iwl_cmd_async(WIDE_ID(DATA_PATH_GROUP, 0x16), (UCHAR FAR *)bc, 16);
   }
   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   c.sta_id = STATION_ID;
   c.mac_id_n_color = ID_AND_COLOR(0, 0);
   c.add_modify = 1;
   if (start) {
      c.add_immediate_ba_tid = tid;
      c.add_immediate_ba_ssn = ssn;
      c.rx_ba_window = win;
      c.modify_mask = STA_MODIFY_ADD_BA_TID;
   } else {
      c.remove_immediate_ba_tid = tid;
      c.modify_mask = STA_MODIFY_REMOVE_BA_TID;
   }
   return iwl_cmd_async(CMD_ADD_STA, (UCHAR FAR *)&c, (USHORT)(FW_API(API_STA_TYPE) ? sizeof(c) : ADD_STA_CMD_V7_SIZE));
}

int hw_ba_start(UCHAR tid, USHORT ssn, USHORT win)
{
   if (IWL_IS_3945(g_cfg->family))
      return -1;
   if (IWL_IS_DVM(g_cfg->family))
      return iwl6_ba(tid, ssn, 1);
   if (IWL_IS_GEN2(g_cfg->family) && g_ax_ba != 1)   /* AX200/AX210: receive block-ack sessions unless PROTOCOL.INI AX200BA = 0 */
      return -1;
   return ba_cmd(tid, ssn, win, 1);
}

int hw_ba_stop(UCHAR tid)
{
   if (IWL_IS_3945(g_cfg->family))
      return 0;
   if (IWL_IS_DVM(g_cfg->family))
      return iwl6_ba(tid, 0, 0);
   return ba_cmd(tid, 0, 0, 0);
}

/* ---- keys -------------------------------------------------------------------------------------------------- */
static int sta_key(UCHAR FAR *key, USHORT pairwise, UCHAR idx, USHORT remove)
{
   static add_sta_key_cmd_t c;
   ULONG st = ADD_STA_SUCCESS;
   int   rc;

   if (g_cmdver[CV_SEC]) {                         /* firmware 77: SEC_KEY_CMD (DATA_PATH_GROUP 0x18), no key slots */
      static UCHAR sk[80];

      fmemset((UCHAR FAR *)sk, 0, sizeof(sk));
      put32((UCHAR FAR *)sk, remove ? 3UL : 1UL);                 /* action REMOVE / ADD                         */
      put32((UCHAR FAR *)sk + 4, 1UL << STATION_ID);              /* sta_mask                                    */
      put32((UCHAR FAR *)sk + 8, (ULONG)(pairwise ? 0 : (idx & 3)));   /* key_id                                */
      put32((UCHAR FAR *)sk + 12, pairwise ? 2UL : 0x42UL);       /* key_flags: CCMP, multicast                  */
      if (!remove)
         fmemcpy((UCHAR FAR *)sk + 16, key, 16);
      return iwl_cmd1(WIDE_ID(DATA_PATH_GROUP, 0x18), (UCHAR FAR *)sk, 80);
   }
   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   c.sta_id = STATION_ID;
   c.key_offset = (UCHAR)(pairwise ? 0 : (IWL_IS_GEN2(g_cfg->family) ? 2 : 1 + (idx & 3)));   /* AX200/AX210: the group key at offset 2 (at offset 1 the firmware died about a second after the join) */
   if (!pairwise && IWL_IS_GEN2(g_cfg->family) && g_ax_gtk == 1)
      c.key_offset = 1;                            /* AX200GTK = 1: the old offset */
   c.key_flags = (USHORT)(STA_KEY_FLG_WEP_KEY_MAP | ((USHORT)(pairwise ? 0 : (idx & 3)) << STA_KEY_FLG_KEYID_POS));
   if (remove)
      c.key_flags |= STA_KEY_NOT_VALID | STA_KEY_FLG_NO_ENC;
   else {
      c.key_flags |= STA_KEY_FLG_CCM;
      fmemcpy((UCHAR FAR *)c.key, key, 16);
   }
   if (!pairwise)
      c.key_flags |= STA_KEY_MULTICAST;
   if (!pairwise && IWL_IS_GEN2(g_cfg->family) && g_ax_gtk == 3)
      c.key_flags &= (USHORT)~STA_KEY_FLG_WEP_KEY_MAP;   /* AX200GTK = 3: experiment, without the 'key map' bit */
   rc = iwl_cmd_status(CMD_ADD_STA_KEY, (UCHAR FAR *)&c, (USHORT)(FW_API(API_TKIP_MIC_KEYS) ? 76 : 64), &st);
   if (rc == 0 && (st & 0xFFUL) != ADD_STA_SUCCESS)
      rc = -13;
   return rc;
}

int hw_key_set(UCHAR FAR *key, USHORT klen, USHORT pairwise, UCHAR idx)
{
   if (IWL_IS_3945(g_cfg->family))
      return iwl39_key_set(key, klen, pairwise, idx);
   if (IWL_IS_DVM(g_cfg->family))
      return iwl6_key_set(key, klen, pairwise, idx);
   if (IWL_IS_GEN2(g_cfg->family) && !pairwise && g_ax_gtk == 0)   /* experiment AX200GTK = 0: the group key is not installed (the firmware died 1.2 s after the join) */
      return 0;
   if (klen != 16 || !g_sta_on)
      return -1;
   if (sta_key(key, pairwise, idx, 0))
      return -2;
   if (pairwise) {
      fmemcpy((UCHAR FAR *)g_ptk, key, 16);
      g_pn_lo = 0;
      if (IWL_IS_GEN2(g_cfg->family) && g_ax_tlc && g_assoc_on)
         send_tlc();                               /* Linux iwl_mvm_sta_state_assoc_to_authorized: init TLC after PTK */
   }
   return 0;
}

int hw_key_clear(USHORT pairwise, UCHAR idx)
{
   if (IWL_IS_3945(g_cfg->family))
      return iwl39_key_clear(pairwise, idx);
   if (IWL_IS_DVM(g_cfg->family))
      return iwl6_key_clear(pairwise, idx);
   if (!g_sta_on)
      return 0;
   return sta_key((UCHAR FAR *)g_ptk, pairwise, idx, 1);
}

/* ---- transmit ---------------------------------------------------------------------------------------------- */
/* hdr: the 802.11 header (24 bytes), body: what follows it. Layout of a slot: cmd header (4), tx command (56),
 * the 802.11 header; the payload (CCMP header + body) at offset 256. */

USHORT g_txlog[16][2], g_txlog_n, g_ba22_n;
UCHAR  g_addba_txr[48];
USHORT g_addba_txr_n, g_addba_tx_qid, g_addba_tx_idx, g_addba_tx_pend;
ULONG  g_addba_tx_fl, g_addba_tx_rate;
/* Raw Action frame capture in iwl_rx_mpdu_mq (before CRC/decrypt/SA filtering):
 * [0..1]=bc, [2..3]=st, [4]=mac_flags2, [5]=fc0, [6]=fc1, [7..12]=SA, [13..21]=body(9B) */
UCHAR  g_rxact[8][22];
USHORT g_rxact_n;
static int tx_frame_locked(UCHAR FAR *hdr, USHORT hlen, const UCHAR FAR *llc, USHORT llen,
                           const UCHAR FAR *body, USHORT blen, USHORT protect, USHORT mgmt);

static int tx_frame(UCHAR FAR *hdr, USHORT hlen, const UCHAR FAR *llc, USHORT llen,
                    const UCHAR FAR *body, USHORT blen, USHORT protect, USHORT mgmt)
{
   USHORT fl = rt_irq_save();
   int    rc;

   if (rt_lock_acquire(&g_hwtxlk, (USHORT)(rt_cpu_id() + 1))) {
      rt_irq_restore(fl);
      return -2;
   }
   rc = tx_frame_locked(hdr, hlen, llc, llen, body, blen, protect, mgmt);
   rt_lock_release(&g_hwtxlk);
   rt_irq_restore(fl);
   return rc;
}

static int tx_frame_locked(UCHAR FAR *hdr, USHORT hlen, const UCHAR FAR *llc, USHORT llen,
                           const UCHAR FAR *body, USHORT blen, USHORT protect, USHORT mgmt)
{
   static USHORT idx, qi;
   static ULONG  ph;
   UCHAR FAR *s;
   tx_cmd_t FAR *t;
   USHORT pad, cmdlen, plen = 0, len, qos = 0, sn = 0;
   USHORT totblen = (USHORT)(llen + blen);
   ULONG  fl;
   UCHAR  sub = (UCHAR)(hdr[0] & 0xF0);
   int    rc;

   if ((USHORT)(totblen + 8) > TX_SLOT_SZ - 256)
      return -3;
   qi = QI_BE;
   if (!mgmt && hlen == 26 && (hdr[0] & 0x80)) {   /* QoS data (TID 0): a sequence number of our own          */
      qos = 1;
      rc = txa_pick(&qi);
      if (rc)
         return rc;
   }
   s = iwl_txq_slot(qi, &idx, &ph);
   if (!s)
      return -2;
   if (qos) {
      sn = txa_alloc_sn();
      hdr[22] = (UCHAR)((hdr[22] & 0x0F) | (UCHAR)(sn << 4));
      hdr[23] = (UCHAR)(sn >> 4);
   }
   pad = (USHORT)((4 - (hlen & 3)) & 3);
   if (IWL_IS_GEN2(g_cfg->family) && qos && !g_ax_qos) {   /* plain data frames: the firmware cannot make an A-MPDU of them (it did, without a BA agreement, and then died) */
      hdr[0] = (UCHAR)(hdr[0] & 0x7F);              /* QoS data (subtype 8) -> data (subtype 0): the header loses its QoS control field */
      hlen = 24;
      pad = 0;
   }
   if (IWL_IS_GEN2(g_cfg->family)) {               /* gen2 TX_CMD (v7/v9, 24B) or AX210 gen3 TX_CMD (v8/v10, 32B) */
      ULONG rate = g_mgmt_rate;
      USHORT offl = (USHORT)(((hlen / 2) << 8) | (pad ? 0x2000 : 0));
      USHORT hdroff = (USHORT)(IWL_IS_AX210(g_cfg->family) ? 32 : 24);

      cmdlen = (USHORT)(hdroff + hlen + pad);
      fmemset(s, 0, cmdlen);
      s[0] = CMD_TX;
      s[2] = (UCHAR)idx;
      s[3] = (UCHAR)iwl_txq_qid(qi);
      put16(s + 4, (USHORT)(hlen + totblen));
      fl = protect ? 0UL : 2UL;                    /* ENCRYPT_DIS unless the hardware encrypts (it adds the CCMP header)  */
      if (mgmt) {
         if (!g_assoc_on || !g_ax_tlc || g_ax_mgmt)
            fl |= 1UL;                             /* CMD_RATE: explicit legacy rate (Linux iwl_mvm_use_host_rate / OpenBSD iwx_tx_fill_cmd) */
         else {
            fl |= 4UL;                             /* HIGH_PRI when firmware picks rate                       */
            rate = 0UL;
         }
      } else if (g_ax_tlc) {
         if (!protect)
            fl |= 4UL;                             /* HIGH_PRI: EAPOL handshake frames                        */
         rate = 0UL;                               /* data: the firmware's rate scaling (TLC) chooses        */
      } else {
         fl |= 1UL;
         if ((llen == 6 && blen >= 2 && body[0] == 0x88 && body[1] == 0x8E) ||
             (llen == 0 && blen >= 8 && body[6] == 0x88 && body[7] == 0x8E)) {
            fl |= 4UL;
            rate = g_mgmt_rate;                    /* AX200TLC=0: EAPOL at the lowest rate, as the firmware would */
         } else
            rate = rs_rate();                      /* AX200TLC=0: the host's ladder                          */
      }
      if (IWL_IS_AX210(g_cfg->family)) {           /* tx_cmd_gen3: len@4(2), flags@6(2), offload@8(4), dram@12(8), rate@20(4), ttl@24(8), hdr@32 */
         put16(s + 6, (USHORT)fl);
         put32(s + 8, (ULONG)offl);
         put32(s + 20, rate);
      } else {                                     /* tx_cmd_gen2: len@4(2), offload@6(2), flags@8(4), dram@12(8), rate@20(4), hdr@24 */
         put16(s + 6, offl);
         put32(s + 8, fl);
         put32(s + 20, rate);
      }
      fmemcpy(s + hdroff, hdr, hlen);
      if (llen)
         fmemcpy(s + 256, llc, llen);
      if (blen)
         fmemcpy(s + 256 + llen, body, blen);
      if (mgmt && blen >= 2 && body[0] == 3 && body[1] == 0) {
         g_addba_tx_qid = iwl_txq_qid(qi);
         g_addba_tx_idx = idx;
         g_addba_tx_fl = fl;
         g_addba_tx_rate = rate;
         g_addba_tx_pend = 1;
      }
      g_txlog[g_txlog_n & 15][0] = (USHORT)((idx << 8) | hdr[0]);   /* TXLOG: ring index, frame control, length, kind */
      g_txlog[g_txlog_n & 15][1] = (USHORT)(hlen + totblen);
      g_txlog_n++;
      return iwl_txq_kick(qi, idx, cmdlen, totblen, (USHORT)(hlen + totblen), 1);
   }
   cmdlen = (USHORT)(4 + sizeof(tx_cmd_t) + hlen + pad);
   fmemset(s, 0, cmdlen);
   s[0] = CMD_TX;
   s[2] = (UCHAR)idx;
   s[3] = (UCHAR)iwl_txq_qid(qi);
   t = (tx_cmd_t FAR *)(s + 4);
   fmemcpy(s + 4 + sizeof(tx_cmd_t), hdr, hlen);
   if (protect) {                                  /* CCMP header: PN 0..1, rsvd, key id 0 | ExtIV, PN 2..5  */
      UCHAR FAR *iv = s + 256;
      U32 pn;

      g_pn_lo++;
      pn.l = g_pn_lo;
      iv[0] = pn.b[0]; iv[1] = pn.b[1]; iv[2] = 0; iv[3] = 0x20;
      iv[4] = pn.b[2]; iv[5] = pn.b[3]; iv[6] = 0; iv[7] = 0;
      plen = 8;
      t->sec_ctl = TX_CMD_SEC_CCM;
      fmemcpy((UCHAR FAR *)t->key, (UCHAR FAR *)g_ptk, 16);
   }
   if (llen)
      fmemcpy(s + 256 + plen, llc, llen);
   if (blen)
      fmemcpy(s + 256 + plen + llen, body, blen);
   plen = (USHORT)(plen + totblen);
   len = (USHORT)(hlen + plen);
   t->len = len;
   fl = TX_CMD_FLG_ACK | TX_CMD_FLG_BT_DIS;
   if (!qos)
      fl |= TX_CMD_FLG_SEQ_CTL;                    /* the firmware numbers the frame                         */
   if (pad) {
      fl |= TX_CMD_FLG_MH_PAD;
      t->offload_assist = TX_CMD_OFFLD_PAD;
   }
   t->rts_retry_limit = RTS_DFAULT_RETRY_LIMIT;
   t->sta_id = STATION_ID;
   t->life_time = TX_CMD_LIFE_TIME_INFINITE;
   t->dram_lsb_ptr = ph + 4 + 8;                   /* the scratch area inside this tx command               */
   if (mgmt) {
      t->rate_n_flags = g_mgmt_rate;
      t->data_retry_limit = MGMT_DFAULT_RETRY_LIMIT;
      t->tid_tspec = MAX_TID_COUNT;
      t->pm_frame_timeout = (USHORT)((sub == 0x00 || sub == 0x20) ? 3 : 2);   /* (re)association request: 3 */
   } else {
      fl |= TX_CMD_FLG_STA_RATE;                   /* the rate table (LQ_CMD)                                */
      t->data_retry_limit = LOW_RETRY_LIMIT;
      t->tid_tspec = qos ? 0 : TID_NON_QOS;
   }
   t->tx_flags = fl;
   return iwl_txq_kick(qi, idx, cmdlen, plen, (USHORT)(len + (protect ? 8 : 0)), txa_bell_ok(qi));
}

int hw_mgmt_tx(UCHAR FAR *f, USHORT len)
{
   if (IWL_IS_3945(g_cfg->family))
      return iwl39_mgmt_tx(f, len);
   if (IWL_IS_DVM(g_cfg->family))
      return iwl6_mgmt_tx(f, len);
   if (len < 24 || !g_hw_ready)
      return -1;
   return tx_frame(f, 24, NULL, 0, f + 24, (USHORT)(len - 24), 0, 1);
}

int hw_data_tx(UCHAR FAR *hdr, USHORT hlen, const UCHAR FAR *llc, USHORT llen,
               const UCHAR FAR *body, USHORT blen, USHORT flags)
{
   if (IWL_IS_3945(g_cfg->family))
      return iwl39_data_tx(hdr, hlen, llc, llen, body, blen, flags);
   if (IWL_IS_DVM(g_cfg->family))
      return iwl6_data_tx(hdr, hlen, llc, llen, body, blen, flags);
   if (!g_sta_on || !g_assoc_on)
      return -1;
   return tx_frame(hdr, hlen, llc, llen, body, blen, (USHORT)((flags & HWTX_PROTECT) ? 1 : 0), 0);
}

int hw_tx_has_room(void)
{
   USHORT qi;

   if (!g_cfg || !g_hw_ready)
      return 0;
   if (IWL_IS_3945(g_cfg->family))
      return iwl39_tx_has_room();
   qi = (USHORT)((iwl_txq_present(QI_AGG) && iwl_txq_qid(QI_AGG) != 0xFFFF) ? QI_AGG : QI_BE);
   return iwl_txq_queued(qi) < TX_SLOTS - 1;
}

/* AX200: a compressed block-ack notification (COMPRESSED_BA_RES v4): the ring indices of our queue up to which the A-MPDU frames are done. */
UCHAR g_ba_dump[48], g_txr_dump[48];
USHORT g_rxrate[3][3];                           /* received frames by kind (beacon/probe response, unicast to others, rest) and modulation (CCK, OFDM, HT) */
USHORT g_txrlog[16][4], g_txrlog_n;                /* non-GEN2: per TX response: status, failure_frame/rts, media time, the word before the status */

USHORT g_tlc_n;
ULONG  g_tlc_flags, g_tlc_rate, g_tlc_amsdu, g_tlc_tid;

void iwl22_tlc_notif(UCHAR FAR *p, USHORT len)
{
   if (len < 20)
      return;
   g_tlc_n++;
   g_tlc_flags = get32(p + 4);
   g_tlc_rate  = get32(p + 8);
   g_tlc_amsdu = get32(p + 12);
   g_tlc_tid   = get32(p + 16);
}

void iwl22_ba_notif(UCHAR FAR *p, USHORT len)
{
   extern USHORT g_txa_ba;
   USHORT tc, o, qn = (USHORT)(g_aq_n ? g_aq_n : DQ_N);

   g_ba22_n++;
   fmemcpy((UCHAR FAR *)g_ba_dump, p, len < 48 ? len : 48);
   if (len < 32)
      return;
   tc = get16(p + 28);
   o = 32;                                         /* COMPRESSED_BA_RES v4 (Linux fw/api/tx.h): tfd[] starts at offset 32 (ra_tid follows it) */
   if ((ULONG)o + (ULONG)tc * 8UL > (ULONG)len)
      return;
   if (iwl_txq_present(QI_AGG) && iwl_txq_qid(QI_AGG) != 0xFFFF) {   /* the aggregation queue: free what the block ack covers */
      USHORT fl = rt_irq_save();

      if (!rt_lock_acquire(&g_hwtxlk, (USHORT)(rt_cpu_id() + 1))) {
         while (tc--) {
            if (get16(p + o) == iwl_txq_qid(QI_AGG)) {
               iwl_txq_reclaim_to(QI_AGG, (USHORT)(get16(p + o + 2) & (qn - 1)));
               g_txa_ba++;
            }
            o = (USHORT)(o + 8);
         }
         rt_lock_release(&g_hwtxlk);
      }
      rt_irq_restore(fl);
   }
}

void iwl_tx_done(UCHAR qid, UCHAR idx, UCHAR FAR *p, USHORT len)
{
   USHORT st, stoff = (USHORT)(IWL_IS_GEN2(g_cfg->family) ? 40 : 36);   /* TX_RSP v6/v7 has a longer fixed part */

   if (len < stoff + 4)
      return;
   if (IWL_IS_GEN2(g_cfg->family)) {               /* new TX API: the response carries the ring index up to which the frames are done (SSN); an A-MPDU is released by its block ack */
      extern USHORT g_txa_resp1, g_txa_ampdu_resp, g_txa_ampdu_frames;
      USHORT aggq = (USHORT)(iwl_txq_present(QI_AGG) && (USHORT)(qid & 0x7F) == iwl_txq_qid(QI_AGG));

      if (g_addba_tx_pend && (USHORT)(qid & 0x7F) == g_addba_tx_qid && (USHORT)idx == g_addba_tx_idx) {
         fmemcpy((UCHAR FAR *)g_addba_txr, p, len < 48 ? len : 48);
         g_addba_txr_n++;
         g_addba_tx_pend = 0;
      }
      fmemcpy((UCHAR FAR *)g_txr_dump, p, len < 48 ? len : 48);
      if (aggq && p[0] > 1) {
         g_tx_last_rate = get32(p + 4);
         g_txa_ampdu_resp++;
         g_txa_ampdu_frames = (USHORT)(g_txa_ampdu_frames + p[0]);
         return;
      }
      st = (USHORT)(get16(p + stoff) & TX_STATUS_MSK);
      g_tx_last_st = get16(p + stoff);
      g_tx_last_rate = get32(p + 4);
      g_tx_last_fail = p[3];
      g_tx_st_hist[(st == TX_STATUS_SUCCESS) ? 0 : (st == TX_STATUS_DIRECT_DONE) ? 1 : (st < 0x80) ? 2 : 3]++;
      if (st == TX_STATUS_SUCCESS || st == TX_STATUS_DIRECT_DONE)
         g_tx_ok++;
      else
         g_tx_fail++;
      if (p[0] == 1 && len >= (USHORT)(stoff + 8)) {
         USHORT fl = rt_irq_save();
         USHORT qn = (USHORT)((aggq && g_aq_n) ? g_aq_n : DQ_N);

         if (!rt_lock_acquire(&g_hwtxlk, (USHORT)(rt_cpu_id() + 1))) {
            iwl_txq_reclaim_to((USHORT)(aggq ? QI_AGG : QI_BE), (USHORT)(get32(p + stoff + 4) & (qn - 1)));
            if (aggq)
               g_txa_resp1++;
            rt_lock_release(&g_hwtxlk);
         }
         rt_irq_restore(fl);
      }
      return;
   }
   fmemcpy((UCHAR FAR *)g_txr_dump, p, len < 48 ? len : 48);   /* the whole TX response of the last frame (non-GEN2 path too) */
   {
      USHORT *e = g_txrlog[g_txrlog_n & 15];

      e[0] = get16(p + stoff);
      e[1] = (USHORT)((p[3] << 8) | p[2]);
      e[2] = get16(p + 8);
      e[3] = get16(p + stoff - 2);
      g_txrlog_n++;
   }
   if (p[2] == 0)
      rs_resp(p[3]);                               /* failure_rts == 0: data statistics for the rate ladder   */
   if (p[0] > 1 && iwl_txq_present(QI_AGG) && qid == iwl_txq_qid(QI_AGG)) {
      txa_tx_resp(qid, p, len);                    /* an A-MPDU: the status field is not a frame's result    */
      return;
   }
   st = (USHORT)(get16(p + stoff) & TX_STATUS_MSK);
   g_tx_last_st = get16(p + stoff);                   /* full status word                                       */
   g_tx_last_fail = p[3];                          /* failure_frame: retries that failed                     */
   g_tx_last_rate = get32(p + 4);                  /* initial_rate                                           */
   g_tx_st_hist[(st == TX_STATUS_SUCCESS) ? 0 : (st == TX_STATUS_DIRECT_DONE) ? 1 : (st < 0x80) ? 2 : 3]++;
   if (st == TX_STATUS_SUCCESS || st == TX_STATUS_DIRECT_DONE)
      g_tx_ok++;
   else
      g_tx_fail++;
   if (iwl_txq_present(QI_AGG) && qid == iwl_txq_qid(QI_AGG)) {
      txa_tx_resp(qid, p, len);
      return;
   }
   {
      USHORT fl = rt_irq_save();

      if (!rt_lock_acquire(&g_hwtxlk, (USHORT)(rt_cpu_id() + 1))) {
         iwl_tx_reclaim(qid, idx);
         rt_lock_release(&g_hwtxlk);
      }
      rt_irq_restore(fl);
   }
}

/* ---- receive ------------------------------------------------------------------------------------------------ */
void iwl_rx_phy(UCHAR FAR *p, USHORT len)
{
   if (len < sizeof(rx_phy_info_t))
      return;
   fmemcpy((UCHAR FAR *)&g_phy, p, sizeof(g_phy));
   g_phy_ok = 1;
}

/* The 802.11 header length of a received frame (for the device's two padding bytes after the header, which it inserts when
 * the header is not a multiple of four bytes long). */
static USHORT rx_hdrlen(UCHAR FAR *f)
{
   USHORT n;

   if (((f[0] >> 2) & 3) == 1)                    /* control: not expected with padding                      */
      return 10;
   n = 24;
   if (((f[0] >> 2) & 3) == 2) {                  /* data                                                   */
      if ((f[1] & 3) == 3)
         n += 6;                                  /* four addresses                                         */
      if (f[0] & 0x80)
         n += 2;                                  /* QoS                                                    */
   }
   if ((f[1] & 0x80) && (((f[0] >> 2) & 3) != 2 || (f[0] & 0x80)))
      n += 4;                                     /* HT control                                             */
   return n;
}

/* Multi-queue receive (9000/22000: 48B v1 desc; AX210: 64B v3 desc):
 * Common header: mpdu_len @0, mac_flags2 @3 (0x20 pad, 0x40 A-MSDU), status @12.
 * v1 (9000/22000): rate @28, energy A/B @32/33, channel @34, gp2 @36, frame @48.
 * v3 (AX210):      rate @36, energy A/B @40/41, channel @42, gp2 @44, frame @64. */
UCHAR g_rxd[2][72];                              /* the first bad (0) and good (1) multi-queue descriptor + frame start */
UCHAR g_rxd_set[2];

/* Rate of the received data frames (firmware rate_n_flags v2 at byte 28 of the descriptor, 9000 / AX200 layout):
 * g_rxm[modulation 0 CCK, 1 OFDM, 2 HT, 3 VHT, 4 HE][streams 1, 2][mcs 0..11]; and the retry bit / A-MPDU share. */
ULONG  g_rxm[5][2][12], g_rxd_n, g_rxd_retry, g_rxd_ampdu;

void iwl_rx_mpdu_mq(UCHAR FAR *p, USHORT len)
{
   USHORT dsz = (USHORT)(IWL_IS_AX210(g_cfg->family) ? 64 : 48);
   USHORT bc, st, fl = 0, hl, i;
   int    a, b, r;
   UCHAR FAR *f;

   if (len < dsz + 24)
      return;
   bc = get16(p);
   st = get16(p + 12);
   if (bc < 24 || (ULONG)dsz + (ULONG)bc > (ULONG)len)
      return;
   if (p[dsz] == 0xD0 || p[dsz] == 0xE0) {         /* raw Action / Action-No-Ack capture before any filtering */
      UCHAR *ra = g_rxact[g_rxact_n & 7];
      USHORT boff = (USHORT)(24 + ((p[3] & 0x20) ? 2 : 0));
      USHORT bl = (bc > boff) ? (USHORT)(bc - boff) : 0;

      if (bl > 9)
         bl = 9;
      rt_setmem((PVOID)ra, 0, 22);
      put16((UCHAR FAR *)ra + 0, bc);
      put16((UCHAR FAR *)ra + 2, st);
      ra[4] = p[3];
      ra[5] = p[dsz];
      ra[6] = p[dsz + 1];
      fmemcpy((UCHAR FAR *)ra + 7, p + dsz + 10, 6);
      if (bl)
         fmemcpy((UCHAR FAR *)ra + 13, p + dsz + boff, bl);
      g_rxact_n++;
   }
   g_rx_mpdu++;
   {
      USHORT w = (USHORT)((!(st & 0x0001) || !(st & 0x0002)) ? 0 : 1);

      if (!g_rxd_set[w]) {
         g_rxd_set[w] = 1;
         fmemcpy((UCHAR FAR *)g_rxd[w], p, 72);
      }
   }
   if (!(st & 0x0001) || !(st & 0x0002)) {
      g_rx_crc++;
      return;
   }
   f = p + dsz;
   if (p[3] & 0x20) {                              /* remove the padding that follows the header (and the CCMP header) */
      hl = rx_hdrlen(f);
      if ((st & 0x0700) == 0x0200)
         hl += 8;
      if ((USHORT)(hl + 2) > bc)
         return;
      for (i = hl; i > 0; i--)
         f[i + 1] = f[i - 1];
      f += 2;
      bc -= 2;
   }
   if ((f[1] & 0x40) && (st & 0x0700) == 0x0200) {
      if (!(st & 0x0040) || !(st & 0x0800)) {       /* MIC not verified / not decrypted                         */
         g_rx_decfail++;
         return;
      }
      fl |= RXF_DECRYPTED;
      if (g_rx_lnf & 0x04000000UL)                 /* FH_RSCSR_RADA_EN: the hardware removed the MIC (Linux RX_FLAG_MIC_STRIPPED) */
         fl |= RXF_MIC_STRIPPED;
   }
   if (!IWL_IS_AX210(g_cfg->family) && (f[0] & 0x0C) == 0x08 && !(f[4] & 1)) {   /* unicast data frame */
      ULONG rf = get32(p + 28);
      USHORT md = (USHORT)((rf >> 8) & 7), mc = (USHORT)(rf & 0x0F);

      g_rxd_n++;
      if (f[1] & 0x08)
         g_rxd_retry++;
      if (get16(p + 5) & 0x20)                      /* phy_info (packed descriptor: byte 5) IWL_RX_MPDU_PHY_AMPDU */
         g_rxd_ampdu++;
      if (md < 5 && mc < 12)
         g_rxm[md][(rf >> 4) & 1][mc]++;
   }
   if (IWL_IS_AX210(g_cfg->family)) {
      a = p[40];
      b = p[41];
      a = a ? -a : -256;
      b = b ? -b : -256;
      r = a > b ? a : b;
      sta_rx_frame(f, bc, p[42], (short)r, fl, get32(p + 44));
   } else {
      a = p[32];
      b = p[33];
      a = a ? -a : -256;
      b = b ? -b : -256;
      r = a > b ? a : b;
      sta_rx_frame(f, bc, p[34], (short)r, fl, get32(p + 36));
   }
}

/* REPLY_RX_MPDU: { USHORT byte_count; USHORT reserved; frame[byte_count]; ULONG status } */
void iwl_rx_mpdu(UCHAR FAR *p, USHORT len)
{
   USHORT bc, fl = 0;
   ULONG  st, e;
   int    a, b, c, r;
   UCHAR FAR *f;

   if (len < 8)
      return;
   bc = get16(p);
   if (bc < 24 || (USHORT)(bc + 8) > len)
      return;
   g_rx_mpdu++;
   f = p + 4;
   st = get32(f + bc);
   if (!(st & RX_MPDU_RES_STATUS_CRC_OK) || !(st & RX_MPDU_RES_STATUS_OVERRUN_OK)) {
      g_rx_crc++;
      return;
   }
   if ((f[1] & 0x40) && (st & RX_MPDU_RES_STATUS_SEC_ENC_MSK) == RX_MPDU_RES_STATUS_SEC_CCM_ENC) {
      if (!(st & RX_MPDU_RES_STATUS_MIC_OK)) {
         g_rx_decfail++;
         return;
      }
      fl |= RXF_DECRYPTED;
   }
   if (!g_phy_ok) {
      g_rx_nophy++;
      return;
   }
   if (g_phy.cfg_phy_cnt > 20) {
      g_rx_phybig++;
      return;
   }
   e = g_phy.non_cfg_phy[1];                       /* energy per antenna (A, B, C), positive dBm below 0     */
   a = (int)(e & 0xFFUL);
   b = (int)((e >> 8) & 0xFFUL);
   c = (int)((e >> 16) & 0xFFUL);
   a = a ? -a : -256;
   b = b ? -b : -256;
   c = c ? -c : -256;
   r = a > b ? a : b;
   r = r > c ? r : c;
   {
      ULONG rf = g_phy.rate_n_flags;
      int   kd = (f[0] == 0x80 || f[0] == 0x50) ? 0 : ((bc >= 10 && !(f[4] & 1)) ? 1 : 2);
      int   md = (rf & 0x100UL) ? 2 : ((rf & 0x200UL) ? 0 : 1);

      g_rxrate[kd][md]++;
   }
   sta_rx_frame(f, bc, (UCHAR)g_phy.channel, (short)r, fl, g_phy.system_timestamp);
}
