# The MAC32 build (branch `mac32`)

A pure 32-bit version of the driver for OS2TCPIP's MAC32 interface (draft 0.4, `src/mac32/mac32.h`, 0BSD). It replaces the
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
3. **MSI and Resource Manager registration are not MAC32 services; they are an addition to the template** (`MAC32_EXT`, on by default; 0BSD). Both are IDC calls into 16-bit drivers (`ACPICA$`, `RESMGR$`), so `mac32hdr.asm` makes them at INITCOMPLETE and `mac32/m32ext.c` decides what to call: it finds the two drivers in the driver chain (with the selector checks `main` uses), the template fetches the PSD function table, and `irq_hook` asks the PSD for an MSI vector (a flat 32-bit call, as on `main`) and gives it to `svc->irq_attach`. If the stack refuses the vector, the card's MSI enable bit is cleared again and the legacy line is used. The RM calls (RMCreateDriver, RMCreateAdapter, then the interrupt resource) run as small scripts the template executes. `MSI = 0` and `RM = 0` in PROTOCOL.INI turn them off; `copy \DEV\WRND32$ con` shows `MSI=`, `RM stage=`. **Untested, and one unknown:** `irq_attach` takes a level and the specification says "shared"; whether PROTMAN accepts an MSI vector as a level, and sends the EOI for it correctly, is for the specification's authors (question 6) to say. If it refuses, the fallback above applies.
4. **(RM is item 3.)** The interrupt resource is registered only if the line is hooked at INITCOMPLETE (boot firmware loaded); with the firmware copied later the adapter is registered without it.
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
