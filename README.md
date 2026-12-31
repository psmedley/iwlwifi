# iwlwifi for OS/2 and ArcaOS

> **Branch `mac32`:** this branch is the pure 32-bit version for OS2TCPIP's MAC32 interface (no NDIS 2, no 16-bit code of its own). It builds but has not been run; see [docs/MAC32.md](docs/MAC32.md) for what changed and what is missing against `main`.

A native driver for **Intel Wireless-AC 7265, 8260 and 9560** WiFi adapters (and, experimentally, other family members) for OS/2 and ArcaOS, structured so that the other members of Linux's **iwlwifi** family can be added. It

> **Branch `mac32`:** this branch is the pure 32-bit version for OS2TCPIP's MAC32 interface (no NDIS 2, no 16-bit code of its own). It builds but has not been run; see [docs/MAC32.md](docs/MAC32.md) for what changed and what is missing against `main`.
has the same shape as the [QCA6174 driver](https://github.com/psmedley/qca6174) and the OS2World RTL drivers:

* a **GenMAC-compatible device** (`\DEV\WRND32$`, DosDevIOCtl category 99h OID GET/SET), so the ArcaOS
  **Wireless LAN Monitor** and `wpa_supplicant` can drive it, and
* an **NDIS 2.0.1 MAC** (`IWLWIF32_NIF`), so the OS/2 TCP/IP stack binds to it as `lanN`.

The chip side is a port of OpenBSD's **iwm(4)** (ISC licence), cross-checked line by line against Linux
**iwlwifi** (`pcie/`, `mvm/`, `fw/api/`). It is a mixed 16/32-bit physical device driver (a small 16-bit NDIS shim, the rest flat 32-bit code) built with Open Watcom 2.0 and
its assembler (WASM); no IBM DDK is needed.

> **Status.** Tested on hardware, with WPA2-PSK, DHCP and file transfers:
>
> | Adapter | PCI id | Firmware (`bin/firmware/`) | State | Best result so far |
> |---|---|---|---|---|
> | Intel Wireless 7265 / 3165 | `8086:095A`, `095B`, `3165`, `3166` | `iwlwifi-7265D-29.ucode` (D step), `iwlwifi-7265-17.ucode` | working on 7265 (ThinkPad X250 and Yoga 14 `095B`, 5 GHz VHT80 and 2.4 GHz HT20, 2 streams, RX/TX aggregation, WPA2-PSK, reconnecting after an aggregated session; boot-time firmware + automatic MAC verified; 3165 not yet tried); uses an ACPI.PSD message-signalled interrupt (MSI) | 5 GHz: 14.7 MB/s down (smbclient), 10.2 MB/s up, 0 ms ping; 2.4 GHz HT20: 10.2 MB/s down, 8.6 MB/s up (build of Dec 29, IBM stack); with Mike Greene's stack and the 32-bit driver on 5 GHz: 27.7 MB/s down (to `NUL`), 16.4 MB/s up (Samba), first 32-bit build |
> | Intel Wireless-AC 8260 / 4165 | `8086:24F3`, `24F4`, `24F6` / `24F5` | `iwlwifi-8000C-36.ucode` | working | 10.5-11 MB/s down, 10.7 MB/s up (5 GHz HT40); 26.1 MB/s down to `NUL` with Mike Greene's stack and the 32-bit driver (5 GHz VHT80) |
> | Intel Wireless-AC 8265 / 8275 | `8086:24FD` | `iwlwifi-8265-36.ucode` | working (boot-time firmware + automatic MAC verified; 2.4 GHz HT20: join, WPA2-PSK, transmit aggregation active) | no speeds reported yet |
> | Intel Wireless-AC 9560 (CNVi) | `8086:A370` (subsystem `4030` tested); also `9FD0`, `9DF0`, `31DC` (experimental, not yet tried) | `iwlwifi-9000-pu-b0-jf-b0-46.ucode` | working (boot-time firmware + automatic MAC verified) | **15.4 MB/s down, 14.4 MB/s up** (5 GHz, 80 MHz VHT) |
> | Intel Wi-Fi 6 AX200 / Killer AX1650 | `8086:2723` | `iwlwifi-cc-a0-77.ucode` (or `-50`) | working (scan, join, WPA2-PSK, DHCP, RX/TX A-MPDU aggregation, firmware TLC rate scaling with LDPC, boot-time firmware verified); firmware 77 recommended | **14.7 MB/s down, 13.5 MB/s up** with the IBM stack (5 GHz VHT80, 2 streams, RX/TX block ack); **54.6 / 36.9 MB/s** with Mike Greene's stack, and **68 / 48.6 MB/s** with the pure 32-bit driver on the `mac32` branch (downloads to `NUL`, uploads over Samba); see docs/TESTING.md |
> | Intel Wi-Fi 6 AX201 (CNVi) | `8086:A0F0`, `02F0`, `06F0`, `34F0`, `3DF0`, `43F0`, `4DF0` | `iwlwifi-QuZ-a0-hr-b0-77.ucode` (or `Qu-c0-hr-b0-77`) | working, experimental (tester report on `A0F0:0070`, QuZ/HR2: scan, join on HT40 2 streams, WPA2-PSK, RX block ack, data transfers) | awaiting speed figures |
> | Intel WiFi Link 5100 / 5300 | `8086:4232`, `4237` / `4235`, `4236` | `iwlwifi-5000-5.ucode` | working, experimental (5100 `4232` tester: boot-time firmware + automatic MAC, WPA2-PSK, DHCP, RX block ack, host rate adaptation; 5300 not yet tried) | awaiting speed figures |
> | Intel PRO/Wireless 3945ABG | `8086:4222`, `4227` | `iwlwifi-3945-2.ucode` | experimental (`iwl3945` / `wpi` path: BSM boot, plain EEPROM, host TX power, 802.11a/b/g, CCMP PTK, group frames decrypted in software); 3945 tester (T60): joins a WPA2 network on 5 GHz and gets DHCP immediately | - |
> | Intel Centrino Advanced-N 6200 / Ultimate-N 6300 | `8086:422C`, `4239` / `422B`, `4238` | `iwlwifi-6000-4.ucode` | experimental: the 6205 path with the first-generation firmware (old file format, no temperature offset calibration); 6200 tester: joins first time, two spatial streams and receive block ack (about 4.1 MB/s down, 2.8 MB/s up; no transmit aggregation yet) | - |
> | Intel Centrino Advanced-N 6205 [Taylor Peak] | `8086:0082`, `0085` | `iwlwifi-6000g2a-6.ucode` | working (`iwldvm` / `iwn` path: OTP/EEPROM, INIT calibration, RXON/ADD_NODE, CCMP PTK/GTK; tester reports: ThinkPad T340p and a Centrino 6205 machine) | - |
> | Intel Centrino Wireless-N 2200 | `8086:0890`, `0891` | `iwlwifi-2000-6.ucode` | written, experimental (2000-series `iwldvm` / `iwn` path: 2.4 GHz 2x2 HT, `RADIO_IQ_INVERT`, temperature offset calibration v2; not yet tried on hardware) | - |
> | Intel Wireless 3160 / 3168 / Wireless-AC 9260 [Thunder Peak] | `8086:08B3`, `08B4` / `24FB` / `2526`, `271B`, `271C` | `iwlwifi-3160-17.ucode` / `iwlwifi-3168-29.ucode` / `iwlwifi-9260-th-b0-jf-b0-46.ucode` | 3160 reported working on a Toshiba Portege (forum report; details and speeds not known); 3168 and 9260 enabled, experimental (the 7000 / 9000 multi-queue RX code paths, discrete `SOC_CONFIGURATION_CMD` + CSR MAC fallback; not yet tried on hardware) | - |
> | Intel Wireless-N/AC 7260 | `8086:08B1`, `08B2` | `iwlwifi-7260-17.ucode` | written (the 7265 code path plus the interrupt coalescing work-around), not yet tried on hardware | - |
> | Intel Comet Lake PCH-LP CNVi (9461 / 9462 / 9560 / Killer 1550) | `8086:02F0` (Jefferson Peak RF) | `iwlwifi-QuZ-a0-jf-b0-77.ucode` (or `Qu-c0-jf-b0-77`) | working, experimental (tester report: ThinkPad T14s Gen 1, UEFI; QuZ MAC + JF radio; `WRND32$` prints `HWREV`/`RFID` to distinguish JF vs HR) | - |
> | Intel Wi-Fi 6E AX210 | `8086:2725` | `iwlwifi-ty-a0-gf-a0-77.ucode` + `.pnvm` (`so-a0-gf-a0` pair for subdev `0090`) | written, experimental (gen3 transport: IML, `.pnvm`, 64-byte RX desc, `tx_cmd_gen3`), not yet tried on hardware | - |
> | Intel Wi-Fi 6 AX101 (CNVi, 1x1 80 MHz) | `8086:51F0`, `51F1`, `54F0`, `7A70`, `7AF0`, `7F70` (So/SoF) and `A0F0`, `02F0`, `06F0`, `34F0`, `3DF0`, `43F0`, `4DF0` (Qu/QuZ), subdev `xx4x` (e.g. `0244`) | `iwlwifi-so-a0-hr-b0-77.ucode` (So/SoF, no `.pnvm`) / `iwlwifi-QuZ-a0-hr-b0-77.ucode` (Qu/QuZ) | written, experimental (HR1 1x1 SISO on Qu/QuZ gen2 and Alder Lake / Alder Lake-N / Raptor Lake So/SoF gen3 CNVi), not yet tried on hardware | - |
> | Intel Wi-Fi 6E AX211 (CNVi) | `8086:51F0`, `51F1`, `54F0`, `7A70`, `7AF0`, `7F70` | `iwlwifi-so-a0-gf-a0-77.ucode` + `iwlwifi-so-a0-gf-a0.pnvm` | written, experimental (gen3 integrated CNVi + IMR support), not yet tried on hardware | - |
>
> Newer Wi-Fi 7 (BE200 / `iwlmld`) adapters are not supported yet (see [docs/NEXT.md](docs/NEXT.md)); AX210/AX211 need both
> `.ucode` and `.pnvm` placed in `C:\IBMCOM\MACS\IWLWIFI\` (or copied to `\DEV\WRND32$` in either order if using `/NOFW`).
> The per-run history is in [docs/TESTING.md](docs/TESTING.md). A COM1 cable helps but is not required: the driver state can
> be read from `\DEV\WRND32$`.

## What it does

| Step | Code | Status |
|---|---|---|
| Find the card on the PCI bus (device table), map BAR0, DMA memory | `os2/pci.c`, `os2/mem.c`, `iwl/iwl_cfg.c` | written |
| Stream the card's `.ucode` (and optional `.pnvm`) from `\IBMCOM\MACS\IWLWIFI\` at `CMD_INIT` (or `\DEV\WRND32$` fallback) and bring up the adapter + factory MAC at `CMD_INITCOMPLETE` before `NETBIND.EXE` | `os2/startup16.asm`, `os2/strat.c`, `os2/mem.c`, `iwl/iwl_fw.c` | working (tested on 7265, 8265, 9560, AX200) |
| Power-up (APM), NIC init, receive ring, TX rings and scheduler, interrupt | `iwl/iwl_trans.c` | written |
| INIT firmware: secured CPU1/CPU2 download over the FH service channel, ALIVE | `iwl/iwl_trans.c`, `iwl/iwl_mvm.c` | written |
| NVM: MAC address, antennas, bands, channel list, LAR | `iwl/iwl_nvm.c` | written |
| Calibration: PHY configuration, PHY database kept for the runtime firmware | `iwl/iwl_mvm.c`, `iwl/iwl_phydb.c` | written |
| Runtime firmware, paging (CPU2 image in host memory), DQA queues, auxiliary station, PHY context, power, regulatory (MCC "ZZ"), UMAC scan configuration | `iwl/iwl_mvm.c`, `iwl/iwl_scan.c` | written |
| Scan (2.4 and 5 GHz, active, wildcard SSID), BSS list to the Wireless LAN Monitor | `iwl/iwl_scan.c`, `wlan/sta.c`, `os2/genmac.c` | written |
| Join: MAC context, binding, station, session protection, open authentication, association (HT capabilities, WMM), rate table, smart FIFO, quotas | `wlan/sta.c`, `iwl/iwl_mac.c` | written |
| WPA2-PSK: EAPOL queue to the supplicant, CCMP keys in the firmware (pairwise and group), CCMP header on transmit | `wlan/sta.c`, `iwl/iwl_mac.c` | written |
| Data: Ethernet <-> 802.11 (LLC/SNAP), TX commands on the BE queue, RX MPDUs decrypted by the firmware | `wlan/sta.c`, `iwl/iwl_mac.c` | written |

Also in: HT40 and 80 MHz (VHT) channels, receive and transmit aggregation (A-MPDU), host and firmware (TLC) rate adaptation, optional power
save (`POWERSAVE = 1`). Not done (see [docs/NEXT.md](docs/NEXT.md)): WPA3 / TKIP / WEP, roaming, 802.11ax, Wi-Fi 7 (BE200 / `iwlmld`), the firmware's own receive reordering on the 9000 family. All options (`MAXWIDTH`, `STREAMS`,
`AMPDU`, `AGGTX`, `RATEADAPT`, `POWERSAVE`, `CHANNEL`, `NETADDRESS`, `MSI`, `RM`) are described in `install\PROTOCOL.INI.example`.

Interrupts: where ACPI.PSD offers one (as the OS/2 AHCI and NVMe drivers use), the driver asks it for a message-signalled
interrupt vector and hooks that; otherwise it uses the PCI interrupt line, with a timer poll as a safety net. The driver also
registers with the Resource Manager (visible in `rmview`). `MSI = 0` and `RM = 0` in PROTOCOL.INI turn these off.

## Install

1. Copy `bin\IWLWIF32.OS2` and `bin\IWLWIF32.NIF` to `C:\IBMCOM\MACS`.
2. Copy the firmware file(s) for your adapter (table above; from `bin\firmware\` or linux-firmware `intel/iwlwifi/`) to `C:\IBMCOM\MACS\IWLWIFI\`.
3. Run NAPS or MPTS and add the Adapter and TCPIP protocol. The description will come up as `Intel Wireless (iwlwifi family) PCIe WLAN (OS/2 native)`
4. Reboot. `copy \DEV\WRND32$ con` prints the driver state (including `BOOTFW=` and `MAC=... (firmware at boot)`);
   `echo up > \DEV\WRND32$` retries a failed start and `echo scan > \DEV\WRND32$` scans, with progress on COM1.

## Building

Linux (cross): put Open Watcom 2.0 `binl64` and NASM on the `PATH`, set `WATCOM`, then `make -C src`.
OS/2: `build.cmd` in `src`. See [BUILD.md](BUILD.md).

## Layout

```
./
  src/os2/    OS/2 plumbing: device header, DevHelp glue, strategy routine, NDIS MAC, GenMAC OIDs, DMA memory, PCI
  src/wlan/   the chip-independent station (scan table, join, keys, EAPOL, Ethernet <-> 802.11) and hw.h, the
              contract a chip back end implements
  src/iwl/    the Intel iwlwifi back end: device table, firmware file, PCIe transport, the mvm firmware conversation
  install/    PROTOCOL.INI and STARTUP.CMD examples, IWLMAC.CMD
  bin/        the driver binary, NIF, and the firmware files
  docs/       ARCHITECTURE, TESTING, ADDING-A-DEVICE, NEXT
```

It started inside the QCA6174 repository and shares its OS/2 plumbing.

## Licence

GPL-2.0-only (`COPYING`). The OS/2 plumbing derives from the OS2World RTL88EU driver (GPL-2.0-only) via the
QCA6174 driver; the chip code is ported from OpenBSD iwm (ISC) and checked against Linux iwlwifi (GPL-2.0 / BSD).
The firmware is Intel's, redistributed under `bin/firmware/LICENCE.iwlwifi_firmware`. See
[PROVENANCE.md](PROVENANCE.md).
