/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * iwl_mvm.c - the firmware conversation of the iwlwifi "mvm" operation mode (7000/8000/9000 firmware):
 * bring-up (INIT image for NVM and calibration, then the runtime image), firmware paging, the global commands
 * (antennas, PHY configuration, Bluetooth coexistence, DQA, the auxiliary station, PHY context, power, regulatory,
 * scan configuration), the dispatch of everything the firmware sends, and the status lines.
 *
 * Port of OpenBSD if_iwm.c (ISC): iwm_preinit/iwm_run_init_mvm_ucode/iwm_init_hw/iwm_load_ucode_wait_alive/
 * iwm_save_fw_paging/iwm_send_paging_cmd/iwm_rx_pkt, cross-checked with Linux iwlwifi mvm/fw.c and mvm/ops.c.
 */
#include "iwl.h"

USHORT g_hw_ready, g_hw_failed, g_hw_state;
UCHAR  g_hw_mac[6], g_hw_nss = 1;
USHORT g_init_complete, g_calib_complete;
USHORT g_alive_len;                             /* length of the ALIVE notification (22000 family)           */
UCHAR  g_alive_hdr[16];
static USHORT g_unhandled, g_last_unhandled, g_fw_errors_seen;
static USHORT g_unh_qid, g_unh_idx, g_unh_len, g_unh_by[256];
static UCHAR  g_unh_d[24];
static ULONG  g_last_fw_err, g_last_fw_err_cmd;

/* ---- antennas --------------------------------------------------------------------------------------- */
UCHAR iwl_valid_tx_ant(void)
{
   UCHAR a;

   if (g_cfg && IWL_IS_DVM(g_cfg->family))
      return g_nvm_tx_ant ? g_nvm_tx_ant : (UCHAR)ANT_A;
   a = (UCHAR)((g_fw.phy_config >> FW_PHY_CFG_TX_CHAIN_POS) & 0xF);
   if (g_nvm_tx_ant)
      a &= g_nvm_tx_ant;
   return a ? a : (UCHAR)ANT_A;
}

UCHAR iwl_valid_rx_ant(void)
{
   UCHAR a;

   if (g_cfg && IWL_IS_DVM(g_cfg->family))
      return g_nvm_rx_ant ? g_nvm_rx_ant : (UCHAR)ANT_A;
   a = (UCHAR)((g_fw.phy_config >> FW_PHY_CFG_RX_CHAIN_POS) & 0xF);
   if (g_nvm_rx_ant)
      a &= g_nvm_rx_ant;
   return a ? a : (UCHAR)ANT_A;
}

static int send_tx_ant(void)
{
   static UCHAR b[4];

   put32((UCHAR FAR *)b, (ULONG)iwl_valid_tx_ant());
   return iwl_cmd1(CMD_TX_ANT_CONFIGURATION, (UCHAR FAR *)b, 4);
}

/* HR1 (AX101, rf_type 0x10C): 1x1 SISO with TX antenna diversity (Linux cfg/rf-hr.c: tx_with_siso_diversity). */
static int is_hr1_siso(void)
{
   return ((g_hw_rf_id & 0x00FFF000UL) >> 12) == 0x10CUL;
}

static int send_phy_cfg(USHORT type)
{
   static UCHAR b[28];                           /* v1: 12 bytes; v3 (fw 77): +16-byte phy_specific_cfg    */
   ULONG pc = g_fw.phy_config;
   USHORT sz = (USHORT)(g_cmdver[CV_PHYCFG] >= 3 ? 28 : 12);

   if (g_nvm_tx_ant || g_nvm_rx_ant) {           /* Linux iwl_mvm_get_phy_config: intersect with valid NVM antennas */
      ULONG m = ~((0xFUL << FW_PHY_CFG_TX_CHAIN_POS) | (0xFUL << FW_PHY_CFG_RX_CHAIN_POS));

      m |= ((ULONG)iwl_valid_tx_ant() << FW_PHY_CFG_TX_CHAIN_POS) |
           ((ULONG)iwl_valid_rx_ant() << FW_PHY_CFG_RX_CHAIN_POS);
      pc &= m;
   }
   fmemset((UCHAR FAR *)b, 0, sizeof(b));
   put32((UCHAR FAR *)b + 0, pc);
   put32((UCHAR FAR *)b + 4, g_fw.img[type].flow_trigger);
   put32((UCHAR FAR *)b + 8, g_fw.img[type].event_trigger);
   return iwl_cmd1(CMD_PHY_CONFIGURATION, (UCHAR FAR *)b, sz);
}

/* ---- smart FIFO ------------------------------------------------------------------------------------- */
int iwl_send_sf(ULONG state, USHORT assoc)
{
   static sf_cfg_cmd_t c;
   static const ULONG def[5][2]  = { { 400, 160 }, { 400, 160 }, { 400, 160 }, { 400, 160 }, { 400, 160 } };
   static const ULONG full[5][2] = { { 2016, 320 }, { 2016, 320 }, { 10016, 2016 }, { 2016, 320 }, { 2016, 320 } };
   USHORT i;

   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   c.state = state;
   c.watermark[0] = 4096;                          /* SF_LONG_DELAY_ON: IWM_SF_W_MARK_SCAN                  */
   c.watermark[1] = assoc ? (g_jht && g_jht_mcs[1] && g_hw_nss >= 2 ? 8192UL : 4096UL) : 8192UL;   /* FULL_ON */
   for (i = 0; i < 5; i++) {
      c.long_delay_timeouts[i][0] = 1000000UL;      /* IWM_SF_LONG_DELAY_AGING_TIMER                          */
      c.long_delay_timeouts[i][1] = 1000000UL;
      c.full_on_timeouts[i][0] = assoc ? full[i][0] : def[i][0];
      c.full_on_timeouts[i][1] = assoc ? full[i][1] : def[i][1];
   }
   return iwl_cmd1(CMD_REPLY_SF_CFG, (UCHAR FAR *)&c, sizeof(c));
}

/* ---- PHY context (one: id 0, color 0) ----------------------------------------------------------------- */
int iwl_send_phy_ctxt(USHORT action, UCHAR ch, UCHAR cs, UCHAR cd, UCHAR width, UCHAR ctrl)
{
   static phy_ctx_cmd_uhb_t u;
   static phy_ctx_cmd_t c;
   ULONG rx = ((ULONG)iwl_valid_rx_ant() << PHY_RX_CHAIN_VALID_POS) | ((ULONG)cs << PHY_RX_CHAIN_CNT_POS) |
              ((ULONG)cd << PHY_RX_CHAIN_MIMO_CNT_POS);
   UCHAR band = (UCHAR)(ch > 14 ? PHY_BAND_5 : PHY_BAND_24);

   if (g_cmdver[CV_PHY] >= 3) {                    /* firmware 77: PHY_CONTEXT_CMD v3/v4: id, action, channel info (8 bytes), lmac_id, rxchain_info, dsp_cfg_flags, reserved */
      static UCHAR p3[32], rl[32];
      int rc;

      fmemset((UCHAR FAR *)p3, 0, sizeof(p3));
      put32((UCHAR FAR *)p3, ID_AND_COLOR(0, 0));
      put32((UCHAR FAR *)p3 + 4, (ULONG)action);
      put32((UCHAR FAR *)p3 + 8, (ULONG)ch);
      p3[12] = band; p3[13] = width; p3[14] = ctrl;
      if (!g_cmdver[CV_RLC])
         put32((UCHAR FAR *)p3 + 20, rx);
      rc = iwl_cmd1(CMD_PHY_CONTEXT, (UCHAR FAR *)p3, sizeof(p3));
      if (rc || g_cmdver[CV_RLC] != 2)
         return rc;
      fmemset((UCHAR FAR *)rl, 0, sizeof(rl));        /* RLC_CONFIG_CMD v2: phy_id, rx_chain_info, ... */
      put32((UCHAR FAR *)rl + 4, rx);
      return iwl_cmd1(WIDE_ID(DATA_PATH_GROUP, 0x08), (UCHAR FAR *)rl, sizeof(rl));
   }
   if (FW_CAPA(CAPA_ULTRA_HB_CHANNELS)) {         /* the wider channel-info layout                          */
      fmemset((UCHAR FAR *)&u, 0, sizeof(u));
      u.id_and_color = ID_AND_COLOR(0, 0);
      u.action = (ULONG)action;
      u.ci.channel = ch;
      u.ci.band = band;
      u.ci.width = width;
      u.ci.ctrl_pos = ctrl;
      u.txchain_info = iwl_valid_tx_ant();
      u.rxchain_info = rx;
      return iwl_cmd1(CMD_PHY_CONTEXT, (UCHAR FAR *)&u, sizeof(u));
   }
   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   c.id_and_color = ID_AND_COLOR(0, 0);
   c.action = (ULONG)action;
   c.ci.band = band;
   c.ci.channel = ch;
   c.ci.width = width;
   c.ci.ctrl_pos = ctrl;
   c.txchain_info = iwl_valid_tx_ant();
   c.rxchain_info = rx;
   return iwl_cmd1(CMD_PHY_CONTEXT, (UCHAR FAR *)&c, sizeof(c));
}

/* ---- power: constantly awake (CAM); no power save at all in this version ------------------------------ */
int iwl_send_power(void)
{
   static device_power_cmd_t d;

   d.flags = g_powersave ? DEVICE_POWER_FLAGS_POWER_SAVE_ENA_MSK : 0;   /* 0: continuously aware mode (CAM)    */
   d.reserved = 0;
   return iwl_cmd1(CMD_POWER_TABLE, (UCHAR FAR *)&d, sizeof(d));
}

/* ---- time quotas: the whole schedule for our binding (firmware without dynamic quota) ----------------- */
int iwl_send_quota(USHORT running)
{
   static quota_t q[MAX_BINDINGS];
   USHORT i, v1 = (USHORT)!FW_API(API_QUOTA_LOW_LATENCY);

   if (FW_CAPA(CAPA_DYNAMIC_QUOTA))
      return 0;
   fmemset((UCHAR FAR *)q, 0, sizeof(q));
   for (i = 0; i < MAX_BINDINGS; i++)
      q[i].id_and_color = FW_CTXT_INVALID;
   q[0].id_and_color = ID_AND_COLOR(0, 0);         /* binding 0 = PHY context 0                              */
   q[0].quota = running ? (ULONG)MAX_QUOTA : 0UL;
   if (v1) {                                       /* v1: 12-byte entries                                    */
      static UCHAR b[MAX_BINDINGS * 12];

      for (i = 0; i < MAX_BINDINGS; i++) {
         put32((UCHAR FAR *)b + i * 12, q[i].id_and_color);
         put32((UCHAR FAR *)b + i * 12 + 4, q[i].quota);
         put32((UCHAR FAR *)b + i * 12 + 8, q[i].max_duration);
      }
      return iwl_cmd1(CMD_TIME_QUOTA, (UCHAR FAR *)b, sizeof(b));
   }
   return iwl_cmd1(CMD_TIME_QUOTA, (UCHAR FAR *)q, sizeof(q));
}

/* ---- auxiliary station (scanning), Bluetooth, regulatory ------------------------------------------------- */
static int add_aux_sta(void)
{
   static add_sta_cmd_t c;
   ULONG st = ADD_STA_SUCCESS;
   USHORT qid = (USHORT)(FW_CAPA(CAPA_DQA_SUPPORT) ? DQA_AUX_QUEUE : LEGACY_AUX_QUEUE);
   static const ULONG qbit[16] = { 1UL, 2UL, 4UL, 8UL, 0x10UL, 0x20UL, 0x40UL, 0x80UL, 0x100UL, 0x200UL, 0x400UL,
                                   0x800UL, 0x1000UL, 0x2000UL, 0x4000UL, 0x8000UL };
   int rc;

   if (!IWL_IS_GEN2(g_cfg->family) && iwl_enable_txq(AUX_STA_ID, qid, TX_FIFO_MCAST, MAX_TID_COUNT))
      return -1;
   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   c.sta_id = AUX_STA_ID;
   if (FW_API(API_STA_TYPE))
      c.station_type = STA_AUX_ACTIVITY;
   c.mac_id_n_color = ID_AND_COLOR(MAC_INDEX_AUX, 0);
   if (!IWL_IS_GEN2(g_cfg->family))               /* gen2/gen3: queues are created by a command, after the station exists */
      c.tfd_queue_msk = qbit[qid];
   c.tid_disable_tx = 0xFFFF;
   rc = iwl_cmd_status(CMD_ADD_STA, (UCHAR FAR *)&c, (USHORT)(FW_API(API_STA_TYPE) ? sizeof(c) : ADD_STA_CMD_V7_SIZE), &st);
   if (rc == 0 && (st & 0xFF) != ADD_STA_SUCCESS)
      rc = -2;
   if (rc == 0 && IWL_IS_GEN2(g_cfg->family)) {
      USHORT q;

      if (iwl22_txq_alloc(AUX_STA_ID, MAX_TID_COUNT, 16, &q))   /* the auxiliary station's queue, 16 descriptors */
         rc = -3;
   }
   return rc;
}

UCHAR g_btmode = 3;                                    /* PROTOCOL.INI BTCOEX = n: 0 disable, 1 NW, 2 BT, 3 WIFI (default), 4 do not send the command (diagnostic) */

static int send_bt_init(void)
{
   static bt_coex_cmd_t c;

   if (g_btmode == 4)
      return 0;
   c.mode = (ULONG)g_btmode;
   c.enabled_modules = (IWL_IS_GEN2(g_cfg->family) || g_btmode == 0) ? 0UL : BT_COEX_HIGH_BAND_RET;   /* iwx enables no module on 22000/AX210; Linux sends 0 with BT_COEX_DISABLE */
   return iwl_cmd1(CMD_BT_CONFIG, (UCHAR FAR *)&c, sizeof(c));
}

/* "ZZ": the world regulatory domain; with LAR the firmware then follows the country it hears in beacons. */
static int send_mcc(void)
{
   static mcc_update_cmd_t c;

   if (g_cfg->family == IWL_FAM_8000 && !g_nvm_lar)
      return 0;
   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   c.mcc = (USHORT)(('Z' << 8) | 'Z');
   c.source_id = (UCHAR)((FW_API(API_WIFI_MCC_UPDATE) || FW_CAPA(CAPA_LAR_MULTI_MCC)) ? MCC_SOURCE_GET_CURRENT
                                                                                    : MCC_SOURCE_OLD_FW);
   return iwl_cmd(CMD_MCC_UPDATE, (UCHAR FAR *)&c,
                  (USHORT)(FW_CAPA(CAPA_LAR_SUPPORT_V3) ? sizeof(c) : MCC_UPDATE_CMD_V1_SIZE),
                  (UCHAR FAR *)0, 0, CMDF_WANT_RESP);
}

/* ---- firmware paging (the CPU2 image lives in host memory; 8000 family) ------------------------------------ */
static DMA    g_pg[NUM_OF_FW_PAGING_BLOCKS];
static USHORT g_pg_nblk, g_pg_last;

static int setup_paging(void)
{
   static UCHAR cmd[12 + NUM_OF_FW_PAGING_BLOCKS * 4];
   fwimg_t *im = &g_fw.img[UCODE_REGULAR];
   USHORT  sec, i, pages;
   ULONG   off = 0;

   if (!im->paging_size)
      return 0;
   for (sec = 0; sec < im->nsec; sec++)
      if (im->sec[sec].devoff == PAGING_SEPARATOR_SECTION)
         break;
   sec++;
   if (sec + 1 >= im->nsec) {
      dd_err("paging: CSS or paging section missing", (ULONG)sec);
      return -1;
   }
   pages = (USHORT)(im->paging_size >> PAGE_2_EXP_SIZE);
   g_pg_nblk = (USHORT)(((pages - 1) >> 3) + 1);
   g_pg_last = (USHORT)(pages - ((g_pg_nblk - 1) << 3));
   if (g_pg_nblk + 1 > NUM_OF_FW_PAGING_BLOCKS)
      return -2;
   if (!g_pg[0].phys) {                            /* first bring-up: CSS block + paging blocks              */
      if (dma_big_alloc((ULONG)FW_PAGING_SIZE, 4096, &g_pg[0]) != 0)
         return -3;
      for (i = 1; i <= g_pg_nblk; i++)
         if (dma_big_alloc(PAGING_BLOCK_SIZE, 4096, &g_pg[i]) != 0)
            return -3;
   }
   /* CSS: the section right after the separator */
   if (blob_read(&g_fwblob, im->sec[sec].off, g_pg[0].va,
                 (USHORT)(im->sec[sec].len < FW_PAGING_SIZE ? im->sec[sec].len : FW_PAGING_SIZE)))
      return -4;
   sec++;
   for (i = 1; i <= g_pg_nblk; i++) {
      USHORT n = (i < g_pg_nblk) ? (USHORT)PAGING_BLOCK_SIZE : (USHORT)(g_pg_last << PAGE_2_EXP_SIZE);

      if (off + n > im->sec[sec].len)
         n = (USHORT)(im->sec[sec].len - off);
      if (blob_read(&g_fwblob, im->sec[sec].off + off, g_pg[i].va, n))
         return -4;
      off += n;
   }
   fmemset((UCHAR FAR *)cmd, 0, sizeof(cmd));
   put32((UCHAR FAR *)cmd, PAGING_CMD_IS_SECURED | PAGING_CMD_IS_ENABLED | (ULONG)g_pg_last);
   put32((UCHAR FAR *)cmd + 4, (ULONG)BLOCK_2_EXP_SIZE);
   put32((UCHAR FAR *)cmd + 8, (ULONG)g_pg_nblk);
   for (i = 0; i <= g_pg_nblk; i++)
      put32((UCHAR FAR *)cmd + 12 + i * 4, g_pg[i].phys >> PAGE_2_EXP_SIZE);
   return iwl_cmd1(WIDE_ID(LONG_GROUP, CMD_FW_PAGING_BLOCK), (UCHAR FAR *)cmd, sizeof(cmd));
}

/* ---- notifications and answers --------------------------------------------------------------------------- */
void iwl_rx_pkt(USHORT code, UCHAR qid, UCHAR idx, UCHAR FAR *p, USHORT len)
{
   if (g_cfg && IWL_IS_DVM(g_cfg->family)) {
      iwl6_rx_pkt(code, qid, idx, p, len);
      return;
   }
   (void)idx;
   switch (code) {
   case CMD_ALIVE:
      if (IWL_IS_GEN2(g_cfg->family) && len >= 68) {   /* mvm_alive_resp v3..v6: status, flags, lmac (48B x 2), umac (16B), sku_id (12B @116), imr (16B @128) */
         g_alive_len = len;
         g_err_table = get32(p + 20);
         g_sched_base = get32(p + 40);
         g_umac_err_table = get32(p + (len == 68 ? 60 : 108));
         if (len >= 128) {
            g_sku_id[0] = get32(p + 116);
            g_sku_id[1] = get32(p + 120);
            g_sku_id[2] = get32(p + 124);
         } else {
            g_sku_id[0] = g_sku_id[1] = g_sku_id[2] = 0UL;
         }
         g_alive_ok = (USHORT)(get16(p) == 0xCAFE);
         fmemcpy((UCHAR FAR *)g_alive_hdr, p, 16);
      } else if (len == sizeof(alive_v3_t)) {
         alive_v3_t FAR *a = (alive_v3_t FAR *)p;

         g_err_table = a->error_event_table_ptr;
         g_umac_err_table = a->error_info_addr;
         g_sched_base = a->scd_base_ptr;
         g_alive_ok = (USHORT)(a->status == ALIVE_STATUS_OK);
      } else if (len == sizeof(alive_v2_t)) {
         alive_v2_t FAR *a = (alive_v2_t FAR *)p;

         g_err_table = a->v1.error_event_table_ptr;
         g_umac_err_table = a->error_info_addr;
         g_sched_base = a->v1.scd_base_ptr;
         g_alive_ok = (USHORT)(a->v1.status == ALIVE_STATUS_OK);
      } else if (len == sizeof(alive_v1_t)) {
         alive_v1_t FAR *a = (alive_v1_t FAR *)p;

         g_err_table = a->error_event_table_ptr;
         g_sched_base = a->scd_base_ptr;
         g_alive_ok = (USHORT)(a->status == ALIVE_STATUS_OK);
      } else
         dd_err("ALIVE of unknown length", (ULONG)len);
      g_alive = 1;
      break;
   case CMD_CALIB_RES_NOTIF_PHY_DB:
      iwl_phydb_store(p, len);
      g_calib_complete = 1;
      break;
   case CMD_INIT_COMPLETE_NOTIF:
      g_init_complete = 1;
      break;
   case CMD_STATISTICS_NOTIF:                     /* sent every few hundred ms; not used                    */
   case CMD_MCC_CHUB_UPDATE:                      /* the regulatory domain the firmware settled on          */
   case CMD_MFUART_LOAD_NOTIF:
   case CMD_DEBUG_LOG_MSG:
   case WIDE_ID(SYSTEM_GROUP, 0xFF):              /* RFI_DEACTIVATE_NOTIF / FSEQ_VER_MISMATCH               */
      break;
   case CMD_REPLY_RX_PHY:
      iwl_rx_phy(p, len);
      break;
   case CMD_REPLY_RX_MPDU:
      if (g_cfg->family >= IWL_FAM_9000)
         iwl_rx_mpdu_mq(p, len);
      else
         iwl_rx_mpdu(p, len);
      break;
   case 0xC2:                                     /* BAR_FRAME_RELEASE (fw/api/rx.h): advance RX BA reorder window */
      if (len >= 8) {
         ULONG st = get32(p), bi = get32(p + 4);
         UCHAR sta = (UCHAR)((st >> 4) & 0x1FUL), tid = (UCHAR)(st & 0x0FUL);

         if (sta == STATION_ID && tid < 8)
            sta_ba_release(tid, (USHORT)(bi & 0x0FFFUL));
      }
      break;
   case CMD_BA_NOTIF:
      if (IWL_IS_GEN2(g_cfg->family))
         iwl22_ba_notif(p, len);
      else
         txa_ba_notif(p, len);
      break;
   case CMD_TX:
      iwl_tx_done(qid, idx, p, len);
      break;
   case CMD_MISSED_BEACONS_NOTIF:
      if (len >= sizeof(missed_beacons_notif_t) &&
          ((missed_beacons_notif_t FAR *)p)->consec_missed_beacons_since_last_rx > 24UL)
         sta_lost();                               /* about 2.5 s without a beacon from the AP               */
      break;
   case CMD_SCAN_OFFLOAD_COMPLETE:
   case CMD_SCAN_ITERATION_COMPLETE:
      iwl_scan_done();                            /* LMAC scan                                              */
      break;
   case WIDE_ID(0, CMD_SCAN_COMPLETE_UMAC):
   case WIDE_ID(0, CMD_SCAN_ITERATION_COMPLETE_UMAC):
   case WIDE_ID(LONG_GROUP, CMD_SCAN_COMPLETE_UMAC):
   case WIDE_ID(LONG_GROUP, CMD_SCAN_ITERATION_COMPLETE_UMAC):
      iwl_scan_done();
      break;
   case CMD_TIME_EVENT_NOTIF:
      iwl_te_notif(p, len);
      break;
   case CMD_REPLY_ERROR:
      if (len >= sizeof(error_resp_t)) {
         g_fw_errors_seen++;
         g_last_fw_err = ((error_resp_t FAR *)p)->error_type;
         g_last_fw_err_cmd = ((error_resp_t FAR *)p)->cmd_id;
         dd_err("firmware reports an error for command", g_last_fw_err_cmd);
      }
      break;
   case WIDE_ID(REGULATORY_AND_NVM_GROUP, CMD_PNVM_INIT_COMPLETE):
      g_pnvm_complete = 1;
      break;
   case WIDE_ID(DATA_PATH_GROUP, 0xF5):           /* RX_NO_DATA_NOTIF (PHY/MU-MIMO monitor, informational)  */
      break;
   case WIDE_ID(DATA_PATH_GROUP, 0xF7):           /* TLC_MNG_UPDATE_NOTIF                                   */
      iwl22_tlc_notif(p, len);
      break;
   case WIDE_ID(DATA_PATH_GROUP, 0xF8):           /* undocumented AX210 fw 77 notification                  */
      break;
   case WIDE_ID(PHY_OPS_GROUP, CMD_CT_KILL_NOTIF):
      dd_err("the adapter is at its critical temperature", (ULONG)get16(p));
      g_fw_error++;
      break;
   default:
      if (qid & 0x80) {                            /* an unsolicited notification we do not use              */
         g_unhandled++;
         g_last_unhandled = code;
         g_unh_qid = qid;
         g_unh_idx = idx;
         g_unh_len = len;
         fmemcpy((UCHAR FAR *)g_unh_d, p, (USHORT)(len < 24 ? len : 24));
         if (code < 256 && g_unh_by[code] < 0xFFFF)
            g_unh_by[code]++;
      }
      break;
   }
}

/* ---- bring-up ------------------------------------------------------------------------------------------- */
static void step(USHORT n)
{
   g_hw_state = n;
   tcom('['); tcom('i'); th8((UCHAR)n); tcom(']');
}

static int fail(const char *what, ULONG v)
{
   dd_err(what, v);
   if (g_fw_error)
      iwl_dump_fw_error();
   g_hw_failed = 1;
   return -1;
}

/* 8000 family: the revision register has a new layout, and the C step is read from the AUX bus (iwm_attach) */
static void read_hw_rev(void)
{
   g_hw_rev = iwl_rd(CSR_HW_REV);
   g_hw_rf_id = (g_cfg->family >= IWL_FAM_9000) ? iwl_rd(CSR_HW_RF_ID) : 0UL;
   if (g_cfg->family < IWL_FAM_8000)
      return;
   g_hw_rev = (g_hw_rev & 0xFFF0UL) | ((((g_hw_rev << 2) >> 2) & 3UL) << 2);
   if (IWL_IS_GEN2(g_cfg->family))                /* 22000 / AX210 do not use the 8000-family AUX C-step probe */
      return;
   if (iwl_prepare_card_hw())
      return;
   iwl_set(CSR_GP_CNTRL, CSR_GP_CNTRL_REG_FLAG_INIT_DONE);
   dd_iodelay(2);
   if (!iwl_poll(CSR_GP_CNTRL, CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY, CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY, 25000))
      return;
   if (iwl_nic_lock()) {
      ULONG st;

      iwl_prph_wr(PRPH_WFPM_CTRL_REG, iwl_prph_rd(PRPH_WFPM_CTRL_REG) | PRPH_ENABLE_WFPM);
      st = (iwl_prph_rd(PRPH_AUX_MISC_REG) >> PRPH_HW_STEP_LOCATION_BITS) & 0xFUL;
      if (st == 3UL)
         g_hw_rev = (g_hw_rev & 0xFFFFFFF3UL) | (2UL << 2);   /* SILICON_C_STEP                             */
      iwl_nic_unlock();
   }
}

static int run_init_image(void)
{
   ULONG t0;
   int   rc;

   g_init_complete = g_calib_complete = 0;
   iwl_phydb_reset();
   if ((rc = iwl_load_ucode(UCODE_INIT)) != 0)
      return fail("the INIT firmware did not start (code: 2 family, 3 load, 4 no ALIVE)", (ULONG)(USHORT)(-rc));
   if (iwl_post_alive())
      return fail("post-ALIVE setup failed (INIT)", 0UL);
   step(0x10);
   if (g_cfg->family < IWL_FAM_8000 && send_bt_init())
      return fail("Bluetooth coexistence command failed", 0UL);
   if (iwl_nvm_init())
      return fail("the NVM could not be read", 0UL);
   step(0x11);
   if (iwl_send_sf(SF_INIT_OFF, 0) || send_tx_ant() || send_phy_cfg(UCODE_INIT))
      return fail("INIT configuration commands failed", 0UL);
   step(0x12);
   t0 = dd_ms();
   while (!(g_init_complete && g_calib_complete)) {   /* the firmware calibrates, sends PHY DB sections      */
      USHORT one = 1;

      hw_wait(&g_init_complete, 100);
      if (g_fw_error)
         return fail("firmware error during calibration", g_err_table);
      if ((long)(dd_ms() - t0) > 2000L)
         return fail("no INIT_COMPLETE from the firmware", (ULONG)((g_init_complete << 1) | g_calib_complete));
      (void)one;
   }
   return 0;
}

/* The unified (22000 family) firmware: start the runtime image, INIT_EXTENDED_CFG_CMD (NVM phase), NVM contents (first run only), NVM_ACCESS_COMPLETE, wait for
 * INIT_COMPLETE_NOTIF. Returns 0, or the result of fail(). */
static int ax200_unified(USHORT read_nvm)
{
   static UCHAR ic[4], nc[4];
   ULONG t0, init_fl = 2UL;                        /* init_flags = BIT(IWL_INIT_NVM)                            */
   int   rc, siso = is_hr1_siso();

   if ((rc = iwl_load_ucode(UCODE_REGULAR)) != 0)
      return fail("the AX200/AX210 firmware did not start (code: 3 load, 4 no ALIVE, 5 context information)", (ULONG)(USHORT)(-rc));
   if (IWL_IS_AX210(g_cfg->family)) {
      extern USHORT g_pnvm_fail;

      step(0x2F);
      if (iwl22_load_pnvm())
         return fail("AX210: PNVM load failed", (ULONG)g_pnvm_fail);
   }
   step(0x30);
   if (siso)
      init_fl |= 4UL;                              /* BIT(IWL_INIT_PHY): HR1 (AX101) tx_with_siso_diversity     */
   put32((UCHAR FAR *)ic, init_fl);
   if (iwl_cmd1(WIDE_ID(SYSTEM_GROUP, 3), (UCHAR FAR *)ic, 4))
      return fail("AX200: INIT_EXTENDED_CFG_CMD failed", 0UL);
   step(0x31);
   g_init_complete = 0;
   put32((UCHAR FAR *)nc, 0UL);                    /* NVM_ACCESS_COMPLETE (REGULATORY_AND_NVM_GROUP 0x0C)      */
   if (iwl_cmd1(WIDE_ID(0x0C, 0), (UCHAR FAR *)nc, 4))
      return fail("AX200: NVM_ACCESS_COMPLETE failed", 0UL);
   if (siso && send_phy_cfg(UCODE_REGULAR))        /* Linux iwl_run_unified_mvm_ucode: before INIT_COMPLETE     */
      return fail("AX200: PHY_CONFIGURATION_CMD failed", 0UL);
   step(0x32);
   t0 = dd_ms();
   while (!g_init_complete) {
      hw_wait(&g_init_complete, 100);
      if (g_fw_error)
         return fail("AX200: firmware error while waiting for INIT_COMPLETE", g_err_table);
      if ((long)(dd_ms() - t0) > 3000L)
         return fail("AX200: no INIT_COMPLETE_NOTIF", 0UL);
   }
   if (read_nvm && iwl_nvm_init_22000())           /* Linux / OpenBSD: NVM_GET_INFO after INIT_COMPLETE_NOTIF   */
      return fail("AX200: NVM_GET_INFO failed", 0UL);
   return 0;
}

static void send_soc_conf(void)
{
   static UCHAR soc[8];                            /* SOC_CONFIGURATION_CMD (SYSTEM_GROUP 1): discrete vs integrated CNVi */
   ULONG soc_fl = 0UL;

   fmemset((UCHAR FAR *)soc, 0, sizeof(soc));
   if (!g_cfg->integrated) {
      soc_fl = 1UL;                                /* SOC_CONFIG_CMD_FLAGS_DISCRETE                          */
   } else {
      if (g_cfg->ltr_delay)
         soc_fl |= ((ULONG)g_cfg->ltr_delay << 2) & 0x0CUL;
      if (g_cfg->low_latency)
         soc_fl |= 2UL;                            /* SOC_CONFIG_CMD_FLAGS_LOW_LATENCY                       */
   }
   put32((UCHAR FAR *)soc + 0, soc_fl);
   put32((UCHAR FAR *)soc + 4, (ULONG)g_cfg->xtal_latency);
   if (iwl_cmd1(WIDE_ID(SYSTEM_GROUP, CMD_SOC_CONFIGURATION), (UCHAR FAR *)soc, 8))
      tstr("[iwl: SOC configuration command refused]");
}

/* AX200: the runtime set-up after the second firmware start (Linux iwl_mvm_up), also repeated after a firmware crash. */
static int ax200_runtime(void)
{
   step(0x39);
   /* stage 4: the runtime set-up of iwl_mvm_up for a unified image (in the second firmware start) */
   iwl_send_sf(SF_INIT_OFF, 0);                    /* Smart FIFO (Linux ignores a failure)                       */
   if (send_tx_ant())
      return fail("AX200 stage 4: TX_ANT_CONFIGURATION failed", 0UL);
   if (send_bt_init())
      tstr("[iwl: BT coexistence command refused]");
   send_soc_conf();
   step(0x35);
   if (0 && add_aux_sta())                         /* iwx scans without an auxiliary station; its queue command crashes fw 50 */
      return fail("AX200 stage 4: the auxiliary station or its queue could not be created", (ULONG)g_q22_fail);
   step(0x36);
   g_phy_on = 0;                                   /* Linux / OpenBSD: PHY context is added on join, not before scanning */
   if (FW_CAPA(CAPA_CT_KILL_BY_FW)) {
      static temp_report_ths_cmd_t ths;            /* no thresholds (num_temps 0): the firmware handles CT-kill  */

      if (iwl_cmd1(WIDE_ID(PHY_OPS_GROUP, CMD_TEMP_REPORTING_THRESHOLDS), (UCHAR FAR *)&ths, sizeof(ths)))
         tstr("[iwl: temperature thresholds refused]");
   }
   if (iwl_send_power())
      return fail("AX200 stage 4: POWER_TABLE failed", 0UL);
   step(0x37);
   if (FW_CAPA(CAPA_LAR_SUPPORT) && send_mcc())
      tstr("[iwl: MCC update refused]");
   if (iwl_scan_config())
      return fail("AX200 stage 4: scan configuration failed", 0UL);
   step(0x38);
   iwl_mac_reset();
   if (!g_cfgmac) {
      fmemcpy((UCHAR FAR *)g_mymac, (UCHAR FAR *)g_hw_mac, 6);
      if (ndis_set_mac(g_mymac) == 0)
         g_boot_mac_set = 1;
   }
   g_hw_nss = (UCHAR)((!g_nvm_mimo_dis && !is_hr1_siso() && (iwl_valid_rx_ant() & 3) == 3) ? 2 : 1);
   step(0x64);
   g_hw_ready = 1;                                /* scanning works; there are no data queues yet: no join */
   tstr("[iwl: AX200 ready for scanning, firmware "); tstr(g_fw.version); tstr("]"); tnl();
   return 0;
}

USHORT g_scan_variant;

/* AX200: end a link by restarting the firmware (the removal commands - station, binding, MAC, PHY context - made the firmware
 * assert in field tests, with an error that has no documentation). Takes a few seconds; everything is rebuilt from scratch. */
USHORT g_ax_restarts;                            /* firmware restarts since the driver loaded (status text AX200 line)  */
ULONG  g_join_ms, g_crash_after = 0xFFFFFFFFUL;   /* time of the last join completion; ms from it to the first SW_ERR after it */

int hw_ax200_reset(void)
{
   ULONG t0 = dd_ms();
   USHORT i;

   g_ax_restarts++;
   g_crash_after = 0xFFFFFFFFUL;

   while ((long)(dd_ms() - t0) < 40L)               /* let a deauthentication frame leave first                     */
      ;
   for (i = 0; i < 3; i++) {                        /* the firmware sometimes dies again while it starts (UMAC 0xA3): try again */
      g_hw_failed = 0;
      g_hw_ready = 0;
      iwl_mac_reset();
      g_phy_on = 0;
      iwl_stop_device();
      if (!iwl_start_hw() && !ax200_unified(0) && !ax200_runtime()) {
         g_hw_failed = 0;
         return 0;
      }
   }
   return -1;
}

/* The firmware crashed (SW_ERR) and nobody noticed yet: the station layer asks, and restarts the firmware (link up or not). */
int hw_fw_dead(void)
{
   return g_cfg && IWL_IS_GEN2(g_cfg->family) && g_hw_ready && g_fw_error;
}

void hw_recover(void)
{
   if (hw_fw_dead())
      hw_ax200_reset();
}

int hw_up(void)
{
   USHORT ac;
   int   rc;
   static const UCHAR fifo[4] = { TX_FIFO_BE, TX_FIFO_BK, TX_FIFO_VI, TX_FIFO_VO };

   g_hw_failed = 0;
   g_hw_ready = 0;
   step(1);
   if (!g_cfg)
      return fail("no supported adapter", 0UL);
   if (IWL_IS_3945(g_cfg->family))
      return iwl39_up();
   if (IWL_IS_DVM(g_cfg->family))
      return iwl6_up();
   if (!g_fwblob.done)
      return fail("the firmware file has not been written to the device", 0UL);
   step(2);
   if (iwl_fw_parse())
      return fail("the firmware file is not usable", g_fwblob.len);
   if (g_cmdver[CV_TLC] >= 4)                      /* firmware 77: no LQ_CMD (the firmware's rate scaling is mandatory); RX block ack uses RX_BAID_ALLOCATION_CONFIG_CMD (capability BAID_ML = 63 is set; ADD_STA with a BA tid made firmware 77 assert) */
      g_ax_tlc = 1;
   step(3);
   pci_enable();
   pci_cfg_wr32(0x40, pci_cfg_rd32(0x40) & ~0x0000FF00UL);   /* RETRY_TIMEOUT 0 (all iwlwifi drivers do this) */
   step(4);
   if (bar_map())
      return fail("BAR0 could not be mapped", g_bar0);
   step(5);
   if (iwl_trans_alloc())
      return fail("not enough DMA memory for the rings", (ULONG)dma_free_bytes());
   step(6);
   read_hw_rev();
   if (g_boot_defer_irq) {
      g_irq_deferred = 1;
   } else {
      iwl_set_mask(0UL);                          /* MAC32: mask card before irq_attach_msi */
      iwl_wr(CSR_INT, 0xFFFFFFFFUL);
      iwl_wr(CSR_FH_INT_STATUS, 0xFFFFFFFFUL);
      if (hook_init() || irq_hook())
         tstr("[iwl: no interrupt: polled]");
      else
         ndis_set_irq(g_pci_irq);
   }
   step(7);
   if (iwl_start_hw())
      return fail("the adapter could not be started", iwl_rd(CSR_GP_CNTRL));
   if (g_rfkill)
      return fail("the radio is switched off (hardware RF kill)", iwl_rd(CSR_GP_CNTRL));
   step(8);
   if (IWL_IS_GEN2(g_cfg->family)) {              /* AX200/AX210: the unified firmware is started twice, as Linux does (iwl_mvm_start_get_nvm, then iwl_mvm_up) */
      if (ax200_unified(1))
         return -1;
      step(0x33);
      iwl_stop_device();
      if (iwl_start_hw())
         return fail("AX200: the adapter could not be restarted after the NVM read", iwl_rd(CSR_GP_CNTRL));
      if (ax200_unified(0))
         return -1;
      if (ax200_runtime())
         return -1;
      return 0;
   }
   if (run_init_image())
      return -1;
   step(0x20);
   iwl_stop_device();
   if (iwl_start_hw())
      return fail("the adapter could not be restarted after INIT", iwl_rd(CSR_GP_CNTRL));
   step(0x21);
   if ((rc = iwl_load_ucode(UCODE_REGULAR)) != 0)
      return fail("the runtime firmware did not start (code: 2 family, 3 load, 4 no ALIVE)", (ULONG)(USHORT)(-rc));
   if (iwl_post_alive())
      return fail("post-ALIVE setup failed", 0UL);
   step(0x22);
   if (setup_paging())
      return fail("firmware paging setup failed", g_fw.img[UCODE_REGULAR].paging_size);
   step(0x23);
   if (send_tx_ant() || iwl_phydb_send() || send_phy_cfg(UCODE_REGULAR) || send_bt_init())
      return fail("runtime configuration (antennas, PHY DB, PHY, BT) failed", 0UL);
   if (FW_CAPA(CAPA_SOC_LATENCY_SUPPORT))
      send_soc_conf();
   step(0x24);
   if (FW_CAPA(CAPA_DQA_SUPPORT)) {
      static UCHAR dqa[4];

      put32((UCHAR FAR *)dqa, (ULONG)DQA_CMD_QUEUE);
      if (iwl_cmd1(WIDE_ID(DATA_PATH_GROUP, CMD_DQA_ENABLE), (UCHAR FAR *)dqa, 4))
         return fail("DQA_ENABLE failed", 0UL);
   }
   if (add_aux_sta())
      return fail("the auxiliary station could not be added", 0UL);
   step(0x25);
   if (iwl_send_phy_ctxt((USHORT)FW_CTXT_ACTION_ADD, g_nvm_nchan ? g_nvm_chan[0] : 1, 1, 1, 0, 0))
      return fail("PHY context add failed", 0UL);
   if (FW_CAPA(CAPA_CT_KILL_BY_FW)) {
      static temp_report_ths_cmd_t ths;            /* no thresholds (num_temps 0): the firmware handles CT-kill  */

      if (iwl_cmd1(WIDE_ID(PHY_OPS_GROUP, CMD_TEMP_REPORTING_THRESHOLDS), (UCHAR FAR *)&ths, sizeof(ths)))
         tstr("[iwl: temperature thresholds refused]");
   }
   if (iwl_send_power())
      return fail("POWER_TABLE failed", 0UL);
   step(0x26);
   if (FW_CAPA(CAPA_LAR_SUPPORT) && send_mcc())
      tstr("[iwl: MCC update refused]");
   if (FW_CAPA(CAPA_UMAC_SCAN) && iwl_scan_config())   /* the LMAC scan (7000 family) needs no configuration */
      return fail("scan configuration failed", 0UL);
   step(0x27);
   for (ac = 0; ac < 4; ac++)
      if (iwl_enable_txq(STATION_ID, (USHORT)((FW_CAPA(CAPA_DQA_SUPPORT) ? DQA_MIN_MGMT_QUEUE : 0) + ac),
                         fifo[ac], TID_NON_QOS))
         return fail("a data queue could not be enabled", (ULONG)ac);
   {
      static beacon_filter_cmd_t bf;               /* all zero: beacon filtering off                         */

      iwl_cmd1(CMD_REPLY_BEACON_FILTERING, (UCHAR FAR *)&bf, sizeof(bf));
   }
   iwl_mac_reset();
   if (!g_cfgmac) {
      fmemcpy((UCHAR FAR *)g_mymac, (UCHAR FAR *)g_hw_mac, 6);
      if (ndis_set_mac(g_mymac) == 0)
         g_boot_mac_set = 1;
   }
   g_hw_nss = (UCHAR)(((iwl_valid_rx_ant() & 3) == 3) ? 2 : 1);
   step(0x64);
   g_hw_ready = 1;
   tstr("[iwl: ready, firmware "); tstr(g_fw.version); tstr("]"); tnl();
   return 0;
}

void hw_down(void)
{
   if (g_cfg && IWL_IS_3945(g_cfg->family)) {
      iwl39_down();
      return;
   }
   if (!g_hw_ready && !g_hw_state)
      return;
   if (g_joined)
      sta_leave();
   g_hw_ready = 0;
   iwl_stop_device();
   iwl_trans_off();
   g_hw_state = 0;
}

/* ---- status lines ---------------------------------------------------------------------------------------- */
void hw_status(void (*ps)(const char *), void (*ph)(ULONG v, USHORT digits), void (*nl)(void))
{
   USHORT i;

   if (g_cfg && IWL_IS_3945(g_cfg->family)) {
      iwl39_status(ps, ph, nl);
      return;
   }
   ps("FWVER="); ps(g_fw.version); ps(" CAPAFLAGS="); ph(g_fw.capaflags, 8); ps(" PHYSKU="); ph(g_fw.phy_config, 8);
   ps(" INITSEC="); ph(g_fw.img[UCODE_INIT].nsec, 2); ps(" RTSEC="); ph(g_fw.img[UCODE_REGULAR].nsec, 2);
   ps(" PAGING="); ph(g_fw.img[UCODE_REGULAR].paging_size, 8); nl();
   ps("API="); for (i = 0; i < 8; i++) ph(g_fw.api[7 - i], 2);
   ps(" CAPA="); for (i = 0; i < 16; i++) ph(g_fw.capa[15 - i], 2); ps(" SCANCH="); ph(g_fw.n_scan_channels, 2); nl();
   ps("HWREV="); ph(g_hw_rev, 8);
   if (g_cfg && IWL_IS_DVM(g_cfg->family))
      iwl6_status(ps, ph, nl);
   if (g_cfg && IWL_IS_GEN2(g_cfg->family)) {
      ULONG mt = (g_hw_rev & 0x0000FFF0UL) >> 4;
      const char *mn = (mt == 0x35UL) ? "(QuZ)" : (mt == 0x33UL) ? "(Qu)" : (mt == 0x34UL) ? "(CC)" :
                       (mt == 0x37UL) ? "(So)" : (mt == 0x42UL) ? "(Ty)" : (mt == 0x43UL) ? "(SoF)" :
                       (mt == 0x44UL) ? "(Ma)" : (const char *)0;

      if (mn)
         ps(mn);
   }
   if (g_hw_rf_id) {
      ULONG rt = (g_hw_rf_id & 0x0FFF000UL) >> 12;
      const char *rn = (rt == 0x105UL) ? "(JF2)" : (rt == 0x108UL) ? "(JF1)" : (rt == 0x10AUL) ? "(HR2)" :
                       (rt == 0x10CUL) ? "(HR1)" : (rt == 0x10DUL) ? "(GF)" : (rt == 0x10EUL) ? "(GF4)" : (const char *)0;

      ps(" RFID="); ph(g_hw_rf_id, 8);
      if (rn)
         ps(rn);
   }
   ps(" GP_CNTRL="); ph(g_nbarsel ? iwl_rd(CSR_GP_CNTRL) : 0UL, 8);
   ps(" CSR_INT="); ph(g_nbarsel ? iwl_rd(CSR_INT) : 0UL, 8); ps(" RFKILL="); ph(g_rfkill, 1);
   ps(" ALIVE="); ph(g_alive, 1); ph(g_alive_ok, 1); ps(" ERRTBL="); ph(g_err_table, 8);
   ps(" SCHED="); ph(g_sched_base, 8); ps(" CMDQ="); ph(g_cmdq, 2); nl();
   ps("IRQDIAG intmask(set/reg)="); ph(g_intmask, 8); ps("/"); ph(g_nbarsel ? iwl_rd(CSR_INT_MASK) : 0UL, 8);
   ps(" fh_int="); ph(g_nbarsel ? iwl_rd(CSR_FH_INT_STATUS) : 0UL, 8); ps(" irqmasked="); ph(g_irq_masked, 1);
   ps(" svcruns="); ph(g_svc_runs, 4); ps(" seen="); ph(g_int_seen, 8);
   ps(" PCIcmd/st="); ph(pci_cfg_rd16(0x04), 4); ps("/"); ph(pci_cfg_rd16(0x06), 4);
   ps(" line/pin="); ph(pci_cfg_rd16(0x3C), 4); nl();
   ps("NVM ver="); ph(g_nvm_version, 4); ps(" chans="); ph(g_nvm_nchan, 2); ps(" 5G="); ph(g_nvm_5ghz, 1);
   ps(" 11n="); ph(g_nvm_11n, 1); ps(" 11ac="); ph(g_nvm_11ac, 1); ps(" txant="); ph(iwl_valid_tx_ant(), 1);
   ps(" rxant="); ph(iwl_valid_rx_ant(), 1); ps(" LAR="); ph(g_nvm_lar, 1); ps(" PHYDB="); ph(g_phydb_n, 2); nl();
   ps("SVC="); ph(g_svc_runs, 4); ps(" RXPKT="); ph(g_rx_pkts, 4); ps(" RXBAD="); ph(g_rx_bad, 4);
   ps(" RXCUR="); ph(iwl_rx_cur(), 2); ps(" LASTCODE="); ph(g_last_code, 4); ps(" UNHANDLED="); ph(g_unhandled, 4);
   ps("/"); ph(g_last_unhandled, 4); ps(" CMDTO="); ph(g_cmd_to, 4); nl();
   if (g_unhandled) {                              /* what the notifications we do not use are                */
      USHORT n = 0;

      ps("UNH last code="); ph(g_last_unhandled, 4); ps(" qid="); ph(g_unh_qid, 2); ps(" idx="); ph(g_unh_idx, 2);
      ps(" len="); ph(g_unh_len, 4); ps(" data="); for (i = 0; i < 24; i++) ph(g_unh_d[i], 2);
      ps(" by code:");
      for (i = 0; i < 256 && n < 6; i++)
         if (g_unh_by[i]) { ps(" "); ph(i, 2); ps("x"); ph(g_unh_by[i], 4); n++; }
      nl();
   }
   ps("FWERR="); ph(g_fw_error, 4); ps(" HWERR="); ph(g_hw_err, 4); ps(" REPLYERR="); ph(g_fw_errors_seen, 4);
   ps(" type="); ph(g_last_fw_err, 8); ps(" cmd="); ph(g_last_fw_err_cmd, 2); nl();
   ps("CMDS="); ph(g_clog_n, 4); ps(" (oldest first, id/result/info):");
   {
      USHORT n = g_clog_n, first = (n > CLOG_N) ? (USHORT)(n - CLOG_N) : 0, k;

      for (k = first; k < n; k++) {
         clog_t *c = &g_clog[k % CLOG_N];

         ps(" "); ph(c->id, 4); ps("/"); ph((ULONG)(USHORT)c->rc, 4);
         if (c->info) { ps("/"); ph(c->info, 8); }
      }
   }
   nl();
   if (g_errlog_ok) {
      ps("FWLOG valid="); ph(g_errlog[0], 8); ps(" id="); ph(g_errlog[1], 8); ps(" data="); ph(g_errlog[7], 8);
      ps(","); ph(g_errlog[8], 8); ps(","); ph(g_errlog[9], 8); ps(" blink2="); ph(g_errlog[4], 8);
      ps(" ilink="); ph(g_errlog[5], 8); ps(","); ph(g_errlog[6], 8); nl();
      ps("FWLOG fwrev="); ph(g_errlog[15], 8); ps("/"); ph(g_errlog[16], 8); ps("/"); ph(g_errlog[17], 8);
      ps(" hw="); ph(g_errlog[18], 8); ps(" board="); ph(g_errlog[19], 8); ps(" pc="); ph(g_errlog[20], 8);
      ps(" fp="); ph(g_errlog[21], 8); ps(" sp="); ph(g_errlog[22], 8); nl();
      ps("FWLOG hcmd="); ph(g_errlog[23], 8); ps(" isr="); ph(g_errlog[24], 8); ps(","); ph(g_errlog[25], 8);
      ps(","); ph(g_errlog[26], 8); ps(","); ph(g_errlog[27], 8); ps(","); ph(g_errlog[28], 8);
      ps(" lastcmdid="); ph(g_errlog[29], 8); ps(" waitevent="); ph(g_errlog[30], 8); nl();
   }
   if (g_cfg && g_cfg->family >= IWL_FAM_9000) {
      USHORT k, w;
      extern UCHAR g_rxd[2][72], g_rxd_set[2];

      for (w = 0; w < 2; w++)
         if (g_rxd_set[w]) {
            ps(w ? "RXDGOOD " : "RXDBAD ");
            for (k = 0; k < 72; k++) ph(g_rxd[w][k], 2);
            nl();
         }
   }
   if (g_cfg && g_cfg->family >= IWL_FAM_9000) {
      extern USHORT g_rxlog[32][2], g_rxlog_n, g_txlog[16][2], g_txlog_n;
      USHORT k, n = g_rxlog_n > 32 ? 32 : g_rxlog_n;

      ps("RXLOG n="); ph(g_rxlog_n, 4); ps(" code/len, oldest first:");
      for (k = 0; k < n; k++) { USHORT i = (USHORT)((g_rxlog_n > 32 ? g_rxlog_n + k : k) & 31); ps(" "); ph(g_rxlog[i][0], 4); ps("/"); ph(g_rxlog[i][1], 4); }
      nl();
      n = g_txlog_n > 16 ? 16 : g_txlog_n;
      ps("TXLOG n="); ph(g_txlog_n, 4); ps(" idx+fc/len:");
      for (k = 0; k < n; k++) { USHORT i = (USHORT)((g_txlog_n > 16 ? g_txlog_n + k : k) & 15); ps(" "); ph(g_txlog[i][0], 4); ps("/"); ph(g_txlog[i][1], 4); }
      nl();
   }
   if (g_cfg && IWL_IS_DVM(g_cfg->family))
      iwl6_status(ps, ph, nl);
   if (g_cfg && IWL_IS_GEN2(g_cfg->family)) {
      USHORT k;
      extern UCHAR g_scan_dump[64], g_ba_dump[48], g_txr_dump[48], g_addba_txr[48], g_rxact[8][22];
      extern USHORT g_ba22_n, g_addba_txr_n, g_rxact_n;
      extern ULONG g_addba_tx_fl, g_addba_tx_rate;
      extern UCHAR g_ax_tlc;
      extern USHORT g_ax_restarts;
      extern ULONG g_crash_after;

      ps("AX200 tlc="); ph(g_ax_tlc, 1); ps(" banotifs="); ph(g_ba22_n, 4); ps(" restarts="); ph(g_ax_restarts, 4); ps(" crash_after_join_ms="); ph(g_crash_after, 8);
      ps(" tlcupd="); ph(g_tlc_n, 4); ps(" tlcrate="); ph(g_tlc_rate, 8); ps(" tlcamsdu="); ph(g_tlc_amsdu, 4); ps("/"); ph(g_tlc_tid, 4); nl();
      ps("CMDVER phy,scancfg,scan,tx,scd,tlc,rlc,sec,prot,baid,phycfg,txnotif="); for (k = 0; k < CV_N; k++) ph(g_cmdver[k], 2); nl();
      ps("LASTBA "); for (k = 0; k < 48; k++) ph(g_ba_dump[k], 2); nl();
      ps("LASTTXR "); for (k = 0; k < 48; k++) ph(g_txr_dump[k], 2); nl();
      ps("ADDBATXR n="); ph(g_addba_txr_n, 4); ps(" fl="); ph(g_addba_tx_fl, 2); ps(" rate="); ph(g_addba_tx_rate, 8); ps(" rsp=");
      for (k = 0; k < 48; k++) ph(g_addba_txr[k], 2);
      nl();
      {
         USHORT n = g_rxact_n > 8 ? 8 : g_rxact_n;

         ps("RXACT n="); ph(g_rxact_n, 4);
         for (k = 0; k < n; k++) {
            USHORT idx = (USHORT)((g_rxact_n > 8 ? g_rxact_n + k : k) & 7);
            USHORT j;

            ps(" ");
            for (j = 0; j < 22; j++)
               ph(g_rxact[idx][j], 2);
         }
         nl();
      }

      ps("SCANCMD ");
      for (k = 0; k < 64; k++) ph(g_scan_dump[k], 2);
      nl();
      if (g_uerrlog_ok) {
         ps("UMACRAW");
         for (k = 0; k < UERRLOG_DW; k++) { ps(" "); ph(g_uerrlog[k], 8); }
         nl();
      }
   }
   if (g_uerrlog_ok) {
      ps("UMACLOG valid="); ph(g_uerrlog[0], 8); ps(" id="); ph(g_uerrlog[1], 8); ps(" data="); ph(g_uerrlog[6], 8);
      ps(","); ph(g_uerrlog[7], 8); ps(","); ph(g_uerrlog[8], 8); ps(" blink="); ph(g_uerrlog[2], 8);
      ps(","); ph(g_uerrlog[3], 8); ps(" ilink="); ph(g_uerrlog[4], 8); ps(","); ph(g_uerrlog[5], 8);
      ps(" cmd="); ph(g_uerrlog[13], 8); ps(" isr="); ph(g_uerrlog[14], 8); nl();
   }
   ps("SCAN n="); ph(g_scan_n, 4); ps(" done="); ph(g_scan_done, 1); ps(" MPDU="); ph(g_rx_mpdu, 4);
   ps(" CRC="); ph(g_rx_crc, 4); { extern USHORT g_rx_nophy, g_rx_phybig; ps(" NOPHY="); ph(g_rx_nophy, 4); ps(" PHYBIG="); ph(g_rx_phybig, 4); } ps(" DECFAIL="); ph(g_rx_decfail, 4); ps(" TXOK="); ph(g_tx_ok, 4);
   ps(" TXFAIL="); ph(g_tx_fail, 4); ps(" TXQ="); ph(iwl_txq_queued(QI_BE), 2); nl();
   ps("POWER save="); ph(g_powersave, 1); nl();
   if (g_cfg && IWL_IS_DVM(g_cfg->family))
      iwl6_status(ps, ph, nl);
   if (g_cfg && IWL_IS_GEN2(g_cfg->family)) {
      USHORT k;

      iwl22_status(ps, ph, nl);
      ps("ALIVENTF len="); ph(g_alive_len, 4); ps(" first16=");
      for (k = 0; k < 16; k++)
         ph(g_alive_hdr[k], 2);
      nl();
   }
   if (g_cfg && g_cfg->family >= IWL_FAM_9000)
      iwl9_status(ps, ph, nl);
   rs_status(ps, ph, nl);
   txa_status(ps, ph, nl);
   ps("ASYNC ok="); ph(g_async_ok, 4); ps(" fail="); ph(g_async_fail, 4); nl();
   { { extern UCHAR g_promisc, g_phyre; { extern ULONG g_telog[8][3], g_telog_n; int i; ps("TELOG(ms,action,status)="); for (i = 0; i < (int)g_telog_n; i++) { ph(g_telog[i][0], 8); ps("/"); ph(g_telog[i][1], 4); ps("/"); ph(g_telog[i][2], 4); ps(" "); } nl(); } { extern UCHAR g_rxch, g_teoff; ps("RXCH="); ph(g_rxch, 1); ps(" TEOFF="); ph(g_teoff, 1); ps(" "); } ps("PHYRE="); ph(g_phyre, 1); ps(" PROMISC="); ph(g_promisc, 1); ps(" "); } ps("BTCOEX="); ph(g_btmode, 1); ps(" "); } { extern UCHAR g_mgmt24; extern ULONG g_mgmt_rate; ps("MGMT24="); ph(g_mgmt24, 1); ps(" mgmtrate="); ph(g_mgmt_rate, 8); nl(); }
   if (g_cfg && !IWL_IS_GEN2(g_cfg->family)) { extern UCHAR g_txr_dump[48]; USHORT k; ps("LASTTXR "); for (k = 0; k < 48; k++) ph(g_txr_dump[k], 2); nl(); }
   if (g_cfg && IWL_IS_GEN2(g_cfg->family)) { extern ULONG g_rxm[5][2][12], g_rxd_n, g_rxd_retry, g_rxd_ampdu; int a, b, c; static const char *mn[5] = { "CCK", "OFDM", "HT", "VHT", "HE" };
      ps("RXDATA unicast data frames="); ph(g_rxd_n, 8); ps(" retry-bit="); ph(g_rxd_retry, 8); ps(" ampdu="); ph(g_rxd_ampdu, 8); ps(" rates (modulation streams MCS=count):");
      for (a = 0; a < 5; a++) for (b = 0; b < 2; b++) for (c = 0; c < 12; c++) if (g_rxm[a][b][c]) { ps(" "); ps(mn[a]); ph((USHORT)(b + 1), 1); ps("x"); ph((USHORT)c, 1); ps("="); ph(g_rxm[a][b][c], 8); }
      nl(); }
   if (!IWL_IS_GEN2(g_cfg->family)) { extern USHORT g_rxrate[3][3]; int a, b; { extern UCHAR g_scancck; ps("SCANCCK="); ph(g_scancck, 1); ps(" "); } ps("RXRATE (CCK,OFDM,HT) beacon/probersp="); for (a = 0; a < 3; a++) { if (a == 1) ps(" unicast-others="); if (a == 2) ps(" rest="); for (b = 0; b < 3; b++) { ph(g_rxrate[a][b], 4); if (b < 2) ps(","); } } nl(); }
   if (!IWL_IS_GEN2(g_cfg->family)) { extern USHORT g_txrlog[16][4], g_txrlog_n; int k, n = g_txrlog_n > 16 ? 16 : (int)g_txrlog_n; ps("TXRLOG n="); ph(g_txrlog_n, 4); ps(" status/fail+rts/media/prev (oldest first):"); for (k = 0; k < n; k++) { int q = (int)((g_txrlog_n > 16 ? g_txrlog_n + k : k) & 15); ps(" "); ph(g_txrlog[q][0], 4); ps("/"); ph(g_txrlog[q][1], 4); ps("/"); ph(g_txrlog[q][2], 4); ps("/"); ph(g_txrlog[q][3], 4); } nl(); }
   ps("TXST last="); ph(g_tx_last_st, 4); ps(" retries="); ph(g_tx_last_fail, 2); ps(" rate="); ph(g_tx_last_rate, 8);
   ps(" hist(ok,direct,fail,other)="); for (i = 0; i < 4; i++) { ph(g_tx_st_hist[i], 4); ps(i < 3 ? "," : ""); } nl();
}
