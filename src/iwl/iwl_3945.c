/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * iwl_3945.c - Intel PRO/Wireless 3945ABG back end (8086:4222, 8086:4227; iwlwifi-3945-2.ucode).
 *
 * Register layout, firmware commands, BSM boot sequence, EEPROM power-group tables and RF/DSP gain tables follow
 * OpenBSD's wpi(4) (if_wpi.c / if_wpireg.h, ISC licence) and Linux iwlegacy (3945-mac.c, GPL-2.0-only).
 *
 * The 3945ABG is 802.11a/b/g only (no HT / A-MPDU) with its own pre-4965 DMA engine (64-entry RX ring, 8x256-entry
 * 16 KB-aligned TX rings, ALM bypass scheduler, BSM firmware bootstrap, plain EEPROM, host-computed per-rate TX power).
 * All DMA memory for 3945 is allocated on demand in iwl39_up(), so other families pay zero memory overhead.
 */
#include "iwl.h"

/* ---- 3945 CSR / FH / PRPH / BSM registers ---------------------------------------------------------------- */
#define WPI_HW_IF_CONFIG            0x000UL
#define WPI_INT                     0x008UL
#define WPI_MASK                    0x00CUL
#define WPI_FH_INT                  0x010UL
#define WPI_GPIO_IN                 0x018UL
#define WPI_RESET                   0x020UL
#define WPI_GP_CNTRL                0x024UL
#define WPI_EEPROM                  0x02CUL
#define WPI_EEPROM_GP               0x030UL
#define WPI_UCODE_GP1_CLR           0x05CUL
#define WPI_UCODE_GP2               0x060UL
#define WPI_GIO_CHICKEN             0x100UL
#define WPI_ANA_PLL                 0x20CUL
#define WPI_MEM_RADDR               0x40CUL
#define WPI_MEM_RDATA               0x41CUL
#define WPI_PRPH_WADDR              0x444UL
#define WPI_PRPH_RADDR              0x448UL
#define WPI_PRPH_WDATA              0x44CUL
#define WPI_PRPH_RDATA              0x450UL
#define WPI_HBUS_TARG_WRPTR         0x460UL
#define WPI_FH_CBBC_CTRL(q)         (0x940UL + (ULONG)(q) * 8UL)
#define WPI_FH_CBBC_BASE(q)         (0x944UL + (ULONG)(q) * 8UL)
#define WPI_FH_RX_CONFIG            0xC00UL
#define WPI_FH_RX_BASE              0xC04UL
#define WPI_FH_RX_WPTR              0xC20UL
#define WPI_FH_RX_RPTR_ADDR         0xC24UL
#define WPI_FH_RSSR_TBL             0xCC0UL
#define WPI_FH_RX_STATUS            0xCC4UL
#define WPI_FH_TX_CONFIG(q)         (0xD00UL + (ULONG)(q) * 32UL)
#define WPI_FH_TX_BASE              0xE80UL
#define WPI_FH_MSG_CONFIG           0xE88UL
#define WPI_FH_TX_STATUS            0xE90UL

#define WPI_ALM_SCHED_MODE          0x2E00UL
#define WPI_ALM_SCHED_ARASTAT       0x2E04UL
#define WPI_ALM_SCHED_TXFACT        0x2E10UL
#define WPI_ALM_SCHED_TXF4MF        0x2E14UL
#define WPI_ALM_SCHED_TXF5MF        0x2E20UL
#define WPI_ALM_SCHED_SBYPASS_MODE1 0x2E2CUL
#define WPI_ALM_SCHED_SBYPASS_MODE2 0x2E30UL
#define WPI_APMG_CLK_ENA            0x3004UL
#define WPI_APMG_CLK_DIS            0x3008UL
#define WPI_APMG_PS                 0x300CUL
#define WPI_APMG_PCI_STT            0x3010UL
#define WPI_APMG_RFKILL             0x3014UL
#define WPI_BSM_WR_CTRL             0x3400UL
#define WPI_BSM_WR_MEM_SRC          0x3404UL
#define WPI_BSM_WR_MEM_DST          0x3408UL
#define WPI_BSM_WR_DWCOUNT          0x340CUL
#define WPI_BSM_DRAM_TEXT_ADDR      0x3490UL
#define WPI_BSM_DRAM_TEXT_SIZE      0x3494UL
#define WPI_BSM_DRAM_DATA_ADDR      0x3498UL
#define WPI_BSM_DRAM_DATA_SIZE      0x349CUL
#define WPI_BSM_SRAM_BASE           0x3800UL

#define WPI_HW_IF_ALM_MB            (1UL << 8)
#define WPI_HW_IF_ALM_MM            (1UL << 9)
#define WPI_HW_IF_SKU_MRC           (1UL << 10)
#define WPI_HW_IF_REV_D             (1UL << 11)
#define WPI_HW_IF_TYPE_B            (1UL << 12)
#define WPI_PRPH_DWORD              (3UL << 24)
#define WPI_GPIO_IN_VMAIN           (1UL << 9)
#define WPI_RESET_NEVO              (1UL << 0)
#define WPI_RESET_SW                (1UL << 7)
#define WPI_RESET_MASTER_DISABLED   (1UL << 8)
#define WPI_RESET_STOP_MASTER       (1UL << 9)
#define WPI_GP_MAC_CLOCK_READY      (1UL << 0)
#define WPI_GP_INIT_DONE            (1UL << 2)
#define WPI_GP_MAC_ACCESS_REQ       (1UL << 3)
#define WPI_GP_SLEEP                (1UL << 4)
#define WPI_GP_PS_MASK              (7UL << 24)
#define WPI_GP_MAC_PS               (4UL << 24)
#define WPI_GP_RFKILL               (1UL << 27)
#define WPI_GIO_L1A_NO_L0S_RX       (1UL << 23)
#define WPI_ANA_PLL_INIT            (1UL << 24)
#define WPI_GP1_RFKILL              (1UL << 1)
#define WPI_GP1_CMD_BLOCKED         (1UL << 2)
#define WPI_FH_RX_STATUS_IDLE       (1UL << 24)
#define WPI_BSM_START_EN            (1UL << 30)
#define WPI_BSM_START               (1UL << 31)
#define WPI_FW_UPDATED              (1UL << 31)
#define WPI_FW_DATA_BASE            0x00800000UL
#define WPI_FW_DATA_MAXSZ           32768UL
#define WPI_FW_TEXT_MAXSZ           81920UL

#define WPI_INT_ALIVE               (1UL << 0)
#define WPI_INT_WAKEUP              (1UL << 1)
#define WPI_INT_SW_RX               (1UL << 3)
#define WPI_INT_RF_TOGGLED          (1UL << 7)
#define WPI_INT_SW_ERR              (1UL << 25)
#define WPI_INT_FH_TX               (1UL << 27)
#define WPI_INT_HW_ERR              (1UL << 29)
#define WPI_INT_FH_RX               (1UL << 31)
#define WPI_INT_MASK                (WPI_INT_SW_ERR | WPI_INT_HW_ERR | WPI_INT_FH_TX | WPI_INT_FH_RX | \
                                     WPI_INT_ALIVE | WPI_INT_WAKEUP | WPI_INT_SW_RX | WPI_INT_RF_TOGGLED)
#define WPI_FH_INT_RX               ((1UL << 16) | (1UL << 17) | (1UL << 18) | (1UL << 30))
#define WPI_FH_TX_IDLE(q)           ((1UL << ((q) + 24)) | (1UL << ((q) + 16)))

#define WPI_EEPROM_READ_VALID       (1UL << 0)
#define WPI_EEPROM_CMD              (1UL << 1)
#define WPI_EEPROM_GP_IF_OWNER      0x00000180UL
#define WPI_APMG_PS_PWR_SRC_MASK    (3UL << 24)
#define WPI_APMG_CLK_DMA            (1UL << 9)
#define WPI_APMG_CLK_BSM            (1UL << 11)
#define WPI_APMG_PCI_STT_L1A_DIS    (1UL << 11)

/* ---- rings & commands ------------------------------------------------------------------------------------ */
#define WPI_TX_RING_COUNT           256
#define WPI_RX_RING_LOG             6
#define WPI_RX_RING_COUNT           64
#define WPI_NTXQUEUES               8
#define WPI_NDMACHNLS               6
#define WPI_TX_SLOTS                32
#define WPI_TX_SLOT_SZ              2048U
#define WPI_CMD_BUF_SZ              2048U
#define WPI_CMD_QID                 4
#define WPI_DATA_QID                0

#define WPI_PAD32(x)                ((((ULONG)(x) + 3UL) & ~3UL) - (ULONG)(x))

/* Notifications */
#define WPI_UC_READY                1
#define WPI_RX_DONE                 27
#define WPI_TX_DONE                 28
#define WPI_START_SCAN              130
#define WPI_STOP_SCAN               132
#define WPI_STATE_CHANGED           161
#define WPI_UCODE_INIT              9

/* Host commands */
#define WPI_CMD_RXON                16
#define WPI_CMD_EDCA_PARAMS         19
#define WPI_CMD_TIMING              20
#define WPI_CMD_ADD_NODE            24
#define WPI_CMD_TX_DATA             28
#define WPI_CMD_MRR_SETUP           71
#define WPI_CMD_SET_LED             72
#define WPI_CMD_SET_POWER_MODE      119
#define WPI_CMD_SCAN                128
#define WPI_CMD_TXPOWER             151
#define WPI_CMD_BT_COEX             155

/* RXON flags & filters */
#define WPI_MODE_STA                3
#define WPI_RXON_24GHZ              (1UL << 0)
#define WPI_RXON_AUTO               (1UL << 2)
#define WPI_RXON_SHSLOT             (1UL << 4)
#define WPI_RXON_SHPREAMBLE         (1UL << 5)
#define WPI_RXON_TSF                (1UL << 15)
#define WPI_FILTER_MULTICAST        (1UL << 2)
#define WPI_FILTER_BSS              (1UL << 5)

/* Nodes, keys, TX flags */
#define WPI_ID_BSS                  0
#define WPI_ID_BROADCAST            24
#define WPI_NODE_UPDATE             1
#define WPI_FLAG_SET_KEY            1
#define WPI_KFLAG_CCMP              0x0002U
#define WPI_KFLAG_MAP               0x0008U
#define WPI_KFLAG_INVALID           0x0800U
#define WPI_KFLAG_MCAST             0x4000U
#define WPI_ACTION_SET_RATE         (1UL << 2)
#define WPI_ANTENNA_BOTH            0xC0U

#define WPI_TX_NEED_ACK             (1UL << 3)
#define WPI_TX_BT_DISABLE           (1UL << 12)
#define WPI_TX_AUTO_SEQ             (1UL << 13)
#define WPI_CIPHER_CCMP             2
#define WPI_LIFETIME_INF            0xFFFFFFFFUL

#define WPI_RX_NOERROR              0x00000003UL
#define WPI_RX_CIPHER_MASK          0x00000700UL
#define WPI_RX_CIPHER_CCMP          0x00000200UL
#define WPI_RX_DECRYPT_MASK         0x00001800UL
#define WPI_RX_DECRYPT_OK           0x00001800UL
#define WPI_RSSI_OFFSET             95

/* EEPROM offsets (16-bit word addresses) */
#define WPI_EEPROM_MAC              0x015UL
#define WPI_EEPROM_REVISION         0x035UL
#define WPI_EEPROM_CAPABILITIES     0x045UL
#define WPI_EEPROM_TYPE             0x04AUL
#define WPI_EEPROM_DOMAIN           0x060UL
#define WPI_EEPROM_BAND1            0x063UL
#define WPI_EEPROM_BAND2            0x072UL
#define WPI_EEPROM_BAND3            0x080UL
#define WPI_EEPROM_BAND4            0x08DUL
#define WPI_EEPROM_BAND5            0x099UL
#define WPI_EEPROM_POWER_GRP        0x100UL

#define WPI_RIDX_OFDM6              0
#define WPI_RIDX_OFDM36             5
#define WPI_RIDX_OFDM48             6
#define WPI_RIDX_OFDM54             7
#define WPI_RIDX_CCK1               8
#define WPI_RIDX_CCK2               9
#define WPI_RIDX_CCK11              11
#define WPI_RIDX_MAX                11
#define WPI_MAX_PWR_INDEX           77

/* ---- packed firmware ABI structures ---------------------------------------------------------------------- */
#pragma pack(push, 1)

typedef struct {
   ULONG  txbase[8];
   ULONG  next;
   ULONG  rsvd[2];
} wpi_shared_t;                                 /* 44 bytes */

typedef struct {
   ULONG  flags;
   struct {
      ULONG addr;
      ULONG len;
   } segs[4];
   UCHAR  rsvd[28];
} wpi_tx_desc_t;                                /* 64 bytes */

typedef struct {
   UCHAR  nrts;
   UCHAR  retrycnt;
   UCHAR  nkill;
   UCHAR  rate;
   ULONG  duration;
   ULONG  status;
} wpi_tx_stat_t;                                /* 12 bytes */

typedef struct {
   ULONG  len;
   UCHAR  type;
   UCHAR  flags;
   UCHAR  idx;
   UCHAR  qid;
} wpi_rx_desc_t;                                /* 8 bytes */

typedef struct {
   UCHAR  myaddr[6];
   USHORT rsvd1;
   UCHAR  bssid[6];
   USHORT rsvd2;
   ULONG  rsvd3[2];
   UCHAR  mode;
   UCHAR  rsvd4[3];
   UCHAR  ofdm_mask;
   UCHAR  cck_mask;
   USHORT associd;
   ULONG  flags;
   ULONG  filter;
   UCHAR  chan;
   UCHAR  rsvd6[3];
} wpi_rxon_t;                                   /* 44 bytes */

typedef struct {
   ULONG  flags;
   struct {
      USHORT cwmin;
      USHORT cwmax;
      UCHAR  aifsn;
      UCHAR  rsvd;
      USHORT txoplimit;
   } ac[4];
} wpi_edca_t;                                   /* 36 bytes */

typedef struct {
   ULONG  tsf_lo;
   ULONG  tsf_hi;
   USHORT bintval;
   USHORT atim;
   ULONG  binitval;
   USHORT lintval;
   UCHAR  dtim_period;
   UCHAR  rsvd;
} wpi_timing_t;                                 /* 20 bytes */

typedef struct {
   UCHAR  control;
   UCHAR  rsvd1[3];
   UCHAR  macaddr[6];
   USHORT rsvd2;
   UCHAR  id;
   UCHAR  flags;
   USHORT rsvd3;
   USHORT kflags;
   UCHAR  tsc2;
   UCHAR  rsvd4;
   USHORT ttak[5];
   UCHAR  kid;
   UCHAR  rsvd5;
   UCHAR  key[16];
   ULONG  action;
   ULONG  mask;
   USHORT tid;
   UCHAR  plcp;
   UCHAR  antenna;
   UCHAR  add_imm;
   UCHAR  del_imm;
   USHORT add_imm_start;
} wpi_node_t;                                   /* 64 bytes */

typedef struct {
   USHORT len;
   USHORT lnext;
   ULONG  flags;
   UCHAR  plcp;
   UCHAR  id;
   UCHAR  tid;
   UCHAR  security;
   UCHAR  key[16];
   UCHAR  tkip[8];
   ULONG  fnext;
   ULONG  lifetime;
   UCHAR  ofdm_mask;
   UCHAR  cck_mask;
   UCHAR  rts_ntries;
   UCHAR  data_ntries;
   USHORT timeout;
   USHORT txop;
} wpi_cmd_data_t;                               /* 52 bytes */

typedef struct {
   ULONG  which;
   struct {
      UCHAR plcp;
      UCHAR flags;
      UCHAR ntries;
      UCHAR next;
   } rates[12];
} wpi_mrr_t;                                    /* 52 bytes */

typedef struct {
   ULONG  unit;
   UCHAR  which;
   UCHAR  off;
   UCHAR  on;
   UCHAR  rsvd;
} wpi_led_t;                                    /* 8 bytes */

typedef struct {
   ULONG  flags;
   ULONG  rxtimeout;
   ULONG  txtimeout;
   ULONG  intval[5];
} wpi_pmgt_t;                                   /* 32 bytes */

typedef struct {
   USHORT len;
   UCHAR  rsvd1;
   UCHAR  nchan;
   USHORT quiet_time;
   USHORT quiet_threshold;
   USHORT crc_threshold;
   USHORT rsvd2;
   ULONG  max_svc;
   ULONG  pause_svc;
   ULONG  flags;
   ULONG  filter;
} wpi_scan_hdr_t;                               /* 28 bytes */

typedef struct {
   UCHAR  id;
   UCHAR  len;
   UCHAR  data[32];
} wpi_scan_essid_t;                             /* 34 bytes */

typedef struct {
   UCHAR  flags;
   UCHAR  chan;
   UCHAR  rf_gain;
   UCHAR  dsp_gain;
   USHORT active;
   USHORT passive;
} wpi_scan_chan_t;                              /* 8 bytes */

typedef struct {
   UCHAR  band;
   UCHAR  rsvd;
   USHORT chan;
   struct {
      UCHAR plcp;
      UCHAR rf_gain;
      UCHAR dsp_gain;
      UCHAR rsvd;
   } rates[12];
} wpi_txpower_t;                                /* 52 bytes */

typedef struct {
   UCHAR  flags;
   UCHAR  lead_time;
   UCHAR  max_kill;
   UCHAR  rsvd;
   ULONG  kill_ack;
   ULONG  kill_cts;
} wpi_btcoex_t;                                 /* 12 bytes */

typedef struct {
   UCHAR  len;
   UCHAR  id;
   UCHAR  rssi;
   UCHAR  agc;
   USHORT signal;
   USHORT noise;
} wpi_rx_stat_t;                                /* 8 bytes */

typedef struct {
   USHORT chan;
   USHORT flags;
   UCHAR  rsvd;
   UCHAR  rate;
   USHORT len;
} wpi_rx_head_t;                                /* 8 bytes */

typedef struct {
   ULONG  flags;
   ULONG  tsf_lo;
   ULONG  tsf_hi;
   ULONG  tbeacon;
} wpi_rx_tail_t;                                /* 16 bytes */

typedef struct {
   ULONG  version;
   UCHAR  revision[8];
   UCHAR  type;
   UCHAR  subtype;
   USHORT rsvd;
   ULONG  logptr;
   ULONG  errptr;
   ULONG  timestamp;
   ULONG  valid;
} wpi_ucode_info_t;                             /* 32 bytes */

typedef struct {
   UCHAR       flags;
   signed char maxpwr;
} wpi_eeprom_chan_t;                            /* 2 bytes */

typedef struct {
   struct {
      UCHAR       index;
      signed char power;
      USHORT      volt;
   } samples[5];
   long        coef[5];
   long        corr[5];
   signed char maxpwr;
   UCHAR       chan;
   short       temp;
} wpi_eeprom_group_t;                           /* 64 bytes */

typedef struct {
   ULONG  desc;
   ULONG  time;
   ULONG  blink[2];
   ULONG  ilink[2];
   ULONG  data;
} wpi_fwdump_t;                                 /* 28 bytes */

#pragma pack(pop)

/* Compile-time layout assertions */
#define WPI_SIZE_IS(t, n) typedef char wpi_chk_##t[(sizeof(t) == (n)) ? 1 : -1]
WPI_SIZE_IS(wpi_shared_t, 44);
WPI_SIZE_IS(wpi_tx_desc_t, 64);
WPI_SIZE_IS(wpi_tx_stat_t, 12);
WPI_SIZE_IS(wpi_rx_desc_t, 8);
WPI_SIZE_IS(wpi_rxon_t, 44);
WPI_SIZE_IS(wpi_edca_t, 36);
WPI_SIZE_IS(wpi_timing_t, 20);
WPI_SIZE_IS(wpi_node_t, 64);
WPI_SIZE_IS(wpi_cmd_data_t, 52);
WPI_SIZE_IS(wpi_mrr_t, 52);
WPI_SIZE_IS(wpi_led_t, 8);
WPI_SIZE_IS(wpi_pmgt_t, 32);
WPI_SIZE_IS(wpi_scan_hdr_t, 28);
WPI_SIZE_IS(wpi_scan_essid_t, 34);
WPI_SIZE_IS(wpi_scan_chan_t, 8);
WPI_SIZE_IS(wpi_txpower_t, 52);
WPI_SIZE_IS(wpi_btcoex_t, 12);
WPI_SIZE_IS(wpi_rx_stat_t, 8);
WPI_SIZE_IS(wpi_rx_head_t, 8);
WPI_SIZE_IS(wpi_rx_tail_t, 16);
WPI_SIZE_IS(wpi_ucode_info_t, 32);
WPI_SIZE_IS(wpi_eeprom_chan_t, 2);
WPI_SIZE_IS(wpi_eeprom_group_t, 64);
WPI_SIZE_IS(wpi_fwdump_t, 28);

/* ---- hardware rate & RF/DSP gain tables (OpenBSD if_wpireg.h) -------------------------------------------- */
static const struct { UCHAR rate; UCHAR plcp; } g_wpi_rates[12] = {
   {  12, 0x0D }, {  18, 0x0F }, {  24, 0x05 }, {  36, 0x07 },
   {  48, 0x09 }, {  72, 0x0B }, {  96, 0x01 }, { 108, 0x03 },
   {   2,   10 }, {   4,   20 }, {  11,   55 }, {  22,  110 }
};

static const UCHAR g_rf_gain_2g[WPI_MAX_PWR_INDEX + 1] = {
   0xFB, 0xFB, 0xFB, 0xFB, 0xFB, 0xFB, 0xFB, 0xFB, 0xBB, 0xBB, 0xBB,
   0xBB, 0xF3, 0xF3, 0xF3, 0xF3, 0xF3, 0xD3, 0xD3, 0xB3, 0xB3, 0xB3,
   0x93, 0x93, 0x93, 0x93, 0x93, 0x93, 0x93, 0x73, 0xEB, 0xEB, 0xEB,
   0xCB, 0xCB, 0xCB, 0xCB, 0xCB, 0xCB, 0xCB, 0xAB, 0xAB, 0xAB, 0x8B,
   0xE3, 0xE3, 0xE3, 0xE3, 0xE3, 0xE3, 0xC3, 0xC3, 0xC3, 0xC3, 0xA3,
   0xA3, 0xA3, 0xA3, 0x83, 0x83, 0x83, 0x83, 0x63, 0x63, 0x63, 0x63,
   0x43, 0x43, 0x43, 0x43, 0x23, 0x23, 0x23, 0x23, 0x03, 0x03, 0x03,
   0x03
};

static const UCHAR g_rf_gain_5g[WPI_MAX_PWR_INDEX + 1] = {
   0xFB, 0xFB, 0xFB, 0xDB, 0xDB, 0xBB, 0xBB, 0x9B, 0x9B, 0x7B, 0x7B,
   0x7B, 0x7B, 0x5B, 0x3B, 0x3B, 0x3B, 0x3B, 0x3B, 0x3B, 0x1B, 0x1B,
   0x1B, 0x73, 0x73, 0x73, 0x53, 0x53, 0x53, 0x53, 0x53, 0x33, 0x33,
   0x33, 0x33, 0x13, 0x13, 0x13, 0x13, 0x13, 0xAB, 0xAB, 0xAB, 0x8B,
   0x8B, 0x8B, 0x8B, 0x6B, 0x6B, 0x6B, 0x6B, 0x4B, 0x4B, 0x4B, 0x4B,
   0x2B, 0x2B, 0x2B, 0x2B, 0x0B, 0x0B, 0x0B, 0x0B, 0x83, 0x83, 0x63,
   0x63, 0x63, 0x63, 0x43, 0x43, 0x43, 0x43, 0x23, 0x23, 0x23, 0x23,
   0x03
};

static const UCHAR g_dsp_gain_2g[WPI_MAX_PWR_INDEX + 1] = {
   0x7F, 0x7F, 0x7F, 0x7F, 0x7D, 0x6E, 0x69, 0x62, 0x7D, 0x73, 0x6C,
   0x63, 0x77, 0x6F, 0x69, 0x61, 0x5C, 0x6A, 0x64, 0x78, 0x71, 0x6B,
   0x7D, 0x77, 0x70, 0x6A, 0x65, 0x61, 0x5B, 0x6B, 0x79, 0x73, 0x6D,
   0x7F, 0x79, 0x73, 0x6C, 0x66, 0x60, 0x5C, 0x6E, 0x68, 0x62, 0x74,
   0x7D, 0x77, 0x71, 0x6B, 0x65, 0x60, 0x71, 0x6A, 0x66, 0x5F, 0x71,
   0x6A, 0x66, 0x5F, 0x71, 0x6A, 0x66, 0x5F, 0x71, 0x6A, 0x66, 0x5F,
   0x71, 0x6A, 0x66, 0x5F, 0x71, 0x6A, 0x66, 0x5F, 0x71, 0x6A, 0x66,
   0x5F
};

static const UCHAR g_dsp_gain_5g[WPI_MAX_PWR_INDEX + 1] = {
   0x7F, 0x78, 0x72, 0x77, 0x65, 0x71, 0x66, 0x72, 0x67, 0x75, 0x6B,
   0x63, 0x5C, 0x6C, 0x7D, 0x76, 0x6D, 0x66, 0x60, 0x5A, 0x68, 0x62,
   0x5C, 0x76, 0x6F, 0x68, 0x7E, 0x79, 0x71, 0x69, 0x63, 0x76, 0x6F,
   0x68, 0x62, 0x74, 0x6D, 0x66, 0x62, 0x5D, 0x71, 0x6B, 0x63, 0x78,
   0x71, 0x6B, 0x63, 0x78, 0x71, 0x6B, 0x63, 0x78, 0x71, 0x6B, 0x63,
   0x78, 0x71, 0x6B, 0x63, 0x78, 0x71, 0x6B, 0x63, 0x6B, 0x63, 0x78,
   0x71, 0x6B, 0x63, 0x78, 0x71, 0x6B, 0x63, 0x78, 0x71, 0x6B, 0x63,
   0x78
};

static const struct {
   ULONG addr;
   UCHAR nchan;
   UCHAR chan[14];
} g_wpi_bands[5] = {
   { WPI_EEPROM_BAND1, 14, { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14 } },
   { WPI_EEPROM_BAND2, 13, { 183, 184, 185, 187, 188, 189, 192, 196, 7, 8, 11, 12, 16 } },
   { WPI_EEPROM_BAND3, 12, { 34, 36, 38, 40, 42, 44, 46, 48, 52, 56, 60, 64 } },
   { WPI_EEPROM_BAND4, 11, { 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140 } },
   { WPI_EEPROM_BAND5,  6, { 145, 149, 153, 157, 161, 165 } }
};

/* ---- 3945 driver state ----------------------------------------------------------------------------------- */
typedef struct {
   UCHAR       chan;
   signed char maxpwr;
   short       temp;
   struct {
      UCHAR       index;
      signed char power;
   } samples[5];
} wpi_pwrgrp_t;

/* DMA buffers (allocated once on first iwl39_up) */
static USHORT         g_wpi_alloc_ok;
static DMA            g_wpi_shared_dma;
static wpi_shared_t  *g_wpi_shared;
static DMA            g_wpi_rxd_dma;            /* 16 KB block containing 16 KB-aligned 256-byte RX desc ring */
static ULONG         *g_wpi_rxd;
static ULONG          g_wpi_rxd_phys;
static DMA            g_wpi_rxbuf_dma[4];       /* 4 x 64 KB = 64 x 4 KB RX buffers                          */
static DMA            g_wpi_txd_dma[WPI_NTXQUEUES];   /* 8 x 28 KB -> 16 KB-aligned 16 KB TX desc rings      */
static wpi_tx_desc_t *g_wpi_txd[WPI_NTXQUEUES];
static ULONG          g_wpi_txd_phys[WPI_NTXQUEUES];
static DMA            g_wpi_cmd_dma;            /* 2048-byte synchronous command buffer                       */
static DMA            g_wpi_txbuf_dma;          /* 64 KB = 32 x 2048-byte TX data/mgmt slots                  */
static DMA            g_wpi_fwd_dma;            /* 32 KB BSM firmware data buffer                             */
static DMA            g_wpi_fwt_dma;            /* 80 KB BSM firmware text buffer                             */

/* Transport & interrupt state */
static USHORT         g_wpi_on;
static USHORT         g_wpi_irq_masked;
static USHORT         g_wpi_svc_lock, g_wpi_svc_again;
static USHORT         g_wpi_rxcur, g_wpi_rxwptr;
static USHORT         g_wpi_cmdcur, g_wpi_txcur;
static USHORT         g_wpi_tx_queued;
static USHORT         g_wpi_alive_flag, g_wpi_uc_valid;
static USHORT         g_wpi_cmd_wait, g_wpi_cmd_done, g_wpi_cmd_err;
static UCHAR          g_wpi_cmd_idx;
static USHORT         g_wpi_scan_done;
static ULONG          g_wpi_intmask;
static ULONG          g_wpi_int_seen;
static USHORT         g_wpi_svc_runs, g_wpi_svc_work, g_wpi_rx_pkts;
static USHORT         g_wpi_last_code, g_wpi_cmd_to;

/* Firmware error dump */
static ULONG          g_wpi_errptr;
static USHORT         g_wpi_err_ok;
static wpi_fwdump_t   g_wpi_errdump;

/* Command history (for status.txt) */
#define WPI_CLOG_N 16
static struct { UCHAR code; short rc; } g_wpi_clog[WPI_CLOG_N];
static USHORT         g_wpi_clog_n;

/* EEPROM / radio / link state */
static UCHAR          g_wpi_cap, g_wpi_type;
static USHORT         g_wpi_rev;
static char           g_wpi_domain[5];
static signed char    g_wpi_maxpwr[256];
static wpi_pwrgrp_t   g_wpi_groups[5];
static int            g_wpi_temp;
static wpi_rxon_t     g_wpi_rxon;
static USHORT         g_wpi_sta_on, g_wpi_assoc;
static UCHAR          g_wpi_ptk[16];
static ULONG          g_wpi_pn;
static UCHAR          g_wpi_scanbuf[2048];

/* Simple AMRR-like data rate adaptation (index into g_wpi_rates: 0..7 OFDM, 8..11 CCK) */
static UCHAR          g_wpi_ridx;
static USHORT         g_wpi_rt_ok, g_wpi_rt_retry, g_wpi_rt_fail;
static ULONG          g_wpi_rt_ms;

/* ---- low-level register & PRPH helpers ------------------------------------------------------------------- */
static void wpi_step(USHORT n)
{
   g_hw_state = n;
   tcom('['); tcom('w'); th8((UCHAR)n); tcom(']');
}

static int wpi_fail(const char *what, ULONG v)
{
   dd_err(what, v);
   g_hw_failed = 1;
   return -1;
}

static void wpi_setbits(ULONG reg, ULONG mask)
{
   mmio_wr(reg, mmio_rd(reg) | mask);
}

static void wpi_clrbits(ULONG reg, ULONG mask)
{
   mmio_wr(reg, mmio_rd(reg) & ~mask);
}

static int wpi_nic_lock(void)
{
   USHORT n;

   wpi_setbits(WPI_GP_CNTRL, WPI_GP_MAC_ACCESS_REQ);
   for (n = 0; n < 1000; n++) {
      if ((mmio_rd(WPI_GP_CNTRL) & (WPI_GP_MAC_CLOCK_READY | WPI_GP_SLEEP)) == WPI_GP_MAC_CLOCK_READY)
         return 0;
      dd_iodelay(10);
   }
   return -1;
}

static void wpi_nic_unlock(void)
{
   wpi_clrbits(WPI_GP_CNTRL, WPI_GP_MAC_ACCESS_REQ);
}

static ULONG wpi_prph_rd(ULONG addr)
{
   mmio_wr(WPI_PRPH_RADDR, WPI_PRPH_DWORD | addr);
   (void)mmio_rd(WPI_PRPH_RADDR);
   return mmio_rd(WPI_PRPH_RDATA);
}

static void wpi_prph_wr(ULONG addr, ULONG data)
{
   mmio_wr(WPI_PRPH_WADDR, WPI_PRPH_DWORD | addr);
   (void)mmio_rd(WPI_PRPH_WADDR);
   mmio_wr(WPI_PRPH_WDATA, data);
}

static void wpi_prph_set(ULONG addr, ULONG mask)
{
   wpi_prph_wr(addr, wpi_prph_rd(addr) | mask);
}

static void wpi_prph_clr(ULONG addr, ULONG mask)
{
   wpi_prph_wr(addr, wpi_prph_rd(addr) & ~mask);
}

static ULONG wpi_mem_rd(ULONG addr)
{
   mmio_wr(WPI_MEM_RADDR, addr);
   (void)mmio_rd(WPI_MEM_RADDR);
   return mmio_rd(WPI_MEM_RDATA);
}

static void wpi_dump_fw_error(void)
{
   ULONG cnt, off;
   USHORT i;
   ULONG *dst;

   if (g_wpi_errptr < WPI_FW_DATA_BASE ||
       g_wpi_errptr + sizeof(wpi_fwdump_t) > WPI_FW_DATA_BASE + WPI_FW_DATA_MAXSZ)
      return;
   if (wpi_nic_lock() != 0)
      return;
   cnt = wpi_mem_rd(g_wpi_errptr);
   if (cnt != 0UL && cnt <= 64UL) {
      off = g_wpi_errptr + 4UL;
      dst = (ULONG *)&g_wpi_errdump;
      for (i = 0; i < (USHORT)(sizeof(wpi_fwdump_t) / 4); i++)
         dst[i] = wpi_mem_rd(off + (ULONG)i * 4UL);
      g_wpi_err_ok = 1;
   }
   wpi_nic_unlock();
}

static void wpi_set_mask(ULONG m)
{
   g_wpi_intmask = m;
   mmio_wr(WPI_MASK, g_irq_deferred ? 0UL : m);
}

/* ---- DMA ring & buffer allocation (only called for 3945) ------------------------------------------------- */
static UCHAR *wpi_rxbuf_va(USHORT i)
{
   return g_wpi_rxbuf_dma[i >> 4].va + (ULONG)(i & 15) * 4096UL;
}

static ULONG wpi_rxbuf_phys(USHORT i)
{
   return g_wpi_rxbuf_dma[i >> 4].phys + (ULONG)(i & 15) * 4096UL;
}

static int wpi_alloc(void)
{
   USHORT i, q;
   ULONG  off;

   if (g_wpi_alloc_ok)
      return 0;

   if (dma_big_alloc(4096UL, 4096, &g_wpi_shared_dma) != 0)
      return -1;
   g_wpi_shared = (wpi_shared_t *)g_wpi_shared_dma.va;
   rt_setmem((PVOID)g_wpi_shared, 0, 4096);

   /* 16 KB-aligned 256-byte RX descriptor ring */
   if (dma_big_alloc(16384UL, 4096, &g_wpi_rxd_dma) != 0)
      return -2;
   off = (16384UL - (g_wpi_rxd_dma.phys & 16383UL)) & 16383UL;
   g_wpi_rxd      = (ULONG *)(g_wpi_rxd_dma.va + off);
   g_wpi_rxd_phys = g_wpi_rxd_dma.phys + off;

   /* 64 x 4 KB RX buffers in 4 x 64 KB contiguous chunks */
   for (i = 0; i < 4; i++) {
      if (dma_big_alloc(65536UL, 4096, &g_wpi_rxbuf_dma[i]) != 0)
         return -3;
      rt_setmem((PVOID)g_wpi_rxbuf_dma[i].va, 0, 32768U);
      rt_setmem((PVOID)(g_wpi_rxbuf_dma[i].va + 32768UL), 0, 32768U);
   }

   /* 8 x 16 KB-aligned TX descriptor rings (28 KB each guarantees a 16 KB-aligned 16 KB slice) */
   for (q = 0; q < WPI_NTXQUEUES; q++) {
      if (dma_big_alloc(28672UL, 4096, &g_wpi_txd_dma[q]) != 0)
         return -4;
      off = (16384UL - (g_wpi_txd_dma[q].phys & 16383UL)) & 16383UL;
      g_wpi_txd[q]      = (wpi_tx_desc_t *)(g_wpi_txd_dma[q].va + off);
      g_wpi_txd_phys[q] = g_wpi_txd_dma[q].phys + off;
      rt_setmem((PVOID)g_wpi_txd[q], 0, 16384U);
      g_wpi_shared->txbase[q] = g_wpi_txd_phys[q];
   }

   /* Synchronous command buffer + 32 x 2048-byte TX data/mgmt slots */
   if (dma_get_al(WPI_CMD_BUF_SZ, 256, &g_wpi_cmd_dma) != 0)
      return -5;
   if (dma_big_alloc((ULONG)WPI_TX_SLOTS * WPI_TX_SLOT_SZ, 4096, &g_wpi_txbuf_dma) != 0)
      return -6;
   rt_setmem((PVOID)g_wpi_txbuf_dma.va, 0, 32768U);
   rt_setmem((PVOID)(g_wpi_txbuf_dma.va + 32768UL), 0, 32768U);

   /* BSM firmware staging buffers (32 KB data + 80 KB text) */
   if (dma_big_alloc(WPI_FW_DATA_MAXSZ, 4096, &g_wpi_fwd_dma) != 0)
      return -7;
   if (dma_big_alloc(WPI_FW_TEXT_MAXSZ, 4096, &g_wpi_fwt_dma) != 0)
      return -8;

   g_wpi_alloc_ok = 1;
   return 0;
}

/* ---- EEPROM reading (OpenBSD wpi_read_prom_data / wpi_read_eeprom) --------------------------------------- */
static int wpi_prom_read(ULONG addr, void *data, USHORT count)
{
   UCHAR *out = (UCHAR *)data;
   ULONG  val = 0;
   USHORT n;

   if (wpi_nic_lock() != 0)
      return -1;
   while (count > 0) {
      mmio_wr(WPI_EEPROM, addr << 2);
      wpi_clrbits(WPI_EEPROM, WPI_EEPROM_CMD);
      for (n = 0; n < 20; n++) {
         val = mmio_rd(WPI_EEPROM);
         if (val & WPI_EEPROM_READ_VALID)
            break;
         dd_iodelay(5);
      }
      if (n == 20) {
         wpi_nic_unlock();
         return -2;
      }
      *out++ = (UCHAR)(val >> 16);
      count--;
      if (count > 0) {
         *out++ = (UCHAR)(val >> 24);
         count--;
      }
      addr++;
   }
   wpi_nic_unlock();
   return 0;
}

static int wpi_read_eeprom(void)
{
   wpi_eeprom_chan_t  chans[14];
   wpi_eeprom_group_t rgrp;
   USHORT b, i;

   if ((mmio_rd(WPI_EEPROM_GP) & 6UL) == 0UL)
      return -1;
   wpi_clrbits(WPI_EEPROM_GP, WPI_EEPROM_GP_IF_OWNER);

   if (wpi_prom_read(WPI_EEPROM_CAPABILITIES, &g_wpi_cap, 1)) return -2;
   if (wpi_prom_read(WPI_EEPROM_REVISION, &g_wpi_rev, 2))     return -3;
   if (wpi_prom_read(WPI_EEPROM_TYPE, &g_wpi_type, 1))        return -4;
   if (wpi_prom_read(WPI_EEPROM_DOMAIN, g_wpi_domain, 4))     return -5;
   g_wpi_domain[4] = 0;
   if (wpi_prom_read(WPI_EEPROM_MAC, g_hw_mac, 6))            return -6;

   g_nvm_nchan = 0;
   g_nvm_5ghz  = 0;
   g_nvm_11n   = 0;
   g_nvm_11ac  = 0;
   g_nvm_lar   = 0;
   g_nvm_tx_ant = 1;
   g_nvm_rx_ant = 3;
   g_nvm_version = g_wpi_rev;
   rt_setmem((PVOID)g_wpi_maxpwr, 0, sizeof(g_wpi_maxpwr));

   for (b = 0; b < 5; b++) {
      if (wpi_prom_read(g_wpi_bands[b].addr, chans, (USHORT)(g_wpi_bands[b].nchan * sizeof(wpi_eeprom_chan_t))))
         continue;
      for (i = 0; i < g_wpi_bands[b].nchan; i++) {
         UCHAR fl = chans[i].flags;
         UCHAR ch = g_wpi_bands[b].chan[i];

         if (!(fl & 1))                           /* WPI_EEPROM_CHAN_VALID */
            continue;
         if (b > 0 && ch <= 14)                   /* skip 4.9 GHz Japanese channels */
            continue;
         g_wpi_maxpwr[ch] = chans[i].maxpwr;
         if (g_nvm_nchan < 64) {
            g_nvm_chan[g_nvm_nchan] = ch;
            g_nvm_flags[g_nvm_nchan] = (USHORT)(1U | ((fl & 8) ? 8U : 0U));
            g_nvm_nchan++;
            if (ch > 14)
               g_nvm_5ghz = 1;
         }
      }
   }

   for (b = 0; b < 5; b++) {
      if (wpi_prom_read(WPI_EEPROM_POWER_GRP + (ULONG)b * 32UL, &rgrp, sizeof(rgrp)))
         return -7;
      g_wpi_groups[b].chan   = rgrp.chan;
      g_wpi_groups[b].maxpwr = rgrp.maxpwr;
      g_wpi_groups[b].temp   = rgrp.temp;
      for (i = 0; i < 5; i++) {
         g_wpi_groups[b].samples[i].index = rgrp.samples[i].index;
         g_wpi_groups[b].samples[i].power = rgrp.samples[i].power;
      }
   }
   return g_nvm_nchan ? 0 : -8;
}

/* ---- APM / hardware init / stop / BSM firmware boot ------------------------------------------------------ */
static int wpi_clock_wait(void)
{
   USHORT n;

   wpi_setbits(WPI_GP_CNTRL, WPI_GP_INIT_DONE);
   for (n = 0; n < 25000; n++) {
      if (mmio_rd(WPI_GP_CNTRL) & WPI_GP_MAC_CLOCK_READY)
         return 0;
      dd_iodelay(100);
   }
   return -1;
}

static int wpi_apm_init(void)
{
   wpi_setbits(WPI_ANA_PLL, WPI_ANA_PLL_INIT);
   wpi_setbits(WPI_GIO_CHICKEN, WPI_GIO_L1A_NO_L0S_RX);
   if (wpi_clock_wait() != 0)
      return -1;
   if (wpi_nic_lock() != 0)
      return -2;
   wpi_prph_wr(WPI_APMG_CLK_ENA, WPI_APMG_CLK_DMA | WPI_APMG_CLK_BSM);
   dd_iodelay(20);
   wpi_prph_set(WPI_APMG_PCI_STT, WPI_APMG_PCI_STT_L1A_DIS);
   wpi_nic_unlock();
   return 0;
}

static void wpi_apm_stop(void)
{
   USHORT n;

   wpi_setbits(WPI_RESET, WPI_RESET_STOP_MASTER);
   if ((mmio_rd(WPI_GP_CNTRL) & WPI_GP_PS_MASK) != WPI_GP_MAC_PS) {
      for (n = 0; n < 100; n++) {
         if (mmio_rd(WPI_RESET) & WPI_RESET_MASTER_DISABLED)
            break;
         dd_iodelay(10);
      }
   }
   wpi_setbits(WPI_RESET, WPI_RESET_SW);
}

static void wpi_nic_config(void)
{
   if ((g_pci_rev & 0xC0) == 0x40)
      wpi_setbits(WPI_HW_IF_CONFIG, WPI_HW_IF_ALM_MB);
   else if (!(g_pci_rev & 0x80))
      wpi_setbits(WPI_HW_IF_CONFIG, WPI_HW_IF_ALM_MM);

   if (g_wpi_cap == 0x80)
      wpi_setbits(WPI_HW_IF_CONFIG, WPI_HW_IF_SKU_MRC);

   if ((g_wpi_rev & 0xF0U) == 0xD0U)
      wpi_setbits(WPI_HW_IF_CONFIG, WPI_HW_IF_REV_D);
   else
      wpi_clrbits(WPI_HW_IF_CONFIG, WPI_HW_IF_REV_D);

   if (g_wpi_type > 1)
      wpi_setbits(WPI_HW_IF_CONFIG, WPI_HW_IF_TYPE_B);
}

static int wpi_blob_copy(ULONG off, UCHAR *dst, ULONG len)
{
   ULONG pos = 0;

   while (pos < len) {
      USHORT n = (len - pos > 32768UL) ? 32768U : (USHORT)(len - pos);

      if (blob_read(&g_fwblob, off + pos, dst + pos, n) != 0)
         return -1;
      pos += n;
   }
   return 0;
}

static int wpi_load_bootcode(void)
{
   static UCHAR bbuf[1024];
   ULONG  dwcount, i;
   USHORT n;

   if (!g_fw.boot_len || g_fw.boot_len > sizeof(bbuf) || (g_fw.boot_len & 3UL))
      return -1;
   if (blob_read(&g_fwblob, g_fw.boot_off, bbuf, (USHORT)g_fw.boot_len) != 0)
      return -2;
   dwcount = g_fw.boot_len >> 2;

   if (wpi_nic_lock() != 0)
      return -3;
   for (i = 0; i < dwcount; i++)
      wpi_prph_wr(WPI_BSM_SRAM_BASE + i * 4UL, get32(bbuf + i * 4UL));

   wpi_prph_wr(WPI_BSM_WR_MEM_SRC, 0UL);
   wpi_prph_wr(WPI_BSM_WR_MEM_DST, 0UL);
   wpi_prph_wr(WPI_BSM_WR_DWCOUNT, dwcount);
   wpi_prph_wr(WPI_BSM_WR_CTRL, WPI_BSM_START);

   for (n = 0; n < 1000; n++) {
      if (!(wpi_prph_rd(WPI_BSM_WR_CTRL) & WPI_BSM_START))
         break;
      dd_iodelay(10);
   }
   if (n == 1000) {
      wpi_nic_unlock();
      return -4;
   }
   wpi_prph_wr(WPI_BSM_WR_CTRL, WPI_BSM_START_EN);
   wpi_nic_unlock();
   return 0;
}

static int wpi_load_firmware(void)
{
   fwimg_t *init = &g_fw.img[UCODE_INIT];
   fwimg_t *rt   = &g_fw.img[UCODE_REGULAR];

   if (init->nsec < 2 || rt->nsec < 2)
      return -1;

   /* Phase 1: INIT ucode (sec[0]=text, sec[1]=data) */
   if (wpi_blob_copy(init->sec[1].off, g_wpi_fwd_dma.va, init->sec[1].len) != 0)
      return -2;
   if (wpi_blob_copy(init->sec[0].off, g_wpi_fwt_dma.va, init->sec[0].len) != 0)
      return -3;

   if (wpi_nic_lock() != 0)
      return -4;
   wpi_prph_wr(WPI_BSM_DRAM_DATA_ADDR, g_wpi_fwd_dma.phys);
   wpi_prph_wr(WPI_BSM_DRAM_DATA_SIZE, init->sec[1].len);
   wpi_prph_wr(WPI_BSM_DRAM_TEXT_ADDR, g_wpi_fwt_dma.phys);
   wpi_prph_wr(WPI_BSM_DRAM_TEXT_SIZE, init->sec[0].len);
   wpi_nic_unlock();

   if (wpi_load_bootcode() != 0)
      return -5;

   g_wpi_alive_flag = 0;
   g_wpi_uc_valid   = 0;
   mmio_wr(WPI_RESET, 0UL);
   if (hw_wait(&g_wpi_alive_flag, 2000) != 0)
      return -6;

   /* Phase 2: runtime ucode (sec[0]=text, sec[1]=data) */
   if (wpi_blob_copy(rt->sec[1].off, g_wpi_fwd_dma.va, rt->sec[1].len) != 0)
      return -7;
   if (wpi_blob_copy(rt->sec[0].off, g_wpi_fwt_dma.va, rt->sec[0].len) != 0)
      return -8;

   g_wpi_alive_flag = 0;
   g_wpi_uc_valid   = 0;
   if (wpi_nic_lock() != 0)
      return -9;
   wpi_prph_wr(WPI_BSM_DRAM_DATA_ADDR, g_wpi_fwd_dma.phys);
   wpi_prph_wr(WPI_BSM_DRAM_DATA_SIZE, rt->sec[1].len);
   wpi_prph_wr(WPI_BSM_DRAM_TEXT_ADDR, g_wpi_fwt_dma.phys);
   wpi_prph_wr(WPI_BSM_DRAM_TEXT_SIZE, WPI_FW_UPDATED | rt->sec[0].len);
   wpi_nic_unlock();

   if (hw_wait(&g_wpi_alive_flag, 2000) != 0)
      return -10;
   return 0;
}

static void wpi_hw_stop(void)
{
   USHORT ch, q, n;

   g_wpi_on = 0;
   g_wpi_irq_masked = 0;
   mmio_wr(WPI_RESET, WPI_RESET_NEVO);
   mmio_wr(WPI_MASK, 0UL);
   mmio_wr(WPI_INT, 0xFFFFFFFFUL);
   mmio_wr(WPI_FH_INT, 0xFFFFFFFFUL);
   wpi_nic_unlock();

   if (wpi_nic_lock() == 0) {
      wpi_prph_wr(WPI_ALM_SCHED_MODE, 0UL);
      wpi_prph_wr(WPI_ALM_SCHED_TXFACT, 0UL);
      for (ch = 0; ch < WPI_NDMACHNLS; ch++) {
         mmio_wr(WPI_FH_TX_CONFIG(ch), 0UL);
         for (n = 0; n < 100; n++) {
            if ((mmio_rd(WPI_FH_TX_STATUS) & WPI_FH_TX_IDLE(ch)) == WPI_FH_TX_IDLE(ch))
               break;
            dd_iodelay(10);
         }
      }
      mmio_wr(WPI_FH_RX_CONFIG, 0UL);
      for (n = 0; n < 100; n++) {
         if (mmio_rd(WPI_FH_RX_STATUS) & WPI_FH_RX_STATUS_IDLE)
            break;
         dd_iodelay(10);
      }
      wpi_prph_wr(WPI_APMG_CLK_DIS, WPI_APMG_CLK_DMA);
      wpi_nic_unlock();
   }

   for (q = 0; q < WPI_NTXQUEUES; q++)
      if (g_wpi_txd[q])
         rt_setmem((PVOID)g_wpi_txd[q], 0, 16384U);
   g_wpi_rxcur = g_wpi_cmdcur = g_wpi_txcur = g_wpi_tx_queued = 0;
   dd_iodelay(5);
   wpi_apm_stop();
}

static int wpi_hw_init(void)
{
   USHORT i, q, n;
   int    rc;

   mmio_wr(WPI_INT, 0xFFFFFFFFUL);
   if (wpi_apm_init() != 0)
      return -1;

   /* Select VMAIN power source */
   if (wpi_nic_lock() != 0)
      return -2;
   wpi_prph_clr(WPI_APMG_PS, WPI_APMG_PS_PWR_SRC_MASK);
   wpi_nic_unlock();
   for (n = 0; n < 5000; n++) {
      if (mmio_rd(WPI_GPIO_IN) & WPI_GPIO_IN_VMAIN)
         break;
      dd_iodelay(10);
   }
   if (n == 5000)
      return -3;

   wpi_nic_config();

   /* Prepare RX ring descriptors & shared block */
   g_wpi_shared->next = 0UL;
   for (q = 0; q < WPI_NTXQUEUES; q++) {
      rt_setmem((PVOID)g_wpi_txd[q], 0, 16384U);
      g_wpi_shared->txbase[q] = g_wpi_txd_phys[q];
   }
   for (i = 0; i < WPI_RX_RING_COUNT; i++) {
      rt_setmem((PVOID)wpi_rxbuf_va(i), 0, 4096U);
      g_wpi_rxd[i] = wpi_rxbuf_phys(i);
   }
   g_wpi_rxcur     = 0;
   g_wpi_rxwptr    = (WPI_RX_RING_COUNT - 1) & ~7;
   g_wpi_cmdcur    = 0;
   g_wpi_txcur     = 0;
   g_wpi_tx_queued = 0;

   /* Program RX ring */
   if (wpi_nic_lock() != 0)
      return -4;
   mmio_wr(WPI_FH_RX_BASE, g_wpi_rxd_phys);
   mmio_wr(WPI_FH_RX_RPTR_ADDR, g_wpi_shared_dma.phys + 32UL);
   mmio_wr(WPI_FH_RX_WPTR, 0UL);
   mmio_wr(WPI_FH_RX_CONFIG,
           (1UL << 31) | (1UL << 29) | (1UL << 27) | (1UL << 24) |
           ((ULONG)WPI_RX_RING_LOG << 20) | (1UL << 12) | (1UL << 4));
   (void)mmio_rd(WPI_FH_RSSR_TBL);
   mmio_wr(WPI_FH_RX_WPTR, (ULONG)g_wpi_rxwptr);
   wpi_nic_unlock();

   /* Program TX rings & ALM bypass scheduler */
   if (wpi_nic_lock() != 0)
      return -5;
   wpi_prph_wr(WPI_ALM_SCHED_MODE, 2UL);
   wpi_prph_wr(WPI_ALM_SCHED_ARASTAT, 1UL);
   wpi_prph_wr(WPI_ALM_SCHED_TXFACT, 0x3FUL);
   wpi_prph_wr(WPI_ALM_SCHED_SBYPASS_MODE1, 0x10000UL);
   wpi_prph_wr(WPI_ALM_SCHED_SBYPASS_MODE2, 0x30002UL);
   wpi_prph_wr(WPI_ALM_SCHED_TXF4MF, 4UL);
   wpi_prph_wr(WPI_ALM_SCHED_TXF5MF, 5UL);
   mmio_wr(WPI_FH_TX_BASE, g_wpi_shared_dma.phys);
   mmio_wr(WPI_FH_MSG_CONFIG, 0xFFFF05A5UL);
   for (q = 0; q < WPI_NDMACHNLS; q++) {
      mmio_wr(WPI_FH_CBBC_CTRL(q), 0UL);
      mmio_wr(WPI_FH_CBBC_BASE(q), 0UL);
      mmio_wr(WPI_FH_TX_CONFIG(q), 0x80200008UL);
   }
   wpi_nic_unlock();
   (void)mmio_rd(WPI_FH_TX_BASE);

   mmio_wr(WPI_UCODE_GP1_CLR, WPI_GP1_RFKILL);
   mmio_wr(WPI_UCODE_GP1_CLR, WPI_GP1_CMD_BLOCKED);
   mmio_wr(WPI_INT, 0xFFFFFFFFUL);
   mmio_wr(WPI_FH_INT, 0xFFFFFFFFUL);
   g_wpi_on = 1;
   wpi_set_mask(WPI_INT_MASK);
   mmio_wr(WPI_UCODE_GP1_CLR, WPI_GP1_RFKILL);
   mmio_wr(WPI_UCODE_GP1_CLR, WPI_GP1_RFKILL);

   rc = wpi_load_firmware();
   if (rc != 0)
      return rc - 10;

   /* Post-alive: check RFKILL & read initial temperature */
   if (wpi_nic_lock() != 0)
      return -30;
   if (!(wpi_prph_rd(WPI_APMG_RFKILL) & 1UL)) {
      wpi_nic_unlock();
      g_rfkill = 1;
      return -31;
   }
   wpi_nic_unlock();
   g_rfkill = 0;

   g_wpi_temp = 0;
   for (n = 0; n < 1000; n++) {
      g_wpi_temp = (int)mmio_rd(WPI_UCODE_GP2);
      if (g_wpi_temp != 0)
         break;
      dd_iodelay(10);
   }
   if (n == 1000)
      return -32;
   return 0;
}

/* ---- synchronous command queue (ring 4) ------------------------------------------------------------------ */
static int wpi_cmd(UCHAR code, const void *buf, USHORT size)
{
   UCHAR         *cb = g_wpi_cmd_dma.va;
   wpi_tx_desc_t *desc;
   USHORT         cur;
   int            rc;

   if (!g_wpi_on || (USHORT)(4 + size) > WPI_CMD_BUF_SZ)
      return -1;

   cur = g_wpi_cmdcur;
   cb[0] = code;
   cb[1] = 0;
   cb[2] = (UCHAR)cur;
   cb[3] = WPI_CMD_QID;
   if (size && buf)
      rt_movmem(cb + 4, buf, size);

   desc = &g_wpi_txd[WPI_CMD_QID][cur];
   rt_setmem((PVOID)desc, 0, sizeof(*desc));
   desc->flags        = (WPI_PAD32(size) << 28) | (1UL << 24);
   desc->segs[0].addr = g_wpi_cmd_dma.phys;
   desc->segs[0].len  = 4UL + (ULONG)size;

   g_wpi_cmd_idx  = (UCHAR)cur;
   g_wpi_cmd_done = 0;
   g_wpi_cmd_err  = 0;
   g_wpi_cmd_wait = 1;

   g_wpi_cmdcur = (USHORT)((cur + 1) & (WPI_TX_RING_COUNT - 1));
   mmio_wr(WPI_HBUS_TARG_WRPTR, ((ULONG)WPI_CMD_QID << 8) | (ULONG)g_wpi_cmdcur);

   rc = hw_wait(&g_wpi_cmd_done, 2000);
   g_wpi_cmd_wait = 0;
   if (rc == 0 && g_wpi_cmd_err)
      rc = -3;
   if (rc == -1)
      g_wpi_cmd_to++;
   g_wpi_clog[g_wpi_clog_n % WPI_CLOG_N].code = code;
   g_wpi_clog[g_wpi_clog_n % WPI_CLOG_N].rc   = (short)rc;
   g_wpi_clog_n++;
   return rc;
}

/* ---- TX power calculation (OpenBSD wpi_get_power_index / wpi_set_txpower) -------------------------------- */
static int wpi_interp(int x, int x1, int y1, int x2, int y2)
{
   long num, den, q;

   if (x2 == x1)
      return y1;
   num = (long)(x - x1) * (long)(y2 - y1);
   den = (long)(x2 - x1);
   if (den < 0) {
      num = -num;
      den = -den;
   }
   if (num >= 0)
      q = (num + (den >> 1)) / den;
   else
      q = -((-num + (den >> 1)) / den);
   return y1 + (int)q;
}

static int wpi_get_power_index(const wpi_pwrgrp_t *grp, UCHAR chan, int ridx)
{
   USHORT is_5g = (USHORT)(chan > 14);
   int    pwr, idx, s;

   pwr = (int)grp->maxpwr / 2;
   switch (ridx) {
   case WPI_RIDX_OFDM36: pwr -= is_5g ?  5 : 0; break;
   case WPI_RIDX_OFDM48: pwr -= is_5g ? 10 : 7; break;
   case WPI_RIDX_OFDM54: pwr -= is_5g ? 12 : 9; break;
   default: break;
   }
   if (g_wpi_maxpwr[chan] > 0 && pwr > (int)g_wpi_maxpwr[chan])
      pwr = (int)g_wpi_maxpwr[chan];

   for (s = 0; s < 3; s++)
      if (pwr > (int)grp->samples[s + 1].power)
         break;
   idx = wpi_interp(pwr, (int)grp->samples[s].power, (int)grp->samples[s].index,
                    (int)grp->samples[s + 1].power, (int)grp->samples[s + 1].index);

   idx -= ((g_wpi_temp - (int)grp->temp) * 11) / 100;
   if (ridx >= WPI_RIDX_CCK1)
      idx += 10;
   if (idx < 0)
      idx = 0;
   else if (idx > WPI_MAX_PWR_INDEX)
      idx = WPI_MAX_PWR_INDEX;
   return idx;
}

static int wpi_set_txpower(void)
{
   static wpi_txpower_t cmd;
   UCHAR  chan = g_wpi_rxon.chan;
   USHORT is_5g = (USHORT)(chan > 14);
   const wpi_pwrgrp_t *grp;
   int    i, idx;

   if (is_5g) {
      grp = &g_wpi_groups[4];
      for (i = 1; i < 4; i++) {
         if (chan <= g_wpi_groups[i].chan) {
            grp = &g_wpi_groups[i];
            break;
         }
      }
   } else {
      grp = &g_wpi_groups[0];
   }

   fmemset((UCHAR FAR *)&cmd, 0, sizeof(cmd));
   cmd.band = (UCHAR)(is_5g ? 0 : 1);
   cmd.chan = (USHORT)chan;
   for (i = 0; i <= WPI_RIDX_MAX; i++) {
      idx = wpi_get_power_index(grp, chan, i);
      cmd.rates[i].plcp = g_wpi_rates[i].plcp;
      if (is_5g) {
         cmd.rates[i].rf_gain  = g_rf_gain_5g[idx];
         cmd.rates[i].dsp_gain = g_dsp_gain_5g[idx];
      } else {
         cmd.rates[i].rf_gain  = g_rf_gain_2g[idx];
         cmd.rates[i].dsp_gain = g_dsp_gain_2g[idx];
      }
   }
   return wpi_cmd(WPI_CMD_TXPOWER, &cmd, sizeof(cmd));
}

/* ---- configuration commands (PS, BT, MRR, EDCA, LED, nodes) ---------------------------------------------- */
static int wpi_set_ps_cam(void)
{
   static wpi_pmgt_t cmd;

   fmemset((UCHAR FAR *)&cmd, 0, sizeof(cmd));
   cmd.flags = 8UL;                               /* WPI_PS_PCI_PMGT (L0s disabled in pci_enable) */
   return wpi_cmd(WPI_CMD_SET_POWER_MODE, &cmd, sizeof(cmd));
}

static int wpi_set_btcoex(void)
{
   static wpi_btcoex_t bt;

   fmemset((UCHAR FAR *)&bt, 0, sizeof(bt));
   bt.flags     = 3;                              /* WPI_BT_COEX_MODE_4WIRE */
   bt.lead_time = 30;
   bt.max_kill  = 5;
   return wpi_cmd(WPI_CMD_BT_COEX, &bt, sizeof(bt));
}

static int wpi_mrr_setup(USHORT is_5g)
{
   static wpi_mrr_t mrr;
   int i;

   fmemset((UCHAR FAR *)&mrr, 0, sizeof(mrr));
   for (i = WPI_RIDX_CCK1; i <= WPI_RIDX_CCK11; i++) {
      mrr.rates[i].plcp   = g_wpi_rates[i].plcp;
      mrr.rates[i].ntries = 1;
      mrr.rates[i].next   = (UCHAR)((i == WPI_RIDX_CCK1) ? WPI_RIDX_CCK1 : (i - 1));
   }
   for (i = WPI_RIDX_OFDM6; i <= WPI_RIDX_OFDM54; i++) {
      mrr.rates[i].plcp   = g_wpi_rates[i].plcp;
      mrr.rates[i].ntries = 1;
      mrr.rates[i].next   = (UCHAR)((i == WPI_RIDX_OFDM6) ?
                                    (is_5g ? WPI_RIDX_OFDM6 : WPI_RIDX_CCK2) : (i - 1));
   }
   mrr.which = 0UL;                               /* WPI_MRR_CTL */
   if (wpi_cmd(WPI_CMD_MRR_SETUP, &mrr, sizeof(mrr)))
      return -1;
   mrr.which = 1UL;                               /* WPI_MRR_DATA */
   return wpi_cmd(WPI_CMD_MRR_SETUP, &mrr, sizeof(mrr));
}

static int wpi_add_bcast_node(USHORT is_5g)
{
   static wpi_node_t n;

   fmemset((UCHAR FAR *)&n, 0, sizeof(n));
   fmemset((UCHAR FAR *)n.macaddr, 0xFF, 6);
   n.id      = WPI_ID_BROADCAST;
   n.plcp    = g_wpi_rates[is_5g ? WPI_RIDX_OFDM6 : WPI_RIDX_CCK1].plcp;
   n.action  = WPI_ACTION_SET_RATE;
   n.antenna = WPI_ANTENNA_BOTH;
   return wpi_cmd(WPI_CMD_ADD_NODE, &n, sizeof(n));
}

static int wpi_send_edca(void)
{
   static wpi_edca_t cmd;
   static const USHORT cwmin[4] = { 15, 15, 7, 3 };
   static const USHORT cwmax[4] = { 1023, 1023, 15, 7 };
   static const UCHAR  aifsn[4] = { 7, 3, 2, 2 };
   static const USHORT txop[4]  = { 0, 0, 3008, 1504 };
   USHORT i;

   fmemset((UCHAR FAR *)&cmd, 0, sizeof(cmd));
   cmd.flags = 1UL;                               /* WPI_EDCA_UPDATE */
   for (i = 0; i < 4; i++) {
      cmd.ac[i].cwmin     = cwmin[i];
      cmd.ac[i].cwmax     = cwmax[i];
      cmd.ac[i].aifsn     = aifsn[i];
      cmd.ac[i].txoplimit = txop[i];
   }
   return wpi_cmd(WPI_CMD_EDCA_PARAMS, &cmd, sizeof(cmd));
}

static void wpi_set_led(UCHAR off, UCHAR on)
{
   static wpi_led_t led;

   led.unit  = 100000UL;
   led.which = 2;                                 /* WPI_LED_LINK */
   led.off   = off;
   led.on    = on;
   led.rsvd  = 0;
   (void)wpi_cmd(WPI_CMD_SET_LED, &led, sizeof(led));
}

static int wpi_config(void)
{
   UCHAR  ch = g_nvm_nchan ? g_nvm_chan[0] : 1;
   USHORT is_5g = (USHORT)(ch > 14);

   if (wpi_set_ps_cam())
      return wpi_fail("3945: SET_POWER_MODE failed", 0UL);
   if (wpi_set_btcoex())
      return wpi_fail("3945: BT_COEX failed", 0UL);

   fmemset((UCHAR FAR *)&g_wpi_rxon, 0, sizeof(g_wpi_rxon));
   fmemcpy((UCHAR FAR *)g_wpi_rxon.myaddr, (UCHAR FAR *)g_mymac, 6);
   g_wpi_rxon.chan      = ch;
   g_wpi_rxon.mode      = WPI_MODE_STA;
   g_wpi_rxon.flags     = WPI_RXON_TSF | (is_5g ? WPI_RXON_SHSLOT : (WPI_RXON_AUTO | WPI_RXON_24GHZ));
   g_wpi_rxon.filter    = WPI_FILTER_MULTICAST;
   g_wpi_rxon.cck_mask  = 0x0F;
   g_wpi_rxon.ofdm_mask = 0xFF;
   if (wpi_cmd(WPI_CMD_RXON, &g_wpi_rxon, sizeof(g_wpi_rxon)))
      return wpi_fail("3945: initial RXON failed", 0UL);
   if (wpi_set_txpower())
      return wpi_fail("3945: initial TXPOWER failed", 0UL);
   if (wpi_add_bcast_node(is_5g))
      return wpi_fail("3945: broadcast node failed", 0UL);
   if (wpi_mrr_setup(is_5g))
      return wpi_fail("3945: MRR setup failed", 0UL);
   return 0;
}

/* ---- RX processing & IRQ service ------------------------------------------------------------------------- */
static void wpi_rate_update(UCHAR retrycnt, int ok)
{
   ULONG now;
   USHORT tot, is_5g;

   if (!g_wpi_assoc)
      return;
   if (ok) {
      g_wpi_rt_ok++;
      if (retrycnt)
         g_wpi_rt_retry++;
   } else {
      g_wpi_rt_fail++;
   }
   now = dd_ms();
   if ((long)(now - g_wpi_rt_ms) < 500L)
      return;
   tot = (USHORT)(g_wpi_rt_ok + g_wpi_rt_fail);
   if (tot < 8)
      return;
   g_wpi_rt_ms = now;
   is_5g = (USHORT)(g_wpi_rxon.chan > 14);
   if ((USHORT)(g_wpi_rt_retry + g_wpi_rt_fail) * 3U > tot) {
      /* Step down: OFDM 54->6 (7..0), then on 2.4 GHz CCK 11->1 (11..8) */
      if (g_wpi_ridx > WPI_RIDX_OFDM6 && g_wpi_ridx <= WPI_RIDX_OFDM54)
         g_wpi_ridx--;
      else if (g_wpi_ridx == WPI_RIDX_OFDM6 && !is_5g)
         g_wpi_ridx = WPI_RIDX_CCK11;
      else if (g_wpi_ridx > WPI_RIDX_CCK1)
         g_wpi_ridx--;
   } else if (g_wpi_rt_fail == 0 && (USHORT)(g_wpi_rt_retry * 10U) < tot) {
      /* Step up */
      if (g_wpi_ridx >= WPI_RIDX_CCK1 && g_wpi_ridx < WPI_RIDX_CCK11)
         g_wpi_ridx++;
      else if (g_wpi_ridx == WPI_RIDX_CCK11)
         g_wpi_ridx = WPI_RIDX_OFDM6;
      else if (g_wpi_ridx < WPI_RIDX_OFDM54)
         g_wpi_ridx++;
   }
   g_wpi_rt_ok = g_wpi_rt_retry = g_wpi_rt_fail = 0;
}

static USHORT g_wpi_nocip_mc, g_wpi_nocip_uc, g_wpi_decf_mc;   /* protected frames the hardware did not decrypt: group / unicast; decrypt failures on group frames */
static ULONG  g_wpi_nocip_last, g_wpi_decf_last;

static void wpi_rx_done(UCHAR *buf)
{
   wpi_rx_stat_t *stat;
   wpi_rx_head_t *head;
   wpi_rx_tail_t *tail;
   UCHAR         *f;
   USHORT         flen, fl = 0;
   ULONG          tflags;
   short          rssi;

   stat = (wpi_rx_stat_t *)(buf + sizeof(wpi_rx_desc_t));
   if (stat->len > 20)
      return;
   head = (wpi_rx_head_t *)((UCHAR *)(stat + 1) + stat->len);
   flen = head->len;
   if (flen < 24 || (ULONG)((UCHAR *)(head + 1) - buf) + (ULONG)flen + sizeof(wpi_rx_tail_t) > 4096UL)
      return;
   f = (UCHAR *)(head + 1);
   tail = (wpi_rx_tail_t *)(f + flen);
   tflags = tail->flags;

   g_rx_mpdu++;
   if ((tflags & WPI_RX_NOERROR) != WPI_RX_NOERROR) {
      g_rx_crc++;
      return;
   }
   if ((f[1] & 0x40) && (tflags & WPI_RX_CIPHER_MASK) == WPI_RX_CIPHER_CCMP) {
      if ((tflags & WPI_RX_DECRYPT_MASK) != WPI_RX_DECRYPT_OK) {
         g_rx_decfail++;
         if (f[4] & 1)
            g_wpi_decf_mc++;
         g_wpi_decf_last = tflags;
         return;
      }
      fl |= RXF_DECRYPTED;
   } else if (f[1] & 0x40) {
      if (f[4] & 1)
         g_wpi_nocip_mc++;
      else
         g_wpi_nocip_uc++;
      g_wpi_nocip_last = tflags;
   }
   rssi = (short)((int)stat->rssi - WPI_RSSI_OFFSET);
   sta_rx_frame((UCHAR FAR *)f, flen, (UCHAR)(head->chan & 0xFFU), rssi, fl, tail->tsf_lo);
}

static void wpi_tx_done(UCHAR *buf, UCHAR qid)
{
   wpi_tx_stat_t *st = (wpi_tx_stat_t *)(buf + sizeof(wpi_rx_desc_t));
   ULONG          code = st->status & 0xFFUL;
   USHORT         fl;

   if ((qid & 7) != WPI_DATA_QID)
      return;

   fl = rt_irq_save();
   if (!rt_lock_acquire(&g_hwtxlk, (USHORT)(rt_cpu_id() + 1))) {
      if (g_wpi_tx_queued)
         g_wpi_tx_queued--;
      rt_lock_release(&g_hwtxlk);
   }
   rt_irq_restore(fl);

   g_tx_last_st   = (USHORT)code;
   g_tx_last_fail = st->retrycnt;
   g_tx_last_rate = (ULONG)st->rate;
   if (code == 1UL || code == 2UL) {
      g_tx_ok++;
      wpi_rate_update(st->retrycnt, 1);
   } else {
      g_tx_fail++;
      wpi_rate_update(st->retrycnt, 0);
   }
}

static void wpi_notif_intr(void)
{
   USHORT hw = (USHORT)(g_wpi_shared->next & (WPI_RX_RING_COUNT - 1));
   USHORT nw;

   if (hw == g_wpi_rxcur)
      return;
   while (g_wpi_rxcur != hw) {
      UCHAR         *buf  = wpi_rxbuf_va(g_wpi_rxcur);
      wpi_rx_desc_t *desc = (wpi_rx_desc_t *)buf;

      g_wpi_rx_pkts++;
      g_wpi_last_code = desc->type;

      if (!(desc->qid & 0x80) && (desc->qid & 7) == WPI_CMD_QID) {
         if (g_wpi_cmd_wait && desc->idx == g_wpi_cmd_idx) {
            g_wpi_cmd_err  = (USHORT)((desc->flags & 0x40) != 0);
            g_wpi_cmd_wait = 0;
            g_wpi_cmd_done = 1;
         }
      }

      switch (desc->type) {
      case WPI_RX_DONE:
         wpi_rx_done(buf);
         break;
      case WPI_TX_DONE:
         wpi_tx_done(buf, desc->qid);
         break;
      case WPI_UC_READY:
         {
            wpi_ucode_info_t *uc = (wpi_ucode_info_t *)(buf + sizeof(wpi_rx_desc_t));

            g_wpi_uc_valid = (USHORT)(uc->valid == 1UL);
            if (uc->subtype != WPI_UCODE_INIT)
               g_wpi_errptr = uc->errptr;
         }
         break;
      case WPI_STOP_SCAN:
         g_wpi_scan_done = 1;
         break;
      case WPI_STATE_CHANGED:
         if (get32(buf + sizeof(wpi_rx_desc_t)) & 1UL)
            g_rfkill = 1;
         break;
      default:
         break;
      }

      g_wpi_rxcur = (USHORT)((g_wpi_rxcur + 1) & (WPI_RX_RING_COUNT - 1));
   }

   nw = (USHORT)(((hw == 0 ? (WPI_RX_RING_COUNT - 1) : (hw - 1)) & ~7));
   if (nw != g_wpi_rxwptr) {
      g_wpi_rxwptr = nw;
      mmio_wr(WPI_FH_RX_WPTR, (ULONG)nw);
   }
}

static void wpi_service_once(void)
{
   ULONG r1, r2;

   r1 = mmio_rd(WPI_INT);
   r2 = mmio_rd(WPI_FH_INT);
   if (r1 == 0xFFFFFFFFUL || (r1 & 0xFFFFFFF0UL) == 0xA5A5A5A0UL)
      return;
   if (r1 | r2) {
      g_wpi_svc_work++;
      mmio_wr(WPI_INT, r1);
      mmio_wr(WPI_FH_INT, r2);
      g_wpi_int_seen |= r1;
      if (r1 & WPI_INT_SW_ERR) {
         g_fw_error++;
         dd_err("3945 firmware error (SW_ERR)", g_wpi_errptr);
         wpi_dump_fw_error();
      }
      if (r1 & WPI_INT_HW_ERR) {
         g_hw_err++;
         dd_err("3945 hardware error (HW_ERR)", r1);
      }
      if (r1 & WPI_INT_RF_TOGGLED)
         g_rfkill = (USHORT)((mmio_rd(WPI_GP_CNTRL) & WPI_GP_RFKILL) == 0UL);
   }
   wpi_notif_intr();
   if (r1 & WPI_INT_ALIVE)
      g_wpi_alive_flag = 1;
   sta_rx_tick();
}

USHORT iwl39_irq(void)
{
   ULONG r1, r2;

   if (!g_wpi_on)
      return 0;
   r1 = mmio_rd(WPI_INT);
   r2 = mmio_rd(WPI_FH_INT);
   if (r1 == 0xFFFFFFFFUL || (r1 & 0xFFFFFFF0UL) == 0xA5A5A5A0UL)
      return 0;
   if (!(r1 & g_wpi_intmask) && !(r2 & WPI_FH_INT_RX))
      return 0;
   mmio_wr(WPI_MASK, 0UL);
   g_wpi_irq_masked = 1;
   return 1;
}

USHORT iwl39_pending(void)
{
   ULONG r;

   if (!g_wpi_on)
      return 0;
   r = mmio_rd(WPI_INT);
   if (r == 0xFFFFFFFFUL || (r & 0xFFFFFFF0UL) == 0xA5A5A5A0UL)
      return 0;
   return (USHORT)((r & g_wpi_intmask) != 0UL);
}

ULONG iwl39_work(void)
{
   return ((ULONG)g_wpi_svc_work << 16) | g_wpi_rx_pkts;
}

void iwl39_service(void)
{
   USHORT id = (USHORT)(rt_cpu_id() + 1);

   if (!g_wpi_on)
      return;
   if (rt_lock_try(&g_wpi_svc_lock, id)) {
      g_wpi_svc_again = 1;
      return;
   }
   do {
      g_wpi_svc_again = 0;
      g_wpi_svc_runs++;
      wpi_service_once();
   } while (g_wpi_svc_again);
   rt_lock_release(&g_wpi_svc_lock);
}

void iwl39_hook(void)
{
   iwl39_service();
   if (g_wpi_irq_masked && g_wpi_on && !g_irq_deferred) {
      g_wpi_irq_masked = 0;
      mmio_wr(WPI_MASK, g_wpi_intmask);
   }
}

void iwl39_attach_irq_deferred(void)
{
   if (!g_wpi_on)
      return;
   mmio_wr(WPI_MASK, 0UL);
   iwl39_service();
   mmio_wr(WPI_INT, 0xFFFFFFFFUL);
   mmio_wr(WPI_FH_INT, 0xFFFFFFFFUL);
   g_wpi_irq_masked = 0;
   if (hook_init() || irq_hook())
      tstr("[iwl39: deferred IRQ hook failed: polled]");
   else
      ndis_set_irq(g_pci_irq);
   g_wpi_intmask = WPI_INT_MASK;
   mmio_wr(WPI_MASK, g_wpi_intmask);
}

/* ---- public bring-up & tear-down ------------------------------------------------------------------------- */
int iwl39_up(void)
{
   int rc;

   g_hw_failed  = 0;
   g_hw_ready   = 0;
   g_wpi_sta_on = 0;
   g_wpi_assoc  = 0;
   g_wpi_err_ok = 0;
   g_fw_error   = 0;
   g_hw_err     = 0;

   wpi_step(1);
   if (!g_fwblob.done)
      return wpi_fail("3945: firmware file not loaded", 0UL);
   wpi_step(2);
   if (iwl_fw_parse())
      return wpi_fail("3945: firmware file not usable", g_fwblob.len);
   wpi_step(3);
   pci_enable();
   pci_cfg_wr32(0x40, pci_cfg_rd32(0x40) & ~0x0000FF00UL);
   wpi_step(4);
   if (bar_map())
      return wpi_fail("3945: BAR0 could not be mapped", g_bar0);
   wpi_step(5);
   if ((rc = wpi_alloc()) != 0)
      return wpi_fail("3945: not enough DMA memory", (ULONG)(USHORT)(-rc));
   wpi_step(6);
   g_hw_rev   = mmio_rd(CSR_HW_REV);
   g_hw_rf_id = 0UL;
   if (g_boot_defer_irq) {
      g_irq_deferred = 1;
   } else {
      mmio_wr(WPI_MASK, 0UL);                     /* MAC32: mask card before irq_attach_msi */
      mmio_wr(WPI_INT, 0xFFFFFFFFUL);
      mmio_wr(WPI_FH_INT, 0xFFFFFFFFUL);
      if (hook_init() || irq_hook())
         tstr("[iwl39: no interrupt: polled]");
      else
         ndis_set_irq(g_pci_irq);
   }
   wpi_step(7);
   if ((rc = wpi_apm_init()) != 0)
      return wpi_fail("3945: APM init failed", (ULONG)(USHORT)(-rc));
   wpi_step(8);
   if ((rc = wpi_read_eeprom()) != 0) {
      wpi_apm_stop();
      return wpi_fail("3945: EEPROM read failed", (ULONG)(USHORT)(-rc));
   }
   wpi_apm_stop();
   if (!g_cfgmac) {
      fmemcpy((UCHAR FAR *)g_mymac, (UCHAR FAR *)g_hw_mac, 6);
      if (ndis_set_mac(g_mymac) == 0)
         g_boot_mac_set = 1;
   }
   wpi_step(9);
   if ((rc = wpi_hw_init()) != 0) {
      wpi_hw_stop();
      return wpi_fail("3945: firmware boot failed", (ULONG)(USHORT)(-rc));
   }
   wpi_step(10);
   if (wpi_config() != 0) {
      wpi_hw_stop();
      return -1;
   }
   g_hw_nss   = 1;
   g_hw_ready = 1;
   wpi_step(0x64);
   wpi_set_led(20, 2);
   tstr("[iwl39: 3945ABG ready, firmware "); tstr(g_fw.version); tstr("]"); tnl();
   return 0;
}

void iwl39_down(void)
{
   if (!g_hw_ready && !g_hw_state)
      return;
   if (g_joined)
      sta_leave();
   g_hw_ready   = 0;
   g_wpi_sta_on = 0;
   g_wpi_assoc  = 0;
   wpi_hw_stop();
   g_hw_state = 0;
}

/* ---- scanning (2.4 GHz then 5 GHz, OpenBSD wpi_scan) ----------------------------------------------------- */
static int wpi_scan_band(USHORT is_5g)
{
   static const UCHAR rates_2g[12] = { 0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24, 0x30, 0x48, 0x60, 0x6C };
   static const UCHAR rates_5g[8]  = { 0x8C, 0x12, 0x98, 0x24, 0xB0, 0x48, 0x60, 0x6C };
   wpi_scan_hdr_t   *hdr;
   wpi_cmd_data_t   *tx;
   UCHAR            *frm, *p;
   wpi_scan_chan_t  *ch;
   USHORT            i, nchan = 0, buflen;
   ULONG             t0;

   fmemset((UCHAR FAR *)g_wpi_scanbuf, 0, sizeof(g_wpi_scanbuf));
   hdr = (wpi_scan_hdr_t *)g_wpi_scanbuf;
   hdr->quiet_time      = 10;
   hdr->quiet_threshold = 1;
   hdr->filter          = WPI_FILTER_MULTICAST;
   if (is_5g)
      hdr->crc_threshold = 1;
   else
      hdr->flags = WPI_RXON_24GHZ | WPI_RXON_AUTO;

   tx = (wpi_cmd_data_t *)(hdr + 1);
   tx->flags    = WPI_TX_AUTO_SEQ;
   tx->id       = WPI_ID_BROADCAST;
   tx->lifetime = WPI_LIFETIME_INF;
   tx->plcp     = g_wpi_rates[is_5g ? WPI_RIDX_OFDM6 : WPI_RIDX_CCK1].plcp;

   /* 4 x wpi_scan_essid_t (all zero = wildcard scan), then probe request frame */
   frm = g_wpi_scanbuf + sizeof(wpi_scan_hdr_t) + sizeof(wpi_cmd_data_t) + 4 * sizeof(wpi_scan_essid_t);
   p = frm;
   p[0] = 0x40; p[1] = 0x00;                      /* Probe Request */
   fmemset((UCHAR FAR *)(p + 4), 0xFF, 6);
   fmemcpy((UCHAR FAR *)(p + 10), (UCHAR FAR *)g_mymac, 6);
   fmemset((UCHAR FAR *)(p + 16), 0xFF, 6);
   p += 24;
   *p++ = 0; *p++ = 0;                            /* wildcard SSID */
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

   ch = (wpi_scan_chan_t *)p;
   for (i = 0; i < g_nvm_nchan; i++) {
      UCHAR c = g_nvm_chan[i];

      if (is_5g ? (c <= 14) : (c > 14))
         continue;
      if (g_forcech && c != g_forcech)
         continue;
      if (!BAND_OK(c))
         continue;
      if ((USHORT)((UCHAR *)(ch + 1) - g_wpi_scanbuf) > WPI_CMD_BUF_SZ - 4)
         break;
      ch->chan     = c;
      ch->flags    = (UCHAR)((g_nvm_flags[i] & 8U) ? 1 : 0);
      ch->dsp_gain = 0x6E;
      if (is_5g) {
         ch->rf_gain = 0x3B;
         ch->active  = 24;
         ch->passive = 110;
      } else {
         ch->rf_gain = 0x28;
         ch->active  = 36;
         ch->passive = 120;
      }
      ch++;
      nchan++;
   }
   if (!nchan)
      return 0;
   hdr->nchan = (UCHAR)nchan;
   buflen     = (USHORT)((UCHAR *)ch - g_wpi_scanbuf);
   hdr->len   = buflen;

   g_wpi_scan_done = 0;
   if (wpi_cmd(WPI_CMD_SCAN, g_wpi_scanbuf, buflen))
      return -1;
   t0 = dd_ms();
   while (!g_wpi_scan_done) {
      hw_wait(&g_wpi_scan_done, 100);
      if (g_fw_error)
         return -2;
      if ((long)(dd_ms() - t0) > 8000L)
         return -3;
   }
   return 0;
}

int iwl39_scan(void)
{
   if (!g_hw_ready)
      return -1;
   sta_age();
   g_scan_n++;
   if (wpi_scan_band(0))
      return -2;
   if (g_nvm_5ghz)
      wpi_scan_band(1);
   return 0;
}

/* ---- join, leave, CCMP keys ------------------------------------------------------------------------------ */
static ULONG wpi_tsf_mod(ULONG hi, ULONG lo, ULONG m)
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

int iwl39_join_prepare(struct net_s *n)
{
   USHORT is_5g = (USHORT)(n->ch > 14);
   ULONG  t0;

   g_wpi_sta_on = 0;
   g_wpi_assoc  = 0;
   fmemcpy((UCHAR FAR *)g_wpi_rxon.myaddr, (UCHAR FAR *)g_mymac, 6);
   fmemcpy((UCHAR FAR *)g_wpi_rxon.bssid, (UCHAR FAR *)n->bssid, 6);
   g_wpi_rxon.chan      = n->ch;
   g_wpi_rxon.associd   = 0;
   g_wpi_rxon.flags     = WPI_RXON_TSF | (is_5g ? WPI_RXON_SHSLOT : (WPI_RXON_AUTO | WPI_RXON_24GHZ));
   g_wpi_rxon.filter    = WPI_FILTER_MULTICAST;
   g_wpi_rxon.cck_mask  = (UCHAR)(is_5g ? 0 : 0x0F);
   g_wpi_rxon.ofdm_mask = 0x15;
   if (wpi_cmd(WPI_CMD_RXON, &g_wpi_rxon, sizeof(g_wpi_rxon)))
      return -1;
   if (wpi_set_txpower())
      return -2;
   if (wpi_add_bcast_node(is_5g))
      return -3;
   if (wpi_mrr_setup(is_5g))
      return -4;

   /* Let firmware hear a beacon before sending Auth */
   t0 = dd_ms();
   while ((long)(dd_ms() - t0) < 220L) {
      hw_service();
      dd_msleep(10);
   }
   return 0;
}

int iwl39_join_complete(void)
{
   static wpi_timing_t tm;
   static wpi_node_t   node;
   USHORT bint  = g_jbcn ? g_jbcn : 100;
   ULONG  b_us  = (ULONG)bint * 1024UL;
   USHORT is_5g = (USHORT)(g_jch > 14);

   fmemset((UCHAR FAR *)&tm, 0, sizeof(tm));
   if (g_jnet) {
      tm.tsf_lo = g_jnet->tsf_lo;
      tm.tsf_hi = g_jnet->tsf_hi;
   }
   tm.bintval     = bint;
   tm.lintval     = 10;
   tm.dtim_period = (UCHAR)(g_jdtim ? (g_jdtim & 0xFF) : 1);
   tm.binitval    = b_us - wpi_tsf_mod(tm.tsf_hi, tm.tsf_lo, b_us);
   if (wpi_cmd(WPI_CMD_TIMING, &tm, sizeof(tm)))
      return -1;

   if (wpi_send_edca())
      tstr("[iwl39: EDCA command refused]");

   g_wpi_rxon.associd = (USHORT)(g_jaid & 0x3FFFU);
   g_wpi_rxon.flags  &= ~(WPI_RXON_SHSLOT | WPI_RXON_SHPREAMBLE);
   if (is_5g || (g_jcaps & 0x0400U))
      g_wpi_rxon.flags |= WPI_RXON_SHSLOT;
   if (g_jcaps & 0x0020U)
      g_wpi_rxon.flags |= WPI_RXON_SHPREAMBLE;
   g_wpi_rxon.filter |= WPI_FILTER_BSS;
   if (wpi_cmd(WPI_CMD_RXON, &g_wpi_rxon, sizeof(g_wpi_rxon)))
      return -2;
   if (wpi_set_txpower())
      return -3;

   /* Re-add broadcast node (RXON clears node table) + add BSS node */
   if (wpi_add_bcast_node(is_5g))
      return -4;

   fmemset((UCHAR FAR *)&node, 0, sizeof(node));
   fmemcpy((UCHAR FAR *)node.macaddr, (UCHAR FAR *)g_jbssid, 6);
   node.id      = WPI_ID_BSS;
   node.plcp    = g_wpi_rates[is_5g ? WPI_RIDX_OFDM6 : WPI_RIDX_CCK1].plcp;
   node.action  = WPI_ACTION_SET_RATE;
   node.antenna = WPI_ANTENNA_BOTH;
   if (wpi_cmd(WPI_CMD_ADD_NODE, &node, sizeof(node)))
      return -5;

   g_wpi_sta_on   = 1;
   g_wpi_assoc    = 1;
   g_wpi_ridx     = WPI_RIDX_OFDM36;              /* start at 36M OFDM; MRR falls back, AMRR climbs to 54M */
   g_wpi_rt_ok    = g_wpi_rt_retry = g_wpi_rt_fail = 0;
   g_wpi_rt_ms    = dd_ms();
   wpi_set_led(0, 1);                             /* solid link LED */
   return 0;
}

void iwl39_leave(void)
{
   USHORT is_5g;

   g_wpi_sta_on = 0;
   g_wpi_assoc  = 0;
   if (!g_hw_ready)
      return;
   is_5g = (USHORT)(g_wpi_rxon.chan > 14);
   fmemset((UCHAR FAR *)g_wpi_rxon.bssid, 0, 6);
   g_wpi_rxon.associd = 0;
   g_wpi_rxon.filter  = WPI_FILTER_MULTICAST;
   g_wpi_rxon.flags   = WPI_RXON_TSF | (is_5g ? WPI_RXON_SHSLOT : (WPI_RXON_AUTO | WPI_RXON_24GHZ));
   (void)wpi_cmd(WPI_CMD_RXON, &g_wpi_rxon, sizeof(g_wpi_rxon));
   (void)wpi_add_bcast_node(is_5g);
   wpi_set_led(20, 2);
}

UCHAR g_wpigkey;                                /* PROTOCOL.INI WPIGKEY (3945 group key variants): 1 zero address (old), 2 on the AP's station, 3 on the broadcast station with the AP's address */

static int wpi_key_cmd(UCHAR FAR *key, USHORT pairwise, UCHAR idx, USHORT remove)
{
   static wpi_node_t n;
   USHORT kf;

   fmemset((UCHAR FAR *)&n, 0, sizeof(n));
   n.id      = (UCHAR)(pairwise ? WPI_ID_BSS : WPI_ID_BROADCAST);
   if (!pairwise && g_wpigkey == 2)
      n.id = WPI_ID_BSS;                           /* WPIGKEY 2: the group key on the AP's own station entry */
   if (g_wpigkey != 1) {                           /* Linux always sends the station's real address with a key update */
      if (!pairwise && n.id == WPI_ID_BROADCAST && g_wpigkey != 3)
         fmemset((UCHAR FAR *)n.macaddr, 0xFF, 6);
      else
         fmemcpy((UCHAR FAR *)n.macaddr, (UCHAR FAR *)g_jbssid, 6);
   }
   n.control = WPI_NODE_UPDATE;
   n.flags   = WPI_FLAG_SET_KEY;
   n.kid     = (UCHAR)(pairwise ? 0 : (1 + (idx & 3)));
   kf = (USHORT)(WPI_KFLAG_MAP | ((USHORT)(pairwise ? 0 : (idx & 3)) << 8));
   if (!pairwise)
      kf |= WPI_KFLAG_MCAST;
   if (remove) {
      kf |= WPI_KFLAG_INVALID;
   } else {
      kf |= WPI_KFLAG_CCMP;
      fmemcpy((UCHAR FAR *)n.key, key, 16);
   }
   n.kflags = kf;
   return wpi_cmd(WPI_CMD_ADD_NODE, &n, sizeof(n));
}

int iwl39_key_set(UCHAR FAR *key, USHORT klen, USHORT pairwise, UCHAR idx)
{
   if (klen != 16 || !g_wpi_sta_on)
      return -1;
   if (!pairwise && g_wpigkey == 0)
      return 0;                                    /* OpenBSD wpi: HW unicast CCMP only; group frames decrypted in SW (sta.c) */
   if (wpi_key_cmd(key, pairwise, idx, 0))
      return -2;
   if (pairwise) {
      fmemcpy((UCHAR FAR *)g_wpi_ptk, key, 16);
      g_wpi_pn = 0;
   }
   return 0;
}

int iwl39_key_clear(USHORT pairwise, UCHAR idx)
{
   if (!g_wpi_sta_on || (!pairwise && g_wpigkey == 0))
      return 0;
   return wpi_key_cmd((UCHAR FAR *)g_wpi_ptk, pairwise, idx, 1);
}

/* ---- transmit (mgmt + data on ring 0) -------------------------------------------------------------------- */
static int wpi_tx_frame(UCHAR FAR *hdr, USHORT hlen, const UCHAR FAR *llc, USHORT llen,
                        const UCHAR FAR *body, USHORT blen,
                        USHORT protect, USHORT mgmt, USHORT eapol)
{
   USHORT         fl_irq;
   USHORT         cur, slot, cmdlen, plen = 0;
   USHORT         totblen = (USHORT)(llen + blen);
   UCHAR         *s;
   ULONG          sph, txfl;
   wpi_cmd_data_t *tx;
   wpi_tx_desc_t  *desc;
   USHORT         is_5g = (USHORT)(g_wpi_rxon.chan > 14);
   UCHAR          sub = (UCHAR)(hdr[0] & 0xF0);

   if ((USHORT)(totblen + 8) > WPI_TX_SLOT_SZ - 256)
      return -3;

   fl_irq = rt_irq_save();
   if (rt_lock_acquire(&g_hwtxlk, (USHORT)(rt_cpu_id() + 1))) {
      rt_irq_restore(fl_irq);
      return -2;
   }
   if (g_wpi_tx_queued >= WPI_TX_SLOTS - 2) {
      rt_lock_release(&g_hwtxlk);
      rt_irq_restore(fl_irq);
      return -2;
   }

   cur  = g_wpi_txcur;
   slot = (USHORT)(cur & (WPI_TX_SLOTS - 1));
   s    = g_wpi_txbuf_dma.va + (ULONG)slot * WPI_TX_SLOT_SZ;
   sph  = g_wpi_txbuf_dma.phys + (ULONG)slot * WPI_TX_SLOT_SZ;

   cmdlen = (USHORT)(4 + sizeof(wpi_cmd_data_t) + ((hlen + 3) & ~3));
   rt_setmem((PVOID)s, 0, cmdlen);
   s[0] = WPI_CMD_TX_DATA;
   s[1] = 0;
   s[2] = (UCHAR)cur;
   s[3] = WPI_DATA_QID;

   tx = (wpi_cmd_data_t *)(s + 4);
   fmemcpy((UCHAR FAR *)(s + 4 + sizeof(wpi_cmd_data_t)), hdr, hlen);

   if (protect) {
      UCHAR *iv = s + 256;
      U32    pn;

      g_wpi_pn++;
      pn.l = g_wpi_pn;
      iv[0] = pn.b[0]; iv[1] = pn.b[1]; iv[2] = 0; iv[3] = 0x20;
      iv[4] = pn.b[2]; iv[5] = pn.b[3]; iv[6] = 0; iv[7] = 0;
      plen = 8;
      tx->security = WPI_CIPHER_CCMP;
      fmemcpy((UCHAR FAR *)tx->key, (UCHAR FAR *)g_wpi_ptk, 16);
   }
   if (llen)
      fmemcpy((UCHAR FAR *)(s + 256 + plen), llc, llen);
   if (blen)
      fmemcpy((UCHAR FAR *)(s + 256 + plen + llen), body, blen);
   plen = (USHORT)(plen + totblen);

   txfl = WPI_TX_AUTO_SEQ | WPI_TX_BT_DISABLE;
   if (!(hdr[4] & 1))
      txfl |= WPI_TX_NEED_ACK;

   tx->len         = (USHORT)(hlen + plen);       /* HW appends 8-byte CCMP MIC */
   tx->flags       = txfl;
   tx->id          = (UCHAR)((mgmt || (hdr[4] & 1)) ? WPI_ID_BROADCAST : WPI_ID_BSS);
   tx->tid         = 0;
   tx->lifetime    = WPI_LIFETIME_INF;
   tx->ofdm_mask   = 0xFF;
   tx->cck_mask    = (UCHAR)(is_5g ? 0 : 0x0F);
   tx->rts_ntries  = 7;
   tx->data_ntries = 15;
   if (mgmt) {
      tx->plcp    = g_wpi_rates[is_5g ? WPI_RIDX_OFDM6 : WPI_RIDX_CCK1].plcp;
      tx->timeout = (USHORT)((sub == 0x00 || sub == 0x20) ? 3 : 2);
   } else if (eapol || (hdr[4] & 1)) {
      tx->plcp    = g_wpi_rates[is_5g ? WPI_RIDX_OFDM6 : WPI_RIDX_CCK1].plcp;
      tx->timeout = 0;
   } else {
      tx->plcp    = g_wpi_rates[g_wpi_ridx <= WPI_RIDX_MAX ? g_wpi_ridx : WPI_RIDX_OFDM6].plcp;
      tx->timeout = 0;
   }

   desc = &g_wpi_txd[WPI_DATA_QID][cur];
   rt_setmem((PVOID)desc, 0, sizeof(*desc));
   desc->flags        = (WPI_PAD32(plen) << 28) | ((plen ? 2UL : 1UL) << 24);
   desc->segs[0].addr = sph;
   desc->segs[0].len  = (ULONG)cmdlen;
   if (plen) {
      desc->segs[1].addr = sph + 256UL;
      desc->segs[1].len  = (ULONG)plen;
   }

   g_wpi_txcur = (USHORT)((cur + 1) & (WPI_TX_RING_COUNT - 1));
   g_wpi_tx_queued++;
   mmio_wr(WPI_HBUS_TARG_WRPTR, ((ULONG)WPI_DATA_QID << 8) | (ULONG)g_wpi_txcur);

   rt_lock_release(&g_hwtxlk);
   rt_irq_restore(fl_irq);
   return 0;
}

int iwl39_mgmt_tx(UCHAR FAR *f, USHORT len)
{
   if (len < 24 || !g_hw_ready)
      return -1;
   return wpi_tx_frame(f, 24, NULL, 0, f + 24, (USHORT)(len - 24), 0, 1, 0);
}

int iwl39_data_tx(UCHAR FAR *hdr, USHORT hlen, const UCHAR FAR *llc, USHORT llen,
                  const UCHAR FAR *body, USHORT blen, USHORT flags)
{
   if (!g_wpi_sta_on || !g_wpi_assoc)
      return -1;
   return wpi_tx_frame(hdr, hlen, llc, llen, body, blen, (USHORT)((flags & HWTX_PROTECT) ? 1 : 0), 0,
                       (USHORT)((flags & HWTX_EAPOL) ? 1 : 0));
}

int iwl39_tx_has_room(void)
{
   return g_wpi_tx_queued < WPI_TX_SLOTS - 2;
}

/* ---- status text (copy \DEV\WRND32$ status.txt) ---------------------------------------------------------- */
void iwl39_status(void (*ps)(const char *), void (*ph)(ULONG v, USHORT digits), void (*nl)(void))
{
   USHORT i, n, first;

   ps("FWVER="); ps(g_fw.version); ps(" BOOTLEN="); ph(g_fw.boot_len, 4); nl();
   ps("WPIGKEY="); ph(g_wpigkey, 1); nl();
   ps("WPI3945 HWREV="); ph(g_hw_rev, 8); ps(" PCIREV="); ph(g_pci_rev, 2);
   ps(" cap="); ph(g_wpi_cap, 2); ps(" rev="); ph(g_wpi_rev, 4); ps(" type="); ph(g_wpi_type, 2);
   ps(" dom="); ps(g_wpi_domain); ps(" temp="); ph((ULONG)g_wpi_temp, 8); nl();
   ps("GP_CNTRL="); ph(g_nbarsel ? mmio_rd(WPI_GP_CNTRL) : 0UL, 8);
   ps(" INT="); ph(g_nbarsel ? mmio_rd(WPI_INT) : 0UL, 8);
   ps(" MASK="); ph(g_nbarsel ? mmio_rd(WPI_MASK) : 0UL, 8);
   ps(" SEEN="); ph(g_wpi_int_seen, 8);
   ps(" RFKILL="); ph(g_rfkill, 1); ps(" ALIVE="); ph(g_wpi_alive_flag, 1); ph(g_wpi_uc_valid, 1); nl();
   ps("NVM chans="); ph(g_nvm_nchan, 2); ps(" 5G="); ph(g_nvm_5ghz, 1);
   ps(" chan="); ph(g_wpi_rxon.chan, 2); ps(" rate_idx="); ph(g_wpi_ridx, 2);
   ps(" plcp="); ph(g_wpi_rates[g_wpi_ridx <= WPI_RIDX_MAX ? g_wpi_ridx : 0].plcp, 2); nl();
   ps("SVC="); ph(g_wpi_svc_runs, 4); ps(" RXPKT="); ph(g_wpi_rx_pkts, 4);
   ps(" RXCUR="); ph(g_wpi_rxcur, 2); ps(" LASTCODE="); ph(g_wpi_last_code, 2);
   ps(" CMDTO="); ph(g_wpi_cmd_to, 4); ps(" FWERR="); ph(g_fw_error, 4); ps(" HWERR="); ph(g_hw_err, 4); nl();
   ps("SCAN n="); ph(g_scan_n, 4); ps(" MPDU="); ph(g_rx_mpdu, 4); ps(" CRC="); ph(g_rx_crc, 4);
   ps(" decfail-group="); ph(g_wpi_decf_mc, 4); ps(" decfail-laststatus="); ph(g_wpi_decf_last, 8);
   ps(" notdecrypted group/unicast="); ph(g_wpi_nocip_mc, 4); ps("/"); ph(g_wpi_nocip_uc, 4); ps(" notdecrypted-laststatus="); ph(g_wpi_nocip_last, 8); nl();
   ps("RXFAIL DECFAIL="); ph(g_rx_decfail, 4); ps(" TXOK="); ph(g_tx_ok, 4); ps(" TXFAIL="); ph(g_tx_fail, 4);
   ps(" TXQ="); ph(g_wpi_tx_queued, 2); ps(" TXLAST="); ph(g_tx_last_st, 2); ps("/"); ph(g_tx_last_fail, 2); nl();
   ps("CMDS="); ph(g_wpi_clog_n, 4); ps(" (code/rc):");
   n = g_wpi_clog_n;
   first = (n > WPI_CLOG_N) ? (USHORT)(n - WPI_CLOG_N) : 0;
   for (i = first; i < n; i++) {
      ps(" "); ph(g_wpi_clog[i % WPI_CLOG_N].code, 2); ps("/"); ph((ULONG)(USHORT)g_wpi_clog[i % WPI_CLOG_N].rc, 4);
   }
   nl();
   if (g_wpi_err_ok) {
      ps("WPIERR desc="); ph(g_wpi_errdump.desc, 8); ps(" data="); ph(g_wpi_errdump.data, 8);
      ps(" blink="); ph(g_wpi_errdump.blink[0], 8); ps(","); ph(g_wpi_errdump.blink[1], 8);
      ps(" ilink="); ph(g_wpi_errdump.ilink[0], 8); ps(","); ph(g_wpi_errdump.ilink[1], 8);
      ps(" time="); ph(g_wpi_errdump.time, 8); nl();
   }
}
