# The MAC32 build (branch `mac32`)

A pure 32-bit version of the driver for OS2TCPIP's MAC32 interface (draft 0.7, interface 1.2, `src/mac32/mac32.h`, 0BSD). It replaces the
NDIS 2 face and all of the driver's own 16-bit code. The chip core (`iwl/`) and the 802.11 station (`wlan/`) are the same as on
`main`.

**Status: it builds and links; it has not been run.** It needs OS2TCPIP's `PROTMAN.OS2` and `AFINETK.SYS` 1.0.0.15 or later (MAC32
is not in IBM's PROTMAN), so the NDIS 2 build on `main` stays the one for every other stack.

## What changed

| 16/32-bit build (`main`) | MAC32 build |
|---|---|
| `startup16.asm`, `ndis16.asm`, `rt32.asm`, `end16.asm`, `segments.inc` | `mac32/mac32hdr.asm`, the 0BSD template: device header, INIT, INITCOMPLETE, `mac32_strategy` entry. The only 16-bit code. |
| `ndis.c`, `ndis.h`: NDIS 2 tables, 16:16 pointers, receive pool of 4 GDT selectors, transmit bounce buffer | `mac32/m32.c`: `struct mac32`, `struct mac32_ops` (open, close, transmit, poll), receive through `svc->rx_get` / `rx_put` / `rx_deliver` (one copy), `svc->link`, `svc->tx_ready`, `svc->ini_get` |
| `pci.c`: configuration ports 0CF8h/0CFCh, `DevHlp SetIRQ`, timer, context hook, ACPI.PSD MSI, Resource Manager | `svc->pci_find` / `pci_read` / `pci_write`, `irq_attach`, `defer_add` / `defer`, `timer`, `mmio_map` |
| `mem.c`: `KernVMAlloc` DMA chunks, GDT selectors | `svc->dma_alloc` / `dma_free` (firmware blobs stay plain `KernVMAlloc` memory) |
| `strat.c`: INIT in two rings, PROTOCOL.INI chunk feed, `KernVMLock` of the 32-bit objects, boot-time firmware | `mac32_init` at INITCOMPLETE, `mac32_strategy` for OPEN / CLOSE / READ / WRITE / GENIOCTL / SHUTDOWN. PROTOCOL.INI keywords through `svc->ini_get`. |
| `rt32.asm`: atomics, locks, port I/O | `mac32/m32rt.c`: the same in C with inline assembler |

The core calls the same functions as before (`ndis_rx_get`, `hook_arm`, `bar_map`, `pci_cfg_*`, `dma_big_alloc`, ...); only the
receive buffer handle became a `void *`. `\DEV\WRND32$` is the template's device name, so the GenMAC IOCtl tools (XWLAN and the
supplicant) open the same device as before. The PROTOCOL.INI section is unchanged (`DriverName = WRND32$`).

## Rules from the specification, and how they are kept

* The stack's calls (`rx_put`, `rx_deliver`, `tx_ready`, `link`) are made at task time only: from the defer function
  (`m32_defer`), from `poll`, or from a strategy request. The interrupt handler (`m32_isr`) and the timer function only call
  `hw_irq()` (which masks the card) and arm the defer.
* One defer function runs on one CPU at a time (`g_dfr`); a second CPU sets a redo flag and the first loops once more.
* Receive is delivered in batches of 16 frames and at the end of every service pass.
* `transmit` never blocks. `sta_tx` has its own lock (it was already callable from interrupt time on any CPU); `MAC32_BUSY` is
  returned when the firmware queue is full and `tx_ready` follows from the next defer pass.
* Link: `svc->link(up)` when the station is associated and, for a secured network, keyed; once after `open`, then on every change.

## What is missing against `main`

1. **Boot-time firmware needs the PROTMAN of OS2TCPIP 1.0.0.18 (interface 1.2; the test PROTMAN for 1.0.0.17 has it too).** The template (`MAC32_FIRMWARE`, from the authors' firmware-test zip) reads the files that `m32_fw_name` names (firmware, PNVM, then an older firmware only if the first did not come) from `\IBMCOM\MACS\IWLWIFI\` at INIT, and PROTMAN keeps them; `mac32_init` takes them with `svc->file_get`, copies them into its firmware blocks and gives them back (`file_free`). `mac32_init` then runs `hw_up()` for `/F2` and `/F3` (default), so the MAC address is known before the stack binds. With a PROTMAN that has no `file_get` (1.0.0.17 as released) no file is asked for and the firmware is copied to `\DEV\WRND32$` after boot as before. `BOOTFW = 0` in PROTOCOL.INI asks for no file. The earlier `IWLHLP$` helper device was dropped: the authors cannot guarantee a second device opened during INIT.
2. **Without boot firmware (`/NOFW`, or a missing file) the adapter's own MAC address is not known at `mac32_init`.** Until
   the firmware runs, `perm_addr` is zero and `cur_addr` is NETADDRESS from PROTOCOL.INI if set. Run `IWLMAC.CMD` once (it writes the adapter's real
   address into PROTOCOL.INI) and reboot. `ndis_set_mac` updates the card structure when the address becomes known, but the
   stack may have read it earlier.
3. **MSI** is `irq_attach_msi` of interface 1.1 (`MAC32_HAS` is asked first, so the driver also runs on a PROTMAN of 1.0, on the legacy line). It needs OS2TCPIP 1.0.0.17. It may be called late and again after `irq_detach` (the card is masked before both: `hw_down` masks it); PROTMAN sends the EOI, also when the handler returns 0 for an MSI vector. `MSI = 0` or `IRQ = n` in PROTOCOL.INI keep the legacy line. The status text shows `MSI=` and `stage=` (1 = PROTMAN of 1.0, 4 = MSI, 5 = refused). Seen working in QEMU only; the first real hardware report would be a 7265.
4. **Resource Manager registration is still not a MAC32 service** (the authors: it can stay in this copy of the template until there is one); it stays an addition to the template (`MAC32_EXT`, on by default, 0BSD): the template makes the `RESMGR$` IDC calls at INITCOMPLETE (driver, adapter, and the interrupt resource when the line is hooked then) as small scripts driven by `mac32/m32ext.c`. `RM = 0` turns it off. Untested; with late firmware the adapter is registered without the interrupt.
5. **Two CPUs** are covered by the defer guard and `sta_tx`'s lock only. The strategy path is assumed to run under the same kernel
   16-bit driver lock as the defer function; this has not been checked.

## Build

Open Watcom 2.0 (`wcc386`, `wlink`) and JWasm (for the template; Open Watcom's `wasm` does not take it):

```sh
export WATCOM=/path/to/open-watcom-2
export PATH=$WATCOM/binl64:/path/to/jwasm:$PATH
export INCLUDE=
make -C src
```

`wlink` accepts the template's link options (`mixed1632`, `nofarcalls`), so JWlink is not needed. The result is `src/IWLWIF32.OS2` (with `bin/IWLWIF32.NIF`; the section of PROTOCOL.INI is `[IWLWIF32_NIF]`, `DriverName = WRND32$`). The firmware folder stays `\IBMCOM\MACS\IWLWIFI\` (agreed with Arca Noae).

## Draft 0.5 notes that were taken in

The template and header are 0.5's (`MAC32_BANNER` is set; `MAC32_FAILCALLS` is not, because the strategy path of this driver would touch a card that was never set up); the transmit counters are added to under a lock (two CPUs); `SHUTDOWN` stops the card. Stack use (the ops, defers and `mac32_init` share a 4 KB kernel stack with the stack's own input path): `tools/stackdepth.py` estimates it statically from the disassembly (frame sizes plus 16 bytes a level for arguments, direct calls only; the indirect calls in this driver are leaf trace helpers). Result: the deepest chains are 28 to 35 calls and about 1.2 to 1.5 KB (defer 1.2, poll 1.3, `mac32_init` 1.2, GenMAC IOCtl 1.5 KB, transmit 0.6 KB; interrupt handler and timer 0.1 KB against 8 KB). Two big locals were the problem and are gone: the 512-byte fast read buffer of the GenMAC IOCtl and the PNVM segment tables (now static, the first under its own spinlock). The largest frame left is 168 bytes (CCMP decrypt). The part that matters most: `rx_deliver` is called from inside the receive path every 16 frames, about 0.4 to 0.7 KB deep, and the stack's input path then calls `transmit` (0.6 KB) from inside it, so the driver's share can reach about 1.3 KB there; the stack's own use is not known to me. This is an estimate, not a measurement: nothing has run. Pass bound: `rx_deliver` is called after every 16 frames (`ndis_rx_put`) and at the end of every pass, so the stack never holds more than 16 of this driver's frames (the limit is 256 per pass, the stack's queue 512). One service pass drains the receive ring as it was at its start: at most 256 buffers (64 on the 3945, 512 entries on the 9000 and 22000 families), plus what an A-MSDU unpacks to. What a flood could keep going was the defer's own repeat loop (a second CPU or the timer re-arming it); it is now capped at 8 passes and then re-armed as a new defer.

## Answers from the authors (MAC32-answers.pdf, OS2TCPIP 1.0.0.17)

* Use **1.0.0.17**: 1.0.0.15 and .16 refuse a card that says `MAC32_MEDIA_WIFI` (for those, set `media = MAC32_MEDIA_ETHER`).
* The adapter's address may be filled in as late as `ops->open`; a later change is not seen. `NETADDRESS` is the MAC's to apply (done).
* `rx_deliver`: flush once after the pass from the top of the defer is preferred, 256 frames a pass at most (their queue holds 512). Changed: `ndis_rx_put` now flushes only at 256 pending, `m32_finish` flushes at the end of the pass. From inside an op (`poll`) `rx_deliver` only queues. Measured by them: 856 bytes from the top of the defer through `transmit` inside `rx_deliver`.
* `link`: a new `bps` while up is fine, once a second at most is plenty; `link( 0 )` does not reset connections (an ssh session survived 8 s down). Strategy requests, defers, ops and poll all run under the 16-bit driver lock today; the handler and timer do not.
* `dma_alloc` returning NULL logs nothing: this driver now logs it, frees what it got and fails `mac32_init`.

## Lesson: the transmit frame belongs to the stack

`ops->transmit` gets a pointer into the stack's own buffer (`const void *frame`), and the stack sends the same frame again after `MAC32_BUSY`.
The NDIS 2 build copied the frame into its own bounce buffer first, so the core's `eth_to_llc` could overwrite
`eth[6..11]` (the SNAP header) in place. Under MAC32 that damaged the frame: a frame sent again after BUSY went out with the
transmitter address `AA:AA:03:00:00:00` and was never acknowledged. On a 2.4 GHz link with a full transmit queue this cut a
download from 9 MB/s to 1 MB/s (Intel 8260, T470s). Per Draft 0.9, `eth_to_llc` now writes the 6-byte SNAP prefix into a
separate stack array passed to `hw_data_tx`, so `frame` is strictly read-only and never modified.

## Draft 0.9 sync

- Synced `src/mac32/mac32.h` and `src/mac32/mac32hdr.asm` to Draft 0.9 (`MAC32IN$` initial header name, `MAC32_IOC_REGNEXT` `0x76` with fallback to `0x70` for a second card, keeping `MAC32_EXT`), plus `INSTANCE` / `m->name` card selection and `m->name` in boot log messages.
- `txdone_mark()` counts only freeing TX completions (`g_tx_ok`, `g_tx_fail`, `g_txa_ba`, `g_txa_resp1` — not `g_txa_ampdu_resp`), samples before `sta_tx()`, checks `hw_tx_has_room()`, and guards `m->stats` and `g_txwait` with a KEE spinlock (`KernAllocSpinLock`/`KernAcquireSpinLock`/`KernReleaseSpinLock`) with interrupts off.
- Bounded `rx_service()` / `iwl9_rx_service()` to 128 RX buffers per defer pass (keeping interrupts masked when `g_rx_more`) so `SVC->rx_deliver()` runs from `m32_finish()` with no locks held; clamped `rx_eth()` to 14..1514 bytes; gated `ndis_rx_get()` on `g_opened`; synced `rx_crc_err`/`rx_err` into `m->stats`; masked the card before `irq_attach_msi` / `irq_detach`.
