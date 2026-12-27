> **Answered** by the authors in MAC32-answers.pdf (draft 0.6, OS2TCPIP 1.0.0.17); the answers are summarised at the end of docs/MAC32.md. Kept for the record.

# Questions for the MAC32 authors (from the iwlwifi port, draft 0.5 / interface 1.1)

Context: `iwlwifi` is a Wi-Fi driver (Intel 3945 to AX210) with a large chip core. The `mac32` branch builds it against draft 0.5
with the template unchanged apart from two options we added (below). It builds and links with Open Watcom `wlink` and JWasm; **it has not
been run on OS/2 yet**, so everything below is from reading the draft, not from a trace. Numbers are given where we have them.

## What we had to add to the template (0BSD, offered back)

1. **`MAC32_FWFEED`**: a helper device `IWLHLP$` in front of the MAC's own. INIT opens it, asks `mac32_fwinfo` for file names, reads the
   firmware (and PNVM) at ring 3 and hands 4 KB pieces to `mac32_fwfeed` through the helper's IOCtls. Needed because a Wi-Fi card
   cannot do anything useful without a firmware file of 200 KB to 1.5 MB, and `mac32_init` runs at ring 0 where files cannot be opened.
2. **`MAC32_EXT`**: Resource Manager registration (`RESMGR$` IDC, RMCreateDriver / RMCreateAdapter / interrupt resource) made at
   INITCOMPLETE as small scripts. Drivers on `main` register this way; MAC32 has no service for it.

## Questions

**Firmware and files** (the file location, `\IBMCOM\MACS\IWLWIFI\`, is agreed with Arca Noae)

1. Would you add a service for this (`file_load( m, name, &buf, &len )` at INITCOMPLETE, or a template hook that reads a file the MAC names)?
   It would replace the helper device. If you prefer the helper, is a second device header in the same file (opened by INIT at ring 3, while
   the MAC's own device is still in INIT) something you guarantee, or does it just happen to work?

**Addresses**

2. Our adapter's own MAC address is known only after the firmware has run (OTP/NVM read through the firmware), which is after
   `mac32_init` unless the firmware was loaded at boot. May a MAC change `perm_addr` / `cur_addr` after `mac32_init`, and when does the
   stack read them (registration, open, every time)? Today the user can set NETADDRESS, and a helper script writes the real one into
   PROTOCOL.INI.
3. Who applies a PROTOCOL.INI `NETADDRESS`: PROTMAN (through `set_station_addr`, which a Wi-Fi MAC leaves NULL), or the MAC? We read it
   ourselves with `ini_get`.

**Interrupts**

4. `irq_attach_msi`: may it be called late, at task time from a strategy request (the firmware can be copied to `\DEV\WRND32$` after
   boot and the card brought up then), and again after `irq_detach` (the card can be stopped and started: `echo up > \DEV\WRND32$`)? We
   attach at bring-up, which is at INITCOMPLETE with boot firmware and later without it.
5. With MSI the draft says the handler still masks the card. Is the EOI for an MSI vector sent by PROTMAN in the same way as for a
   line (the draft says "our code sends the EOI")? MSI was seen working in QEMU only; we will report from a 7265 machine, which needed
   MSI on `main`.
6. `irq_attach` takes a level and says "shared". For a card behind a PCIe root port with INTx routed to a level other than the PCI
   line register's value (we see machines where the register is wrong), is there a way to ask PROTMAN which level the card really uses?

**Calling the stack**

7. `rx_deliver` runs the stack's whole input path on our stack (4 KB kernel stack in all). How much of it does that use, worst case, and
   how deep does `transmit` go from inside it? Our static estimate: the driver's own chains are 1.2 to 1.5 KB at most, about 0.5 to
   0.7 KB deep when `rx_deliver` is called from inside the receive loop (every 16 frames), plus up to 0.6 KB for a `transmit` inside it.
   Would you rather have us flush only after the pass (a larger batch, 256 frames, shallower stack)?
8. `link( m, up, bps )`: a Wi-Fi link changes speed often (rate adaptation, 1 to 1200 Mb/s). Is it fine to call `link` with a new
   `bps` while up, how often, and does the stack react to a changed speed alone (no down/up)? And when we roam (down, then up within a
   second), do TCP connections survive, or does the stack reset them on `link( 0 )`? We keep the link down while not keyed.
9. Is a defer, `transmit` and a strategy request (GENIOCTL on our own device: scan, join, set keys) serialised by the same 16-bit driver
    lock? We assumed yes for strategy requests and guard the card ourselves against the rest; the draft only promises it for defers and ops.

**Cards and modules**

10. Two adapters in one machine: the template has one `mac32_card` per file. Is the intended answer one module file per card (a
    second copy under another name), or can a file register several cards? We support one.
11. Wi-Fi: is there, or will there be, anything for the things a wireless card has and Ethernet has not (scan results, SSID, signal) in
    the stack? We keep them in a private GenMAC OID device (`\DEV\WRND32$`) that the supplicant and the XWLAN tools open, and tell the
    stack only `link` and the frames. `get_filter` / `get_mclist` are read and ignored (an associated station sees what it sees).

**Memory**

12. `dma_alloc`: we take 24 blocks of 64 KB at INITCOMPLETE and a few larger ones for the AX200 and later (up to 2 MB). Is there a limit
    on the total a module may hold resident, and what happens when `dma_alloc` fails at boot on a small machine? `dma_alloc` "may cross
    a 64 KB line": our cards take rings of up to 64 KB; do you mean that physical contiguity is kept across the line?

## What we can offer back

The two template options (0BSD), a Wi-Fi example of a MAC32 module with a very large core, a static stack-depth script
(`tools/stackdepth.py`) that could check other MACs, and hardware tests on 3945, 4965, 5100, 6200, 7265, 8260, 9560 and AX200/AX201
cards, once the MAC32 build has run at all.
