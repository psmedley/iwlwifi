# iwlwifi on MAC32: first run report (Intel 7265, OS2TCPIP 1.0.0.17 + the firmware-test PROTMAN)

For Mike. Driver: IWLWIFI.OS2, branch `mac32` of psmedley/iwlwifi, built 27 Dec 2026 against MAC32 draft 0.6 / interface 1.2
(your mac32.h and mac32hdr.asm from MAC32-firmware-test, `MAC32_FIRMWARE` on). Machine: an Intel Wireless-AC 7265
(PCI 8086:095B, subsystem 8086:5210), firmware `iwlwifi-7265D-29.ucode` (1,036,312 bytes). Status text taken from the
driver's own device (`copy \DEV\WRND32$ con`).

## The three things you asked about

**1. Does the firmware load? Yes.** `fw_name` named the file, your template read it at INIT, and `file_get` gave it to `mac32_init`
as flat memory: `FWFILE=iwlwifi-7265D-29.ucode LEN=000FD018 loaded`, the length is the file's size to the byte. The driver copied
it into its own blocks and called `file_free`. 4 MB per file was enough for this card; the other cards we support use files of up to about
1.5 MB (not yet tried through `file_get`, and the AX210 also needs a second, PNVM file). We do not need a file again after `mac32_init`; a card reset reloads from our copy.

**2. Does the card come up? Yes.** `STATE=READY`, no firmware error, no hardware error, the firmware's ALIVE seen, and
`MAC=4C:34:88:9F:BC:DF (firmware at boot)`: the card's own address was known inside `mac32_init`, before the stack bound. A scan
finds 20 networks. (It also joins an AP; see the update below.)

**3. Does MSI work on the 7265? Yes, as far as it goes.** `irq_attach_msi` returned 0 (`MSI=1 stage=4`), the interrupt handler
was entered 341 times in the first minute after boot, and our 32 ms polling fall-back found nothing the interrupt had missed. The card
is masked in the handler as the draft says. So this is the first hardware report you asked for: MSI delivers on a real 7265.
Not yet tried: `irq_detach` and a second attach on hardware (`echo up > \DEV\WRND32$` after a stop), and two CPUs.

## Other things that worked

* 1.2 template and header, `MAC32_HAS( m, file_get )` and `irq_attach_msi` were present and used; `mac32_card.version` 1.2 was accepted
  by 1.0.0.17 and media `MAC32_MEDIA_WIFI` was taken (you fixed that).
* `dma_alloc`: 18 of the 24 blocks of 64 KB we ask for at INITCOMPLETE were granted (the driver logs the shortfall; that is
  enough for it to run). We ask for the blocks one after the other at INITCOMPLETE; we have not looked into why 6 were refused.
* Resource Manager registration through our template addition (`MAC32_EXT`): driver, adapter and interrupt resource all
  returned 0.
* Our private GenMAC device `\DEV\WRND32$` (strategy requests, status text, OIDs) answers through `mac32_strategy`; the supplicant
  tools talk to it as before (about 400 IOCtls in the status).

## Update: the card joins, and frames go through the interface

A second status from the same kind of card (an Intel 7265 in another machine, same firmware file, same AP) from the build with
the join timing: `LINK=JOINED`, `PTK AUTHORIZED`, HT20, rssi about -42 dBm. About 2,300 frames came in through `rx_put`
(`rx=0x90C`) and 45 went out through `transmit` (`tx=0x2D`), `txerr=0`, `nobuf=2`. TX aggregation was set up
(ADDBA accepted). So the data path (transmit, rx_put, rx_deliver, link) works with a Wi-Fi card. An Intel 8260 also joined and
passed frames the same way. (Throughput was not measured with the Intel driver; a QCA6174 driver of the same author, on the same
interface, did about 40 MB/s down and 12 MB/s up over SMB.)

The join needs retries, and we do not know why. The AP ignores the first authentication frames: the 7265 got its reply on try 6
of 6 (waits ended at 166, 330, 496, 660, 825 ms, then success at 856 ms), the 8260 on try 3. Each wait is about 150 ms as intended, so
the sleep (`KernBlock`) is fine. We have not yet compared this with the older NDIS 2 build of the driver. Nothing points to PROTMAN.

Still not tried on hardware: `irq_detach` with a second `irq_attach_msi`, and two CPUs.

## A finding for the interface documentation: the transmit frame belongs to the stack

Our first throughput runs showed a download of about 1 MB/s on 2.4 GHz (the same laptop does 9.7 MB/s with our older NDIS 2 build, and
11-16 MB/s on 5 GHz with MAC32). The cause was in our driver, and it is easy to repeat in another one: our core rewrote bytes 6-11
of the frame it was given (it builds the SNAP header there) before it copied the frame into the card's queue. With NDIS 2 that was
our own bounce buffer. With MAC32 it is the stack's buffer, and after `MAC32_BUSY` the stack sends the same frame again, now
with a damaged source address (`AA:AA:03:00:00:00`), which the access point does not acknowledge. With the transmit queue
full, every retry after BUSY failed, each costing several milliseconds of air time. We now save the six bytes and put them
back before `transmit` returns, BUSY included. After that: 9.01 MB/s on 2.4 GHz (HT20, two streams, Intel 8260), with 3 failed
transmissions against 789 good ones, down from about 1,600 against 500.

Suggestion: say in mac32.h at `transmit` that the frame is read-only and must be unchanged when the call returns, in
particular after `MAC32_BUSY`. We found it from the status text, not from the documentation.

A second, smaller one: after `MAC32_BUSY` we first called `tx_ready` at the next defer pass whatever the state of our queue. The
stack retried at once, got BUSY again and the loop used about half a second of CPU per second (T470s at 1 MB/s). We now call
`tx_ready` after the next transmit completion, with a fall-back every 64th pass. A line in the draft saying `tx_ready` is
for "there is room now", and not "try again", could save the next author the same loop.

## Throughput through the interface (Intel 8260, a ThinkPad T470s)

Same AP and spot, 5 GHz channel 100, VHT80, two streams, WPA2-PSK, an HTTPS download with `wget`:

* writing to `NUL`: **26.1 MB/s** (one run)
* writing to the disk: 10 to 12 MB/s (the disk of that laptop was the limit; the three runs were 10.5, 10 and 12 MB/s)

Where the time goes during a download (cycles, from a counter in our status text; about 2.7 GHz): the card's service work
10.7 % of the whole run, about 20 % of one CPU during the transfer; the stack's own `rx_get` and `rx_put` calls under 0.5 %;
`rx_deliver`, which runs the stack's input path inside our defer, 0.9 % (about 51 microseconds per delivery); `transmit` 0.2 %.
Frames per `rx_deliver`: about 23. So the interface itself costs little CPU: at 26 MB/s there is no sign of the host being the
limit. (The 2.4 GHz link, HT20, did 9.0 MB/s to disk with the same card; we have not measured it to `NUL`.)

## Throughput on the 7265 (ThinkPad X250), 5 GHz VHT80, 2 streams

Download to `NUL`: **27.7 MB/s**. Upload over Samba (a file copy to a share): **16.4 MB/s**. Same AP, channel 100, WPA2-PSK. No firmware error, no link drop, MSI on,
receive and transmit block ack both active (about 21,000 aggregates in the upload).

This run is on our *first* 32-bit build (the one from the file rename), before three fixes of ours that all concern the transmit
path: the stack was asked for `tx_ready` after every defer pass (so it retried at once and looped), we wrote into the transmit
frame (see the section above), and the join needed more authentication tries. The status shows the first two: `txbusy` 35,551
against 198,503 frames sent in the upload (18 %), 154 failed frames out of about 5,800, and the busiest second at 61 % of the
processor. So these numbers are a floor for this card; a run on the current build will follow.

For comparison, the same card on our mixed 16/32-bit driver reached 12.2 MB/s down and 10.2 MB/s up (download to disk, upload over Samba).

## Throughput on the AX200 (Dell XPS 13, Killer AX1650w), 5 GHz VHT80, 2 streams

The same card, access point and spot, three configurations (download to `NUL` / upload over Samba):

| driver and stack | down | up |
|---|---|---|
| mixed 16/32-bit driver, IBM stack | 11.9 MB/s | 13.5 MB/s |
| mixed 16/32-bit driver, your stack | 54.6 MB/s | 36.9 MB/s |
| pure 32-bit driver (MAC32), your stack | **68 MB/s** | **48.6 MB/s** |

The access point sends at 2-stream VHT MCS 9 (780 Mbit/s) for 99.5 % of the frames and we send at the same rate, so 68 MB/s is
about 70 % of the link rate. No firmware error, no drops, retry bit on 3.4 to 3.7 % of received frames.

Where the time goes (cycles, about 2.2 GHz, same counters as above): the card's service work 0.7 % of the download session and
1.3 % of the upload; `rx_deliver` (your input path, inside our defer) 0.1 %; `transmit` 0.6 %. Frames per `rx_deliver` in the
download: about 52. The processor is idle for the interface and the driver; the link is the limit.

Two things for the interface notes. With transmit aggregation a frame's completion is not a single TX response: it arrives later as
a block-ack notification. We ask for `tx_ready` only after a completion since the last `MAC32_BUSY`, and had to count those
notifications as completions or the stack was only released by a safety net. The safety net still fires after the fix (6,609 times
in 341,000 frames, 1.9 %; before: 11,784 in 221,000, 5.3 %, but on a different band, so not an exact comparison). Also the first run on this machine joined 2.4 GHz channel 11
(HT20, 130 Mbit/s) because that node was louder, and gave 9.9 MB/s: the access point choice matters more than anything in the driver.

## Comments on the interface (none blocking)

* `fw_name` runs before the DEVICE= arguments are visible to the MAC, so a `/NOFW`-style switch cannot be used there; we read a
  PROTOCOL.INI keyword (`BOOTFW = 0`) with `ini_get` instead. It would be convenient to have the arguments in `fw_name` too, but we
  have a way, so it is not a request.
* The status text above shows `vec=00` for the MSI vector: `irq_attach_msi` does not tell the MAC which vector it got. Handy for
  a log line, not needed.
* If `file_get` is the only way the driver gets its firmware, a driver on a PROTMAN without it (1.0.0.17 as released) needs the
  old copy to `\DEV\...` path; we kept it, and say so in the README.

Everything else in `docs/MAC32.md` of the branch (stack-depth estimate, pass bound, what we changed in the template: only
`MAC32_EXT`, RM registration) is as in the answers you sent.

Paul Smedley, with help from Claude Code.
