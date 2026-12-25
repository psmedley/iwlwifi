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

1. **No boot-time firmware.** The template's INIT does not read files, and ring 0 cannot open a file at INITCOMPLETE. The firmware is
   copied to `\DEV\WRND32$` after boot (`install/STARTUP.CMD.example`), as the old `/NOFW` mode did. This is question 6 of the
   specification (a `file_load` service, or a firmware hook in the template's INIT).
2. **The adapter's own MAC address is not known at `mac32_init`** (it comes from the firmware or from OTP once the adapter runs). Until
   then `perm_addr` is zero and `cur_addr` is NETADDRESS from PROTOCOL.INI if set. Run `IWLMAC.CMD` once (it writes the adapter's real
   address into PROTOCOL.INI) and reboot. `ndis_set_mac` updates the card structure when the address becomes known, but the
   stack may have read it earlier.
3. **No MSI.** The 7265 machines (ThinkPad X250, Yoga 14) get their interrupt through ACPI.PSD MSI on `main`. MAC32 1.0 offers shared
   legacy interrupts only (question 6 again). The 32 ms timer poll (`TIMERPOLL=` in the status) still delivers frames when the line
   never fires, but expect those machines to be slower, or to need `IRQ = n`.
4. **No Resource Manager registration.**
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
