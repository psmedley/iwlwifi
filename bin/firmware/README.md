# Firmware

The driver needs one file (or two on AX210/AX211: `.ucode` and `.pnvm`), placed in `C:\IBMCOM\MACS\IWLWIFI\` so the driver loads it automatically at boot (or copied to `\DEV\WRND32$` in `STARTUP.CMD` if using `/NOFW` — see `install/STARTUP.CMD.example`):

| Adapter | File | Source |
|---|---|---|
| Intel PRO/Wireless 3945ABG (`8086:4222`, `4227`), experimental | `iwlwifi-3945-2.ucode` (150,100 bytes, firmware 15.32.2.9; v1 24-byte header) | linux-firmware |
| Intel Centrino Advanced-N 6205 [Taylor Peak] (`8086:0082`, `0085`), experimental | `iwlwifi-6000g2a-6.ucode` (677,296 bytes, firmware 18.168.6.1) | linux-firmware `intel/iwlwifi/` |
| Intel Centrino Wireless-N 2200 (`8086:0890`, `0891`), experimental | `iwlwifi-2000-6.ucode` (695,876 bytes, firmware 18.168.6.1) | linux-firmware `intel/iwlwifi/` |
| Intel Centrino Advanced-N 6200 (`8086:422C`, `4239`), experimental | `iwlwifi-6000-4.ucode` (454,608 bytes, firmware 9.221.4.1; the old pre-TLV file format, which the driver reads itself) | linux-firmware |
| Intel WiFi Link 5100 / 5300 (`8086:4232`, `4237` / `4235`, `4236`), experimental | `iwlwifi-5000-5.ucode` (340,696 bytes, firmware 8.83.5.1) | linux-firmware |
| Intel Wireless 3160 (`8086:08B3`, `08B4`), experimental | `iwlwifi-3160-17.ucode` (918,268 bytes) | linux-firmware |
| Intel Wireless 3168 (`8086:24FB`), experimental | `iwlwifi-3168-29.ucode` (1,036,276 bytes) | linux-firmware |
| Intel Wireless-AC 9260 [Thunder Peak] (`8086:2526`, `271B`, `271C`), experimental | `iwlwifi-9260-th-b0-jf-b0-46.ucode` (1,456,088 bytes) | linux-firmware |
| Intel Wireless-AC 8260 (`8086:24F3`, `24F4`, `24F5`, `24F6`) | `iwlwifi-8000C-36.ucode` (2,425,084 bytes, firmware 36.c8e8e144.0) | linux-firmware `intel/iwlwifi/` |
| Intel Wireless-AC 9560 (`8086:A370`, subsystem `4030`, CNVi) | `iwlwifi-9000-pu-b0-jf-b0-46.ucode` (1,519,568 bytes, firmware 46.7e3e4b69.0, the file Linux loads on this card) | linux-firmware `intel/iwlwifi/` |
| Intel Wireless-N/AC 7260 (`8086:08B1`, `08B2`), experimental | `iwlwifi-7260-17.ucode` (1,049,340 bytes) | linux-firmware `intel/iwlwifi/` |
| Intel Wireless 7265 (`8086:095A`, `095B`) / 3165 (`3165`, `3166`, untested) | `iwlwifi-7265D-29.ucode` (1,036,312 bytes) for the D step (most cards); `iwlwifi-7265-17.ucode` (1,180,412 bytes) for the older B/C steps | linux-firmware `intel/iwlwifi/` |
| Intel Wi-Fi 6 AX200 / Killer AX1650w (`8086:2723`), in development | `iwlwifi-cc-a0-77.ucode` (preferred; firmware 77) or `iwlwifi-cc-a0-50.ucode` (1,101,228 bytes; the driver adapts its command layouts to the version table in the file) / `iwlwifi-cc-a0-77.ucode` (1,368,100 bytes, firmware 77.8dbafb52.0, the file Linux loads on the author's laptop; uncompressed: Linux ships it as `.ucode.zst`) | linux-firmware `intel/iwlwifi/` |
| Intel Wi-Fi 6 AX201 CNVi (`8086:A0F0`, `02F0`, `06F0`, `34F0`, `3DF0`, `43F0`, `4DF0`), experimental | `iwlwifi-QuZ-a0-hr-b0-77.ucode` (1,406,720 bytes, QuZ step — most Tiger Lake `A0F0` / Comet Lake units with HR radio) or `iwlwifi-Qu-c0-hr-b0-77.ucode` (1,406,592 bytes, Qu C0 step) | linux-firmware `intel/iwlwifi/` |
| Intel Comet Lake PCH-LP CNVi WiFi with Jefferson Peak RF (`8086:02F0` — Wireless-AC 9461/9462/9560 / Killer 1550s/i), experimental | `iwlwifi-QuZ-a0-jf-b0-77.ucode` (1,323,320 bytes, QuZ step) or `iwlwifi-Qu-c0-jf-b0-77.ucode` (1,323,312 bytes, Qu C0 step); `WRND32$` prints `HWREV=...(QuZ/QuC0)` and `RFID=...(JF1/JF2/HR1/HR2)` to confirm which file matches | linux-firmware `intel/iwlwifi/` |
| Intel Wi-Fi 6E AX210 (`8086:2725`), experimental | `iwlwifi-ty-a0-gf-a0-77.ucode` (1,594,276 bytes) + `iwlwifi-ty-a0-gf-a0.pnvm` (55,020 bytes); subsystem `0090` uses the `so-a0-gf-a0` pair below | linux-firmware `intel/iwlwifi/` |
| Intel Wi-Fi 6 AX101 / AX201 CNVi on Alder Lake / Raptor Lake (`8086:51F0`, `51F1`, `54F0`, `7A70`, `7AF0`, `7F70`, Harrison Peak HR1/HR2 RF), experimental | `iwlwifi-so-a0-hr-b0-77.ucode` (1,500,532 bytes; no `.pnvm` needed); Qu/QuZ slots (`A0F0`, `02F0`, `06F0`, `34F0`, `3DF0`, `43F0`, `4DF0`) with AX101 use `iwlwifi-QuZ-a0-hr-b0-77.ucode` (or `Qu-c0-hr-b0-77`) above | linux-firmware `intel/iwlwifi/` |
| Intel Wi-Fi 6E AX211 CNVi (`8086:51F0`, `51F1`, `54F0`, `7A70`, `7AF0`, `7F70`, Garfield Peak GF RF), experimental | `iwlwifi-so-a0-gf-a0-77.ucode` (1,641,260 bytes) + `iwlwifi-so-a0-gf-a0.pnvm` (55,176 bytes); Jefferson Peak RF on these slots uses `iwlwifi-so-a0-jf-b0-77.ucode` (1,446,036 bytes, no `.pnvm`) | linux-firmware `intel/iwlwifi/` |
| Intel Wireless-AC 8265 (`8086:24FD`), experimental | `iwlwifi-8265-36.ucode` (2,432,528 bytes, firmware 36.c8e8e144.0, same release as the 8260's file) | linux-firmware `intel/iwlwifi/` |

The file is Intel's, redistributed unmodified under `LICENCE.iwlwifi_firmware` (from linux-firmware); read that
licence before redistributing it further. Older 8000C files (`-34`, `-27`, ...) should work too but have not been
looked at; the driver chooses command versions from the file's API/capability bits.
