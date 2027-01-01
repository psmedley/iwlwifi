/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * iwl_dvm.c - Intel 6000-series (iwldvm / Centrino Advanced-N 6205 Taylor Peak) operation mode.
 *
 * Follows OpenBSD if_iwn.c / if_iwnreg.h and Linux drivers/net/wireless/intel/iwlwifi/dvm/:
 * OTP/EEPROM reader, 5000/6000 NIC config and TX scheduler bring-up, INIT firmware calibration capture and
 * replay, RXON/ADD_NODE/LINK_QUALITY/SCAN, CCMP hardware crypto (PTK + GTK), TX and RX_PHY/MPDU_RX_DONE.
 */
#include "iwl.h"
#include "wlan.h"

/* ---- EEPROM / OTP constants (OpenBSD if_iwnreg.h) -------------------------------------------------------- */
#define EEPROM_READ_VALID       0x00000001UL
#define EEPROM_GP_IF_OWNER      0x00000180UL
#define OTP_GP_DEV_SEL_OTP      0x00010000UL
#define OTP_GP_ECC_CORR_STTS    0x00100000UL
#define OTP_GP_ECC_UNCORR_STTS  0x00200000UL
#define HW_IF_EEPROM_LOCKED     0x00200000UL
#define APMG_PS_EARLY_PWROFF    0x00400000UL
#define APMG_PS_RESET_REQ       0x04000000UL

#define EEPROM_MAC              0x015U
#define EEPROM_SKU_CAP          0x045U
#define EEPROM_RFCFG            0x048U
#define EEPROM_REG              0x066U
#define EEPROM_CAL              0x067U
#define EEPROM_CRYSTAL          0x128U
#define EEPROM_TEMP             0x12AU
#define EEPROM_RAWTEMP          0x12BU

/* ---- DVM RXON / NODE / TX / RX flag constants ------------------------------------------------------------ */
#define DVM_MODE_STA            3

#define DVM_RXON_24GHZ          0x00000001UL
#define DVM_RXON_AUTO           0x00000004UL
#define DVM_RXON_TGG_PROT       0x00000008UL
#define DVM_RXON_SHSLOT         0x00000010UL
#define DVM_RXON_SHPREAMBLE     0x00000020UL
#define DVM_RXON_TSF            0x00008000UL
#define DVM_RXON_HT40MINUS      0x00400000UL
#define DVM_RXON_HT_MIXED2040   (2UL << 25)
#define DVM_RXON_CTS_TO_SELF    0x40000000UL

#define DVM_FILTER_MULTICAST    0x00000004UL
#define DVM_FILTER_BSS          0x00000020UL
#define DVM_FILTER_BEACON       0x00000040UL

#define DVM_NODE_UPDATE         0x01
#define DVM_FLAG_SET_KEY        0x01
#define DVM_KFLAG_CCMP          0x0002U
#define DVM_KFLAG_MAP           0x0008U
#define DVM_KFLAG_INVALID       0x0800U
#define DVM_KFLAG_GROUP         0x4000U

#define DVM_TX_NEED_ACK         0x00000008UL
#define DVM_TX_LINKQ            0x00000010UL
#define DVM_TX_BT_DISABLE       0x00001000UL
#define DVM_TX_AUTO_SEQ         0x00002000UL
#define DVM_TX_NEED_PADDING     0x00100000UL
#define DVM_TX_LIFETIME_INF     0xFFFFFFFFUL
#define DVM_NONQOS_TID          16

#define DVM_RFLAG_MCS           0x01
#define DVM_RFLAG_CCK           0x02
#define DVM_RFLAG_HT40          0x08
#define DVM_RFLAG_SGI           0x20
#define DVM_RFLAG_ANT(x)        ((UCHAR)(((x) & 3) << 6))
#define DVM_XRFLAG_ANT(x)       ((USHORT)(((x) >> 2) & 1))   /* bit 16 of rate_n_flags = ANT_C */

#define DVM_CAL_SLOTS           5
#define DVM_CAL_MAX             1536

/* ---- module state ---------------------------------------------------------------------------------------- */
static UCHAR  g_dvm_otp, g_dvm_cal_ver;
static USHORT g_dvm_rfcfg, g_dvm_temp, g_dvm_rawtemp, g_dvm_volt;
static ULONG  g_dvm_crystal;
static UCHAR  g_dvm_txmask = 3, g_dvm_rxmask = 3;
static USHORT g_dvm_dec_mc;                     /* decryption failures on group-addressed frames */
static ULONG  g_dvm_dec_last;                   /* RX status word of the last decryption failure */
static UCHAR  g_dvm_ntx = 2, g_dvm_nrx = 2;
UCHAR g_dvmjoin;                                /* PROTOCOL.INI DVMJOIN: 1 no CTS-to-self, 2 timing after the RXON, 3 forced RX chain, 4 RXON without the associated state, 5 AID only, 6 ASSOC bit only, 7 associated plus beacon-aware */

static UCHAR  g_cal_buf[DVM_CAL_SLOTS][DVM_CAL_MAX];
static USHORT g_cal_len[DVM_CAL_SLOTS];
static USHORT g_dvm_cal_done, g_dvm_scan_done;

static dvm_rxon_t    g_rxon;
static dvm_rx_stat_t g_dvm_rxs;
static USHORT        g_dvm_rxs_ok;
static USHORT        g_dvm_sta_on, g_dvm_assoc;
static UCHAR         g_dvm_ptk[16];
static ULONG         g_dvm_pn;
static UCHAR         g_dvm_scanbuf[2048];

/* DVM host rate ladder & adaptation (the firmware always starts each TX at retry[0]) */
#define DVM_LAD_MAX 24
typedef struct { UCHAR plcp, rflags; USHORT xrflags; } dvm_rate_t;
static dvm_rate_t g_dvm_lad[DVM_LAD_MAX];
static USHORT     g_dvm_lad_n, g_dvm_lad_delim;
static USHORT     g_dvm_rs_cur, g_dvm_rs_good, g_dvm_rs_bad, g_dvm_rs_probe;
static USHORT     g_dvm_rs_up, g_dvm_rs_down, g_dvm_rs_pct;
static ULONG      g_dvm_rs_t, g_dvm_rs_block, g_dvm_rs_hold = 3000UL;
static UCHAR      g_dvm_ap_sgi20, g_dvm_ap_sgi40;

static void dvm_set_rate(UCHAR *plcp, UCHAR *rflags, USHORT *xrflags, UCHAR code, UCHAR fl, UCHAR ant)
{
   *plcp    = code;
   *rflags  = (UCHAR)(fl | DVM_RFLAG_ANT(ant));
   *xrflags = DVM_XRFLAG_ANT(ant);
}

static USHORT popcnt3(UCHAR m)
{
   USHORT n = 0;

   if (m & 1) n++;
   if (m & 2) n++;
   if (m & 4) n++;
   return n ? n : 1;
}

static UCHAR lsb_ant(UCHAR m)
{
   if (m & 1) return 1;
   if (m & 2) return 2;
   if (m & 4) return 4;
   return 1;
}

static void dvm_step(USHORT s)
{
   g_hw_state = s;
   dd_step((UCHAR)(s & 0xFF));
}

static int dvm_fail(const char *what, ULONG v)
{
   dd_err(what, v);
   if (g_fw_error)
      iwl_dump_fw_error();
   g_hw_failed = 1;
   return -1;
}

/* ---- OTP / EEPROM reader (OpenBSD iwn_read_eeprom / iwn5000_read_eeprom) --------------------------------- */
static int eeprom_lock(void)
{
   USHORT i, t;

   for (i = 0; i < 100; i++) {
      iwl_set(CSR_HW_IF_CONFIG_REG, HW_IF_EEPROM_LOCKED);
      for (t = 0; t < 100; t++) {
         if (iwl_rd(CSR_HW_IF_CONFIG_REG) & HW_IF_EEPROM_LOCKED)
            return 0;
         dd_iodelay(10);
      }
   }
   return -1;
}

static void eeprom_unlock(void)
{
   iwl_clr(CSR_HW_IF_CONFIG_REG, HW_IF_EEPROM_LOCKED);
}

static int prom_read(ULONG addr, UCHAR *out, USHORT count)
{
   ULONG  val, tmp;
   USHORT t;

   for (; count > 0; addr++) {
      iwl_wr(CSR_EEPROM_REG, addr << 2);
      for (t = 0; t < 100; t++) {
         val = iwl_rd(CSR_EEPROM_REG);
         if (val & EEPROM_READ_VALID)
            break;
         dd_iodelay(5);
      }
      if (t == 100)
         return -1;
      if (g_dvm_otp) {
         tmp = iwl_rd(CSR_OTP_GP_REG);
         if (tmp & OTP_GP_ECC_UNCORR_STTS)
            return -2;
         if (tmp & OTP_GP_ECC_CORR_STTS)
            iwl_set(CSR_OTP_GP_REG, OTP_GP_ECC_CORR_STTS);
      }
      *out++ = (UCHAR)(val >> 16);
      count--;
      if (count > 0) {
         *out++ = (UCHAR)(val >> 24);
         count--;
      }
   }
   return 0;
}

static USHORT prom_rd16(ULONG addr)
{
   UCHAR b[2];

   if (prom_read(addr, b, 2))
      return 0;
   return (USHORT)((USHORT)b[0] | ((USHORT)b[1] << 8));
}

static int dvm_read_eeprom(void)
{
   static const USHORT band_off[7] = { 0x004, 0x013, 0x021, 0x02E, 0x03A, 0x041, 0x049 };
   static const struct { UCHAR n; UCHAR ch[14]; } bands[7] = {
      { 14, { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14 } },
      { 13, { 183, 184, 185, 187, 188, 189, 192, 196, 7, 8, 11, 12, 16, 0 } },
      { 12, { 34, 36, 38, 40, 42, 44, 46, 48, 52, 56, 60, 64, 0, 0 } },
      { 11, { 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 0, 0, 0 } },
      {  6, { 145, 149, 153, 157, 161, 165, 0, 0, 0, 0, 0, 0, 0, 0 } },
      {  7, { 1, 2, 3, 4, 5, 6, 7, 0, 0, 0, 0, 0, 0, 0 } },
      { 11, { 36, 44, 52, 60, 100, 108, 116, 124, 132, 149, 157, 0, 0, 0 } }
   };
   UCHAR  chbuf[28], hdr[4], cry[4];
   USHORT val, reg_base, cal_base, b, i, j;

   g_dvm_otp = (UCHAR)((iwl_rd(CSR_OTP_GP_REG) & OTP_GP_DEV_SEL_OTP) != 0);
   if ((iwl_rd(CSR_EEPROM_GP) & 7UL) == 0)
      return -1;
   if (eeprom_lock())
      return -2;
   if (g_dvm_otp) {
      if (!iwl_nic_lock()) {
         eeprom_unlock();
         return -3;
      }
      iwl_prph_set(PRPH_APMG_PS_CTRL_REG, APMG_PS_RESET_REQ);
      dd_iodelay(5);
      iwl_prph_clr(PRPH_APMG_PS_CTRL_REG, APMG_PS_RESET_REQ);
      iwl_nic_unlock();
      iwl_set(CSR_DBG_LINK_PWR_MGMT_REG, CSR_RESET_LINK_PWR_MGMT_DISABLED);
      iwl_clr(CSR_EEPROM_GP, EEPROM_GP_IF_OWNER);
      iwl_set(CSR_OTP_GP_REG, OTP_GP_ECC_CORR_STTS | OTP_GP_ECC_UNCORR_STTS);
   }

   g_nvm_nchan = 0;
   g_nvm_5ghz = 0;
   g_nvm_11ac = 0;
   g_nvm_lar = 0;
   val = prom_rd16(EEPROM_SKU_CAP);
   g_nvm_11n = (UCHAR)((val & 0x0040U) != 0);
   g_dvm_rfcfg = prom_rd16(EEPROM_RFCFG);
   g_dvm_txmask = (UCHAR)((g_dvm_rfcfg >> 8) & 0x07);
   g_dvm_rxmask = (UCHAR)((g_dvm_rfcfg >> 12) & 0x07);
   if (!g_dvm_txmask) g_dvm_txmask = 3;
   if (!g_dvm_rxmask) g_dvm_rxmask = 3;
   hw_dvm_ant_override(&g_dvm_txmask, &g_dvm_rxmask);
   g_dvm_ntx = (UCHAR)popcnt3(g_dvm_txmask);
   g_dvm_nrx = (UCHAR)popcnt3(g_dvm_rxmask);
   g_nvm_tx_ant = g_dvm_txmask;
   g_nvm_rx_ant = g_dvm_rxmask;

   if (prom_read(EEPROM_MAC, g_hw_mac, 6)) {
      eeprom_unlock();
      return -4;
   }

   reg_base = prom_rd16(EEPROM_REG);
   for (b = 0; b < 5; b++) {
      if (prom_read((ULONG)reg_base + band_off[b], chbuf, (USHORT)(bands[b].n * 2)))
         continue;
      for (i = 0; i < bands[b].n; i++) {
         UCHAR fl = chbuf[i * 2];
         UCHAR ch = bands[b].ch[i];

         if (!(fl & 1))
            continue;
         if (b > 0 && ch <= 14)                   /* skip 4.9 GHz Japanese channels                         */
            continue;
         if (g_nvm_nchan < 64) {
            g_nvm_chan[g_nvm_nchan] = ch;
            g_nvm_flags[g_nvm_nchan] = (USHORT)(1U | ((fl & 8) ? 8U : 0U));
            g_nvm_nchan++;
            if (ch > 14)
               g_nvm_5ghz = 1;
         }
      }
   }
   for (b = 5; b < 7; b++) {                      /* 40 MHz permitted primary channels                      */
      if (prom_read((ULONG)reg_base + band_off[b], chbuf, (USHORT)(bands[b].n * 2)))
         continue;
      for (i = 0; i < bands[b].n; i++) {
         if (!(chbuf[i * 2] & 1))
            continue;
         for (j = 0; j < g_nvm_nchan; j++)
            if (g_nvm_chan[j] == bands[b].ch[i])
               g_nvm_flags[j] |= 0x0200U;
      }
   }

   cal_base = prom_rd16(EEPROM_CAL);
   if (prom_read((ULONG)cal_base, hdr, 4) == 0) {
      g_dvm_cal_ver = hdr[0];
      g_dvm_volt = get16((UCHAR FAR *)hdr + 2);
   }
   g_nvm_version = (USHORT)g_dvm_cal_ver;
   if (prom_read((ULONG)cal_base + EEPROM_CRYSTAL, cry, 4) == 0)
      g_dvm_crystal = get32((UCHAR FAR *)cry);
   g_dvm_temp = prom_rd16((ULONG)cal_base + EEPROM_TEMP);
   g_dvm_rawtemp = hw_dvm_2000() ? prom_rd16((ULONG)cal_base + EEPROM_RAWTEMP) : 0U;

   eeprom_unlock();
   return g_nvm_nchan ? 0 : -5;
}

/* ---- NIC configuration and TX scheduler (Linux dvm/main.c + OpenBSD iwn5000_post_alive) ------------------ */
void iwl6_nic_config(void)
{
   ULONG type = (ULONG)(g_dvm_rfcfg & 3);
   ULONG step = (ULONG)((g_dvm_rfcfg >> 2) & 3);
   ULONG dash = (ULONG)((g_dvm_rfcfg >> 4) & 3);
   ULONG mask, reg, v;

   reg = (g_hw_rev & 0x0000000FUL);
   mask = CSR_HW_IF_CONFIG_REG_MSK_MAC_DASH | CSR_HW_IF_CONFIG_REG_MSK_MAC_STEP;
   if (type <= 3UL) {
      reg |= (type << 10) | (step << 14) | (dash << 12);
      mask |= CSR_HW_IF_CONFIG_REG_MSK_PHY_TYPE | CSR_HW_IF_CONFIG_REG_MSK_PHY_STEP |
              CSR_HW_IF_CONFIG_REG_MSK_PHY_DASH;
   }
   v = iwl_rd(CSR_HW_IF_CONFIG_REG);
   v = (v & ~mask) | reg | CSR_HW_IF_CONFIG_REG_BIT_RADIO_SI | CSR_HW_IF_CONFIG_REG_BIT_MAC_SI;
   iwl_wr(CSR_HW_IF_CONFIG_REG, v);
   iwl_prph_set(PRPH_APMG_PS_CTRL_REG, APMG_PS_EARLY_PWROFF);
   if (hw_dvm_ipa())                              /* Centrino Advanced-N 6200 (6000i): 2x2 internal PA */
      iwl_set(CSR_GP_DRIVER_REG, 0x00000002UL);   /* CSR_GP_DRIVER_REG_BIT_RADIO_SKU_2x2_IPA */
   if (hw_dvm_2000())                             /* 2000 series (Centrino Wireless-N 2200): radio IQ invert */
      iwl_set(CSR_GP_DRIVER_REG, 0x00000080UL);   /* CSR_GP_DRIVER_REG_BIT_RADIO_IQ_INVER */
}

int iwl6_post_alive(ULONG sched_phys)
{
   static const UCHAR qid2fifo[7] = { 3, 2, 1, 0, 7, 5, 6 };
   USHORT q, ch;

   if (!iwl_nic_lock())
      return -1;
   g_sched_base = iwl_prph_rd(SCD_SRAM_BASE_ADDR);
   iwl_nic_unlock();
   iwl_wr(CSR_DRAM_INT_TBL_REG, 0UL);             /* legacy CSR_INT mode (no ICT)                           */
   iwl_wr(CSR_INT, 0xFFFFFFFFUL);
   iwl_set_mask(CSR_INI_SET_MASK);

   if (iwl_mem_wr(g_sched_base + 0x600UL, (UCHAR FAR *)0, 520 / 4))
      return -2;
   if (!iwl_nic_lock())
      return -3;
   iwl_prph_wr(SCD_DRAM_BASE_ADDR, sched_phys >> 10);
   iwl_prph_wr(SCD_CHAINEXT_EN, 0UL);
   iwl_set(FH_TX_CHICKEN_BITS_REG, FH_TX_CHICKEN_BITS_SCD_AUTO_RETRY_EN);
   iwl_prph_wr(SCD_QCHAIN_SEL, 0x000FFFEFUL);     /* chain mode on all 20 queues except cmd queue 4         */
   iwl_prph_wr(SCD_AGGR_SEL, 0UL);
   for (q = 0; q < 20; q++) {
      iwl_prph_wr(SCD_QUEUE_RDPTR(q), 0UL);
      iwl_wr(HBUS_TARG_WRPTR, (ULONG)(q << 8));
      iwl_mem_wr32(g_sched_base + 0x600UL + (ULONG)q * 8UL, 0UL);
      iwl_mem_wr32(g_sched_base + 0x600UL + (ULONG)q * 8UL + 4UL, (64UL << 16) | 64UL);
   }
   iwl_prph_wr(SCD_INTR_MASK, 0x000FFFFFUL);
   iwl_prph_wr(SCD_TXFACT, 0x000000FFUL);
   for (q = 0; q < 7; q++)
      iwl_prph_wr(SCD_QUEUE_STATUS_BITS(q), 0x00FF0018UL | (ULONG)qid2fifo[q]);
   for (ch = 0; ch < FH_TCSR_CHNL_NUM; ch++)
      iwl_wr(FH_TCSR_CHNL_TX_CONFIG_REG(ch),
             FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_ENABLE | FH_TCSR_TX_CONFIG_REG_VAL_DMA_CREDIT_ENABLE);
   iwl_nic_unlock();
   iwl_prph_clr(PRPH_APMG_PCIDEV_STT_REG, 0x00000800UL);   /* L1-Active back on                              */
   return 0;
}

/* ---- calibration and basic configuration commands -------------------------------------------------------- */
static int dvm_send_wimax_coex(void)
{
   static dvm_wimax_coex_t c;

   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   return iwl_cmd1(DVM_CMD_WIMAX_COEX, (UCHAR FAR *)&c, sizeof(c));
}

static int dvm_send_crystal_calib(void)
{
   static UCHAR c[8];

   fmemset((UCHAR FAR *)c, 0, sizeof(c));
   c[0] = 15;                                     /* IWN5000_PHY_CALIB_CRYSTAL                              */
   c[2] = 1;                                      /* ngroups                                                */
   c[3] = 1;                                      /* isvalid                                                */
   c[4] = (UCHAR)(g_dvm_crystal & 0xFFUL);
   c[5] = (UCHAR)((g_dvm_crystal >> 16) & 0xFFUL);
   return iwl_cmd1(DVM_CMD_PHY_CALIB, (UCHAR FAR *)c, sizeof(c));
}

static int dvm_send_temp_offset(void)
{
   if (hw_dvm_2000()) {                           /* 2000 series: 12-byte temp offset v2 (OpenBSD iwn2000_temp_offset_calib) */
      static UCHAR c2[12];
      USHORT hi = g_dvm_rawtemp ? g_dvm_temp    : 2700U;
      USHORT lo = g_dvm_rawtemp ? g_dvm_rawtemp : 2700U;

      fmemset((UCHAR FAR *)c2, 0, sizeof(c2));
      c2[0] = 18;                                 /* IWN2000_PHY_CALIB_TEMP_OFFSET                          */
      c2[2] = 1;
      c2[3] = 1;
      put16((UCHAR FAR *)c2 + 4, hi);
      put16((UCHAR FAR *)c2 + 6, lo);
      put16((UCHAR FAR *)c2 + 8, g_dvm_volt);
      return iwl_cmd1(DVM_CMD_PHY_CALIB, (UCHAR FAR *)c2, sizeof(c2));
   } else {
      static UCHAR c[8];
      USHORT off = g_dvm_temp ? g_dvm_temp : 2700U;

      fmemset((UCHAR FAR *)c, 0, sizeof(c));
      c[0] = 18;                                  /* IWN6000_PHY_CALIB_TEMP_OFFSET                          */
      c[2] = 1;
      c[3] = 1;
      put16((UCHAR FAR *)c + 4, off);
      return iwl_cmd1(DVM_CMD_PHY_CALIB, (UCHAR FAR *)c, sizeof(c));
   }
}

static int dvm_query_calib(void)
{
   static dvm_calib_cfg_t c;
   ULONG t0;

   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   c.ucode.once.enable = 0xFFFFFFFFUL;
   c.ucode.once.start  = 0xFFFFFFFFUL;
   c.ucode.once.send   = 0xFFFFFFFFUL;
   c.ucode.flags       = 0xFFFFFFFFUL;
   g_dvm_cal_done = 0;
   if (iwl_cmd1(DVM_CMD_CALIB_CONFIG, (UCHAR FAR *)&c, sizeof(c)))
      return -1;
   t0 = dd_ms();
   while (!g_dvm_cal_done) {
      hw_wait(&g_dvm_cal_done, 100);
      if (g_fw_error)
         return -2;
      if ((long)(dd_ms() - t0) > 3000L)
         return -3;
   }
   return 0;
}

static int dvm_replay_calib(void)
{
   USHORT i;

   for (i = 0; i < DVM_CAL_SLOTS; i++) {
      if (!g_cal_len[i])
         continue;
      if (iwl_cmd1(DVM_CMD_PHY_CALIB, (UCHAR FAR *)g_cal_buf[i], g_cal_len[i]))
         return -1;
   }
   return 0;
}

static int dvm_runtime_calib(void)
{
   static dvm_calib_cfg_t c;

   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   c.ucode.once.enable = 0xFFFFFFFFUL;
   c.ucode.once.start  = 2UL;                     /* IWN5000_CALIB_DC                                       */
   return iwl_cmd1(DVM_CMD_CALIB_CONFIG, (UCHAR FAR *)&c, sizeof(c));
}

static int dvm_set_txpower(void)
{
   static dvm_txpower_t c;

   c.global_limit = 32;                           /* 16 dBm in half-dBm                                     */
   c.flags = 0x40;                                /* IWN5000_TXPOWER_NO_CLOSED                              */
   c.srv_limit = 0x7F;                            /* IWN5000_TXPOWER_AUTO                                   */
   c.rsvd = 0;
   return iwl_cmd1(DVM_CMD_TXPOWER_DBM, (UCHAR FAR *)&c, sizeof(c));
}

/* Receiver sensitivity (Linux dvm/calib.c iwl_sensitivity_write: iwl5000_sensitivity for 5000 series,
 * iwl6000_sensitivity for 6200/6300). The first-generation firmware does not tune this itself; sent as the WORK table. */
static int dvm_send_sensitivity(void)
{
   static UCHAR c[24];
   static const USHORT tbl5[11] = {
      100,        /* 0  min energy CCK detect (nrg_th_cck)          */
      100,        /* 1  min energy OFDM detect (nrg_th_ofdm)        */
      105,        /* 2  auto corr 32 x1 (ofdm_x1 min)               */
      220,        /* 3  auto corr 32 x1 mrc                         */
      400,        /* 4  auto corr 40 x4 mrc (cck mrc max)           */
      90,         /* 5  auto corr 32 x4 (ofdm min)                  */
      170,        /* 6  auto corr 32 x4 mrc                         */
      190,        /* 7  barker corr                                 */
      390,        /* 8  barker corr mrc                             */
      200,        /* 9  auto corr 40 x4 (cck max)                   */
      62          /* 10 OFDM energy threshold in (nrg_th_cca)       */
   };
   static const USHORT tbl6[11] = {
      110,        /* 0  min energy CCK detect (nrg_th_cck)          */
      110,        /* 1  min energy OFDM detect (nrg_th_ofdm)        */
      105,        /* 2  auto corr 32 x1 (ofdm_x1 min)               */
      192,        /* 3  auto corr 32 x1 mrc                         */
      160,        /* 4  auto corr 40 x4 mrc (cck mrc min)           */
      80,         /* 5  auto corr 32 x4 (ofdm min)                  */
      128,        /* 6  auto corr 32 x4 mrc                         */
      190,        /* 7  barker corr                                 */
      336,        /* 8  barker corr mrc                             */
      125,        /* 9  auto corr 40 x4 (cck min)                   */
      62          /* 10 OFDM energy threshold in (nrg_th_cca)       */
   };
   const USHORT *tbl = hw_dvm_pll() ? tbl5 : tbl6;
   USHORT i;

   fmemset((UCHAR FAR *)c, 0, sizeof(c));
   put16((UCHAR FAR *)c, 1U);                     /* SENSITIVITY_CMD_CONTROL_WORK_TABLE                     */
   for (i = 0; i < 11; i++)
      put16((UCHAR FAR *)c + 2 + 2 * i, tbl[i]);
   return iwl_cmd1(DVM_CMD_SENSITIVITY, (UCHAR FAR *)c, sizeof(c));
}

static int dvm_send_btcoex(void)
{
   static dvm_btcoex_t c;

   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   c.flags = 0x03;                                /* CHAN_ANN | BT_PRIO                                     */
   c.lead_time = 30;
   c.max_kill = 5;
   return iwl_cmd1(DVM_CMD_BT_COEX, (UCHAR FAR *)&c, sizeof(c));
}

static int dvm_set_critical_temp(void)
{
   static dvm_crit_temp_t c;

   iwl_wr(CSR_UCODE_DRV_GP1_CLR, 0x00000008UL);   /* CTEMP_STOP_RF                                          */
   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   c.tempR = 110UL;                               /* 110 degC                                               */
   return iwl_cmd1(DVM_CMD_SET_CRITICAL_TEMP, (UCHAR FAR *)&c, sizeof(c));
}

static int dvm_set_ps_cam(void)
{
   static dvm_pmgt_t c;
   USHORT i;

   fmemset((UCHAR FAR *)&c, 0, sizeof(c));
   c.flags = 0x0008U;                             /* IWN_PS_PCI_PMGT (ASPM L0s disabled)                    */
   for (i = 0; i < 5; i++)
      c.intval[i] = 1UL;
   return iwl_cmd1(DVM_CMD_SET_POWER_MODE, (UCHAR FAR *)&c, sizeof(c));
}

static USHORT dvm_rxchain_val(USHORT force)
{
   USHORT rc = (USHORT)(((USHORT)(g_dvm_rxmask & 7) << 1) |
                        ((USHORT)(g_dvm_nrx & 3) << 10) |
                        ((USHORT)(g_dvm_nrx & 3) << 12));
   if (force)
      rc |= (USHORT)(1U | ((USHORT)(g_dvm_rxmask & 7) << 4) | ((USHORT)(g_dvm_rxmask & 7) << 7));
   return rc;
}

/* Linux dvm/sta.c iwl_sta_init_lq: dual_stream_ant_msk must have two antennas:
 * 1 TX ant (5100) -> ANT_AB (3); 2 TX ants (6200 ANT_BC, 6205 ANT_AB) -> valid_tx_ant; 3 TX ants -> valid & ~first. */
static UCHAR dvm_dual_ant(UCHAR first)
{
   UCHAR m = (UCHAR)(g_dvm_txmask & 7);
   UCHAR d = (UCHAR)(m & ~first);

   if (!d)
      return 3;
   if (g_dvm_ntx == 2)
      return m;
   return d;
}

static int dvm_add_bcast_node(USHORT is_5g)
{
   static dvm_node_t n;
   static dvm_lq_cmd_t lq;
   UCHAR  txant = lsb_ant(g_dvm_txmask);
   USHORT i;

   fmemset((UCHAR FAR *)&n, 0, sizeof(n));
   fmemset((UCHAR FAR *)n.macaddr, 0xFF, 6);
   n.id = DVM_STA_BCAST;
   if (iwl_cmd1(DVM_CMD_ADD_NODE, (UCHAR FAR *)&n, sizeof(n)))
      return -1;
   fmemset((UCHAR FAR *)&lq, 0, sizeof(lq));
   lq.id = DVM_STA_BCAST;
   lq.antmsk_1stream = txant;
   lq.antmsk_2stream = dvm_dual_ant(txant);
   lq.ampdu_max = 1;
   lq.ampdu_threshold = 3;
   lq.ampdu_limit = 4000;
   for (i = 0; i < 16; i++)
      dvm_set_rate(&lq.retry[i].plcp, &lq.retry[i].rflags, &lq.retry[i].xrflags,
                   (UCHAR)(is_5g ? 0x0D : 10), (UCHAR)(is_5g ? 0 : DVM_RFLAG_CCK), txant);
   return iwl_cmd1(DVM_CMD_LINK_QUALITY, (UCHAR FAR *)&lq, sizeof(lq));
}

static int dvm_send_rxon(void)
{
   return iwl_cmd1(DVM_CMD_RXON, (UCHAR FAR *)&g_rxon, sizeof(g_rxon));
}

static int dvm_config(void)
{
   static UCHAR txm[4];
   UCHAR  ch = g_nvm_nchan ? g_nvm_chan[0] : 1;
   USHORT is_5g = (USHORT)(ch > 14);

   if (!hw_dvm_gen1() && dvm_send_temp_offset())
      return dvm_fail("6205: temperature offset calibration failed", 0UL);
   if ((!hw_dvm_gen1() || g_dvmjoin == 15) && dvm_runtime_calib())   /* Linux sends it only where the temperature offset calibration is needed (6000 gen2); the first-generation firmware asserts when it associates after it */
      return dvm_fail("6205: runtime calibration config failed", 0UL);
   put32((UCHAR FAR *)txm, (ULONG)g_dvm_txmask);
   if (iwl_cmd1(DVM_CMD_TX_ANT_CONFIG, (UCHAR FAR *)txm, 4))
      return dvm_fail("6205: TX_ANT_CONFIG failed", 0UL);
   if (dvm_send_btcoex())
      tstr("[iwl6: BT coex refused]");

   if (!g_cfgmac) {
      fmemcpy((UCHAR FAR *)g_mymac, (UCHAR FAR *)g_hw_mac, 6);
      if (ndis_set_mac(g_mymac) == 0)
         g_boot_mac_set = 1;
   }
   fmemset((UCHAR FAR *)&g_rxon, 0, sizeof(g_rxon));
   fmemcpy((UCHAR FAR *)g_rxon.myaddr, (UCHAR FAR *)g_mymac, 6);
   fmemcpy((UCHAR FAR *)g_rxon.wlap, (UCHAR FAR *)g_mymac, 6);
   g_rxon.mode = DVM_MODE_STA;
   g_rxon.chan = ch;
   g_rxon.flags = DVM_RXON_TSF | (is_5g ? DVM_RXON_SHSLOT : (DVM_RXON_CTS_TO_SELF | DVM_RXON_AUTO | DVM_RXON_24GHZ));
   g_rxon.filter = DVM_FILTER_MULTICAST;
   g_rxon.cck_mask = (UCHAR)(is_5g ? 0 : 0x0F);
   g_rxon.ofdm_mask = 0xFF;
   g_rxon.ht_single_mask = 0xFF;
   g_rxon.ht_dual_mask = 0xFF;
   g_rxon.ht_triple_mask = 0xFF;
   g_rxon.rxchain = dvm_rxchain_val(0);
   if (dvm_send_rxon())
      return dvm_fail("6205: initial RXON failed", 0UL);
   if (dvm_add_bcast_node(is_5g))
      return dvm_fail("6205: broadcast node failed", 0UL);
   if (dvm_set_txpower())
      return dvm_fail("6205: TXPOWER_DBM failed", 0UL);
   if (hw_dvm_gen1() && dvm_send_sensitivity())
      tstr("[iwl6: sensitivity command refused]");
   if (dvm_set_critical_temp())
      tstr("[iwl6: critical temp command refused]");
   if (dvm_set_ps_cam())
      tstr("[iwl6: power mode command refused]");
   return 0;
}

/* ---- full bring-up (iwl6_up) ----------------------------------------------------------------------------- */
int iwl6_up(void)
{
   int rc;

   g_hw_failed = 0;
   g_hw_ready = 0;
   g_dvm_sta_on = g_dvm_assoc = 0;
   g_dvm_rxs_ok = 0;
   fmemset((UCHAR FAR *)g_cal_len, 0, sizeof(g_cal_len));

   dvm_step(1);
   if (!g_fwblob.done)
      return dvm_fail("the firmware file has not been written to the device", 0UL);
   dvm_step(2);
   if (iwl_fw_parse())
      return dvm_fail("the firmware file is not usable", g_fwblob.len);
   dvm_step(3);
   pci_enable();
   pci_cfg_wr32(0x40, pci_cfg_rd32(0x40) & ~0x0000FF00UL);
   dvm_step(4);
   if (bar_map())
      return dvm_fail("BAR0 could not be mapped", g_bar0);
   dvm_step(5);
   if (iwl_trans_alloc())
      return dvm_fail("not enough DMA memory for the rings", (ULONG)dma_free_bytes());
   dvm_step(6);
   g_hw_rev = iwl_rd(CSR_HW_REV);
   g_hw_rf_id = 0UL;
   if (g_boot_defer_irq) {
      g_irq_deferred = 1;
   } else {
      iwl_set_mask(0UL);                          /* MAC32: mask card before irq_attach_msi */
      iwl_wr(CSR_INT, 0xFFFFFFFFUL);
      iwl_wr(CSR_FH_INT_STATUS, 0xFFFFFFFFUL);
      if (hook_init() || irq_hook())
         tstr("[iwl6: no interrupt: polled]");
      else
         ndis_set_irq(g_pci_irq);
   }
   dvm_step(7);
   if (iwl_start_hw())
      return dvm_fail("6205: adapter could not be started", iwl_rd(CSR_GP_CNTRL));
   dvm_step(8);
   if ((rc = dvm_read_eeprom()) != 0)
      return dvm_fail("6205: OTP/EEPROM read failed", (ULONG)(USHORT)(-rc));
   iwl_stop_device();
   if (iwl_start_hw())
      return dvm_fail("6205: adapter could not be restarted after OTP read", iwl_rd(CSR_GP_CNTRL));
   if (g_rfkill)
      return dvm_fail("the radio is switched off (hardware RF kill)", iwl_rd(CSR_GP_CNTRL));

   /* Pass 1: INIT firmware calibration */
   dvm_step(0x10);
   if ((rc = iwl_load_ucode(UCODE_INIT)) != 0)
      return dvm_fail("6205: INIT firmware did not start", (ULONG)(USHORT)(-rc));
   dvm_step(0x11);
   if (iwl_post_alive())
      return dvm_fail("6205: post-ALIVE (INIT) failed", 0UL);
   dvm_step(0x12);
   if (dvm_send_wimax_coex())
      return dvm_fail("6205: WiMAX coex (INIT) failed", 0UL);
   if (dvm_send_crystal_calib())
      return dvm_fail("6205: crystal calib (INIT) failed", 0UL);
   dvm_step(0x13);
   if (dvm_query_calib())
      return dvm_fail("6205: INIT calibration failed", 0UL);

   /* Pass 2: runtime firmware */
   dvm_step(0x20);
   iwl_stop_device();
   if (iwl_start_hw())
      return dvm_fail("6205: adapter could not be restarted for runtime", iwl_rd(CSR_GP_CNTRL));
   dvm_step(0x21);
   if ((rc = iwl_load_ucode(UCODE_REGULAR)) != 0)
      return dvm_fail("6205: runtime firmware did not start", (ULONG)(USHORT)(-rc));
   dvm_step(0x22);
   if (iwl_post_alive())
      return dvm_fail("6205: post-ALIVE (runtime) failed", 0UL);
   dvm_step(0x23);
   if (dvm_send_wimax_coex())
      return dvm_fail("6205: WiMAX coex failed", 0UL);
   if (dvm_send_crystal_calib())
      return dvm_fail("6205: crystal calib failed", 0UL);
   if (dvm_replay_calib())
      return dvm_fail("6205: calibration replay failed", 0UL);
   dvm_step(0x24);
   if (dvm_config())
      return -1;
   g_hw_nss = (UCHAR)(g_dvm_nrx >= 2 && g_dvm_ntx >= 2 ? 2 : 1);   /* two streams need two transmit chains (the 5100 has one) */
   dvm_step(0x64);
   iwl_wr(0x094UL, 0x00000060UL);                /* CSR_LED_REG: indicator light on (Linux iwl_led_enable) */
   g_hw_ready = 1;
   tstr("[iwl6: 6205 ready, firmware "); tstr(g_fw.version); tstr("]"); tnl();
   return 0;
}

/* ---- RX notification dispatch (iwl6_rx_pkt) -------------------------------------------------------------- */
static short dvm_get_rssi(const dvm_rx_stat_t *s)
{
   ULONG agc = (get32((UCHAR FAR *)s->phybuf + 4) >> 9) & 0x7FUL;
   USHORT r0 = (USHORT)(get16((UCHAR FAR *)s->phybuf + 8) & 0xFFU);
   USHORT r1 = (USHORT)(get16((UCHAR FAR *)s->phybuf + 10) & 0xFFU);
   USHORT r2 = (USHORT)(get16((UCHAR FAR *)s->phybuf + 12) & 0xFFU);
   USHORT r = r0 > r1 ? r0 : r1;

   if (r2 > r) r = r2;
   return (short)((int)r - (int)agc - 44);
}

void iwl6_rx_pkt(USHORT code, UCHAR qid, UCHAR idx, UCHAR FAR *p, USHORT len)
{
   switch (code) {
   case DVM_NOTIF_ALIVE:
      if (len >= 32) {
         g_err_table = get32(p + 20);
         g_alive = 1;
         g_alive_ok = (USHORT)(get32(p + 28) == 1UL);
      }
      break;
   case DVM_NOTIF_CALIB_RESULT:
      if (len >= 4 && len <= DVM_CAL_MAX) {
         int slot = (p[0] == 9) ? 0 : (p[0] == 11) ? 1 : (p[0] == 16) ? 2 : (p[0] == 17) ? 3 : (p[0] == 8) ? 4 : -1;

         if (slot >= 0) {
            fmemcpy((UCHAR FAR *)g_cal_buf[slot], p, len);
            g_cal_len[slot] = len;
         }
      }
      break;
   case DVM_NOTIF_CALIB_DONE:
      g_dvm_cal_done = 1;
      break;
   case DVM_NOTIF_STOP_SCAN:
      g_dvm_scan_done = 1;
      break;
   case DVM_NOTIF_RX_PHY:
      if (len >= sizeof(dvm_rx_stat_t)) {
         fmemcpy((UCHAR FAR *)&g_dvm_rxs, p, sizeof(dvm_rx_stat_t));
         g_dvm_rxs_ok = 1;
      }
      break;
   case DVM_NOTIF_RX_MPDU:
      if (len >= 8 && g_dvm_rxs_ok && g_dvm_rxs.cfg_phy_len <= 20) {
         USHORT bc = get16(p), fl = 0;
         UCHAR FAR *f = p + 4;
         ULONG st;

         if (bc < 24 || (USHORT)(bc + 8) > len)
            break;
         g_rx_mpdu++;
         st = get32(f + bc);
         if ((st & 0x00000003UL) != 0x00000003UL) {
            g_rx_crc++;
            break;
         }
         if ((f[1] & 0x40) && (st & 0x00000700UL) == 0x00000200UL) {
            if ((st & 0x00000840UL) != 0x00000840UL) {   /* 5000/6000 REPLY_RX_MPDU (0xC1): DEC_DONE (0x800) | MIC_OK (0x40); bit 12 is NOT a decrypt bit */
               g_rx_decfail++;
               if (f[4] & 1)
                  g_dvm_dec_mc++;                  /* group-addressed (broadcast/multicast) frame */
               g_dvm_dec_last = st;
               break;
            }
            fl |= RXF_DECRYPTED;
         }
         sta_rx_frame(f, bc, (UCHAR)(g_dvm_rxs.chan & 0xFFU), dvm_get_rssi(&g_dvm_rxs), fl, g_dvm_rxs.tstamp_lo);
      }
      break;
   case DVM_NOTIF_TX_DONE:
      if (qid != g_cmdq) {
         iwl_tx_reclaim(qid, idx);
         if (len >= sizeof(dvm_tx_stat_t)) {
            ULONG st = get32(p + 32) & 0xFFUL;

            g_tx_last_st = (USHORT)st;
            g_tx_last_fail = p[3];
            g_tx_last_rate = (ULONG)p[4] | ((ULONG)p[5] << 8) | ((ULONG)get16(p + 6) << 16);
            if (st == 1UL || st == 2UL) {
               g_tx_ok++;
               if (g_dvm_rs_good < 0xFF00)
                  g_dvm_rs_good++;
               if (p[2] == 0 && g_dvm_rs_bad < 0xFF00)
                  g_dvm_rs_bad = (USHORT)(g_dvm_rs_bad + p[3]);
            } else {
               g_tx_fail++;
               if (g_dvm_rs_bad < 0xFF00)
                  g_dvm_rs_bad = (USHORT)(g_dvm_rs_bad + (p[3] ? p[3] : 1));
            }
         }
      }
      break;
   case DVM_NOTIF_BEACON_MISSED:
      if (len >= 4 && get32(p) >= 12UL && g_dvm_assoc)
         sta_lost();
      break;
   default:
      break;
   }
}

/* ---- scanning (OpenBSD iwn_scan, one band per command) --------------------------------------------------- */
static int dvm_scan_band(USHORT is_5g)
{
   static const UCHAR rates_2g[12] = { 0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24, 0x30, 0x48, 0x60, 0x6C };
   static const UCHAR rates_5g[8]  = { 0x8C, 0x12, 0x98, 0x24, 0xB0, 0x48, 0x60, 0x6C };
   dvm_scan_hdr_t *hdr;
   dvm_tx_cmd_t   *tx;
   UCHAR          *frm, *p;
   dvm_scan_chan_t *ch;
   UCHAR           txant = lsb_ant(g_dvm_txmask);
   USHORT          i, nchan = 0, buflen;
   ULONG           t0;

   fmemset((UCHAR FAR *)g_dvm_scanbuf, 0, sizeof(g_dvm_scanbuf));
   hdr = (dvm_scan_hdr_t *)g_dvm_scanbuf;
   hdr->quiet_time = 10;
   hdr->quiet_threshold = 1;
   hdr->crc_threshold = 1;
   hdr->rxchain = dvm_rxchain_val(1);
   hdr->filter = DVM_FILTER_MULTICAST | DVM_FILTER_BEACON;
   if (!is_5g)
      hdr->flags = DVM_RXON_24GHZ | DVM_RXON_AUTO;

   tx = (dvm_tx_cmd_t *)(g_dvm_scanbuf + sizeof(dvm_scan_hdr_t));
   tx->flags = DVM_TX_AUTO_SEQ;
   tx->id = DVM_STA_BCAST;
   tx->lifetime = DVM_TX_LIFETIME_INF;
   dvm_set_rate(&tx->plcp, &tx->rflags, &tx->xrflags,
                (UCHAR)(is_5g ? 0x0D : 10), (UCHAR)(is_5g ? 0 : DVM_RFLAG_CCK), txant);

   /* 20 x dvm_scan_essid_t (all zero = wildcard scan), followed by probe request template */
   frm = g_dvm_scanbuf + sizeof(dvm_scan_hdr_t) + sizeof(dvm_tx_cmd_t) + 20 * sizeof(dvm_scan_essid_t);
   p = frm;
   p[0] = 0x40; p[1] = 0x00;                      /* Probe Request                                          */
   fmemset((UCHAR FAR *)(p + 4), 0xFF, 6);        /* DA = broadcast                                         */
   fmemcpy((UCHAR FAR *)(p + 10), (UCHAR FAR *)g_mymac, 6);
   fmemset((UCHAR FAR *)(p + 16), 0xFF, 6);       /* BSSID = broadcast                                      */
   p += 24;
   *p++ = 0; *p++ = 0;                            /* wildcard SSID                                          */
   if (is_5g) {
      *p++ = 1; *p++ = 8;
      fmemcpy((UCHAR FAR *)p, (UCHAR FAR *)rates_5g, 8);
      p += 8;
   } else {
      *p++ = 1; *p++ = 8;
      fmemcpy((UCHAR FAR *)p, (UCHAR FAR *)rates_2g, 8);
      p += 8;
      *p++ = 50; *p++ = 4;
      fmemcpy((UCHAR FAR *)p, (UCHAR FAR *)(rates_2g + 8), 4);
      p += 4;
   }
   tx->len = (USHORT)(p - frm);

   ch = (dvm_scan_chan_t *)p;
   for (i = 0; i < g_nvm_nchan; i++) {
      UCHAR c = g_nvm_chan[i];

      if (is_5g ? (c <= 14) : (c > 14))
         continue;
      if (g_forcech && c != g_forcech)
         continue;
      if (!BAND_OK(c))
         continue;
      if ((USHORT)((UCHAR *)(ch + 1) - g_dvm_scanbuf) > sizeof(g_dvm_scanbuf))
         break;
      ch->chan = c;
      ch->flags = (g_nvm_flags[i] & 8U) ? 1UL : 0UL;   /* active vs passive                                  */
      ch->active = (USHORT)(is_5g ? 22 : 33);
      ch->passive = (USHORT)(is_5g ? 110 : 120);
      ch->dsp_gain = 0x6E;
      ch->rf_gain = (UCHAR)(is_5g ? 0x3B : 0x28);
      ch++;
      nchan++;
   }
   if (!nchan)
      return 0;
   hdr->nchan = (UCHAR)nchan;
   buflen = (USHORT)((UCHAR *)ch - g_dvm_scanbuf);
   hdr->len = buflen;

   g_dvm_scan_done = 0;
   if (iwl_cmd1(DVM_CMD_SCAN, (UCHAR FAR *)g_dvm_scanbuf, buflen))
      return -1;
   t0 = dd_ms();
   while (!g_dvm_scan_done) {
      hw_wait(&g_dvm_scan_done, 100);
      if (g_fw_error)
         return -2;
      if ((long)(dd_ms() - t0) > 8000L)
         return -3;
   }
   return 0;
}

int iwl6_scan(void)
{
   if (!g_hw_ready)
      return -1;
   g_scan_n++;
   if (dvm_scan_band(0))
      return -2;
   if (g_nvm_5ghz)
      dvm_scan_band(1);
   return 0;
}

/* ---- join, leave, keys (OpenBSD iwn_auth / iwn_run / Linux dvm/sta.c) ------------------------------------ */
static void rxon_set_ht40(void)
{
   g_rxon.flags &= ~(DVM_RXON_HT40MINUS | (3UL << 25));
   if (g_jht && g_j40) {
      g_rxon.flags |= DVM_RXON_HT_MIXED2040;
      if (g_jsco == 3)
         g_rxon.flags |= DVM_RXON_HT40MINUS;
   }
}

int iwl6_join_prepare(struct net_s *n)
{
   USHORT is_5g = (USHORT)(n->ch > 14);
   ULONG  t0;

   g_dvm_sta_on = 0;
   g_dvm_assoc = 0;
   fmemcpy((UCHAR FAR *)g_rxon.bssid, (UCHAR FAR *)n->bssid, 6);
   g_rxon.chan = n->ch;
   g_rxon.associd = 0;
   g_rxon.flags = DVM_RXON_TSF | (is_5g ? DVM_RXON_SHSLOT : (DVM_RXON_CTS_TO_SELF | DVM_RXON_AUTO | DVM_RXON_24GHZ));
   g_rxon.filter = DVM_FILTER_MULTICAST;
   g_rxon.cck_mask = (UCHAR)(is_5g ? 0 : 0x0F);
   g_rxon.ofdm_mask = 0x15;
   rxon_set_ht40();
   if (dvm_send_rxon())
      return -1;
   if (dvm_set_txpower())
      return -2;
   if (dvm_add_bcast_node(is_5g))
      return -3;
   /* Let firmware hear a beacon before Auth TX (regulatory enforcement on 6205) */
   t0 = dd_ms();
   while ((long)(dd_ms() - t0) < 220L) {
      hw_service();
      dd_msleep(10);
   }
   return 0;
}

/* two spatial streams: two transmit and two receive chains, the AP receives MCS 8-15, PROTOCOL.INI STREAMS allows it */
static int dvm_two_streams(void)
{
   return g_jht && g_dvm_ntx >= 2 && g_dvm_nrx >= 2 && g_maxnss >= 2 && g_jht_mcs[1] != 0 && g_dvmjoin != 17;
}

static void dvm_parse_ht_sgi(void)
{
   USHORT pos = 0;

   g_dvm_ap_sgi20 = g_dvm_ap_sgi40 = 0;
   while ((USHORT)(pos + 2) <= g_jreslen) {
      UCHAR id = g_jres[pos], l = g_jres[pos + 1];

      if ((USHORT)(pos + 2 + l) > g_jreslen)
         break;
      if (id == 45 && l >= 26) {
         g_dvm_ap_sgi20 = (UCHAR)((g_jres[pos + 2] & 0x20) != 0);
         g_dvm_ap_sgi40 = (UCHAR)((g_jres[pos + 2] & 0x40) != 0);
         break;
      }
      pos = (USHORT)(pos + 2 + l);
   }
}

static void dvm_ladder_build(void)
{
   static const UCHAR ofdm_plcp[8] = { 0x0D, 0x0F, 0x05, 0x07, 0x09, 0x0B, 0x01, 0x03 };
   static const UCHAR cck_plcp[4]  = { 10, 20, 55, 110 };
   UCHAR  txant = lsb_ant(g_dvm_txmask);
   UCHAR  dual  = dvm_dual_ant(txant);
   USHORT is_5g = (USHORT)(g_jch > 14);
   UCHAR  htfl;
   int    k;

   dvm_parse_ht_sgi();
   g_dvm_lad_n = g_dvm_lad_delim = 0;
   htfl = DVM_RFLAG_MCS;
   if (g_j40) {
      htfl |= DVM_RFLAG_HT40;
      if (g_dvm_ap_sgi40)
         htfl |= DVM_RFLAG_SGI;
   } else if (g_dvm_ap_sgi20) {
      htfl |= DVM_RFLAG_SGI;
   }

   if (g_jht) {
      if (dvm_two_streams()) {
         for (k = 7; k >= 3 && g_dvm_lad_n < DVM_LAD_MAX; k--) {
            if (!(g_jht_mcs[1] & (1 << k)))
               continue;
            dvm_set_rate(&g_dvm_lad[g_dvm_lad_n].plcp, &g_dvm_lad[g_dvm_lad_n].rflags,
                         &g_dvm_lad[g_dvm_lad_n].xrflags, (UCHAR)(8 + k), htfl, dual);
            g_dvm_lad_n++;
         }
         g_dvm_lad_delim = g_dvm_lad_n;
      }
      for (k = 7; k >= 0 && g_dvm_lad_n < DVM_LAD_MAX; k--) {
         if (!(g_jht_mcs[0] & (1 << k)))
            continue;
         dvm_set_rate(&g_dvm_lad[g_dvm_lad_n].plcp, &g_dvm_lad[g_dvm_lad_n].rflags,
                      &g_dvm_lad[g_dvm_lad_n].xrflags, (UCHAR)k, htfl, txant);
         g_dvm_lad_n++;
      }
   }
   for (k = 7; k >= 0 && g_dvm_lad_n < DVM_LAD_MAX; k -= 2) {
      dvm_set_rate(&g_dvm_lad[g_dvm_lad_n].plcp, &g_dvm_lad[g_dvm_lad_n].rflags,
                   &g_dvm_lad[g_dvm_lad_n].xrflags, ofdm_plcp[k], 0, txant);
      g_dvm_lad_n++;
   }
   if (!is_5g) {
      for (k = 3; k >= 0 && g_dvm_lad_n < DVM_LAD_MAX; k--) {
         dvm_set_rate(&g_dvm_lad[g_dvm_lad_n].plcp, &g_dvm_lad[g_dvm_lad_n].rflags,
                      &g_dvm_lad[g_dvm_lad_n].xrflags, cck_plcp[k], DVM_RFLAG_CCK, txant);
         g_dvm_lad_n++;
      }
   }
}

static int dvm_lq_send(USHORT rung, USHORT async)
{
   static dvm_lq_cmd_t lq;
   UCHAR  txant = lsb_ant(g_dvm_txmask);
   USHORT is_5g = (USHORT)(g_jch > 14);
   USHORT k;

   fmemset((UCHAR FAR *)&lq, 0, sizeof(lq));
   lq.id = DVM_STA_BSS;
   lq.antmsk_1stream = txant;
   lq.antmsk_2stream = dvm_dual_ant(txant);
   lq.mimo = (UCHAR)(g_dvm_lad_delim > rung ? g_dvm_lad_delim - rung : 0);
   lq.ampdu_max = 1;                              /* non-aggregated TX                                      */
   lq.ampdu_threshold = 3;
   lq.ampdu_limit = 4000;

   for (k = 0; k < 16; k++) {
      if ((USHORT)(rung + k) < g_dvm_lad_n) {
         lq.retry[k].plcp    = g_dvm_lad[rung + k].plcp;
         lq.retry[k].rflags  = g_dvm_lad[rung + k].rflags;
         lq.retry[k].xrflags = g_dvm_lad[rung + k].xrflags;
      } else {
         dvm_set_rate(&lq.retry[k].plcp, &lq.retry[k].rflags, &lq.retry[k].xrflags,
                      (UCHAR)(is_5g ? 0x0D : 10), (UCHAR)(is_5g ? 0 : DVM_RFLAG_CCK), txant);
      }
   }
   if (async)
      return iwl_cmd_async(DVM_CMD_LINK_QUALITY, (UCHAR FAR *)&lq, sizeof(lq));
   return iwl_cmd1(DVM_CMD_LINK_QUALITY, (UCHAR FAR *)&lq, sizeof(lq));
}

static int dvm_set_bss_lq(void)
{
   dvm_ladder_build();
   g_dvm_rs_cur = g_dvm_rs_good = g_dvm_rs_bad = g_dvm_rs_probe = 0;
   g_dvm_rs_block = 0;
   g_dvm_rs_hold = 3000UL;
   g_dvm_rs_t = dd_ms();
   return dvm_lq_send(0, 0);
}

void iwl6_rs_tick(void)
{
   ULONG  now;
   USHORT tot, pct, last, old;

   if (!g_rateadapt || !g_dvm_assoc || g_dvm_lad_n < 2)
      return;
   now = dd_ms();
   if ((long)(now - g_dvm_rs_t) < 200L)
      return;
   tot = (USHORT)(g_dvm_rs_good + g_dvm_rs_bad);
   if (tot < 16)
      return;
   g_dvm_rs_t = now;
   pct = (USHORT)u32_div((ULONG)g_dvm_rs_good * 100UL, (ULONG)tot);
   g_dvm_rs_pct = pct;
   g_dvm_rs_good = g_dvm_rs_bad = 0;
   last = (USHORT)(g_dvm_lad_n - 1);
   old = g_dvm_rs_cur;
   if (pct < 55 && g_dvm_rs_cur < last) {
      g_dvm_rs_cur = (USHORT)(g_dvm_rs_cur + ((pct < 30 && g_dvm_rs_cur + 1 < last) ? 2 : 1));
      g_dvm_rs_block = now + 3000UL;
      g_dvm_rs_probe = 0;
      g_dvm_rs_down++;
   } else if (g_dvm_rs_probe && pct < 75) {
      g_dvm_rs_cur++;
      g_dvm_rs_hold += g_dvm_rs_hold;
      if (g_dvm_rs_hold > 30000UL)
         g_dvm_rs_hold = 30000UL;
      g_dvm_rs_block = now + g_dvm_rs_hold;
      g_dvm_rs_probe = 0;
      g_dvm_rs_down++;
   } else if (pct >= 92 && g_dvm_rs_cur > 0 && (long)(now - g_dvm_rs_block) >= 0L) {
      g_dvm_rs_cur--;
      g_dvm_rs_probe = 1;
      g_dvm_rs_up++;
   } else if (pct >= 75) {
      g_dvm_rs_probe = 0;
   }
   if (g_dvm_rs_cur != old)
      dvm_lq_send(g_dvm_rs_cur, 1);
}

static int dvm_add_bss_node(void)
{
   static dvm_node_t n;

   fmemset((UCHAR FAR *)&n, 0, sizeof(n));
   fmemcpy((UCHAR FAR *)n.macaddr, (UCHAR FAR *)g_jbssid, 6);
   n.id = DVM_STA_BSS;
   if (g_jht) {
      n.htmask = (0x03UL << 19) | (1UL << 21) | (1UL << 22) | (0x07UL << 23);
      n.htflags = (((ULONG)(g_ampdu_par & 3) << 19) | ((ULONG)((g_ampdu_par >> 2) & 7) << 23));
      if (g_j40)
         n.htflags |= (1UL << 21);
   }
   if (iwl_cmd1(DVM_CMD_ADD_NODE, (UCHAR FAR *)&n, sizeof(n)))
      return -4;
   g_dvm_sta_on = 1;
   g_jnss = (UCHAR)(dvm_two_streams() ? 2 : 1);
   if (dvm_set_bss_lq())
      return -5;
   return 0;
}

/* REPLY_QOS_PARAM (0x13): the EDCA table Linux/OpenBSD send around association; the first-generation firmware asserts without it */
static int dvm_send_qos(void)
{
   static ULONG q[9];
   static const USHORT cwmin[4] = { 15, 15, 7, 3 }, cwmax[4] = { 1023, 1023, 15, 7 };
   static const UCHAR  aifs[4] = { 7, 3, 2, 2 };
   static const USHORT txop[4] = { 0, 0, 3008, 1504 };       /* AC order BK, BE, VI, VO (Linux q = 3 - queue); microseconds */
   USHORT i;

   fmemset((UCHAR FAR *)q, 0, sizeof(q));
   q[0] = 1UL | (g_jht ? 2UL : 0UL);                          /* UPDATE_EDCA | TGN */
   for (i = 0; i < 4; i++) {
      q[1 + 2 * i] = (ULONG)cwmin[i] | ((ULONG)cwmax[i] << 16);
      q[2 + 2 * i] = (ULONG)aifs[i] | ((ULONG)txop[i] << 16);
   }
   return iwl_cmd1(0x13, (UCHAR FAR *)q, 36);
}

static ULONG tsf_mod(ULONG hi, ULONG lo, ULONG m)   /* (hi:lo) mod m, m < 2^31 */
{
   ULONG  r = hi % m;
   USHORT i;

   for (i = 0; i < 32; i++) {
      ULONG top = r >> 31;

      r = (r << 1) | (lo >> 31);
      lo <<= 1;
      if (top || r >= m)
         r -= m;
   }
   return r;
}

int iwl6_join_complete(void)
{
   static dvm_timing_t tm;
   USHORT bint = g_jbcn ? g_jbcn : 100;
   ULONG  b_us = (ULONG)bint * 1024UL;
   USHORT is_5g = (USHORT)(g_jch > 14);
   int    early = hw_dvm_gen1();                  /* the older firmware wants the AP's station before the associating RXON (Linux adds it at authentication) */

   fmemset((UCHAR FAR *)&tm, 0, sizeof(tm));
   if (g_jnet) {
      tm.tstamp_lo = g_jnet->tsf_lo;
      tm.tstamp_hi = g_jnet->tsf_hi;
   }
   tm.bintval = bint;
   tm.lintval = 10;
   tm.rsvd = (USHORT)(g_jdtim ? (g_jdtim & 0xFF) : 1);   /* low byte = dtim_period: the firmware divides by it once the associated state is on, so 0 crashed it */
   tm.binitval = b_us - tsf_mod(tm.tstamp_hi, tm.tstamp_lo, b_us);
   if (g_dvmjoin != 2 && g_dvmjoin != 12 && iwl_cmd1(DVM_CMD_TIMING, (UCHAR FAR *)&tm, sizeof(tm)))
      return -1;

   if (early && g_dvmjoin != 14 && dvm_send_qos())
      tstr("[iwl6: QoS command refused]");
   if (early && g_dvmjoin != 8 && dvm_add_bss_node())
      return -4;
   g_rxon.associd = (USHORT)(g_jaid & 0x3FFFU);
   g_rxon.flags &= ~(DVM_RXON_SHSLOT | DVM_RXON_SHPREAMBLE);
   if (g_jcaps & 0x0400U)
      g_rxon.flags |= DVM_RXON_SHSLOT;
   if (g_jcaps & 0x0020U)
      g_rxon.flags |= DVM_RXON_SHPREAMBLE;
   if (is_5g)
      g_rxon.flags |= DVM_RXON_SHSLOT;             /* 5 GHz always uses the short slot (Linux iwl_check_rxon_cmd) */
   if (g_dvmjoin == 4 || g_dvmjoin == 5)            /* 4: no associated state at all, 5: the AID but no ASSOC filter bit */
      g_rxon.filter &= ~DVM_FILTER_BSS;
   else
      g_rxon.filter |= DVM_FILTER_BSS;
   if (g_dvmjoin == 4 || g_dvmjoin == 6)            /* 6: the ASSOC filter bit but AID 0 */
      g_rxon.associd = 0;
   if (g_dvmjoin == 7)                              /* 7: associated, plus beacon-aware */
      g_rxon.filter |= DVM_FILTER_BEACON;
   if (g_dvmjoin == 1)
      g_rxon.flags &= ~DVM_RXON_CTS_TO_SELF;
   if (g_dvmjoin == 3)
      g_rxon.rxchain = dvm_rxchain_val(1);
   g_rxon.cck_mask = (UCHAR)(is_5g ? 0 : 0x0F);
   g_rxon.ofdm_mask = 0x15;
   rxon_set_ht40();
   if (g_dvmjoin == 9)                              /* 9: the rate masks of the first RXON */
      g_rxon.ofdm_mask = 0xFF;
   if (g_dvmjoin == 10)                             /* 10: no TSF-to-host flag */
      g_rxon.flags &= ~DVM_RXON_TSF;
   if (g_dvmjoin == 13)                             /* 13: only the ASSOC filter bit */
      g_rxon.filter = DVM_FILTER_BSS;
   if (g_dvmjoin == 11) {                           /* 11: an RXON without the associated state first, then the associating one */
      ULONG f = g_rxon.filter;
      USHORT a = g_rxon.associd;

      g_rxon.filter &= ~DVM_FILTER_BSS;
      g_rxon.associd = 0;
      if (dvm_send_rxon())
         return -2;
      g_rxon.filter = f;
      g_rxon.associd = a;
   }
   if (dvm_send_rxon())
      return -2;
   if (g_dvmjoin == 8 && dvm_add_bss_node())
      return -4;
   if (g_dvmjoin == 2 && iwl_cmd1(DVM_CMD_TIMING, (UCHAR FAR *)&tm, sizeof(tm)))
      return -1;
   if (hw_dvm_gen1() && dvm_send_sensitivity())
      tstr("[iwl6: sensitivity command refused]");
   if (hw_dvm_pll()) {                              /* 5000 series: reset the chain noise gain (OpenBSD iwn5000_init_gains) */
      static UCHAR ng[4];

      fmemset((UCHAR FAR *)ng, 0, sizeof(ng));
      ng[0] = 18;
      ng[2] = 1;
      ng[3] = 1;
      if (iwl_cmd1(DVM_CMD_PHY_CALIB, (UCHAR FAR *)ng, sizeof(ng)))
         tstr("[iwl6: noise gain reset refused]");
   }
   if (dvm_set_txpower())
      return -3;

   if (!early && dvm_add_bss_node())
      return -4;
   g_dvm_assoc = 1;
   return 0;
}

void iwl6_leave(void)
{
   USHORT is_5g;

   g_dvm_sta_on = 0;
   g_dvm_assoc = 0;
   if (!g_hw_ready)
      return;
   is_5g = (USHORT)(g_rxon.chan > 14);
   fmemset((UCHAR FAR *)g_rxon.bssid, 0, 6);
   g_rxon.associd = 0;
   g_rxon.filter = DVM_FILTER_MULTICAST;
   g_rxon.flags = DVM_RXON_TSF | (is_5g ? DVM_RXON_SHSLOT : (DVM_RXON_CTS_TO_SELF | DVM_RXON_AUTO | DVM_RXON_24GHZ));
   dvm_send_rxon();
   dvm_add_bcast_node(is_5g);
}

static int dvm_key_cmd(UCHAR FAR *key, USHORT pairwise, UCHAR idx, USHORT remove)
{
   static dvm_node_t n;
   USHORT kf;

   fmemset((UCHAR FAR *)&n, 0, sizeof(n));
   n.id = DVM_STA_BSS;                            /* Linux dvm/sta.c: both PTK and GTK install on AP sta_id */
   n.control = DVM_NODE_UPDATE;
   n.flags = DVM_FLAG_SET_KEY;
   n.kid = (UCHAR)(pairwise ? 0 : (1 + (idx & 3)));
   kf = (USHORT)(DVM_KFLAG_MAP | ((USHORT)(pairwise ? 0 : (idx & 3)) << 8));
   if (!pairwise)
      kf |= DVM_KFLAG_GROUP;
   if (remove) {
      kf |= DVM_KFLAG_INVALID;
   } else {
      kf |= DVM_KFLAG_CCMP;
      fmemcpy((UCHAR FAR *)n.key, key, 16);
   }
   n.kflags = kf;
   return iwl_cmd1(DVM_CMD_ADD_NODE, (UCHAR FAR *)&n, sizeof(n));
}

int iwl6_key_set(UCHAR FAR *key, USHORT klen, USHORT pairwise, UCHAR idx)
{
   if (klen != 16 || !g_dvm_sta_on)
      return -1;
   if (!pairwise && g_dvmjoin == 18)
      return 0;                                    /* DVMJOIN 18: skip HW GTK install, let sta.c decrypt group frames in SW */
   if (dvm_key_cmd(key, pairwise, idx, 0))
      return -2;
   if (pairwise) {
      fmemcpy((UCHAR FAR *)g_dvm_ptk, key, 16);
      g_dvm_pn = 0;
   }
   return 0;
}

int iwl6_key_clear(USHORT pairwise, UCHAR idx)
{
   if (!g_dvm_sta_on)
      return 0;
   return dvm_key_cmd((UCHAR FAR *)g_dvm_ptk, pairwise, idx, 1);
}

/* Receive block ack (Linux iwl_sta_rx_agg_start/stop, OpenBSD iwn_ampdu_rx_start): the firmware answers the AP's
 * aggregates with block acks once the station has the TID; the frames are reordered by the host (sta.c).
 * MUST use iwl_cmd_async() because hw_ba_start/stop run inside hw_service() while g_svc_lock is held! */
int iwl6_ba(UCHAR tid, USHORT ssn, USHORT start)
{
   static dvm_node_t n;

   if (!g_dvm_sta_on || g_dvmjoin == 16)           /* DVMJOIN 16: refuse RX BA for A/B comparison            */
      return -1;
   fmemset((UCHAR FAR *)&n, 0, sizeof(n));
   n.id = DVM_STA_BSS;
   n.control = DVM_NODE_UPDATE;
   if (start) {
      n.flags = 0x08;                              /* STA_MODIFY_ADD_BA_TID                                  */
      n.addba_tid = tid;
      n.addba_ssn = ssn;
   } else {
      n.flags = 0x10;                              /* STA_MODIFY_REMOVE_BA_TID                               */
      n.delba_tid = tid;
   }
   return iwl_cmd_async(DVM_CMD_ADD_NODE, (UCHAR FAR *)&n, sizeof(n)) ? -2 : 0;
}

/* ---- transmit (mgmt + data) ------------------------------------------------------------------------------ */
static int dvm_tx_frame(UCHAR FAR *hdr, USHORT hlen, const UCHAR FAR *llc, USHORT llen,
                        const UCHAR FAR *body, USHORT blen, USHORT protect, USHORT mgmt, USHORT eapol)
{
   USHORT fl_irq = rt_irq_save();
   USHORT idx, pad, cmdlen, plen = 0, len, totlen;
   USHORT totblen = (USHORT)(llen + blen);
   ULONG  ph, fl;
   UCHAR FAR *s;
   dvm_tx_cmd_t FAR *t;
   UCHAR  sta, txant = lsb_ant(g_dvm_txmask);
   USHORT is_5g = (USHORT)(g_rxon.chan > 14);
   UCHAR  sub = (UCHAR)(hdr[0] & 0xF0);

   if ((USHORT)(totblen + 8) > TX_SLOT_SZ - 256) {
      rt_irq_restore(fl_irq);
      return -3;
   }
   if (rt_lock_acquire(&g_hwtxlk, (USHORT)(rt_cpu_id() + 1))) {
      rt_irq_restore(fl_irq);
      return -2;
   }
   s = iwl_txq_slot(QI_BE, &idx, &ph);
   if (!s) {
      rt_lock_release(&g_hwtxlk);
      rt_irq_restore(fl_irq);
      return -2;
   }
   pad = (USHORT)((4 - (hlen & 3)) & 3);
   cmdlen = (USHORT)(4 + sizeof(dvm_tx_cmd_t) + hlen + pad);
   fmemset(s, 0, cmdlen);
   s[0] = DVM_CMD_TX_DATA;
   s[2] = (UCHAR)idx;
   s[3] = (UCHAR)iwl_txq_qid(QI_BE);
   t = (dvm_tx_cmd_t FAR *)(s + 4);
   fmemcpy(s + 4 + sizeof(dvm_tx_cmd_t), hdr, hlen);
   if (protect) {
      UCHAR FAR *iv = s + 256;
      U32 pn;

      g_dvm_pn++;
      pn.l = g_dvm_pn;
      iv[0] = pn.b[0]; iv[1] = pn.b[1]; iv[2] = 0; iv[3] = 0x20;
      iv[4] = pn.b[2]; iv[5] = pn.b[3]; iv[6] = 0; iv[7] = 0;
      plen = 8;
      t->security = 2;                            /* IWN_CIPHER_CCMP                                        */
      fmemcpy((UCHAR FAR *)t->key, (UCHAR FAR *)g_dvm_ptk, 16);
   }
   if (llen)
      fmemcpy(s + 256 + plen, llc, llen);
   if (blen)
      fmemcpy(s + 256 + plen + llen, body, blen);
   plen = (USHORT)(plen + totblen);
   len = (USHORT)(hlen + plen);
   totlen = (USHORT)(len + (protect ? 8 : 0));    /* 5000/6000 scheduler includes 8-byte CCMP MIC           */

   fl = DVM_TX_AUTO_SEQ | DVM_TX_BT_DISABLE;
   if (!(hdr[4] & 1))                             /* unicast DA expects ACK                                 */
      fl |= DVM_TX_NEED_ACK;
   if (pad)
      fl |= DVM_TX_NEED_PADDING;

   sta = (UCHAR)((mgmt || (hdr[4] & 1)) ? DVM_STA_BCAST : DVM_STA_BSS);
   t->len = len;
   t->id = sta;
   t->lifetime = DVM_TX_LIFETIME_INF;
   t->loaddr = ph + 4 + 8;                        /* scratch dword inside dvm_tx_cmd_t                      */
   t->rts_ntries = 60;
   t->data_ntries = 15;
   t->tid = (UCHAR)((!mgmt && hlen == 26 && (hdr[0] & 0x80)) ? 0 : DVM_NONQOS_TID);
   if (mgmt || eapol || sta == DVM_STA_BCAST) {
      dvm_set_rate(&t->plcp, &t->rflags, &t->xrflags,
                   (UCHAR)(is_5g ? 0x0D : 10), (UCHAR)(is_5g ? 0 : DVM_RFLAG_CCK), txant);
      if (mgmt)
         t->timeout = (USHORT)((sub == 0x00 || sub == 0x20) ? 3 : 2);
   } else {
      fl |= DVM_TX_LINKQ;                         /* use firmware BSS LQ retry table                        */
      t->linkq = 0;
      dvm_set_rate(&t->plcp, &t->rflags, &t->xrflags,
                   (UCHAR)(is_5g ? 0x0D : 10), (UCHAR)(is_5g ? 0 : DVM_RFLAG_CCK), txant);
   }
   t->flags = fl;
   iwl_txq_kick_sta(QI_BE, idx, cmdlen, plen, totlen, sta, 1);
   rt_lock_release(&g_hwtxlk);
   rt_irq_restore(fl_irq);
   return 0;
}

int iwl6_mgmt_tx(UCHAR FAR *f, USHORT len)
{
   if (len < 24 || !g_hw_ready)
      return -1;
   return dvm_tx_frame(f, 24, NULL, 0, f + 24, (USHORT)(len - 24), 0, 1, 0);
}

int iwl6_data_tx(UCHAR FAR *hdr, USHORT hlen, const UCHAR FAR *llc, USHORT llen,
                 const UCHAR FAR *body, USHORT blen, USHORT flags)
{
   if (!g_dvm_sta_on || !g_dvm_assoc)
      return -1;
   return dvm_tx_frame(hdr, hlen, llc, llen, body, blen, (USHORT)((flags & HWTX_PROTECT) ? 1 : 0), 0,
                       (USHORT)((flags & HWTX_EAPOL) ? 1 : 0));
}

void iwl6_status(void (*ps)(const char *), void (*ph)(ULONG v, USHORT digits), void (*nl)(void))
{
   if (g_errlog_ok) {
      USHORT q;

      ps("DVMERRTBL raw dwords 0..35:");
      for (q = 0; q < ERRLOG_DW; q++) {
         ps(" "); ph(g_errlog[q], 8);
      }
      nl();
   }
   ps("DVM6000 dvmjoin="); ph(g_dvmjoin, 1); ps(" otp="); ph(g_dvm_otp, 1); ps(" rfcfg="); ph(g_dvm_rfcfg, 4);
   ps(" cal="); ph(g_cal_len[0], 3); ps("/"); ph(g_cal_len[1], 3); ps("/"); ph(g_cal_len[2], 3); ps(" decfail-group="); ph(g_dvm_dec_mc, 4); ps(" decfail-laststatus="); ph(g_dvm_dec_last, 8); ps(" tx_iq_perd/dc="); ph(g_cal_len[3], 3); ps("/"); ph(g_cal_len[4], 3);
   ps(" crystal="); ph(g_dvm_crystal, 8); ps(" temp="); ph(g_dvm_temp, 4);
   if (hw_dvm_2000()) {
      ps(" rawtemp="); ph(g_dvm_rawtemp, 4); ps(" volt="); ph(g_dvm_volt, 4);
   }
   ps(" chan="); ph(g_rxon.chan, 2); nl();
   ps("DVMRS rung="); ph(g_dvm_rs_cur, 2); ps("/"); ph(g_dvm_lad_n, 2); ps(" mimo="); ph(g_dvm_lad_delim, 2);
   ps(" plcp="); ph(g_dvm_rs_cur < g_dvm_lad_n ? g_dvm_lad[g_dvm_rs_cur].plcp : 0, 2);
   ps(" fl="); ph(g_dvm_rs_cur < g_dvm_lad_n ? ((ULONG)g_dvm_lad[g_dvm_rs_cur].rflags | ((ULONG)g_dvm_lad[g_dvm_rs_cur].xrflags << 8)) : 0UL, 4);
   ps(" up="); ph(g_dvm_rs_up, 4); ps(" down="); ph(g_dvm_rs_down, 4); ps(" ok%="); ph(g_dvm_rs_pct, 3); nl();
}
