/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * iwl_cfg.c - the devices this back end knows, their configuration, and the back end's identity functions.
 *
 * PCI ids and family assignments follow Linux iwlwifi (pcie/drv.c, cfg/7000.c, cfg/8000.c, cfg/9000.c) and
 * OpenBSD if_iwm.c (iwm_attach). To add a device of a family that is already supported, add a line to
 * g_devs[]. To add a family, see docs/ADDING-A-DEVICE.md: the family-specific code paths are marked with
 * g_cfg->family tests (firmware download, NVM layout, interrupt work-arounds, receive queue type).
 */
#include "iwl.h"

/* ---- compile-time checks of the firmware structures (sizes from OpenBSD if_iwmreg.h, gcc) ------------ */
#define SIZE_IS(t, n)  typedef char chk_##t[(sizeof(t) == (n)) ? 1 : -1]
SIZE_IS(alive_v1_t, 44);
SIZE_IS(alive_v2_t, 64);
SIZE_IS(alive_v3_t, 68);
SIZE_IS(nvm_access_cmd_t, 8);
SIZE_IS(phy_cfg_cmd_t, 12);
SIZE_IS(sf_cfg_cmd_t, 92);
SIZE_IS(scd_txq_cfg_cmd_t, 12);
SIZE_IS(add_sta_cmd_t, 48);
SIZE_IS(add_sta_key_cmd_t, 76);
SIZE_IS(phy_ctx_cmd_t, 36);
SIZE_IS(phy_ctx_cmd_uhb_t, 40);
SIZE_IS(binding_cmd_t, 28);
SIZE_IS(mac_ctx_cmd_t, 148);
SIZE_IS(mac_data_sta_t, 44);
SIZE_IS(time_event_cmd_t, 36);
SIZE_IS(time_event_resp_t, 16);
SIZE_IS(device_power_cmd_t, 4);
SIZE_IS(mac_power_cmd_t, 40);
SIZE_IS(beacon_filter_cmd_t, 44);
SIZE_IS(mcast_filter_cmd_t, 12);
SIZE_IS(mcc_update_cmd_t, 28);
SIZE_IS(lq_cmd_t, 88);
SIZE_IS(tx_cmd_t, 56);
SIZE_IS(tx_resp_t, 40);
SIZE_IS(rx_phy_info_t, 68);
SIZE_IS(scan_config_t, 36);
SIZE_IS(scan_chan_umac_t, 8);
SIZE_IS(missed_beacons_notif_t, 20);
SIZE_IS(error_resp_t, 20);
SIZE_IS(temp_report_ths_cmd_t, 20);
SIZE_IS(bt_coex_cmd_t, 8);
SIZE_IS(rx_transfer_desc_t, 16);
SIZE_IS(rx_completion_desc_t, 32);
SIZE_IS(tx_cmd_gen3_t, 28);
SIZE_IS(context_info_gen3_t, 104);
SIZE_IS(prph_scratch_t, 1660);
SIZE_IS(dvm_rxon_t, 50);
SIZE_IS(dvm_timing_t, 20);
SIZE_IS(dvm_node_t, 92);
SIZE_IS(dvm_tx_cmd_t, 56);
SIZE_IS(dvm_lq_cmd_t, 88);
SIZE_IS(dvm_scan_hdr_t, 28);
SIZE_IS(dvm_scan_essid_t, 34);
SIZE_IS(dvm_scan_chan_t, 12);
SIZE_IS(dvm_rx_stat_t, 60);
SIZE_IS(dvm_tx_stat_t, 36);
SIZE_IS(dvm_calib_cfg_t, 92);
SIZE_IS(dvm_wimax_coex_t, 68);
SIZE_IS(dvm_pmgt_t, 36);
SIZE_IS(dvm_btcoex_t, 12);
SIZE_IS(dvm_crit_temp_t, 12);
SIZE_IS(dvm_txpower_t, 4);

/* ---- family configurations --------------------------------------------------------------------------- */
/* Only the 8000 family is driven by this build. The others are listed so that the driver can name what it
 * found, and as the starting point for adding them (docs/ADDING-A-DEVICE.md). */
static const iwl_cfg_t cfg_3945 = { IWL_FAM_3945, IWL_NVM,     0, 1, 0U,     "iwlwifi-3945-2.ucode" };
static const iwl_cfg_t cfg_6205 = { IWL_FAM_6000, IWL_NVM,     0, 1, 0U,     "iwlwifi-6000g2a-6.ucode" };
static const iwl_cfg_t cfg_6200 = { IWL_FAM_6000, IWL_NVM,     0, 1, 0U,     "iwlwifi-6000-4.ucode" };   /* 6000 series first generation (Centrino Advanced-N 6200): the pre-TLV firmware file, no temperature offset calibration */
static const iwl_cfg_t cfg_5100 = { IWL_FAM_6000, IWL_NVM,     0, 1, 0U,     "iwlwifi-5000-5.ucode" };   /* 5000 series (WiFi Link 5100): the 6000 path, TLV firmware, no temperature offset calibration */
static const iwl_cfg_t cfg_2200 = { IWL_FAM_6000, IWL_NVM,     0, 1, 0U,     "iwlwifi-2000-6.ucode" };   /* 2000 series (Centrino Wireless-N 2200): 6000 DVM path + RADIO_IQ_INVERT + temp offset calib v2 */
static const iwl_cfg_t cfg_8260 = { IWL_FAM_8000, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-8000C-36.ucode" };
static const iwl_cfg_t cfg_8265 = { IWL_FAM_8000, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-8265-36.ucode" };
static const iwl_cfg_t cfg_7260 = { IWL_FAM_7000, IWL_NVM,     1, 1, 16384U, "iwlwifi-7260-17.ucode" };   /* the 7265 code path plus the interrupt coalescing work-around (host_int_oper) */
static const iwl_cfg_t cfg_3160 = { IWL_FAM_7000, IWL_NVM,     1, 1, 16384U, "iwlwifi-3160-17.ucode" };
static const iwl_cfg_t cfg_7265 = { IWL_FAM_7000, IWL_NVM,     0, 1, 16384U, "iwlwifi-7265D-29.ucode" };
static const iwl_cfg_t cfg_7265_bc = { IWL_FAM_7000, IWL_NVM,  0, 1, 16384U, "iwlwifi-7265-17.ucode" };
static const iwl_cfg_t cfg_3168 = { IWL_FAM_7000, IWL_NVM_SDP, 0, 1, 16384U, "iwlwifi-3168-29.ucode" };
static const iwl_cfg_t cfg_9560 = { IWL_FAM_9000, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-9000-pu-b0-jf-b0-46.ucode", 1, (char *)0, 0, 0, 0, 650 };   /* CNVi, "Jefferson Peak" radio */
static const iwl_cfg_t cfg_ax200 = { IWL_FAM_22000, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-cc-a0-77.ucode", 0 };   /* firmware 77 (the file Linux 6.x and OpenBSD iwx use); firmware 50 still works: the command layouts follow the versions the file announces */
static const iwl_cfg_t cfg_ax201_500 = { IWL_FAM_22000, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-QuZ-a0-hr-b0-77.ucode", 1, (char *)0, 0, 1, 0, 500 };     /* CNVi: A0F0, 02F0, 06F0 (Harrison Peak / AX201) */
static const iwl_cfg_t cfg_cml_quz_jf = { IWL_FAM_22000, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-QuZ-a0-jf-b0-77.ucode", 1, (char *)0, 0, 1, 0, 500 };    /* CNVi: 02F0, 06F0 (Jefferson Peak / 9461/9462/9560) */
static const iwl_cfg_t cfg_ax201_1820 = { IWL_FAM_22000, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-QuZ-a0-hr-b0-77.ucode", 1, (char *)0, 0, 3, 0, 1820 };   /* CNVi: 34F0, 3DF0, 4DF0 */
static const iwl_cfg_t cfg_ax201_12000 = { IWL_FAM_22000, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-QuZ-a0-hr-b0-77.ucode", 1, (char *)0, 0, 2, 1, 12000 }; /* CNVi: 43F0 */
static const iwl_cfg_t cfg_qu_c0_hr_500 = { IWL_FAM_22000, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-Qu-c0-hr-b0-77.ucode", 1, (char *)0, 0, 1, 0, 500 };   /* Qu C0 step + HR1/HR2 */
static const iwl_cfg_t cfg_qu_c0_hr_1820 = { IWL_FAM_22000, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-Qu-c0-hr-b0-77.ucode", 1, (char *)0, 0, 3, 0, 1820 };
static const iwl_cfg_t cfg_qu_c0_hr_12000 = { IWL_FAM_22000, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-Qu-c0-hr-b0-77.ucode", 1, (char *)0, 0, 2, 1, 12000 };
static const iwl_cfg_t cfg_qu_c0_jf_500 = { IWL_FAM_22000, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-Qu-c0-jf-b0-77.ucode", 1, (char *)0, 0, 1, 0, 500 };   /* Qu C0 step + JF1/JF2 */
static const iwl_cfg_t cfg_ax210_ty = { IWL_FAM_AX210, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-ty-a0-gf-a0-77.ucode", 0, "iwlwifi-ty-a0-gf-a0.pnvm", 0, 0, 0, 0 };
static const iwl_cfg_t cfg_ax210_so = { IWL_FAM_AX210, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-so-a0-gf-a0-77.ucode", 0, "iwlwifi-so-a0-gf-a0.pnvm", 0, 0, 0, 0 };
static const iwl_cfg_t cfg_ax211_so_ll = { IWL_FAM_AX210, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-so-a0-gf-a0-77.ucode", 1, "iwlwifi-so-a0-gf-a0.pnvm", 0, 2, 1, 12000 };
static const iwl_cfg_t cfg_ax211_imr = { IWL_FAM_AX210, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-so-a0-gf-a0-77.ucode", 1, "iwlwifi-so-a0-gf-a0.pnvm", 1, 2, 1, 12000 };
static const iwl_cfg_t cfg_ax211_so_500 = { IWL_FAM_AX210, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-so-a0-gf-a0-77.ucode", 1, "iwlwifi-so-a0-gf-a0.pnvm", 0, 1, 0, 500 };
static const iwl_cfg_t cfg_so_hr_ll = { IWL_FAM_AX210, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-so-a0-hr-b0-77.ucode", 1, (char *)0, 0, 2, 1, 12000 };    /* CNVi: 51F0, 54F0 (HR1 AX101 / HR2 AX201) */
static const iwl_cfg_t cfg_so_hr_imr = { IWL_FAM_AX210, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-so-a0-hr-b0-77.ucode", 1, (char *)0, 1, 2, 1, 12000 };   /* CNVi: 51F1, 7A70 (HR1 AX101 / HR2 AX201) */
static const iwl_cfg_t cfg_so_hr_500 = { IWL_FAM_AX210, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-so-a0-hr-b0-77.ucode", 1, (char *)0, 0, 1, 0, 500 };     /* CNVi: 7AF0, 7F70 (HR1 AX101 / HR2 AX201) */
static const iwl_cfg_t cfg_so_jf_ll = { IWL_FAM_AX210, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-so-a0-jf-b0-77.ucode", 1, (char *)0, 0, 2, 1, 12000 };    /* CNVi: 51F0, 54F0 (JF 9560/9461/9462)     */
static const iwl_cfg_t cfg_so_jf_imr = { IWL_FAM_AX210, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-so-a0-jf-b0-77.ucode", 1, (char *)0, 1, 2, 1, 12000 };   /* CNVi: 51F1, 7A70 (JF 9560/9461/9462)     */
static const iwl_cfg_t cfg_so_jf_500 = { IWL_FAM_AX210, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-so-a0-jf-b0-77.ucode", 1, (char *)0, 0, 1, 0, 500 };     /* CNVi: 7AF0, 7F70 (JF 9560/9461/9462)     */
static const iwl_cfg_t cfg_9260 = { IWL_FAM_9000, IWL_NVM_EXT, 0, 1, 32768U, "iwlwifi-9260-th-b0-jf-b0-46.ucode" };

static const iwl_dev_t g_devs[] = {
   /* 3945 family (iwl3945 / wpi: Intel PRO/Wireless 3945ABG) */
   { 0x4222, 0xFFFF, &cfg_3945, "Intel(R) PRO/Wireless 3945ABG (experimental)" },
   { 0x4227, 0xFFFF, &cfg_3945, "Intel(R) PRO/Wireless 3945ABG (experimental)" },
   /* 6000 family (iwldvm / iwn: Centrino Advanced-N 6205 Taylor Peak) */
   { 0x0082, 0xFFFF, &cfg_6205, "Intel(R) Centrino(R) Advanced-N 6205 (experimental)" },
   { 0x0085, 0xFFFF, &cfg_6205, "Intel(R) Centrino(R) Advanced-N 6205 AGN (experimental)" },
   { 0x422C, 0xFFFF, &cfg_6200, "Intel(R) Centrino(R) Advanced-N 6200 AGN (experimental)" },
   { 0x4239, 0xFFFF, &cfg_6200, "Intel(R) Centrino(R) Advanced-N 6200 AGN (experimental)" },
   { 0x422B, 0xFFFF, &cfg_6200, "Intel(R) Centrino(R) Ultimate-N 6300 AGN (experimental)" },
   { 0x4238, 0xFFFF, &cfg_6200, "Intel(R) Centrino(R) Ultimate-N 6300 AGN (experimental)" },
   { 0x4232, 0xFFFF, &cfg_5100, "Intel(R) WiFi Link 5100 AGN (experimental)" },
   { 0x4235, 0xFFFF, &cfg_5100, "Intel(R) WiFi Link 5300 AGN (experimental)" },
   { 0x4236, 0xFFFF, &cfg_5100, "Intel(R) WiFi Link 5300 AGN (experimental)" },
   { 0x4237, 0xFFFF, &cfg_5100, "Intel(R) WiFi Link 5100 AGN (experimental)" },
   /* 2000 series (iwldvm / iwn: Centrino Wireless-N 2200 BGN) */
   { 0x0890, 0xFFFF, &cfg_2200, "Intel(R) Centrino(R) Wireless-N 2200 BGN (experimental)" },
   { 0x0891, 0xFFFF, &cfg_2200, "Intel(R) Centrino(R) Wireless-N 2200 BGN (experimental)" },
   /* 8000 family (Linux cfg/8000.c: iwl8260_cfg, iwl8265_cfg) */
   { 0x24F3, 0xFFFF, &cfg_8260, "Intel(R) Dual Band Wireless-AC 8260" },
   { 0x24F4, 0xFFFF, &cfg_8260, "Intel(R) Dual Band Wireless-AC 8260" },
   { 0x24F5, 0xFFFF, &cfg_8260, "Intel(R) Dual Band Wireless-AC 4165" },
   { 0x24F6, 0xFFFF, &cfg_8260, "Intel(R) Dual Band Wireless-AC 8260" },
   { 0x24FD, 0xFFFF, &cfg_8265, "Intel(R) Dual Band Wireless-AC 8265 (experimental)" },
   /* 7000 family: not driven yet (firmware download without CPU2, NVM layout, 7260 coalescing work-around) */
   { 0x08B1, 0xFFFF, &cfg_7260, "Intel(R) Wireless-N/AC 7260 (experimental)" },
   { 0x08B2, 0xFFFF, &cfg_7260, "Intel(R) Wireless-N/AC 7260 (experimental)" },
   { 0x08B3, 0xFFFF, &cfg_3160, "Intel(R) Wireless 3160 (experimental)" },
   { 0x08B4, 0xFFFF, &cfg_3160, "Intel(R) Wireless 3160 (experimental)" },
   { 0x095A, 0xFFFF, &cfg_7265, "Intel(R) Wireless 7265 (experimental)" },
   { 0x095B, 0xFFFF, &cfg_7265, "Intel(R) Wireless 7265 (experimental)" },
   { 0x3165, 0xFFFF, &cfg_7265, "Intel(R) Wireless 3165 (experimental)" },
   { 0x3166, 0xFFFF, &cfg_7265, "Intel(R) Wireless 3165 (experimental)" },
   { 0x24FB, 0xFFFF, &cfg_3168, "Intel(R) Wireless 3168 (experimental)" },
   /* 9000 family (multi-queue receive: Wireless-AC 9260 Thunder Peak) */
   { 0x2526, 0xFFFF, &cfg_9260, "Intel(R) Wireless-AC 9260 (experimental)" },
   { 0x271B, 0xFFFF, &cfg_9260, "Intel(R) Wireless-AC 9260 (experimental)" },
   { 0x271C, 0xFFFF, &cfg_9260, "Intel(R) Wireless-AC 9260 (experimental)" },
   /* 22000 / AX210 families */
   { 0x2723, 0xFFFF, &cfg_ax200, "Intel(R) Wi-Fi 6 AX200 (scan only)" },
   { 0xA0F0, 0xFFFF, &cfg_ax201_500, "Intel(R) Wi-Fi 6 AX201 CNVi (experimental)" },
   /* Comet Lake PCH-LP CNVi (8086:02F0): QuZ MAC with either Jefferson Peak (9461/9462/9560) or Harrison Peak (AX201/AX101) RF */
   { 0x02F0, 0x0030, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9560, experimental)" },
   { 0x02F0, 0x0034, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9560, experimental)" },
   { 0x02F0, 0x0038, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9560, experimental)" },
   { 0x02F0, 0x003C, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9560, experimental)" },
   { 0x02F0, 0x0060, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9461, experimental)" },
   { 0x02F0, 0x0064, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9461, experimental)" },
   { 0x02F0, 0x00A0, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9462, experimental)" },
   { 0x02F0, 0x00A4, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9462, experimental)" },
   { 0x02F0, 0x0230, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9560, experimental)" },
   { 0x02F0, 0x0234, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9560, experimental)" },
   { 0x02F0, 0x0238, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9560, experimental)" },
   { 0x02F0, 0x023C, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9560, experimental)" },
   { 0x02F0, 0x0260, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9461, experimental)" },
   { 0x02F0, 0x0264, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9461, experimental)" },
   { 0x02F0, 0x02A0, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9462, experimental)" },
   { 0x02F0, 0x02A4, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9462, experimental)" },
   { 0x02F0, 0x1030, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9560, experimental)" },
   { 0x02F0, 0x1551, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (Killer 1550s, experimental)" },
   { 0x02F0, 0x1552, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (Killer 1550i, experimental)" },
   { 0x02F0, 0x2030, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9560, experimental)" },
   { 0x02F0, 0x2034, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9560, experimental)" },
   { 0x02F0, 0x4030, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9560, experimental)" },
   { 0x02F0, 0x4034, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9560, experimental)" },
   { 0x02F0, 0x40A4, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9462, experimental)" },
   { 0x02F0, 0x4234, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9560, experimental)" },
   { 0x02F0, 0x42A4, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9462, experimental)" },
   { 0x02F0, 0x6030, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9560, experimental)" },
   { 0x02F0, 0x6034, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9560, experimental)" },
   { 0x02F0, 0xA030, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9560, experimental)" },
   { 0x02F0, 0xA034, &cfg_cml_quz_jf, "Intel(R) Comet Lake PCH-LP CNVi WiFi (9560, experimental)" },
   { 0x02F0, 0xFFFF, &cfg_ax201_500, "Intel(R) Comet Lake PCH-LP CNVi WiFi (AX201, experimental)" },
   { 0x06F0, 0xFFFF, &cfg_ax201_500, "Intel(R) Wi-Fi 6 AX201 CNVi (experimental)" },
   { 0x34F0, 0xFFFF, &cfg_ax201_1820, "Intel(R) Wi-Fi 6 AX201 CNVi (experimental)" },
   { 0x3DF0, 0xFFFF, &cfg_ax201_1820, "Intel(R) Wi-Fi 6 AX201 CNVi (experimental)" },
   { 0x4DF0, 0xFFFF, &cfg_ax201_1820, "Intel(R) Wi-Fi 6 AX201 CNVi (experimental)" },
   { 0x43F0, 0xFFFF, &cfg_ax201_12000, "Intel(R) Wi-Fi 6 AX201 CNVi (experimental)" },
   { 0x2725, 0x0090, &cfg_ax210_so, "Intel(R) Wi-Fi 6E AX210 (So/GF, experimental)" },
   { 0x2725, 0xFFFF, &cfg_ax210_ty, "Intel(R) Wi-Fi 6E AX210 (experimental)" },
   { 0x51F0, 0xFFFF, &cfg_ax211_so_ll, "Intel(R) Wi-Fi 6E AX211 CNVi (experimental)" },
   { 0x51F1, 0xFFFF, &cfg_ax211_imr, "Intel(R) Wi-Fi 6E AX211 CNVi (experimental)" },
   { 0x54F0, 0xFFFF, &cfg_ax211_so_ll, "Intel(R) Wi-Fi 6E AX211 CNVi (experimental)" },
   { 0x7A70, 0xFFFF, &cfg_ax211_imr, "Intel(R) Wi-Fi 6E AX211 CNVi (experimental)" },
   { 0x7AF0, 0xFFFF, &cfg_ax211_so_500, "Intel(R) Wi-Fi 6E AX211 CNVi (experimental)" },
   { 0x7F70, 0xFFFF, &cfg_ax211_so_500, "Intel(R) Wi-Fi 6E AX211 CNVi (experimental)" },
   { 0xA370, 0x4030, &cfg_9560, "Intel(R) Wireless-AC 9560 160MHz" },
   { 0xA370, 0xFFFF, &cfg_9560, "Intel(R) Wireless-AC 9560 CNVi" },   /* Cannon Lake PCH CNVi */
   { 0x9FD0, 0xFFFF, &cfg_9560, "Intel(R) Wireless-AC 9560 CNVi (experimental)" },
   { 0x9DF0, 0xFFFF, &cfg_9560, "Intel(R) Wireless-AC 9560 CNVi (experimental)" },
   { 0x31DC, 0xFFFF, &cfg_9560, "Intel(R) Wireless-AC 9560 CNVi (experimental)" },
};
#define NDEVS (sizeof(g_devs) / sizeof(g_devs[0]))

const iwl_cfg_t *g_cfg;
char *g_devname = "no supported Intel wireless adapter";
static char g_unsup[] = "an Intel wireless adapter this build does not drive yet";
static USHORT g_seen_unsup;

/* The distinct device ids of the table, one by one (the MAC32 build asks PROTMAN for each id's instances). */
USHORT hw_pci_dev_id(USHORT i)
{
   USHORT k, j, n = 0;

   for (k = 0; k < NDEVS; k++) {
      for (j = 0; j < k; j++)
         if (g_devs[j].dev == g_devs[k].dev)
            break;
      if (j < k)
         continue;
      if (n++ == i)
         return g_devs[k].dev;
   }
   return 0;
}

/* Intel CNVi PCI subsystem device ID encodes the companion RF card in bits 7:4 (and Killer IDs 1551/1552/1651/1652):
 *   0x40 -> HR1 (AX101 1x1 80MHz)
 *   0x70 / 0x1651 / 0x1652 -> HR2 (AX201 / AX203 2x2)
 *   0x30 / 0x60 / 0xA0 / 0x1551 / 0x1552 -> JF (9560 / 9461 / 9462)
 *   otherwise -> GF (AX211 / AX411 on So/SoF) or HR (AX201 on Qu/QuZ). */
static int cnvi_rf_class(USHORT subdev)
{
   USHORT rf = (USHORT)(subdev & 0x00F0U);

   if (rf == 0x0040U)
      return 1;                                   /* HR1: AX101                                            */
   if (rf == 0x0070U || subdev == 0x1651U || subdev == 0x1652U)
      return 2;                                   /* HR2: AX201 / AX203                                    */
   if (rf == 0x0030U || rf == 0x0060U || rf == 0x00A0U || subdev == 0x1551U || subdev == 0x1552U)
      return 3;                                   /* JF: 9560 / 9461 / 9462                                */
   return 0;
}

/* INIT: called for every PCI function. */
int hw_pci_match(USHORT ven, USHORT dev, USHORT subven, USHORT subdev)
{
   USHORT i;

   (void)subven;
   if (ven != 0x8086)
      return 0;
   for (i = 0; i < NDEVS; i++) {
      if (g_devs[i].dev != dev)
         continue;
      if (g_devs[i].subdev != 0xFFFF && g_devs[i].subdev != subdev)
         continue;
      if (!g_devs[i].cfg->supported) {
         if (!g_seen_unsup) {
            g_seen_unsup = 1;
            g_devname = g_devs[i].name;           /* reported if nothing better turns up                   */
         }
         return 0;
      }
      g_cfg = g_devs[i].cfg;
      g_devname = g_devs[i].name;
      if (g_cfg == &cfg_ax201_500 || g_cfg == &cfg_ax201_1820 || g_cfg == &cfg_ax201_12000) {
         if (cnvi_rf_class(subdev) == 1)
            g_devname = "Intel(R) Wi-Fi 6 AX101 CNVi (experimental)";
      } else if (g_cfg == &cfg_ax211_so_ll || g_cfg == &cfg_ax211_imr || g_cfg == &cfg_ax211_so_500) {
         int rf = cnvi_rf_class(subdev);

         if (rf == 1 || rf == 2) {
            g_cfg = (g_cfg == &cfg_ax211_imr) ? &cfg_so_hr_imr :
                    (g_cfg == &cfg_ax211_so_ll) ? &cfg_so_hr_ll : &cfg_so_hr_500;
            g_devname = (rf == 1) ? "Intel(R) Wi-Fi 6 AX101 CNVi (experimental)"
                                  : "Intel(R) Wi-Fi 6 AX201 CNVi (experimental)";
         } else if (rf == 3) {
            g_cfg = (g_cfg == &cfg_ax211_imr) ? &cfg_so_jf_imr :
                    (g_cfg == &cfg_ax211_so_ll) ? &cfg_so_jf_ll : &cfg_so_jf_500;
            g_devname = "Intel(R) Wireless-AC 9560/946x CNVi (So/JF, experimental)";
         }
      }
      g_bar_len = 0x00010000UL;                   /* BAR0 is 8 KB on these devices; one 64 KB window maps it */
      return 1;
   }
   return 0;
}

/* MAC32 draft 0.8: refine g_cfg and g_devname from read-only CSR_HW_REV (0x028) and CSR_HW_RF_ID (0x09C)
 * read inside fw_name() at INIT before firmware files are requested. 0xFFFFFFFF / 0 = not known (keep PCI match). */
void hw_refine_cfg(ULONG raw_rev, ULONG raw_rfid)
{
   ULONG mt, rt;

   if (!g_cfg || raw_rev == 0xFFFFFFFFUL || raw_rev == 0UL)
      return;
   if (g_cfg == &cfg_7265) {
      if ((raw_rev & 0x0000FFF0UL) == 0x0180UL)   /* 7265 B/C step (not 7265D = 0x210) */
         g_cfg = &cfg_7265_bc;
      return;
   }
   if (!IWL_IS_GEN2(g_cfg->family))
      return;
   mt = (raw_rev & 0x0000FFF0UL) >> 4;
   rt = (raw_rfid != 0xFFFFFFFFUL && raw_rfid != 0UL) ? ((raw_rfid & 0x00FFF000UL) >> 12) : 0UL;
   if (g_cfg == &cfg_ax210_ty || g_cfg == &cfg_ax210_so) {
      if (mt == 0x37UL) {
         g_cfg = &cfg_ax210_so;
         g_devname = "Intel(R) Wi-Fi 6E AX210 (So/GF, experimental)";
      } else if (mt == 0x42UL) {
         g_cfg = &cfg_ax210_ty;
         g_devname = "Intel(R) Wi-Fi 6E AX210 (experimental)";
      }
      return;
   }
   if (g_cfg == &cfg_ax211_so_ll || g_cfg == &cfg_ax211_imr || g_cfg == &cfg_ax211_so_500 ||
       g_cfg == &cfg_so_hr_ll || g_cfg == &cfg_so_hr_imr || g_cfg == &cfg_so_hr_500 ||
       g_cfg == &cfg_so_jf_ll || g_cfg == &cfg_so_jf_imr || g_cfg == &cfg_so_jf_500) {
      int imr = g_cfg->imr;
      int ll  = g_cfg->low_latency;

      if (rt == 0x10CUL || rt == 0x10AUL) {       /* HR1 (AX101) or HR2 (AX201/AX203) */
         g_cfg = imr ? &cfg_so_hr_imr : (ll ? &cfg_so_hr_ll : &cfg_so_hr_500);
         g_devname = (rt == 0x10CUL) ? "Intel(R) Wi-Fi 6 AX101 CNVi (experimental)"
                                     : "Intel(R) Wi-Fi 6 AX201 CNVi (experimental)";
      } else if (rt == 0x105UL || rt == 0x108UL) { /* JF2 / JF1 (9560/9461/9462) */
         g_cfg = imr ? &cfg_so_jf_imr : (ll ? &cfg_so_jf_ll : &cfg_so_jf_500);
         g_devname = "Intel(R) Wireless-AC 9560/946x CNVi (So/JF, experimental)";
      } else if (rt == 0x10DUL) {                  /* GF (AX211/AX411) */
         g_cfg = imr ? &cfg_ax211_imr : (ll ? &cfg_ax211_so_ll : &cfg_ax211_so_500);
         g_devname = "Intel(R) Wi-Fi 6E AX211 CNVi (experimental)";
      }
      return;
   }
   if (g_cfg == &cfg_ax201_500 || g_cfg == &cfg_ax201_1820 || g_cfg == &cfg_ax201_12000 ||
       g_cfg == &cfg_cml_quz_jf || g_cfg == &cfg_qu_c0_hr_500 || g_cfg == &cfg_qu_c0_hr_1820 ||
       g_cfg == &cfg_qu_c0_hr_12000 || g_cfg == &cfg_qu_c0_jf_500) {
      int quc = (mt == 0x33UL && (raw_rev & 3UL) == 2UL);   /* Qu C0 step (raw bits 1:0 == 2) */
      USHORT xt = g_cfg->xtal_latency;

      if (rt == 0x105UL || rt == 0x108UL) {
         g_cfg = quc ? &cfg_qu_c0_jf_500 : &cfg_cml_quz_jf;
         g_devname = "Intel(R) CNVi WiFi (Qu/JF, experimental)";
      } else if (rt == 0x10CUL || rt == 0x10AUL || quc) {
         if (xt == 12000)      g_cfg = quc ? &cfg_qu_c0_hr_12000 : &cfg_ax201_12000;
         else if (xt == 1820)  g_cfg = quc ? &cfg_qu_c0_hr_1820  : &cfg_ax201_1820;
         else                  g_cfg = quc ? &cfg_qu_c0_hr_500   : &cfg_ax201_500;
         if (rt == 0x10CUL)
            g_devname = "Intel(R) Wi-Fi 6 AX101 CNVi (experimental)";
         else if (rt == 0x10AUL)
            g_devname = "Intel(R) Wi-Fi 6 AX201 CNVi (experimental)";
      }
   }
}

char *hw_name(void)
{
   if (!g_cfg && g_seen_unsup)
      return g_devname[0] ? g_devname : g_unsup;
   return g_devname;
}

char *hw_fw_name(void)
{
   return g_cfg ? g_cfg->fw : "iwlwifi-8000C-36.ucode";
}

char *hw_fw_alt_name(void)
{
   if (!g_cfg)
      return (char *)0;
   if (g_cfg == &cfg_ax200)
      return "iwlwifi-cc-a0-50.ucode";
   if (g_cfg == &cfg_ax201_500 || g_cfg == &cfg_ax201_1820 || g_cfg == &cfg_ax201_12000)
      return "iwlwifi-Qu-c0-hr-b0-77.ucode";
   if (g_cfg == &cfg_qu_c0_hr_500 || g_cfg == &cfg_qu_c0_hr_1820 || g_cfg == &cfg_qu_c0_hr_12000)
      return "iwlwifi-QuZ-a0-hr-b0-77.ucode";
   if (g_cfg == &cfg_cml_quz_jf)
      return "iwlwifi-Qu-c0-jf-b0-77.ucode";
   if (g_cfg == &cfg_qu_c0_jf_500)
      return "iwlwifi-QuZ-a0-jf-b0-77.ucode";
   if (g_cfg == &cfg_7265)
      return "iwlwifi-7265-17.ucode";
   if (g_cfg == &cfg_7265_bc)
      return "iwlwifi-7265D-29.ucode";
   return (char *)0;
}

int hw_dvm_gen1(void)
{
   return g_cfg == &cfg_6200 || g_cfg == &cfg_5100;
}

int hw_dvm_2000(void)
{
   return g_cfg == &cfg_2200;
}

/* The EEPROM antenna masks of these cards are known to be wrong; Linux (cfg/5000.c, cfg/6000.c) and OpenBSD override them. */
int hw_dvm_ant_override(UCHAR *tx, UCHAR *rx)
{
   char *n = g_devname;
   USHORT i;

   if (!g_cfg || (g_cfg != &cfg_5100 && g_cfg != &cfg_6200))
      return 0;
   for (i = 0; n[i] && n[i + 1] && n[i + 2] && n[i + 3]; i++) {
      if (n[i] == '5' && n[i + 1] == '1' && n[i + 2] == '0' && n[i + 3] == '0') { *tx = 2; *rx = 3; return 1; }   /* 5100: TX chain B only */
      if (n[i] == '5' && n[i + 1] == '3' && n[i + 2] == '0' && n[i + 3] == '0') { *tx = 7; *rx = 7; return 1; }
      if (n[i] == '6' && n[i + 1] == '2' && n[i + 2] == '0' && n[i + 3] == '0') { *tx = 6; *rx = 6; return 1; }
      if (n[i] == '6' && n[i + 1] == '3' && n[i + 2] == '0' && n[i + 3] == '0') { *tx = 7; *rx = 7; return 1; }
   }
   return 0;
}

int hw_dvm_pll(void)                              /* 5000 series: CSR_ANA_PLL_CFG must be set (Linux pll_cfg_val) */
{
   return g_cfg == &cfg_5100;
}

int hw_dvm_ipa(void)                              /* Centrino Advanced-N 6200 (6000i): 2x2 internal PA (not 6300) */
{
   char *n = g_devname;
   USHORT i;

   if (g_cfg != &cfg_6200)
      return 0;
   for (i = 0; n[i] && n[i + 1] && n[i + 2] && n[i + 3]; i++)
      if (n[i] == '6' && n[i + 1] == '2' && n[i + 2] == '0' && n[i + 3] == '0')
         return 1;
   return 0;
}

char *hw_pnvm_name(void)
{
   return g_cfg ? g_cfg->pnvm : (char *)0;
}

/* An iwlwifi .ucode file in the TLV format starts with a zero ULONG and the magic "IWL\n". */
int hw_fw_is_mine(UCHAR FAR *h, USHORT n)
{
   if (n < 8)
      return 0;
   /* pre-TLV 3945 v1 file: 24-byte header (ver with api 1..2 in byte 1, no build dword, inst_size 4 KB..1 MB) */
   if (n >= 24 && h[1] >= 1 && h[1] <= 2 && h[3] != 0 && !(h[4] & 3) && h[6] != 0 && h[6] < 0x10 && h[7] == 0)
      return 1;
   /* pre-TLV 6000 file: ver (api 3..6 in byte 1), build, then the image sizes (multiples of 4, instruction image 4 KB..1 MB) */
   if (n >= 28 && h[1] >= 3 && h[1] <= 6 && h[3] != 0 && !(h[8] & 3) && h[10] != 0 && h[10] < 0x10 && h[11] == 0)
      return 1;
   return h[0] == 0 && h[1] == 0 && h[2] == 0 && h[3] == 0 && h[4] == 'I' && h[5] == 'W' && h[6] == 'L' && h[7] == '\n';
}

/* A .pnvm file is a raw TLV stream starting with UCODE_TLV_PNVM_SKU (64, len 12), HW_TYPE (58), or PNVM_VERSION (62). */
int hw_pnvm_is_mine(UCHAR FAR *h, USHORT n)
{
   ULONG t, l;

   if (n < 8)
      return 0;
   t = get32(h);
   l = get32(h + 4);
   if (t == UCODE_TLV_PNVM_SKU && l == 12UL)
      return 1;
   if (t == UCODE_TLV_HW_TYPE && l >= 4UL && l <= 64UL)
      return 1;
   if (t == UCODE_TLV_PNVM_VERSION && l == 4UL)
      return 1;
   return 0;
}

UCHAR hw_vendor_oui(USHORT i)
{
   static const UCHAR intel[3] = { 0x00, 0x1B, 0x21 };   /* an Intel OUI; the adapter's own when known     */

   if (g_hw_mac[0] | g_hw_mac[1] | g_hw_mac[2])
      return g_hw_mac[i < 3 ? i : 0];
   return intel[i < 3 ? i : 0];
}
