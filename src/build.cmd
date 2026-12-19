@echo off
rem SPDX-License-Identifier: GPL-2.0-only
rem Build mixed 16/32-bit IWLWIFI.OS2 on OS/2 / ArcaOS with Open Watcom 2.0 (wcc386, wasm, wlink).
rem usage: build    (run in iwlwifi\src; objects go to obj\, the driver to IWLWIFI.OS2)
if "%WATCOM%"=="" set WATCOM=u:\WATCOM
set PATH=%WATCOM%\binp;%PATH%
set beginlibpath=%WATCOM%\binp\dll
set INCLUDE=
if not exist obj mkdir obj
for %%f in (startup16 ndis16 rt32 end16) do wasm -5p -bt=os2 -zq -i=os2 -fo=obj\%%f.obj os2\%%f.asm
for %%f in (strat pci mem ndis genmac dbg) do wcc386 -bt=os2v2 -5r -omlinear -s -wx -ze -zl -zq -zdp -zff -zgf -mf -zp1 -j -nt=CODE32 -i=os2 -i=wlan -i=iwl -fo=obj\%%f.obj os2\%%f.c
for %%f in (sta) do wcc386 -bt=os2v2 -5r -omlinear -s -wx -ze -zl -zq -zdp -zff -zgf -mf -zp1 -j -nt=CODE32 -i=os2 -i=wlan -i=iwl -fo=obj\%%f.obj wlan\%%f.c
for %%f in (iwl_cfg iwl_fw iwl_trans iwl_mvm iwl_dvm iwl_3945 iwl_nvm iwl_phydb iwl_scan iwl_agg iwl_ctxt iwl_gen2 iwl_mac) do wcc386 -bt=os2v2 -5r -omlinear -s -wx -ze -zl -zq -zdp -zff -zgf -mf -zp1 -j -nt=CODE32 -i=os2 -i=wlan -i=iwl -fo=obj\%%f.obj iwl\%%f.c
wlink @iwlwifi.lnk
