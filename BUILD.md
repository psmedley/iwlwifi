# Building (MAC32 branch: pure 32-bit LX driver)

This branch builds the MAC32 version (see docs/MAC32.md). It needs JWasm for the 0BSD template header (`mac32/mac32hdr.asm`), on the
`PATH` or as `JWASM=`; `wlink` does the linking. The notes below describe the mixed 16/32-bit build on `main`.


Open Watcom C 2.0 (`wcc386`, `wasm`, `wlink`). Nothing from the IBM DDK or NASM is needed.

## Linux (cross build)

```sh
export WATCOM=/path/to/open-watcom-2
export PATH=$WATCOM/binl64:$WATCOM/binl:$PATH
export INCLUDE=
make -C src
```

The result is `src/IWLWIFI32.OS2` (a 32-bit OS/2 LX `PHYSDEVICE` module with a minimal 16-bit resident shim, in the same style as `uniaud32` and the OS/2 MultiMac drivers); `src/IWLWIFI.map` is the link map. `make -C src clean` removes `obj/` and the outputs.

## OS/2 / ArcaOS

Open Watcom 2.0 `binp` on the `PATH`, `WATCOM` set; in `src` run `build.cmd`.

## Flags and rules

`wcc386 -bt=os2v2 -5r -omlinear -s -wx -ze -zl -zq -zdp -zff -zgf -mf -zp1 -j -nt=CODE32 -i=os2 -i=wlan -i=iwl`
`wasm -5p -bt=os2 -zq -i=os2`

* **Mixed 16/32-bit LX layout (`os2/segments.inc`, `iwlwifi.lnk`):**
  * Object 1 (`DATA16`, `use16`, `SHARED`, `16:16_ALIAS`): chained device headers (`IWLHLP$` -> `WRND32$`), NDIS 2.0.1 tables (`gCCT`, `gSCT`, `gSST`, `gUDT`, `gMCAL`, `g_rcb[128]`), and INIT buffers (~3 KB).
  * Object 2 (`CODE16`, `use16`, `16:16_ALIAS`): Ring-3 INIT helper, strategy/IRQ/NDIS 16-bit stubs, and `DevHlp` 32->16 trampoline (~1 KB).
  * Object 3 (`CGROUP` / `CODE32`, `use32`, `BIG`): all 32-bit driver code, permanently locked at Ring-0 INIT via `KernVMLock`.
  * Object 4 (`DGROUP` / `DATA32` + `_BSS`, `use32`, `SHARED`, `BIG`): all 32-bit driver data/BSS, permanently locked via `KernVMLock`.
* **Linker options (`iwlwifi.lnk`):** `system os2v2 physdevice` with `option int,tog` (`INTernalrelocs` + `TOGglerelocsflag`) so `NO_INT_FIXUPS` is cleared in the LX header, and `option nodefaultlibs` (no Ring-3 C runtime linked). All `DOSCALLS` and `KEE` ordinals are imported directly in `iwlwifi.lnk`.
* **Pointer safety:** Internal pointers are flat 0:32 (`#define FAR` is empty). All 16:16 pointers inside OS/2 request packets and NDIS 2.0.1 wire structures are typed explicitly as `FARPTR16` (`ULONG`) and translated via `rt_virt16_to_lin()` (`DevHlp_VirtToLin`, `5Bh`) for GDT/NDIS selectors or `KernSelToFlat()` + `KernCopyIn`/`KernCopyOut` for Ring-3 LDT user buffers.
* **`startup16.obj` must be linked first** (device header at `DATA16:0000`), **`end16.obj` last** (resident/lock end markers).
* **Structure packing:** Firmware and OS/2/NDIS wire structures are packed (`-zp1`) and verified at compile time (`SIZE_IS` in `iwl/iwl_cfg.c` and `NDIS_SIZE_IS` in `os2/ndis.c`).
