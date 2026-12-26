# The MAC32 build (branch `mac32`)

A pure 32-bit version of the driver for OS2TCPIP's MAC32 interface (draft 0.5, interface 1.1, `src/mac32/mac32.h`, 0BSD). It replaces the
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

1. **Boot-time firmware needs an addition to the template** (`MAC32_FWFEED` in `mac32cfg.inc`, on by default here). The stock template does no file I/O at INIT. This build adds a helper device `IWLHLP$` in front of `WRND32$` (as `main` always had). At INIT, after the registration, the template opens the helper, asks `mac32_fwinfo` for the file names, reads the firmware (and PNVM) from `\IBMCOM\MACS\IWLWIFI\` (or `C:` of that) in 4 KB pieces and hands them to `mac32_fwfeed` through the helper's IOCtls. `mac32_init` at INITCOMPLETE then runs `hw_up()` for `/F2` and `/F3` (default), so the adapter's MAC address is known before the stack binds. `/NOFW` or `/F0` turns it off; copying the firmware to `\DEV\WRND32$` still works. The addition is 0BSD like the template and could be proposed upstream; the proper fix is still a `file_load` service (spec question 6). It is untested: the INIT-time sequence (helper opened while the MAC device is still in INIT, pci_find via `svc` before INITCOMPLETE) is exactly what `main` does with its two headers, but with MAC32 services it has not run.
2. **Without boot firmware (`/NOFW`, or a missing file) the adapter's own MAC address is not known at `mac32_init`.** Until
   the firmware runs, `perm_addr` is zero and `cur_addr` is NETADDRESS from PROTOCOL.INI if set. Run `IWLMAC.CMD` once (it writes the adapter's real
   address into PROTOCOL.INI) and reboot. `ndis_set_mac` updates the card structure when the address becomes known, but the
   stack may have read it earlier.
3. **MSI** is `irq_attach_msi` of interface 1.1 (`MAC32_HAS` is asked first, so the driver also runs on a PROTMAN of 1.0, on the legacy line): PROTMAN gets the vector from ACPI.PSD and sets the card up; if it says -1 the legacy line is used. It needs the PROTMAN planned for 1.0.0.17. `MSI = 0` or `IRQ = n` in PROTOCOL.INI keep the legacy line. The status text shows `MSI=` and `stage=` (1 = PROTMAN of 1.0, 4 = MSI, 5 = refused). MSI was seen working in QEMU only, per the draft.
4. **Resource Manager registration is still not a MAC32 service**; it stays an addition to the template (`MAC32_EXT`, on by default, 0BSD): the template makes the `RESMGR$` IDC calls at INITCOMPLETE (driver, adapter, and the interrupt resource when the line is hooked then) as small scripts driven by `mac32/m32ext.c`. `RM = 0` turns it off. Untested; with late firmware the adapter is registered without the interrupt.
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

`wlink` accepts the template's link options (`mixed1632`, `nofarcalls`), so JWlink is not needed. The result is `src/IWLWIFI.OS2`.

## Draft 0.5 notes that were taken in

The template and header are 0.5's (`MAC32_BANNER` is set; `MAC32_FAILCALLS` is not, because the strategy path of this driver would touch a card that was never set up); the transmit counters are added to under a lock (two CPUs); `SHUTDOWN` stops the card. Stack use (the ops, defers and `mac32_init` share a 4 KB kernel stack with the stack's own input path): `tools/stackdepth.py` estimates it statically from the disassembly (frame sizes plus 16 bytes a level for arguments, direct calls only; the indirect calls in this driver are leaf trace helpers). Result: the deepest chains are 28 to 35 calls and about 1.2 to 1.5 KB (defer 1.2, poll 1.3, `mac32_init` 1.2, GenMAC IOCtl 1.5 KB, transmit 0.6 KB; interrupt handler and timer 0.1 KB against 8 KB). Two big locals were the problem and are gone: the 512-byte fast read buffer of the GenMAC IOCtl and the PNVM segment tables (now static, the first under its own spinlock). The largest frame left is 168 bytes (CCMP decrypt). The part that matters most: `rx_deliver` is called from inside the receive path every 16 frames, about 0.4 to 0.7 KB deep, and the stack's input path then calls `transmit` (0.6 KB) from inside it, so the driver's share can reach about 1.3 KB there; the stack's own use is not known to me. This is an estimate, not a measurement: nothing has run. Pass bound: `rx_deliver` is called after every 16 frames (`ndis_rx_put`) and at the end of every pass, so the stack never holds more than 16 of this driver's frames (the limit is 256 per pass, the stack's queue 512). One service pass drains the receive ring as it was at its start: at most 256 buffers (64 on the 3945, 512 entries on the 9000 and 22000 families), plus what an A-MSDU unpacks to. What a flood could keep going was the defer's own repeat loop (a second CPU or the timer re-arming it); it is now capped at 8 passes and then re-armed as a new defer.
