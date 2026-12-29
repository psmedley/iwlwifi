# Testing

The driver has not run on hardware yet. This is the plan for the first runs; it relies on the COM1 trace (the
driver only writes the transmit register of COM1, at whatever speed the BIOS or kernel debugger left) and on the
status text that a read of `\DEV\WRND32$` returns.

Use a machine where the WiFi card is not needed to boot, keep a working CONFIG.SYS to fall back to, and remove
GenMAC / other `WRND32$` drivers first. `/B` (beeps) and `/S1`..`/S9` (stop INIT after a step) locate a boot hang
without a serial port, as in the QCA6174 driver.

## 1. Load

`DEVICE=C:\IBMCOM\MACS\IWLWIFI.OS2 /V`. Expected:

```
IWLWIFI: Intel wireless (iwlwifi family) WLAN driver for OS/2.
Intel(R) Dual Band Wireless-AC 8260
IWLWIFI: NDIS MAC registered with the Protocol Manager.
IWLWIFI: GenMAC device WRND32$. Copy the firmware file to it at boot:
iwlwifi-8000C-36.ucode
```

`copy \DEV\WRND32$ con` shows `ADAPTER=`, `PCI=`, `ID=8086:24F3`, the subsystem ids, the IRQ and BAR0. A device of a
family this build does not drive yet makes the driver refuse to load and name it.

## 2. Firmware upload and bring-up

```
copy /b C:\IBMCOM\MACS\IWLWIFI\iwlwifi-8000C-36.ucode \DEV\WRND32$
copy \DEV\WRND32$ con
```

COM1: `[fw 002500FC loaded]`, then the bring-up steps `[i01][i02]...[i64]` and
`[iwl: ready, firmware 36.c8e8e144.0]`, or `[IWLWIFI: <what failed> <value>]`. The status text then shows
`STATE=0064 READY`, `FWVER=36.c8e8e144.0`, `RTSEC=0C INITSEC=0D PAGING=00026000`, `HWMAC=` (the adapter's address),
`NVM ... chans=` (about 30-40), `txant=3 rxant=3`, `PHYDB=` (a dozen sections).

What to look at when it stops (`STATE=`, hex; ARCHITECTURE.md section 5):

| STATE | Meaning | Look at |
|---|---|---|
| 7 | the card is not ready / no MAC clock | `GP_CNTRL=`; is the card owned by the management engine (AMT)? |
| 8 | INIT firmware: a chunk not taken, or no ALIVE | `LASTERR`; `CSR_INT=`; `RXPKT=` (0: nothing came back on the receive ring) |
| 10 | NVM | `CMDTO=` (commands timed out), `REPLYERR=` |
| 11 | calibration | `PHYDB=`, `FWERR=` |
| 21 | runtime firmware | as 8 |
| 22 | paging | `PAGING=`, `LASTERR` |
| 23-27 | a configuration command | `LASTERR` names it; `REPLYERR type= cmd=` is the firmware's complaint |

`echo up > \DEV\WRND32$` retries. `echo r 24 > \DEV\WRND32$` reads a CSR register (here GP_CNTRL) onto COM1.

## 3. Scan

`echo scan > \DEV\WRND32$`, then `copy \DEV\WRND32$ con`: `SCAN n=` counts scans, `MPDU=` received frames,
`NETS=` and one `NET=channel rssi HT ssid` line per network. Then start the Wireless LAN Monitor: it should list the
same networks.

## 4. Open network

`echo join MyOpenNet > \DEV\WRND32$`: COM1 `[joined aid xxxx]` or `[join rc FFFF fail nn]`:

| JFAIL | Meaning |
|---|---|
| 1 | SSID not in the scan table |
| 2 | no authentication reply (frames not sent? `TXOK`/`TXFAIL`; wrong channel?) |
| 3 | authentication refused |
| 4 | no association reply |
| 5 | association refused |
| 9 | the firmware objects for the join failed (`LASTERR`) |
| 11 | the post-association commands failed |

Then bind TCP/IP (DHCP) and ping. `MGMTRX=` counts the management frames the AP sent back (subtype 11 authentication, 1 association response, 12
deauthentication, 10 disassociation); `TXST` shows the firmware's status for the last frame sent (`0001` ok) and the
rate it used. `DATA rx= ndis= tx=` and `TXOK=`/`TXFAIL=` show the data path; `drop=` counts
received frames dropped (0 not from our AP, 1 null data, 2 A-MSDU, 3 protected but not decrypted, 4 too short,
5 before the keys, 6 not LLC/SNAP).

## 5. WPA2-PSK

With the Wireless LAN Monitor or wpa_supplicant: `EAPOL=`/`EAPOLQ=` show the handshake frames, `LINK= ... PTK
AUTHORIZED` the installed keys. `DECFAIL=` counts frames the firmware could not decrypt.

## 5b. 5 GHz and 40 MHz

The driver uses a 40 MHz channel when the access point runs one and the regulatory data allows it; `LINK=` shows
`HT40 NSS=2 SCO=1` (secondary channel above) or `SCO=3` (below), `HT20` otherwise; the NDIS link speed follows
(300 Mbit/s for two streams of 40 MHz). The last transmit's rate is in `TXST rate=` (flags: `00000800` 40 MHz,
`00002000` short GI, `0000C000` two antennas, `00000100` HT, low byte the MCS: 0F is MCS 15).

To compare, put `MAXWIDTH = 20` and `STREAMS = 1` in the `[IWLWIFI_NIF]` section of PROTOCOL.INI. To test 5 GHz
(the driver picks the strongest access point of the SSID, which is usually the 2.4 GHz one), pin the primary
channel with `CHANNEL = 149` (or 36, 40, 44, 48: channels 52-144 are DFS channels that the firmware may refuse to
transmit on until it has checked for radar, so they are a poorer first test).

## 5c. Receive aggregation

`BA(rx aggregation) sessions=` counts the block-ack sessions the AP started (`refused=` the ones we could not take:
no free session, no HT, or no memory), `direct=` frames handed on at once, `reordered=` frames that were held and
released, `old=`/`dup=` frames dropped as duplicates, `timeouts=` holes closed after 100 ms, `maxheld=` the most frames
held at once. `ASYNC ok= fail=` counts the firmware's answers to the ADD_STA commands that start and stop sessions
(`fail` should stay 0; a failed one also appears in `CMDS=` as `8018/FFF3/<status>`). While downloading, `sessions=`
should become non-zero and `reordered=` should grow; compare the speed with `AMPDU = 0` in PROTOCOL.INI. If a download
stalls or TCP slows to a crawl, send me the BA line, `timeouts=` high means the AP's frames are not arriving.


## 5d. Transmit aggregation

After 24 QoS data frames the driver sends an ADDBA request (TID 0); if the AP accepts, TID 0 moves to its own firmware
queue (queue 10) and the firmware builds A-MPDUs. `AGGTX = 0` in PROTOCOL.INI turns it off, to compare.

* `TXBA(tx aggregation) qosframes= addba= accepted= refused= timeouts= delba=`: requests sent, AP answers.
* `TXAGG state=` idle / offered / configuring / ACTIVE / FAILED, with the next sequence number, queue and ring position.
* `TXAGG started= cfgok= cfgfail= cmdfail= scdbug= drain= giveup=`: `cfgok` should reach `started`; `scdbug` counts frames
  that used the normal queue to avoid a scheduler restriction; `drain` counts waits for the normal queue to empty.
* `TXAGG banotif= single= ampdus= frames=`: block-ack notifications, single-frame and aggregate completions.
  `queued=` on the first TXAGG line must return to 0 when the upload ends (otherwise slots leak).

Test: upload a large file (compare with `AGGTX = 0`). If the upload stalls, `state=` and `queued=` tell where.

## 6. Interrupts

`IRQS=` grows while the adapter is busy; `SPUR=` counts interrupts on a shared line that were not ours. `IRQS=0` with
everything working means the driver runs polled (ARCHITECTURE.md section 8, question 1).

## 7. Hardware results

**Run 1** (8260, subsystem 8086:0010, rev 3A, IRQ 12, BAR0 EC000000; build 3a8d465): the driver loaded; the status
text before the firmware was as expected. After the copy: `STATE=0025 FAILED`, `LASTERR=POWER_TABLE failed`.
Everything before that worked: `FWVER=36.c8e8e144.0`, ALIVE twice (`ALIVE=11`), `HWMAC=40:A3:CC:4F:31:02`,
`NVM ver=0E56 chans=26 5G=1 11n=1 11ac=1 txant=3 rxant=3 LAR=1`, `PHYDB=0F`, 115 interrupts delivered (`IRQHOOKED=1`),
46 firmware packets received. Then `FWERR=1` (the firmware crashed), `CMDTO=1`, `REPLYERR=1`, last packet `0002`
(REPLY_ERROR). Cause suspected: the temperature-thresholds command was sent with 44 bytes instead of 20 (fixed;
a REPLY_ERROR answer is now treated as a failed command).

**Run 2** (build 7d8d850): `STATE=0064 READY`, no firmware errors. `CMDS=` shows the whole sequence accepted
(ADD_STA, PHY_CONTEXT, thresholds `0404`, POWER_TABLE `0077`, MCC `00C8`, SCAN_CFG `010C`, four `001D` queue
configurations, `00D2`, SCAN_REQ `010D`). The scan found 16 access points (RSSI -41 to -78 dBm): 2.4 GHz channels
1, 4, 6, 11 and 5 GHz channels 36, 56, 136, 149, hidden SSIDs included; 19 frames received, none with a CRC error.
`LAT irq2hook max=004E` (78 ms from interrupt to the task-time handler at worst). `JFAIL=08` is a join attempted
by the Wireless LAN Monitor while the adapter was not ready (before the fix). The Monitor's `GET` requests now get
answers and the MAC is set (`MAC=40:A3:CC:4F:31:02`).

**Run 3** (build a506edf plus the CRLF fix): joined `smedleywan` on 2.4 GHz channel 11 (AID 5, WPA2-PSK, HT, `PTK
AUTHORIZED`), 41,716 frames received and 10,121 sent in one session, no decryption failures, no CRC errors, no
firmware errors; the last transmit was MCS 7, short GI, no retries (-39 dBm). `MGMTRX=` shows one association
response, one authentication and two action frames (the ADDBA requests we refuse). Download speed about 3.3 MB/s.
Three observations: 408 sends were refused because all 16 transmit slots were busy (now 32); 1,869 firmware
statistics notifications were counted as unhandled (now ignored); 96 received frames were dropped as "not
LLC/SNAP" (`drop[6]`), not yet understood and not important at this rate.

**Run 4** (build 4d8657e, HT40 but not yet receive aggregation): joined `smedleywan` on 5 GHz channel 149 (`HT40
NSS=2 SCO=1`), last transmit `rate=4000E90F` = MCS 15, 40 MHz, short GI, two antennas (300 Mbit/s), no retries; no
firmware, CRC or decryption errors; `txbusy=0`; `UNHANDLED=0`. Download about 4.7 MB/s (was 3.3 MB/s on 2.4 GHz channel
11, 20 MHz, one stream). 75 received frames were dropped as "not LLC/SNAP"; these are probably IEEE 802.3 frames with a
plain LLC header (NetBEUI, NetBIOS over LLC, bridge BPDUs), which the driver now converts instead (`8023 rx= tx=`
in the `DATA` line counts them).

**Run 5** (build 085a99b: receive aggregation): on 2.4 GHz channel 11, HT20 with two streams (`rate=0000E10F`, MCS 15,
144 Mbit/s), download above 6.5 MB/s (3.3 MB/s on the same channel with one stream and no aggregation).
`BA sessions=2 refused=0`, `ASYNC ok=2 fail=0`, `direct=50096 reordered=1055 old=472 dup=0 timeouts=0 maxheld=17`: the
AP's two block-ack sessions were accepted, 2% of the frames needed reordering, the 0.9% `old` are retransmissions of
frames already delivered, no hole ever timed out. No firmware, CRC or decryption errors. Two things seen: `UNHANDLED`
grew to 2949 with last code 0000 (it was 0 before aggregation: leftover bytes in reused receive buffers, now cleared
after use; the `UNH` line records what they are), and `drop[6]=32` frames not LLC/SNAP (that build did not yet carry
IEEE 802.3 frames: see run 4).

New status lines for a failure of this kind:

* `CMDS=n (oldest first, id/result/info): ...` the last 12 host commands: `id` (group in the high byte), result
  `0000` ok, `FFFB` refused by the firmware (info = its error type), `FFFC` no answer, `FFF9` the firmware crashed.
* `FWLOG ...` and `UMACLOG ...`: the firmware's own error table, read after a crash (`id=` is the error code,
  `data=` three error-specific words, `lastcmdid=`/`hcmd=` the command it was handling). Please send these.

Please send the full `copy \DEV\WRND32$ con` output and the COM1 log with any report.

**Run 6** (build c5117e4): downloads and `ls` on an SMB share stalled, small exchanges worked. Cause: the receive check
`len - hl + 14 > sizeof(g_eth)` (added with the 802.3 conversion) counted the 8-byte LLC/SNAP header as if it stayed, so
every full-size frame (1500-byte IP packet = 1522 > 1520) was dropped (`drop[4]` counts these). `g_eth` is now 1600 bytes.
`AMPDU = 0` and `MAXWIDTH = 20` did not help, which pointed away from aggregation.

**Run 7** (build b38af5b: both aggregations): 2.4 GHz channel 11, HT20 two streams (MCS 15), download about 6.6 MB/s.
`TXAGG state=ACTIVE`, one session (`started=1 cfgok=1`), 5631 A-MPDUs carrying 20121 frames (about 3.6 per aggregate),
`queued=0` afterwards, no command or configuration failures. `TXFAIL`/`hist fail` in this run counted every aggregate
response (its status field is not a frame result): not a real failure, fixed afterwards. `UNHANDLED` (notification with
code 0, queue 0x80, 4 bytes `01 00 00 00`) still grows with receive traffic; harmless so far.

**Throughput ceiling (runs 7-9):** download and upload both stop at about 6.6 MB/s on 2.4 GHz HT20 (144 Mbit/s raw), while a
wired OS/2 machine reaches about 15 MB/s. The `LAT` line now also shows the average interrupt-to-service latency and the
time spent in the service hook (`busy total=`, `worst-second=` ms per second; near 1000 means the CPU is the limit).
Compare `hooks=` with `irqs=` and with the received frame count: about one hook per frame means per-frame overhead.
Changes made for this: no hook re-arm for frames queued while the hook is already running, and one NDIS
IndicationComplete per batch of received frames instead of one per frame.

**Run 8** (build b38af5b, 5 GHz channel 149, HT40, two streams, `rate=4000E90F` = 300 Mbit/s): download with wget
10.5-11 MB/s, upload over SMB 10.7 MB/s (2.4 GHz HT20 gave 6.6 MB/s both ways; uploads were 3.3 MB/s without TX
aggregation). Both aggregation sessions up, no timeouts, no failures; `queued=` back to 0 when idle.

## 5e. 80 MHz (VHT)

On a 5 GHz AP that advertises VHT with an 80 MHz operating width (and when the NVM allows 80 MHz on its channel) the
link line reads `HT... VHT80 NSS=2`, the last transmit rate (`TXST rate=`) has bit 26 set (VHT, e.g. `0400....`) and
the width bits 1000h (80 MHz). `MAXWIDTH = 40` (or 20) in PROTOCOL.INI restores the earlier behaviour. If the join
fails or the link stalls with VHT80, send the status and say which AP; try `MAXWIDTH = 40` to compare.

**Run 9** (build 491ec33, 5 GHz channel 149, HT40): download about 10 MB/s. `service busy worst-second=00A6ms` (17 % of
one second): the CPU is not the limit; one hook per interrupt (`hooks=E045 irqs=E03E`), average latency under 1 ms.
The `DRIVER` line now says `phase1 vht80` for builds with 80 MHz support, and a `WIDTH` line shows what the AP offers
(`vhtcaps`, `vht80`, `centre`) and what the adapter allows (`nvm80`, `nvm40`).

**Run 10** (build 78d7b87, first VHT80 attempt): the firmware crashed (`FWLOG id=00002078 data=...,04004009`), after which
every join failed (`JFAIL=09`, all commands `FFF9`). `04004009` is a rate word: VHT, antenna A, MCS 9. The rate table
sent after the 80 MHz join contained a one-stream MCS 9 entry for the later retries, which run at 20 MHz, where VHT
MCS 9 does not exist for one or two streams. Fixed: those entries are capped at MCS 8.

**Run 11** (build 4c2e893, 5 GHz channel 149, VHT80, `rate=4400F019` = VHT, 80 MHz, two streams, MCS 9, short GI): joined and
stable, no firmware errors. Download 8.6 MB/s, upload 6.9 MB/s: slower than HT40 (10.5 and 10.7 MB/s) because every
frame started at MCS 9 and fell down the table on retries (`retries=02`), the firmware having no rate scaling for this
device. Hence the rate ladder below.

## 5f. Rate adaptation

The driver keeps a ladder of rates (two streams then one, fastest first) and sends the firmware a 16-entry table starting
at the current rung; every 200 ms the transmit results move the rung (`RATE` status line): `rung=` current/total,
`first=` the rate word at that rung, `up=`/`down=` moves, `lastok%=` share of attempts that succeeded. `RATEADAPT = 0` in
PROTOCOL.INI keeps the first rung. Expect the rung to settle a few steps down on a weak link; with VHT80 and a good
link, `first=` should show MCS 7-9 for two streams (rate word ends in 17, 18 or 19 with bit 4 set).

**Run 12** (build c002b36, VHT80 with rate adaptation): download about 10 MB/s (12 MB/s for short stretches), upload
9.6 MB/s. `RATE rung=01/10 first=4400F018` (two streams, MCS 8, 80 MHz), `lastok%` 61-78, up/down moves every few
seconds. 80 MHz is not faster than HT40 here (10.5-11 down, 10.7 up): the radio is no longer the limit at about
100 Mbit/s, so the ceiling is in the host path (stack, copies, per-frame work) or the AP/server. Failed probes of a
faster rate now back off (3 s, doubling up to 30 s).

## 5g. Power save

`POWERSAVE = 1` in PROTOCOL.INI sends the firmware the power-save settings (device and MAC power commands: power
management enabled, 100 ms awake time after any frame in either direction, no U-APSD). The status line `POWER save=`
shows the setting. Expect: first ping after a pause a few ms slower (the beacon interval); bulk transfers unchanged.
If throughput drops or the link stalls with `POWERSAVE = 1`, send the status and turn it off (the default).

**Run 13** (build 8ab895a, VHT80, rate adaptation with probe back-off; the status had no `POWER` line, so the power-save
build was not the one running): download about 10 MB/s (11-12 at times), upload 9.8 MB/s. Probing is calmer on the download
(`up=1 down=2`), still active during the long upload (`up=7 down=8`). The `DRIVER` line says `phase1 vht80 ps` for builds with power save.

**Run 14** (build 88ba0bc, `POWERSAVE = 1`, VHT80): download 10.1 MB/s (up to 12 at times), upload 9.6 MB/s: the same as
with power save off. `POWER save=1`, no firmware errors, aggregation and rate adaptation as before (upload settled at
`rung=03/10 first=...F016`, two streams MCS 6).

## 6. Intel Wireless-AC 9560 (9000 family)

`8086:A370`, subsystem `4030`. Copy `bin\firmware\iwlwifi-9000-pu-b0-jf-b0-46.ucode` instead of the 8260 file (same `copy /b ...
\DEV\WRND32$` line; same driver and `IWLWIFI.NIF`). The firmware is loaded like the 8000 family's (service channel, secured CPU1 /
CPU2 sections); receive uses two rings (multi-queue receive, `MQRX` status line).

**First test (build e3c2af8, context-info boot):** the card was found (`ID=8086:A370 SUB=8086:4030`, IRQ 13, `BAR0=91234000`), the
firmware file arrived (`LEN=00172FD0`), the INIT image was split into 9 sections (548,520 bytes copied into memory), 64 receive
buffers were posted, and then nothing: `RXPKT=0`, `ALIVE=00`, `CSR_INT=0`, `the INIT firmware did not start`. The cause was my
reading of Linux: the context-info boot (`ctxt-info.c`) belongs to the 22000 family; the 9000 family loads its firmware through the
service channel like the 8000 (`iwl_pcie_load_given_ucode_8000`). The boot was replaced by the 8000-style load; only the
multi-queue receive stays.

What to send back: the status text; milestones `READY`, `no ALIVE from the firmware`, `the NVM could not be read`, later steps as on the 8260.

## 7. Intel Wireless 7265 / 3165 (7000 family), first build

For `8086:095A` / `095B` (7265) and `3165` / `3166` (3165). Copy the firmware for your card's step: `iwlwifi-7265D-29.ucode` for
the D step (most 7265 and all 3165 cards; Linux prints `loaded firmware version 29...` for them) or `iwlwifi-7265-17.ucode` for
an older B/C step, using the usual `copy /b ... \DEV\WRND32$` line. What is new for this family: the firmware sections are
pushed through the service channel without the 8000's secure-boot handshake (the CPU is released with `CSR_RESET = 0`), the NVM
is read in the old layout (MAC in the HW section, SKU and channels in the SW section) and scanning uses the LMAC scan
(`SCAN_OFFLOAD_REQUEST`), because these firmware files have no UMAC scan.
Send the status text as for the 8260. Milestones in order: `READY`; `no ALIVE from the firmware`; `the NVM could not be read`
(the `NVM` line shows what was found); a scan that finds nothing (`SCAN n= done=`); join and data as on the 8260.

**9560, second test (build b1b38ee):** `SVC=0000`, nothing loaded, same failure. Cause: in `iwl_load_ucode` the 9000 family fell into the
"family not ported" branch (a condition I wrote as `family != 8000`). Fixed; the failure message of a firmware that does not start
now carries a code (2 = family not driven, 3 = a section did not load, 4 = no ALIVE).

**9560, third test (build 7e7fc42):** the load ran this time (`IRQS=0014`, one interrupt per firmware chunk, `SVC=003D`) and the firmware then
raised a firmware error before ALIVE (`FWERR=0001`, `ERRTBL=0`; code 4). Two start-up steps of Linux for this family were missing and
are now in: clearing the "persistence" bit (HPM_DEBUG bit 12, left set by firmware that an earlier driver started: the card had been
used under Linux without a power cycle) and `UREG_CHICK` = MSI enable (the multi-queue receive hardware must be told it is not
in MSI-X mode). The status has a `PERSIST hpm= wprot=` line (value of HPM_DEBUG and of the write-protect word at start-up) and, after a
failed start, `SBOOT cpu1= umag1= umag2=` (secure-boot status words). If it still fails, those three values are the next clue;
powering the machine off completely (not a reboot) before the test also removes the persistence question.

**9560, fourth test (build 891b1a4, after a full power-off):** `PERSIST hpm=0 wprot=0` (so the persistence bit was not the problem), no firmware
error this time, 21 interrupts (about 20 firmware chunks plus one), `ALIVE=00`, `SBOOT cpu1=00000003`, `RXPKT=0`: the firmware loads and then
never announces itself. New diagnostics: `INTCAUSES` (which interrupt causes were seen: ALIVE, receive, firmware-load), `SBOOT cpu2=`
(the 9000 family's secure-boot registers are the CPU1/CPU2 pair at 0xA01E30/34; the `umag` ones are 22000-family), and an `RFH` line after
a failed start (receive-DMA configuration read back, whether the device took any receive buffers: `frb_r`, `urb_w`, `stts`, `used0`).

**9560, fifth test (build 9ae5ece):** `INTCAUSES seen=08000001 alive=0001 rx=0000 fhtx=0014`: the firmware **did start** (the ALIVE interrupt came after the
20 chunk interrupts) but its ALIVE message never arrived through the receive rings. The receive hardware reads back as programmed
(`RFH dmacfg=87940000 gen=00000013 active=00010001`), the device fetched 32 free buffers (`frb_r=0020`), and wrote nothing
(`urb_w=0`, `stts=0`, `used0=0`). `SBOOT cpu1=00000003 cpu2=000300E2`. Next diagnostics: `RXBUF0/1` (the first bytes of two receive buffers, zeroed at
start: any DMA write by the device shows), `RFHREGS` (the ring addresses read back against what was meant), `CHICK DRV_GP1 DRV_GP2 MBOX FHINT`.

**9560, sixth test (build 6a19662):** `RXBUF0/1` all zero, `RFHREGS` equal to what was written, `CHICK=01000000` (MSI-mode write took effect): the receive hardware is
configured and reads the free ring but the firmware never writes anything into it. Candidates left: Linux calls `iwl_pcie_prepare_card_hw`
again at the start of `start_fw` (this re-sets the OS_ALIVE mailbox bit that the reset in `start_hw` cleared), which the 8260 path
does not do; the next build does it for the 9000 family, waits 3 s for the ALIVE, and prints the RFH status/descriptor registers (`RFHST`).

**9560, seventh test (build d31ac88):** with the OS_ALIVE mailbox bit now set (`MBOX=00000020`) the firmware is still silent. The RFH shows it holds
our first two buffers (`rbd0=00B50001 rbd1=00B51002`, write pointer `orb=00B50000`) and has written nothing. Found in the Linux table:
every `A370` entry is a `*_cfg_soc` configuration (`integrated = true`), for which `iwl_pcie_rx_mq_hw_init` sets the receive DMA chunk size to
64 bytes (`RFH_GEN_CFG` bit 4 clear), not 128. The driver used 128 (`gen=00000013`); an SoC-attached device may not accept 128-byte write
bursts. The device table now carries an `integrated` flag; the next build writes `RFH_GEN_CFG = 3` for these parts.

**9560, eighth test (build 6ca5567): `STATE=0064 READY`.** The 64-byte receive DMA chunk for integrated parts was the missing piece. The card booted both images,
the driver read the NVM (`MAC=F4:D1:08:C6:99:59`, NVM version 1135, 26 channels, 5 GHz, 11n, 11ac), the runtime image started and 13 scans ran
(`SCAN n=000D done=1`). No networks were found (`NETS=0000`) because the receive packet format is different in multi-queue mode: `MPDU=00C0 CRC=00BD`
means the legacy parser misread the status of 189 of 192 frames. Next build parses the multi-queue descriptor (`iwl_rx_mpdu_mq`: 48-byte
descriptor before the frame, status word at offset 12, padding after the header, energy and channel in the descriptor); receive block-ack
sessions are refused on this family for now (the firmware reorders in multi-queue mode).

**9560, ninth test (build 6febe1a): joined.** `LINK=JOINED 88 ... RSN PTK AUTHORIZED HT40 NSS=2` on 5 GHz channel 136 (`NETS=000A`, ten networks
listed); `wpa_supplicant` connected, but `dhclient` needed a long time to get an address. In multi-queue mode the hardware can remove the
MIC (the 8 bytes after the data of a CCMP frame) itself: Linux sets `RX_FLAG_MIC_STRIPPED` when the packet's `len_n_flags` has `FH_RSCSR_RADA_EN`
(bit 26). The station layer always cut 8 bytes as the MIC, so every protected frame lost its last 8 bytes of data (a DHCP offer or an ARP reply
with a truncated payload is dropped by the stack: long waits). Now `RXF_MIC_STRIPPED` carries that flag and the cut is skipped when the hardware
already did it. The 8260 path is unchanged.

**9560, tenth test (build c88e0a8): DHCP is quick now.** 2.4 GHz channel 1, HT20, two streams (`rate=0000E10F`), download only 2.3 MB/s: receive block-ack sessions
were refused on this family (`refused=0002`), so the AP sent single MPDUs (the 8260 gave 3.3 MB/s in the same situation). Two changes: the host reorder
buffer and the ADD_STA block-ack session are enabled for the 9000 family too (the firmware's BAID hints are not used yet; frames are reordered by their
sequence numbers as on the 8260), and `CSR_INT` reads of `0xA5A5A5Ax` (the MAC asleep) are ignored in the service loop (they were counted as a hardware
error: `HWERR=0001`, `INTCAUSES seen=BDA5A5A3`).

**9560, eleventh test (two statuses, 2.4 GHz and 5 GHz): about 2.3 MB/s and 1.8 MB/s.** Both still show `BA ... sessions=0000 refused=0002` and
`ASYNC ok<=1`: no block-ack ADD_STA was ever sent, which is the behaviour of the previous build (it refused receive aggregation on this family);
the newer build (281d3c2) lets the ADDBA through. The `DRIVER=` line now ends in `r2` for builds with that change, and the BA line shows why
requests are refused (`refusedwhy(nobuf,hw)=`). At 5 GHz the transmit aggregation also `giveup=0001` once (the normal queue never emptied within 2 s) and the
station layer kept believing it was active; it now asks again after 3 s (`hw_txagg_active`).

**9560, twelfth test (build 8f632df, `r2`): receive aggregation works on the 9000 family.** `BA sessions=0002 refused=0000`, 2.4 GHz HT20 two streams about 5.8 MB/s (8260:
6.6), 5 GHz HT40 (channel 136) just over 7 MB/s. On channel 136 the link stayed at HT40 although the AP offers 80 MHz (`vht80=1 centre=8A`): the check that
the primary channel's position in the 80 MHz block agrees with the 40 MHz secondary offset had the pairs the wrong way round for the middle channels
(channel 136 is the second channel of the pair 132/136: secondary below, sco 3). Fixed (`r3`); channel 149 (first of its pair) had worked.

**9560, thirteenth test (build 34c33ca, `r3`): 80 MHz works.** `LINK=JOINED 88 ... VHT80 NSS=2` on 5 GHz channel 136 (`rate=4400F019`: VHT, 80 MHz, two streams, MCS 9, short GI):
download **15.4 MB/s**, upload over SMB **14.4 MB/s** (about the wired OS/2 machine's 15 MB/s, and well above the 8260's 10.5 MB/s at HT40).
Receive aggregation `sessions=0002`, transmit aggregation ACTIVE, no firmware errors, `HWERR=0000`.

## 8. Intel Wi-Fi 6 AX200 (22000 family), stage 1: boot to ALIVE

`8086:2723` (Killer AX1650w subsystem `1a56:1653` and the others). Copy `bin\firmware\iwlwifi-cc-a0-77.ucode` (uncompressed) instead of the other
firmware files, the usual `copy /b ... \DEV\WRND32$` line. What is written: the gen2 start-up (as Linux `iwl_trans_pcie_gen2_start_fw`): persistence bit,
MSI mode, the context information (14 LMAC, 15 UMAC and 19 paging sections of this file, about 1.35 MB copied into memory), the command-queue ring
(32 TFH descriptors) and the receive rings described to the firmware, the free buffers announced when the ALIVE interrupt arrives.
**Nothing after ALIVE is written**, so a successful stage 1 ends in a status that says `LASTERR=AX200 stage 1 done: the firmware sent ALIVE ...`.
What to send back: the status text, in particular `STATE=`, `LASTERR=`, `CTXINFO lmac=0E umac=0F paging=13 ... fail=0000`, `ALIVENTF len= first16=`
(length 68 or 116 and the first bytes of the notification: `FECA` first means status 0xCAFE = OK), `INTCAUSES`, `MQRX`, `PERSIST`, `CSR_INT`, `ERRTBL`, `SCHED`.
Failure codes in the message: 3 a section did not load, 4 no ALIVE, 5 the context information could not be built (`CTXINFO fail=` says which section).

**AX200, first test (build 8e7260b):** most of it worked at once. `CTXINFO lmac=0E umac=0F paging=13 dram=00149AC4 fail=0000` (all 48 sections copied), the firmware booted
(`INTCAUSES alive=1 rx=2`, `FWVER=77.3cda2a2c.0`) and the gen2 receive path works: the device wrote three entries into the used ring (`urb_w=0003`, `RXPKT=3`, `used0=00000001`).
It was reported as "no ALIVE" because the ALIVE notification of firmware 77 is longer than the 68 / 116 bytes known (it carries more data after the
UMAC part): the length check rejected it (`ALIVE=10`, `ALIVENTF len=0000`). The ALIVE parser now takes any length of 68 or more (the status word and the first
LMAC / UMAC pointers are at the same offsets) and records the length. An unhandled notification `0xF7` (12 bytes) arrived with it.
Stage 2 is in the same build (`r3` marker unchanged): the gen2 command queue (TFH descriptor: 256 bytes, header buffer 20 bytes + rest, wide command header
for every command, write pointer register with the queue id in bits 16+), then `INIT_EXTENDED_CFG_CMD` (SYSTEM group 2, command 3, flags = NVM), `NVM_ACCESS_COMPLETE`
(group 0x0C, command 0) and the wait for `INIT_COMPLETE_NOTIF`. Success reads `LASTERR=AX200 stage 2 done: ALIVE, two commands through the gen2 command queue and INIT_COMPLETE ...`.

**AX200, second test (build ecd35f3): stage 2 done.** `STATE=0033 ... LASTERR=AX200 stage 2 done`: ALIVE (`ALIVENTF len=0090 first16=FECA00004D0000002C2ADA3C...`: status 0xCAFE, firmware 77.0x3CDA2A2C, 144 bytes),
`ERRTBL=004DFF20 SCHED=00620000`, both commands answered (`CMDS=0002: 0203/0000 0C00/0000`) and `INIT_COMPLETE_NOTIF` received. The gen2 command queue works. Next: `NVM_GET_INFO` (MAC address, channels),
then the runtime phase of the unified firmware and the data queues.

**AX200, third build (stage 3, after ecd35f3): `NVM_GET_INFO`.** Between `INIT_EXTENDED_CFG_CMD` and `NVM_ACCESS_COMPLETE` the driver now asks the firmware for the NVM contents
(`REGULATORY_AND_NVM_GROUP` 0x0C command 2; answer: version, SKU flags, TX / RX chains, LAR, 32-bit channel flags) and takes the MAC address from the strap registers at CSR 0x08 / 0x0C.
Success: `LASTERR=AX200 stage 3 done ...` with `MAC=` filled in and the `NVM ver= chans= 5G= 11n= 11ac= txant= rxant= LAR=` line. Still to write for this family: restart into the runtime phase
(the unified firmware is started a second time without reading the NVM), the gen2 queue creation command, the gen2 transmit command and status, then the commands the 9560 path already sends (PHY, MAC, station, scan) in their newer versions.

**AX200, fourth build (stages 3 and 4, firmware 50): to a driver that scans.** The command versions the firmware accepts are listed in its `CMD_VERSIONS` table; firmware 77 (the
file used in the first tests) asks for newer versions than the Linux 5.4 sources this port is based on (scan v15, PHY context v4, queue command v3 ...), firmware 50 is the newest that
Linux 5.4 loads, so the AX200 now uses `iwlwifi-cc-a0-50.ucode` (copy that file, uncompressed, instead of the 77). New in this build, after the INIT phase and `NVM_GET_INFO`
(MAC address from the CSR strap, 26 channels...): `TX_ANT_CONFIGURATION`, the BT command, the auxiliary station and its queue (`ADD_STA`, then `SCD_QUEUE_CFG` in the data-path group
with a ring of 16 TFH descriptors and a byte-count table; the answer gives the queue number: `TXQ22 last= wptr=` in the status), PHY context, power, regulatory (MCC), scan
configuration, then `STATE=0064 READY`: scanning works, **joining does not yet** (no data queues, no transmit command, no rate-scaling offload command). A scan is `echo scan > \DEV\WRND32$`
or the Wireless LAN Monitor; networks appear in the `NET=` lines.
The code segment is at 57 KB of the 64 KB a small-model driver can have; the data path of this family will need the medium memory model (several code segments) or a trimmed status output.

**AX200, fifth test (build ef91661, firmware 50): the NVM phase works, `TX_ANT_CONFIGURATION` crashes the firmware.** `NVM` read fine (`chans=32 5G=1 11n=1 11ac=1 txant=3 rxant=3 LAR=1`),
firmware 50 boots like 77 (`ALIVENTF len=0074`), the first three commands answered, the fourth (`0x98`) timed out with a firmware assertion (`FWLOG id=00000071`, `UMACLOG cmd=00030098`).
Linux does not send it in the first start: it stops the device after the NVM read and starts the unified firmware a second time (`iwl_mvm_start_get_nvm` then `iwl_mvm_up`), and the
runtime commands go to that second instance; I had skipped the restart. The MAC address (`HWMAC=...8B`) was read from the wrong CSR (0x08 is `CSR_INT`); the straps are at 0x388 / 0x38C
(OTP 0x380 / 0x384). Both fixed in the next build.

**AX200, later tests (builds 1939247 to 20f75bb): scanning works (24 networks listed).** The crashes were all command-format problems, found by reading OpenBSD `iwx`:
1. Firmware API >= 50 rejects group-0 commands (`BAD_COMMAND`, UMAC error id 0x38): they must be sent as `LONG_GROUP` (group 1) in the wide header.
2. The auxiliary station queue (`SCD_QUEUE_CFG`) crashed the firmware and is not needed: `iwx` scans without an auxiliary station, so it is skipped.
3. `SCAN_CFG_CMD` must be the 12-byte reduced form when API bit 56 is set (the old 36+ byte form is accepted, then the firmware asserts at the first scan).
4. Scan request v9: `adwell_default_hb_n_aps` at byte 18; second-LMAC dwell values.
5. `REPLY_RX_MPDU` must use the multi-queue descriptor parser for every family >= 9000 (the AX200 used the old parser: 96% "CRC failures").
The start-up scan-variant harness (`SCANTRY`) is still in the build; it can be removed. Next: the data path (docs/NEXT.md).

**AX200 data path (first build, untested):** one data queue created by `SCD_QUEUE_CFG` after `ADD_STA` (station id 0, TID 15, 32 TFH descriptors, queue number from the firmware's answer, doorbell `qid<<16 | wptr`),
TX_CMD v7 (gen2 layout, hardware adds the CCMP header, `ENCRYPT_DIS` for unprotected frames, rate in every command from the host's rate ladder because there is no LQ_CMD),
TX response status at byte 40, `ADD_STA` without a queue mask, `BINDING_CONTEXT_CMD` always 28 bytes. Aggregation, TLC offload and power save are not wired for this family yet.

**AX200, ring size lesson:** a 128-entry data ring made the firmware assert at the first wrap (entry 127 -> 0): the `TXLOG` of five consecutive crashes ended `7E 7F 00 01`.
The 32-entry ring wraps every 32 frames without trouble, so it stays. (`TXLOG`, `RXLOG`, `LASTBA`, `LASTTXR` and `SCANTRY` exist for such investigations.)
PROTOCOL.INI options for the AX200: `AX200TLC` (firmware rate scaling, default 1), `AX200QOS` (QoS data frames, default 1), `MQBUFS` (receive buffers 64 | 128 | 256, default 64).

**AX200, first complete transfer (build 20e5e0c): a 285 MB download over HTTP finished at 3.16 MB/s, `FWERR=0000` afterwards** (link: 2.4 GHz channel 11, HT20, 2 streams, WPA2-PSK, DHCP, ping, samba all fine).
Summary of what the AX200 needed beyond the 8000/9000 code (all found by reading OpenBSD `iwx` and Linux 5.4/5.10):
group-0 commands as LONG_GROUP; reduced SCAN_CFG; scan request v9; multi-queue RX descriptors; SCD_QUEUE_CFG as legacy command 0x1D for TID 0 (TID 15 maps to a small FIFO);
gen2 TX_CMD v7 with hardware CCMP; TLC_MNG_CONFIG v2 (24 bytes); SOC_CONFIGURATION_CMD (discrete); TX slots released by the TX response's ring index; a 32-entry data ring (128 crashes at the first wrap);
the link is ended by restarting the firmware (the removal commands crash it). Still missing: RX block-ack sessions (declined), TX aggregation, power save, PMF.

AX200 next test: `AX200BA = 1` (RX block-ack sessions) on a 5 GHz VHT80 link; compare with the 3.16 MB/s of the 2.4 GHz HT20 run.

**AX200, 5 GHz VHT80 (ch 149), build 3109864:** without `AX200BA` 4.6 MB/s, the firmware died at 44% (UMAC 0x5D); with `AX200BA = 1` 6.55 MB/s (RX BA sessions=3, direct 6830, reordered 1424, refused 0), died at 14%.
The late 0x5D crash gets earlier the higher the throughput: suspect the RX FIFO watchdog (64 receive buffers, service stalls up to 80 ms); the default is now 256 buffers (`MQBUFS`).

**AX200 on a DFS channel (136, VHT80, centre 138): the firmware dies within seconds** (LMAC 0xEDC after 5 ping replies with `MQBUFS=64`, after 27/60 acknowledged frames in two download attempts, with and without `AX200BA`).
Channels 11 and 149 (not DFS) ran for hundreds of MB. Not understood; Linux joins DFS channels. Suspect something regulatory (MCC / channel flags) or the PHY context for radar channels. Avoid channels 100-144 with the AX200 for now.

**AX200, channel 149 VHT80, 256 buffers:** with `AX200BA = 1`: 10/10 pings, a download completed at 9.52 MB/s; the next one stopped at 97% (6.2 MB/s, UMAC 0x5D); without block-ack the download crashes within seconds (0x5D, TXOK ~36).
Block-ack on is now the default. `MQBUFS` goes up to 480 (the 512-entry ring minus a margin): the firmware's RX FIFO watchdog fires when the host is slow to return buffers (interrupt latency of 80 ms is normal on OS/2).

**AX200, startup crash roulette (builds ec94a09 to 487877c):** the firmware dies about 1.2 s after a join completes in roughly half of the joins (`crash_after_join_ms=4AB`, UMAC 0x5D or LMAC 0xEDC), just as the group key is installed and DHCP / the first broadcast traffic starts.
The driver restarts the firmware and the supplicant reconnects (42 restarts in one session); a connection that gets past the first seconds ran a 285 MB wget at 7.44 MB/s and earlier ones at 9.5 MB/s.
Suspects not yet excluded: the group key (ADD_STA_KEY for the GTK; diagnostic `AX200GTK = 0`), the first broadcast / multicast receive. Excluded: data ring size, rate scaling (TLC), aggregation, streams, width, receive buffer count.

**AX200, group key slot (build 2bfc4f7): the group key in slot 2 (`AX200GTK = 2`) instead of slot 1 removed the startup crash** (firmware dead ~1.2 s after every second join with slot 1; with slot 2 two downloads completed at 7 and 8.14 MB/s, `restarts` 6 instead of 42).
Slot 2 is now the default (`AX200GTK = 1` restores slot 1; 0 skips the group key; 3 = slot 2 without the key-map bit). Remaining: a crash minutes into heavy traffic (145 s after the join, during an upload; UMAC 0x5D).

**AX200, status at the end of the first long session (build 6267c7a, group key slot 2):** the 1-second startup crash is gone, but the firmware still dies at random within seconds to minutes of bulk traffic in a large share of the joins
(`crash_after_join_ms` 0FE5 = 4 s, B543 = 46 s, 2382B = 145 s; LMAC 0xEDC or UMAC 0x5D); both of the last two crashes came right after a 350-byte data frame (an HTTP request) went out, and several earlier ones right after a burst of full-size received frames.
Recovery works (the driver restarts the firmware and the supplicant reconnects), downloads that survive run at 7 - 9.5 MB/s. Not tried: firmware 77 / 59 (needs newer command versions: PHY context v3, scan v14, ADD_STA v12, MAC context v5, TLC v3 at least).

**AX200, firmware 77 port (build after f27925b): untested.** The two newest status files (fw 50) show the same LMAC crash both times (id 0xEDC, pc 004F2334, last command TX_CMD), so it is deterministic in firmware 50; the driver now speaks firmware 77, the file Linux 6.x and OpenBSD `iwx` use on the AX200.
The driver reads the firmware's `CMD_VERSIONS` table (status line `CMDVER phy,scancfg,scan,tx,scd,tlc,rlc,sec,prot,txnotif`, expect `04 05 0F 09 03 04 02 01 01 07` for firmware 77 and zeros for 50) and picks the layout per command, so firmware 50 keeps working:
PHY_CONTEXT v3/v4 (32 bytes) + RLC_CONFIG v2 (rx chains moved there); SCAN_CFG v5 (no broadcast station); SCAN_REQ_UMAC v14/15 (1940 bytes, 67 channel slots); SCD_QUEUE_CONFIG v3 (DATA_PATH 0x17, queue on TID 15 as iwx does);
SESSION_PROTECTION (MAC_CONF_GROUP 5, not removed: it ends by itself) instead of TIME_EVENT; TLC_MNG_CONFIG v4 (28 bytes); SEC_KEY_CMD (DATA_PATH 0x18) instead of ADD_STA_KEY (no key slots); rate_n_flags version 2 for the management rate (TX_CMD notification version 7).
First fw 77 test: `DQA_ENABLE` (sent as iwx does) crashed the firmware (UMAC 0x2FF, cmd 0x0500); Linux does not send it on the 22000 family, removed. Not yet done for firmware 77: RX block-ack sessions (BAID commands; `AX200BA` is forced off), TX power / LARI, statistics clear, LTR. To test: `copy /b iwlwifi-cc-a0-77.ucode \DEV\WRND32$` (file in `bin/firmware/`), then send the status text (check `CMDVER`, `STATE`, `FWERR`, `LASTERR`, `SCAN`).

**AX200 firmware 77, second test (build 744cb9e): the firmware boots, 14 scans work (networks listed), PHY context v3 + RLC, MAC context, binding, ADD_STA and the SCD queue v3 are all accepted;** the join dies at the next command, SESSION_PROTECTION_CMD (UMAC assert 0x11A, command 0x0305, same layout as iwx). It is now skipped on firmware 77 (the driver never scans in the background). Next: join, TLC v4, SEC_KEY, data.

**AX200 firmware 77, third test (build 82b3d87): no firmware error any more, but the join times out:** 16 authentication frames were queued on the new queue 1 (TID 15) and no TX response and no AP frame came back (RXLOG has no 0x1C at all). Suspect: ADD_STA with `tid_disable_tx = 0xFFFF` (a firmware-50 habit) disables TID 15; iwx leaves it 0. Changed for firmware 77.

**AX200 firmware 77, fourth test (build 2044f15, TIDs enabled): same: 3 authentication frames per attempt are queued, no TX response, no AP frame.** Firmware 77 has the SESSION_PROT_CMD capability, and then the firmware gives an unassociated MAC no air time without a protection session; the earlier assert may have come from the disabled TIDs. Session protection is sent again.

**AX200 firmware 77, fifth test (build aeb5d58): session protection asserts again (UMAC 0x11A, cmd 0x0305) with all TIDs enabled.** The MAC context sent before the association had beacon interval 0 and DTIM interval 0 (firmware 50 accepted that; iwx always fills them); they are now always filled in (beacon interval from the AP, DTIM period 1 if unknown).

**AX200 firmware 77, sixth test (build 401fa73): the firmware now asserts in MAC_CONTEXT_CMD (UMAC 0x12A, data 028F5C28 = 0xFFFFFFFF / 100, the beacon-interval reciprocal).** In the version 5 layout the two reciprocal fields are reserved (iwx: `reserved1`, `data_policy`); they are sent as 0 on firmware 77 now (bi and dtim_interval stay filled).

**AX200 firmware 77, seventh test (build 318ac02): it connects** (association, WPA2, DHCP, ping all work; SCD queue v3, MAC context without reciprocals, session protection, TLC v4, SEC_KEY all accepted). A download crawls at ~24 KB/s and the supplicant reconnects often.
From the status: the AP deauthenticates us with reason 6 (class-2 frame from a non-authenticated station: the AP lost our association while we kept sending), 26 firmware restarts in the session (earlier failed joins included), TLC update notifications (DATA_PATH 0xF7) arrive, all TX responses are OK (5612), 169 protected data frames were dropped as not decrypted, RX block-ack is refused (forced off on firmware 77). `crash_after_join_ms` stayed empty: the last link did not end in a firmware crash.
Diagnostics added: the full TLC notification (`UNH` line, 24 bytes: sta, flags, rate_n_flags v2, amsdu) and `ms_after_join` in the `LOST` line (time from the join to the AP's deauthentication).

**AX200 firmware 77, eighth test (build 180dc16): ping drops out and downloads crawl.** The data path is healthy by every counter we have: all 3712 TX responses OK, the last TX rate_n_flags 0xD313 = VHT, 80 MHz, 2 streams, MCS 3 (the firmware's rate scaling works), the AP's deauthentication always arrives *before* the driver's next join (`ms_after_join` negative), so the AP ends the link, not the firmware (`crash_after_join_ms` empty, no new firmware error).
The AP sent 105 deauthentications (reasons 6 and 7: class 2 / class 3 frame from a station that is not authenticated / associated) and 26 disassociations in about 30 associations; 309 protected data frames in one run were not flagged as decrypted by the hardware (`drop[3]`).
Added `DEAUTHLOG`: the last 8 deauthentication / disassociation frames with reason code and time, to see the AP's first reason in a cycle (4 = inactivity, 8 = leaving, 15/16 = key handshake, ...).

**AX200 firmware 77, ninth test (build 9f28aea, DEAUTHLOG):** the AP's frames come in bursts: a disassociation with reason 8 ("leaving the BSS"), then reason-6 deauthentications about 1 s apart (1308, 1024, 1000 ms) while the supplicant retries; the next join then stayed up for the 49 s until the status was taken. During a download the RXLOG shows almost only beacons and small frames, no full-size data frames: the AP is not sending, which looks like flow control or an AP that believes the station sleeps (power save), not like frame loss in the driver (drops are about 3-6 %, mostly broadcast frames).
iwx sends the same CAM power commands as the driver. Added `MGMTTX` (the last 8 management frames we send, with time) to put both sides on one clock.

**AX200 firmware 77, tenth test (build 19a0dfc, MGMTTX + DEAUTHLOG, channels 149 and 11):** channel 149: pings average 1 ms but the link drops repeatedly; channel 11: 78 % of the pings in the first minute failed.
Timeline from MGMTTX / DEAUTHLOG (ms): ch 11: our association at 27E38, our only frame afterwards is the ADDBA refusal at 28620, the AP's disassociation (reason 8) comes at 2B911 = 13.4 s after the association; ch 149: association 2EF92, AP disassociation (reason 8) 3359C = 18.7 s later, with nothing from us but the ADDBA refusal. After that the AP answers every frame we still send with reason 6 deauthentications (about 1 s apart, the supplicant's retries) until the next join.
So the AP starts every drop on its own, 13-19 s into the association. Added `RXFLAGS` (received data frames with the retry bit, longer than 1000 bytes, more-data, power-management): a high share of retries would mean the AP does not hear our acknowledgements.

**AX200 firmware 77, eleventh test (build 3b652c1, RXFLAGS):** received data frames: 878, of them 8 with the retry bit (1 %), 434 longer than 1000 bytes, 81 with more-data, none with power-management: the AP hears our acknowledgements and large frames arrive, so this is not an acknowledgement problem. In this run the AP's disassociation (reason 8) came 41 ms after our refusal of its ADDBA request (earlier runs: 13-19 s after the association).
The only long-lived fw 50 connections (9.5 MB/s) had receive block-ack on; with it refused (and the firmware 77 build forces that) the AP keeps asking and may be treating the refusal as misbehaviour. RX block-ack is no longer forced off for firmware 77 (the capability BAID_ML, which would need the new BAID command, is not set in this firmware, so the ADD_STA path is the right one); `AX200BA = 0` in PROTOCOL.INI turns it off again.

**AX200 firmware 77, twelfth test (build c1999ac, RX block-ack back on): the firmware asserts in ADD_STA with an immediate-BA tid (UMAC 0x3121, command 0x0118) and the pings fail; with `AX200BA = 0` the behaviour is as before.** Firmware 77 has the capability BAID_ML_SUPPORT (bit 63; I had looked at the wrong bit): receive block ack goes through RX_BAID_ALLOCATION_CONFIG_CMD (DATA_PATH_GROUP 0x16, version 2: action ADD 0 / REMOVE 2, sta mask, tid, ssn, window), as iwx does. The driver sends that now (status line `CMDVER ... baid` shows version 2 for firmware 77).

**AX200 firmware 77, thirteenth test (build 53beb47): block ack works** (`CMDVER ... baid=02`; BA sessions 5, direct 72, no firmware error), ping loss 6 %, but the download never started.
Timeline: association 2E9C4, AP disassociation (reason 8) at 34EAC (25.8 s later), then more deauthentications from the AP, and our own deauthentication only at 3CC15, 32 s after the AP dropped us. A bug in the station layer: a deauthentication / disassociation from the AP set `g_link_lost`, but the next beacon from the same AP (every 100 ms) cleared it again, so the loss was only noticed if the supplicant polled in between; meanwhile the driver kept sending to an AP that no longer knew it (hence the endless reason 6 deauthentications). The AP's frames now set a separate flag that beacons do not clear. (This does not explain why the AP drops us in the first place: 2 s, 13 s, 19 s, 26 s after the association in four runs.)

**AX200 firmware 77, fourteenth test (build cc8479f; the driver now reacts to the AP's deauthentication at once, 6 ms):** constant disconnects once a download starts, none with plain pings.
In three runs the AP's disassociation / deauthentication came 37-41 ms after our ADDBA response (action frame D0): D0 at 43CCB and disassociation (reason 8) at 43CF4; D0 at 4308C and deauthentication at 430B1; the same 41 ms in the run before the BAID change (response = decline). The other runs (13-26 s) had other timing, so this may be a coincidence of the first seconds. Test: `AX200BA = 2` makes the driver ignore ADDBA requests (no action frame at all); if the drops stop, the frame (or what the firmware does with it) is the culprit.

**AX200 firmware 77, fifteenth test (build d455785, `AX200BA = 2`: no ADDBA response at all):** the drops continue, so the ADDBA response is not the cause (no D0 frame in MGMTTX). The AP's disassociation (reason 8) came 2.1 s and 2.3 s after the two associations, and 1.9 / 1.8 / 1.9 s in the three earlier runs with a response: about two seconds after the association, the time of the first DHCP exchange and the first data frames. (Older runs with 13-26 s existed, with the long drops earlier unexplained.)
Added `DATALOG`: the last 24 Ethernet frames crossing the driver (direction, ethertype, IP protocol, length, UDP port or TCP flags, time) to see what we and the AP exchange in the two seconds before a drop; 61 / 67 (UDP ports 0043/0044 = DHCP).

**AX200 firmware 77, sixteenth test (build 42c95af, defaults = block ack on):** the links were longer this time: one association stayed up at least 16 s, the other 81 s (association 2126B, AP disassociation reason 8 at 34FC9, our reaction 19 ms later at 34FE8), so the drops are not a fixed 2 s timer (2 s ... 81 s over all runs). The DATALOG snapshots (taken calm, 6 s after a join) show a normal exchange: EAPOL 4-way + group key handshake, ARP, ICMP, many received UDP broadcasts (NetBIOS, mDNS), no DHCP in this session (static address?).
The ring held only the last ~6 s, so it could not show what preceded a drop. The driver now freezes a copy of the ring at the first deauthentication / disassociation from the AP (`DATALOG at the AP's last drop`), UDP ports now print with four digits.

**AX200 firmware 77, seventeenth test (build 246b52c): this time the AP did not drop us at all (`DEAUTHLOG` empty) but the firmware crashed 6.4 s after the join (`crash_after_join_ms=1926`) and the restart that followed died too (UMAC 0xA3 at NVM_ACCESS_COMPLETE, data DEADBEEF);** the driver kept showing a joined link on dead firmware (no ping, no download).
Two gaps: a crash on an idle link was only noticed when a later command failed (no proactive restart), and a failed restart was not retried (the startup crash is known from firmware 50 too). Now: `sta_poll` treats a firmware error as a lost link (and restarts the firmware even when no link is up), and `hw_ax200_reset` tries up to three times.

**AX200 firmware 77, eighteenth test (build 04914bf, crash recovery): connected very quickly, then died 339 ms after the join (`crash_after_join_ms=153`, UMAC 0x5D, data 00080000/80472FF2/40A02C10 as in every 0x5D crash so far, last UMAC command 0x050F = the TLC command sent at the end of the join).** The driver now reacts at once (our deauthentication 0.26 s after the join, firmware restarted by the second attempt, scans work afterwards: CMDS ends 0203 0C00 ... 010D 010D 010D); the link then stayed down because wpa_supplicant no longer tried (it puts a BSSID that failed several times on an ignore list for 1800 s; restart the supplicant or xwlan after such a run).
The 0x5D data is the same in all crashes (0x5D is the common failure of both firmware 50 and 77 runs, seconds to minutes after a join, with the key command, the TLC command or none as the last command). Added `EVLOG`: the last 32 events in time order (command sent, packet received, frame queued, with ms) frozen at the first firmware error, to see what happens in the last milliseconds.

**AX200 firmware 77, nineteenth test (build 17c6f31, EVLOG): joins fail again and again.** Each attempt is the same: association, the join commands up to MAC_PM (00A9), then our own deauthentication ~285 ms after the association and a firmware restart. The EVLOG (frozen at the first firmware error since the last start) ends with two *received* packets, 0203 and 0C00, at the same millisecond as the MAC_PM answer and with no command of that kind sent: they are the answers to the first two commands of a firmware start, i.e. stale data.
Cause (probable): `iwl22_rx_init`, used by every firmware restart, rebuilt the free ring but did not clear the receive buffers; buffers the crashed firmware had filled hold its old packets, which the next firmware's shorter packets do not overwrite, so the driver parsed them as new (and handled the stale answers as answers to commands in flight, which can confuse the command queue and fail the join). All receive buffers are now cleared at every start.

**AX200 firmware 77, twentieth test (build 3cea1bb, receive buffers cleared): the EVLOG no longer shows stale packets, and it shows the real sequence:** after our previous deauthentication the AP answers our first authentication with a disassociation (reason 8, 15 ms later; its old state); the driver set `g_link_lost` for it while the join was still running, the join completed (11D05), and the first request after it found the stale flag, so the driver deauthenticated itself in the same millisecond as the TLC command (11E0C) and restarted the firmware (the "firmware error" 80 ms later, SW_ERR at 11E5C, happens in that restart). "Connected and immediately disconnected" was a driver bug: the loss flags are now cleared when a join completes.
Consequence for the older data: the `crash_after_join_ms` values of a few hundred ms were our own restarts, and the constant UMAC 0x5D data (00080000 / 80472FF2 / 40A02C10 on every run) is probably the firmware's fingerprint of being stopped by the host, not a random crash.

**AX200 firmware 77, twenty-first test (build 50423fa, loss flags fixed): pings fine (1-2 drops in 20), a download makes the link cycle.** The frozen DATALOG shows what precedes the AP's first disassociation (at 217FA): a download in full flow, 18 received TCP frames of 1514 bytes within 5 ms (an A-MPDU burst; BA sessions 11, direct 735, reordered 35, old 3, max held 14) and a few 54-byte ACKs from us; the AP's disassociation arrives 2 ms after the last burst frame. Afterwards our stack keeps sending (about 27 TX responses in 8 ms in the EVLOG) and the AP answers each frame with reason 6 until the driver leaves 106 ms later.
Next experiment: the same download with `AX200BA = 0` (receive block ack refused) on this build; earlier BA-off runs were distorted by the loss-flag bugs fixed since.

**AX200 firmware 77, twenty-second test (build 50423fa, `AX200BA = 0`): the download still cycles (about 35 KB/s on average).** With block ack refused (sessions 0, refused 10) the frozen DATALOG again shows a full-speed burst (13+ frames of 1514 bytes within 2 ms) and the AP's first disassociation in the same millisecond as the last frame (29378). So receive block ack is not the cause.
Across all runs since the loss flags were fixed, the AP's first disassociation / deauthentication comes 1.8-2.3 s after our association (assoc 210E0 -> 217FA, 28BD3 -> 29378, 24C20 and 25A18 in the `AX200BA = 2` runs, 32074 -> 32842, 43597 -> 43CF4), regardless of the block-ack setting, 35-51 ms after our ADDBA response when we send one. 1.8 s is also when a download gets going; ping-only links lived 16-81 s.
Next: A/B with firmware 50 on this build (`copy /b iwlwifi-cc-a0-50.ucode \DEV\WRND32$`): if firmware 50 now cycles the same way the AP's behaviour changed since the old 9.5 MB/s runs; if it holds, the cause is in what firmware 77 does on the air.

**AX200, firmware 50 on the current build (user report, no status): the download cycles too (about 28 KB/s, many firmware restarts).** So the cycling is not specific to firmware 77. The association request is the same for both firmwares and the same one that ran 285 MB downloads on this AP with firmware 50 earlier. To tell "the AP / environment changed" from "a host-side change since then broke it": `bin/old-f27925b/IWLWIFI.OS2` is the build from before the firmware 77 work (commit f27925b); test it with firmware 50 at the same place and channel.

**AX200, other APs (builds 50423fa/5b227fe, firmware 77): channel 136 (an upstairs AP) and a phone hotspot behave like `smedleywan`.** Frozen DATALOGs again end in a burst of full-size frames with a train of 54-byte ACKs from us, followed by the AP's disassociation; the hotspot also sent reason 15 (4-way handshake timeout) three times and reason 7 (class 3 frame from a non-associated station). The old build (f27925b) with firmware 50 stayed up longer but had no crash detection (LMAC 0xEDC after 39 s) and downloads did not start.
So: not the AP, not the firmware version, not block ack. Signal level of `smedleywan` as seen by the driver is -64 to -75 dBm (NET lines: byte = 256 - dBm). Next: the same laptop under Linux at the same spot (signal, bitrate, a download) to separate radio/antenna conditions from the driver.

**Linux on the same laptop (user report): `smedleywan` on `a8:29:48:cb:e0:d1`, 5745 MHz, signal -57 dBm, beacon signal avg -47 dBm, rx 780-866 Mbit/s VHT-MCS 8/9 NSS 2, tx 650 Mbit/s MCS 7 NSS 2, tx retries 0, failed 0, MFP yes, connected 4888 s and 590 MB received without a drop.** The beacons in our status files come from a different node of the mesh (`a8:29:48:cd:29:c0`), with our signal reading at -65...-75 dBm, and our firmware's TLC settles at MCS 3 (0xD313) on the uplink.
So the radio and the position are fine. The status text now prints the BSSID and signal of the node we joined (`LINK ... BSSID= rssi(256-dBm)=`) and the BSSID of every scan entry (`NET ... bssid=`): if the driver sits on a weak node while `cb:e0:d1` is in the list at -47 dBm, a mesh controller's client steering (reason 8) and the low rates have the same explanation.

**AX200 firmware 77 (build 7062457, channel 149, the `smedleywan` node the driver joined is `a8:29:48:cb:e0:d1` at -46 dBm: the same one Linux uses, so node choice is not the problem).** The EVLOGs of several runs end the same way: a command answer (00A9 or 0516) followed at once by *answers* 0203 and 0C00 with no such commands sent; the UMAC 0xA3 crash has `cmd=00010C00` (NVM_ACCESS_COMPLETE, slot 1); the join keeps failing near the 32nd command of a boot (scans + join commands).
Cause (found by reading how Linux gen2 handles the write pointer): the device counts the write pointer modulo 256 and takes the ring slot from its low bits (Linux `iwl_txq_inc_wrap` wraps at `max_tfd_queue_size` = 256, `n_window` = 32 only picks the slot). The driver wrote the pointer wrapped at the ring size (32): after the 32nd command the pointer went 31 -> 0 and the device saw 225 new entries and ran the old slots again (INIT_EXTENDED_CFG 0203, NVM_ACCESS_COMPLETE 0C00 -> UMAC assert 0xA3; later slots would replay scans, MAC / station / key commands and old data frames). The same applies to the data queue (the 128-entry ring "crashed at its first wrap" in an earlier test).
The doorbell now carries a free-running pointer modulo 256 (`q->wp`) for the command queue and the data queue; the slot index stays masked. This may explain a large part of the crashes, the AP drops (replayed MAC / station commands) and the failed joins seen so far.

**AX200 firmware 77, build 51abf0a (write pointer modulo 256): it works.** Channel 149, joined `a8:29:48:cb:e0:d1` (-65 dBm by the driver's reading), 90 s of ping without loss, a 300 MB download at 9.5 MB/s without a single reconnect; at the status (about 3 minutes after the join): no AP deauthentication (`DEAUTHLOG` empty), no firmware error (`FWERR=0`, `LASTERR` empty, no `0203` / `0C00` strays in the EVLOG), `restarts=0`, 40,973 data frames sent without a failure, block-ack sessions 2 (direct 17010, reordered 7256, held at most 27).
So the write pointer wrapped at the ring size was the cause of the "random" firmware crashes (UMAC 0x5D / 0xA3, LMAC 0xEDC), the AP's disassociations (replayed MAC / station / key commands and old frames) and the cycling downloads, on firmware 50 as well as 77. Left to look at: a high share of received frames carries the retry bit (the AP resends; interrupt latency reached 248 ms under load), TX power / uplink rate (the firmware's rate scaling), a proper upload test, firmware 50 on this build, and removing diagnostics to make room (about 750 bytes of code are left).

**AX200 firmware 77, build 51abf0a: upload of a 300 MB file through Samba at 2.9 MB/s** (download 9.5 MB/s). Status after the upload (the link had been up about 8 minutes): no AP deauthentication, `FWERR=0`, `restarts=0`, about 59,000 data frames sent without a failure (big TX frames of 1534 bytes in `TXLOG`), block-ack sessions 2, `txbusy=0`. Interrupt latency up to 248 ms, 174 spurious interrupts.
Upload limits to look at: one data queue of 32 frames in flight (completion is learned from the TX responses, which wait for the service path), no transmit aggregation (every MPDU goes out alone), and the OS/2 Samba client itself (uploads are often slower than downloads there; a plain TCP upload would show how much). The 128-entry ring that crashed at its first wrap in an earlier test was the write-pointer bug fixed in 51abf0a, so a larger window is possible now (`TX_SLOTS`, ring size).

**AX200 transmit window 32 -> 64 frames (build after 423e002; not yet tested).** The data queue's ring and slot buffers are 64 entries on the AX200 (two DMA blocks of 32 slots, the 64 KB limit of one block; `g_txs`), the other families keep 32; the age-based release starts 8 slots before the end. The 128-entry ring that "crashed at its first wrap" earlier was the write-pointer bug fixed in 51abf0a. Look at: upload speed (2.9 MB/s with 32), `TXQ22 ... entries=040`, no firmware error, download still 9.5 MB/s.

**AX200 with the 64-frame transmit window (build ae561b5): download 9.03 MB/s, Samba upload 2.58 MB/s, stable (no restarts, no AP deauthentication, `FWERR=0`).** The status shows `TXQ22 ... entries=020`: the ring is still 32 entries, so the second block of 32 slots did not fit in the DMA pool (24 chunks of 64 KB asked for at load time, whatever the system grants; each block of 32 slots needs almost a whole chunk) and the driver fell back to 32. The upload therefore did not change. Added `DMAPOOL chunks= txslots= free bytes per chunk:` to the status text to see how many chunks the system granted and what is left.

**AX200 with 64 frames in flight (build 1136f19 and the same binary re-run after a re-copy): download 9.5 MB/s, Samba upload 2.9 MB/s, `txslots=40` and `TXQ22 entries=040` in the status, `DMAPOOL chunks=18` (hex: all 24 chunks) with 15 chunks free; the earlier `entries=020` status came from the previous binary, not from a failed allocation.** The window was not the limit. The last TX response's rate (0x00105304) is VHT 80 MHz, 1 stream, MCS 4 (~117-130 Mbit/s), Linux uses 2 streams MCS 7; every MPDU goes out alone and pays preamble + SIFS + ACK.
**AX200 TX aggregation (new, untested):** iwx shows what the firmware needs: once the AP accepts our ADDBA request the host only adds one more TX queue for the TID (SCD_QUEUE_CONFIG v3 ADD, TID 0) and puts that TID's QoS data frames on it; the firmware runs the block-ack session and forms the A-MPDUs. Implemented: a second ring + slot buffers for the aggregation queue (`iwl22_aggq_cfg`, answer in `iwl22_aggq_answer` via `txa_scd_answer`), state OFFER (let the ordinary queue drain) -> CFG (asynchronous command, frames still use the ordinary queue) -> ACTIVE (QoS data on the aggregation queue), completion by single-frame TX responses (routed by queue id) and by the compressed block-ack notification (`iwl22_ba_notif`, layout from iwx: ra_tid entries 4 bytes, tfd entries q_num / tfd_index / scd_queue / tid). The ADDBA request goes out after 24 QoS frames (an upload, not a ping). `AGGTX = 0` in PROTOCOL.INI switches it off (plain data frames). Diagnostics removed to make room: EVLOG, DATALOG, MGMTTX, RXFLAGS, DMAPOOL.
Look at: `TXAGG state=ACTIVE`, `cfgok`, `banotif` and `ampdus/frames` growing during an upload, no firmware error, no AP drop, the upload speed (2.9 MB/s before).

**AX200 TX aggregation first test (build bdc520d): upload 3.2 MB/s, but `TXAGG state=idle started=0`, `addba=0`: the aggregation never started.** The queue setup loop marks queues below `QI_AGG` as usable; the aggregation queue itself was never marked on the AX200, so `iwl_txq_present(QI_AGG)` (and with it `hw_txagg_ok`) stayed false and no ADDBA request was sent. Fixed (`ok = 1` with the allocation of its slots). The 3.2 MB/s are the other effects of the build (64-frame window, cleanup).

**AX200 TX aggregation, second test (build 41455de): upload 3.29 MB/s; 11 ADDBA requests sent, `accepted=0 refused=0 timeouts=11`, no answer from the AP** (`MGMTRX` action frames: still only the 2 requests the AP sent us at the start). The request goes out during the upload, when the data queue is saturated: `hw_mgmt_tx` then returns -2 (no free slot / lock) and `tx_addba_req` ignored it and waited for an answer to a frame that was never sent. The request is now retried at the next tick until the frame is queued, and only then does the wait start.

**AX200 TX aggregation, third test (a0c8d2e?): upload 3.38 MB/s, `addba=11 accepted=0 timeouts=11` again,** one `D0` frame of ADDBA size in the last 16 TX frames. Not clear whether the retry build was running (the status had no build identity: the DRIVER line now carries `built <date> <time>`, and `TXBA ... addba=` shows `(no slot: n)`, the requests that found no free slot and were retried). If the requests do go out and the AP never answers, either the request is not what this AP expects or it ignores ADDBA requests from this client; test on another AP (the upstairs channel 136 AP or a phone hotspot) to tell the two apart.

**AX200 TX aggregation, fourth test (build of Nov 30 15:15, stamped in the DRIVER line): upload 3.38 MB/s on channel 149 and 2.84 MB/s on channel 136 (both `smedleywan` nodes), `addba=11/13 (no slot: 0) accepted=0 timeouts=11/13`.** All requests do reach the radio (no slot failures), no node answers.
Why it matters: the 8260 on the same AP and channel 149 (run 8 above) went from 3.3 MB/s without TX aggregation to 10.7 MB/s with it, with the same ADDBA request code and "both aggregation sessions up, no timeouts". The AX200 sits at exactly the 3.3 MB/s of "no TX aggregation"; its uplink rate is fine (TX response rate 0x0010D318 = 2 streams MCS 8 80 MHz, ~780 Mbit/s), so the missing aggregation is the whole gap, and the AX200's own ADDBA *responses* work (the AP aggregates towards us). Only our ADDBA *requests* go unanswered.
**State at the pause (resume here):** the AX200 is otherwise done: join, WPA2, DHCP, download 9.5 MB/s, no restarts or AP drops over minutes of traffic, TX window 64, TX aggregation code in place (second queue, completion by TX response / compressed BA notification) but never activated because the AP does not answer the request. The status now has `ADDBAREQ` (the 33 bytes of the last request as handed to the back end).
Next steps: (1) a test with this build on a simple AP (phone hotspot, 5 GHz) to see whether any AP answers; (2) read `ADDBAREQ` for anything wrong in the frame (addresses, sequence control, token, parameter set); (3) compare with what the 8260 path sends for the same request (gen1 sets TX_CMD_FLG_SEQ_CTL so the firmware numbers non-QoS / management frames; the gen2 path sends the host's own sequence number; the ADDBA response frames work, so look at the request's body and timing: the 8260 sends it after 24 QoS frames too); (4) if the firmware has to be told about the session (BAID-style command for TX), look at the new TX API in Linux `iwl_mvm_sta_tx_agg_*`. Then: clean-up (the "(scan only)" name string, `bin/old-f27925b`), firmware 50 on this build, AX201 (see the device table in `src/iwl/iwl_cfg.c`; needs the PCI ID of the machine and a tester) and AX210/AX211.

**Intel Wireless-AC 8265 (`8086:24FD`, subsystem `8086:0010`, rev 78), a tester's status, firmware `iwlwifi-8265-36.ucode` (36.9f0a2d68), 2.4 GHz channel 1, HT20, 2 streams, WPA2-PSK:** it works on the first try. `STATE=READY`, no firmware error (`FWERR=0`, `HWERR=0`), joined (AID 4), authorized; about 4,800 data frames received and 620 sent; receive block ack 2 sessions (direct 1,794, reordered 143); **transmit aggregation active** (`TXAGG state=ACTIVE`, `started=1 cfgok=1`, 42 block-ack notifications, 42 A-MPDUs with 139 frames, `queued=0`); `TXST` 504 ok / 12 failed (normal retries); rate adaptation running (`rung 0/16`, `up=3 down=2`). No download / upload speeds were reported.

**9560 on the mixed 16/32-bit driver (build Dec 3 2026 12:36, user report, three chipsets tested with success).** `LINK=JOINED` VHT80 two streams, WPA2, no deauths, `FWERR/HWERR/REPLYERR/CMDTO` all 0.
Receive aggregation `sessions=0002 refused=0000`; transmit aggregation became ACTIVE on its own (`addba=0001 accepted=0001`, `TXAGG win=40`). Download 14.9 MB/s, upload about 10 MB/s over SMB
(the 16-bit build had 15.4 / 14.4; no A/B test was done since the 16-bit driver is retired). The 16-bit driver was merged away: `main` is now the mixed 16/32-bit driver,
the `bin/old-f27925b` pre-firmware-77 test build was removed.

**Intel Wireless-AC 7265 (`8086:095B`, subsystem `8086:5210`, rev 59, ThinkPad X250), firmware `iwlwifi-7265D-29.ucode` (`29.9ef079ed.0`), ACPI.PSD MSI (`IRQ=38`):** tested and working on both bands.
- **5 GHz (VHT80, 2 streams, WPA2-PSK):** **12.2 MB/s down, 10.2 MB/s up**, 0 ms ping; needs `NETADDRESS` in `PROTOCOL.INI`.
- **2.4 GHz (channel 6, HT20, 2 streams, WPA2-PSK, build `bcf60ab`):** **6 MB/s down, 3.5 MB/s up**, `JFAIL=00`, `FWERR/HWERR/REPLYERR/CRC` all 0; receive aggregation active (`sessions=2`, `refused=0`), transmit aggregation active (`TXAGG state=ACTIVE`, `queued=0`), host rate adaptation running.
- **Band steering finding:** 2.4 GHz joins initially timed out (`JFAIL=02`) against TP-Link Omada APs with Band Steering enabled — the AP hardware-ACKed every Authentication frame while silently withholding Authentication replies, and re-scans still probed 5 GHz even with `CHANNEL=6`. Disabling Band Steering fixed it immediately; commit `bcf60ab` also honours `CHANNEL=` in LMAC/UMAC/DVM scans (so `prsp5=0`), extends open-system Auth retries to 6 × 150 ms inside the session-protection time event, and fixes the `BTCOEX=0` and `MGMT24` diagnostics.

**Intel Wi-Fi 6 AX200 (`8086:2723`, Killer AX1650w `1A56:1653`), firmware `iwlwifi-cc-a0-77.ucode`, TX A-MPDU aggregation & TLC fixed (commits `63e0e3b`, `e43f06e`, `a0a82ce`): **14.7 MB/s down, 13.5 MB/s up** (5 GHz VHT80, 2 streams, WPA2-PSK, boot-time firmware).**
- **Root causes resolved:**
  1. Firmware 77 owns TX BA session negotiation itself (`TX_AMPDU_SETUP_IN_HW` / `IEEE80211_C_ADDBA_OFFLOAD`) and intercepts ADDBA Responses, so host-sent ADDBA Requests always timed out (`63e0e3b`: open Queue 2 / `TID 0` directly via `SCD_QUEUE_CONFIG_CMD v3` without sending a host ADDBA Request, and fix `COMPRESSED_BA_RES v4` `tfd[]` offset to `32`).
  2. `iwl22_aggq_answer()` had rejected non-zero `rsp->flags` (`0x0001` = `TX_QUEUE_CFG_ENABLE_QUEUE`), failing Queue 2 setup (`e43f06e`).
  3. Queue 2 (`TID 0`) needed a 256-TFD ring (`cb_size = 5`, pre-allocated via `dma_big_alloc` in `iwl22_alloc()`) and `idx & (qn - 1)` byte-count table indexing with `hlen + blen` length, `ADD_STA` needed corrected `STA_FLG_MAX_AGG_SIZE_MSK` (`0x00780000`) / `STA_FLG_AGG_MPDU_DENS_MSK` (`0x03800000`) bitmasks and `assoc_id`, and `TLC_MNG_CONFIG_CMD v4` needed `STBC`/`LDPC` flags and a post-PTK refresh (`a0a82ce`).
- **Verified result (`a0a82ce`):** `TXQ22 aq=100`, `TXAGG state=ACTIVE q=02 queued=00 banotif=74A3` (~30,000 compressed BA notifications reclaimed cleanly, ~95% aggregated TX), `tlcupd=0020 tlcrate=0011D317` (VHT80 2SS MCS 7 + LDPC + SGI), `FWERR=0`, `restarts=0`, `TXFAIL=0`, `CRC=0`, `DECFAIL=0`, `txbusy=0`, `nobuf=0`. Upload jumped from ~3.3 MB/s to **13.5 MB/s** alongside **14.7 MB/s** download.

## Results with Mike Greene's TCP/IP stack (MAC32), and the 7265 on the current build

Downloads are to `NUL`, uploads are over Samba. 5 GHz channel 100, VHT80, 2 streams, WPA2-PSK, unless stated.

**AX200 (Dell XPS 13, Killer AX1650w `1A56:1653`, firmware 77), the same card, access point and spot with three configurations:**

| driver and stack | build | down | up |
|---|---|---|---|
| mixed 16/32-bit (`main`), IBM stack | Dec 29 17:43:42 | 11.9 MB/s (similar to disk and `NUL`) | 13.5 MB/s |
| mixed 16/32-bit (`main`), Mike Greene's stack | Dec 29 17:43:42 | 54.6 MB/s | 36.9 MB/s |
| pure 32-bit (`mac32`), Mike Greene's stack | Dec 29 09:34:13 | **68 MB/s** | **48.6 MB/s** |

The ceiling of about 12 MB/s seen on every Intel card with the IBM stack was the stack, not the driver. At 68 MB/s the access point sends at
2-stream VHT MCS 9 (780 Mbit/s) for 99.5 % of the frames and the card sends at the same rate, about 70 % of the link rate; the retry bit is set on
3.4 to 3.7 % of the received frames; `FWERR=0`, `restarts=0`, `TXFAIL=0`. Processor use (`PROF` line, about 2.2 GHz): the card's service work 0.7 %
of the download session and 1.3 % of the upload, `rx_deliver` about 0.1 %, `transmit` 0.6 %; 52 frames per `rx_deliver` in the download.
Seen and open: `nobuf=015F` on the mixed driver at 54 MB/s (351 times the stack had no receive buffer, 80 buffers); one receive block-ack request
refused for lack of a buffer on the 32-bit driver (`refused=1`, `refusedwhy nobuf=1`); `txwait-slow` still counts 6,609 passes in 341,000 transmitted frames in the upload.

The first 32-bit run on this machine joined 2.4 GHz channel 11 (HT20) because that node was louder and gave 9.9 MB/s down, 7.1 MB/s up: use `BAND = 5`.
That run showed `txwait-slow=2E08`: aggregated transmit completions (compressed block-ack notifications, A-MPDU responses) were not counted as completions for
`tx_ready` (commit 5e05088); the 5 GHz run is after that fix.

**8260 (ThinkPad T470s), 32-bit driver, Mike Greene's stack:** 26.1 MB/s down to `NUL` (5 GHz VHT80); 10 - 12 MB/s to disk, where the laptop's disk was the limit.
The per-piece cycle counts (`PROF`) showed the card's service work at 10.7 % of the whole run, `rx_deliver` 0.9 %, `transmit` 0.2 %.

**7265 (ThinkPad X250):**
- mixed driver, IBM stack, build Dec 29 17:43:42 (the build with the `ADD_STA` mask fix), 2.4 GHz channel 6 HT20, 2 streams: **10.2 MB/s down, 8.6 MB/s up**
  (earlier 6 / 3.5); transmit aggregation active, `FWERR=0`, `TXFAIL=0`, `txbusy` 10,602 / 53,932 (the queue full while the stack pushes).
- pure 32-bit driver (the first IWLWIF32 build, Dec 28 03:39:09, before the `tx_ready` and transmit-frame fixes), Mike Greene's stack, 5 GHz VHT80:
  **27.7 MB/s down, 16.4 MB/s up**; `txbusy` 18 - 22 % of the frames sent, 154 failed frames in the upload.
