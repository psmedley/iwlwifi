# SPDX-License-Identifier: GPL-2.0-only
# Mixed 16/32-bit LX PHYSDEVICE build with Open Watcom 2.0 (wcc386, wasm, wlink).
# Cross build on Linux (binl64 on PATH, WATCOM set):  make
# Native build on OS/2 / ArcaOS:  build.cmd
CFLAGS = -bt=os2v2 -5r -omlinear -s -wx -ze -zl -zq -zdp -zff -zgf -mf -zp1 -j -nt=CODE32 -i=os2 -i=wlan -i=iwl
AFLAGS = -5p -bt=os2 -zq -i=os2

ASM    = startup16 ndis16 rt32 end16
OS2C   = strat pci mem ndis genmac dbg
WLANC  = sta
IWLC   = iwl_cfg iwl_fw iwl_trans iwl_mvm iwl_dvm iwl_3945 iwl_nvm iwl_phydb iwl_scan iwl_agg iwl_ctxt iwl_gen2 iwl_mac
HDRS   = os2/kee.h os2/drv.h os2/os2dd.h os2/ndis.h wlan/hw.h wlan/wlan.h iwl/iwl.h

OBJS   = $(addprefix obj/,$(addsuffix .obj,$(ASM) $(OS2C) $(WLANC) $(IWLC)))

IWLWIFI.OS2: obj $(OBJS) iwlwifi.lnk
	wlink @iwlwifi.lnk

obj:
	mkdir -p obj

obj/%.obj: os2/%.asm os2/segments.inc
	wasm $(AFLAGS) -fo=$@ $<

obj/%.obj: os2/%.c $(HDRS)
	wcc386 $(CFLAGS) -fo=$@ $<

obj/%.obj: wlan/%.c $(HDRS)
	wcc386 $(CFLAGS) -fo=$@ $<

obj/%.obj: iwl/%.c $(HDRS)
	wcc386 $(CFLAGS) -fo=$@ $<

clean:
	rm -rf obj IWLWIFI.OS2 IWLWIFI.map

.PHONY: clean
