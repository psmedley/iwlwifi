# iwlwifi on MAC32: first run report (Intel 7265, OS2TCPIP 1.0.0.17 + the firmware-test PROTMAN)

For Mike. Driver: IWLWIFI.OS2, branch `mac32` of psmedley/iwlwifi, built 27 Dec 2026 against MAC32 draft 0.6 / interface 1.2
(your mac32.h and mac32hdr.asm from MAC32-firmware-test, `MAC32_FIRMWARE` on). Machine: an Intel Wireless-AC 7265
(PCI 8086:095B, subsystem 8086:5210; CPU count not recorded), firmware `iwlwifi-7265D-29.ucode` (1,036,312 bytes). Status text taken from the
driver's own device (`copy \DEV\WRND32$ con`).

## The three things you asked about

**1. Does the firmware load? Yes.** `fw_name` named the file, your template read it at INIT, and `file_get` gave it to `mac32_init`
as flat memory: `FWFILE=iwlwifi-7265D-29.ucode LEN=000FD018 loaded`, the length is the file's size to the byte. The driver copied
it into its own blocks and called `file_free`. 4 MB per file was enough for this card; the other cards we support use files of up to about
1.5 MB (not yet tried through `file_get`, and the AX210 also needs a second, PNVM file). We do not need a file again after `mac32_init`; a card reset reloads from our copy.

**2. Does the card come up? Yes.** `STATE=READY`, no firmware error, no hardware error, the firmware's ALIVE seen, and
`MAC=4C:34:88:9F:BC:DF (firmware at boot)`: the card's own address was known inside `mac32_init`, before the stack bound. A scan
finds 20 networks. (The card does not yet associate; see below. That is not MAC32 as far as we can tell.)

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

## What does not work yet, and what we don't know

The card does not join the access point: the first frame we send (open authentication) gets no reply. Six tries over about a
second, each reported transmitted OK by the firmware; no management frame from the AP, nothing addressed to us, while 15 beacons of
that AP arrive during the same time (so channel and receive are right). We do not know yet whether this is the 32-bit layer or a
problem the 7265 already had on the older NDIS 2 build; we have asked for that build's status from the same card. A new line
in the status (`JOINT`) records the time each wait lasted, to rule out that our sleep (`KernBlock`) returns early in this
environment. Nothing in what we can see points to PROTMAN.

Counters on your side of the interface are therefore still zero (`rx=0 tx=0`); no frame has gone through `transmit` or `rx_put`
yet. **So the data path of MAC32 (transmit, rx_put, rx_deliver, link, tx_ready) is still untested with a Wi-Fi card.** We will
report as soon as an association works.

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
