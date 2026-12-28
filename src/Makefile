# SPDX-License-Identifier: GPL-2.0-only
# Pure 32-bit MAC32 build (branch mac32): Open Watcom 2.0 (wcc386, wlink) and JWasm for the 0BSD template header.
# Cross build on Linux (binl64 on PATH, WATCOM set, jwasm on PATH):  make
JWASM  ?= jwasm
CFLAGS = -bt=os2 -5r -omlinear -s -wx -ze -zl -zq -zdp -zff -zgf -mf -zp1 -j -nd=D32 -nt=CODE32 -i=os2 -i=wlan -i=iwl -i=mac32 -i=$(WATCOM)/h

OS2C   = dbg genmac mem
M32C   = m32 m32rt m32ext
WLANC  = sta
IWLC   = iwl_cfg iwl_fw iwl_trans iwl_mvm iwl_dvm iwl_3945 iwl_nvm iwl_phydb iwl_scan iwl_agg iwl_ctxt iwl_gen2 iwl_mac
HDRS   = os2/kee.h os2/drv.h os2/os2dd.h wlan/hw.h wlan/wlan.h iwl/iwl.h mac32/mac32.h

OBJS   = obj/mac32hdr.obj $(addprefix obj/,$(addsuffix .obj,$(M32C) $(OS2C) $(WLANC) $(IWLC)))

IWLWIF32.OS2: obj $(OBJS) iwlwifi.lnk
	wlink @iwlwifi.lnk

obj:
	mkdir -p obj

obj/mac32hdr.obj: mac32/mac32hdr.asm mac32/mac32cfg.inc
	$(JWASM) -q -Cp -Imac32 -Fo$@ $<

obj/%.obj: mac32/%.c $(HDRS)
	wcc386 $(CFLAGS) -fo=$@ $<

obj/%.obj: os2/%.c $(HDRS)
	wcc386 $(CFLAGS) -fo=$@ $<

# dbg.c carries the build date and time: compile it on every build so the status text shows when the driver was made
obj/dbg.obj: FORCE
FORCE:

obj/%.obj: wlan/%.c $(HDRS)
	wcc386 $(CFLAGS) -fo=$@ $<

obj/%.obj: iwl/%.c $(HDRS)
	wcc386 $(CFLAGS) -fo=$@ $<

clean:
	rm -rf obj IWLWIF32.OS2 IWLWIF32.map

.PHONY: clean FORCE
