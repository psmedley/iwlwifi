;**************************************************************************
; SPDX-FileCopyrightText: 2026 Michael Greene <mikeos2@gmail.com>
; SPDX-License-Identifier: 0BSD
;
; mac32hdr.asm - the 16-bit shell of a MAC32 MAC: device header, strategy
;                entry, registration with \DEV\MAC32$
;
; Purpose : The only 16-bit code a MAC32 MAC needs. A MAC assembles it
;           unchanged with its own mac32cfg.inc and links it first.
;           - INIT (ring 3): keeps the DevHlp entry and the DEVICE=
;             arguments, opens \DEV\MAC32$ and sends MAC32_IOC_REGISTER
;             with the flat address of the MAC's mac32_card. Without
;             MAC32$, or when it refuses, one line on the screen and a
;             quiet failure (8115h): the MAC is unloaded and the boot
;             goes on.
;           - INITCOMPLETE (ring 0): mac32_init(&mac32_card, args) on a
;             flat stack; a result other than 0 calls
;             mac32_card.svc->unregister.
;           - Every other request: mac32_strategy(&mac32_card, rp) with a
;             flat rp; its result is the packet's status. Until
;             mac32_init has returned 0 the template answers 810Ch itself.
; Option  : MAC32_FWFEED (mac32cfg.inc), an addition of the iwlwifi MAC (0BSD like the rest): a helper device
;           (MAC32_HLPNAME) in front of the MAC's own, so that INIT can feed firmware files to the 32-bit code.
;           A device that has finished its INIT can be opened and sent IOCtls at ring 0; the MAC's own device is
;           still in INIT then. INIT opens the helper, asks mac32_fwinfo( m, ctl ) for the file names, reads each
;           file in 4 KB pieces and sends them one by one to mac32_fwfeed( m, ctl ). Best effort: any failure just
;           leaves the firmware to be copied to the device later. mac32_fwinfo / mac32_fwfeed are not called when
;           MAC32_FWFEED is not defined.
; Option  : MAC32_EXT (mac32cfg.inc), another addition of the iwlwifi MAC (0BSD): Resource Manager registration, which MAC32
;           does not offer: an IDC call into a 16-bit driver (RESMGR$),
;           so INITCOMPLETE makes it here, driven by the 32-bit code: mac32_extpre( m, ext ) finds the two drivers and
;           mac32_extnext( m, ext ) hands out a script of RM calls (ext.nscript entries, 0 = done) which run_script runs.
; Exports : the device header (first in the 16-bit data object),
;           _end_of_code, _end_of_data
; Notes   : - mac32cfg.inc (the MAC's, on the include path) defines
;             MAC32_DEVNAME, the 8-character device name, e.g.
;               MAC32_DEVNAME equ <'RTL8125$'>
;             and may define MAC32_BANNER, a text (at most 60 characters)
;             that INIT shows after the name once MAC32$ took the card:
;               MAC32_BANNER equ <'RTL8125 1.0, 32-bit driver'>
;             and MAC32_FAILCALLS (equ 1): after a mac32_init that failed
;             requests still go to mac32_strategy, so that the MAC can say
;             why through its own device (m->svc is set, but only log and
;             ini_get may be used). SHUTDOWN then comes too.
;           - The link needs: format os2 lx physdevice, option mixed1632,
;             and the imports KEE_40 KEE.40, KEE_41 KEE.41, DOSOPEN
;             DOSCALLS.70, DOSCLOSE DOSCALLS.59, DOSWRITE DOSCALLS.138,
;             DOSDEVIOCTL DOSCALLS.53, DosFlatDS DOSCALLS.370
;             (tests/mac32nul/mac32nul.lnk). No other 16-bit object: the
;             code and data ends are this file's.
;           - The thunk (call32 / c32_in) is VTNET's (src/vtnet/thunk.asm):
;             KernThunkStackTo32 adds the 16-bit stack's base to ESP and
;             EBP, so their high words are cleared first; it changes EAX
;             and EDX, so the result crosses KernThunkStackTo16 on the
;             stack.
;           - Strategy calls come on any CPU; the thunk uses only the
;             stack.
;
; ========================================================================
;
;   This file is part of the os2tcpip project, a rebuild of the OS/2
;   MPTN components with Open Watcom v2 (>29 Nov2026 snapshot),
;   JWasm and JWlink. MAC32 is the project's own interface (plans 55,
;   56); this file and mac32.h are 0BSD so that a MAC under any licence
;   can use them.
;
; ========================================================================
;
; Written with AI assistance (Claude Opus 5.5 by Anthropic) under the
; direction and review of the maintainer. Built with Open Watcom 2.0 on
; Linux, Windows XP and ArcaOS 5.1. Corrections are welcome.
;
; ========================================================================
;
; Change log:
;
;   2026-12-21  MG  Initial version (plan 56 step 1). Ernie's review of
;                   !917: INIT reloads the packet pointer after the DOS
;                   calls; 810Ch without a card; the name's length is
;                   checked.
;   2026-12-21  MG  cardflat is a flat offset (dd offset FLAT:...): without
;                   "offset" JWasm made it a 16:16 alias pointer (LX fixup
;                   type 13h), and PROTMAN's MAC32$ trapped (000E, CR2
;                   2AD000B8) reading the card (plan 56 step 2a test).
;   2026-12-24  MG  MAC32_BANNER (optional): a line on the screen at INIT
;                   (a tester missed VTNET32's). The card's address and
;                   IRQ are known only at INITCOMPLETE, too late for one.
;   2026-12-25  MG  MAC32_FAILCALLS (optional; Paul Smedley's review).
;**************************************************************************

        .386p

        INCLUDE mac32cfg.inc
mac32_nlen SIZESTR MAC32_DEVNAME
IF mac32_nlen NE 10                     ; 8 characters and the quotes
        .ERR    <MAC32_DEVNAME must be 8 characters: pad it with blanks>
ENDIF

IFDEF MAC32_FWFEED
HLP_IOC_CAT     equ     80h             ; the helper's IOCtls: 1 = file names, 2 = a piece of a file
FW_BUFSZ        equ     4096
ENDIF
IFDEF MAC32_EXT
SC_N            equ     6               ; script entries
SC_SZ           equ     28              ; fn dw, nbytes dw, rc dd, args 20 bytes
EXT_BLK         equ     188             ; offset of the 384 byte RM block in ext
ENDIF
MAC32_IOC_CAT   equ     81h             ; mac32.h
MAC32_IOC_REGISTER equ  70h
SVC_UNREGISTER  equ     48              ; offsetof( struct mac32_svc, unregister )
CARD_SVC        equ     52              ; offsetof( struct mac32, svc )

CMD_INIT        equ     00h
CMD_INITCOMPLETE equ    1Fh
ST_DONE         equ     0100h
ST_QUIETFAIL    equ     8115h           ; done, error, quiet init failure
ST_GENFAIL      equ     810Ch

_DATA   SEGMENT WORD PUBLIC USE16 'DATA'
_DATA   ENDS
CONST   SEGMENT WORD PUBLIC USE16 'DATA'
CONST   ENDS
CONST2  SEGMENT WORD PUBLIC USE16 'DATA'
CONST2  ENDS
_BSS    SEGMENT WORD PUBLIC USE16 'BSS'
_BSS    ENDS
DGROUP  GROUP   _DATA, CONST, CONST2, _BSS
MAINSEG SEGMENT WORD PUBLIC USE16 'CODE'
MAINSEG ENDS
CODE32  SEGMENT DWORD PUBLIC USE32 'CODE'
CODE32  ENDS

        ; FAR16: as plain FAR, outside the segments, JWasm makes the calls
        ; 16:32 (66h 9Ah) and DOSCALLS' 16-bit RETF leaves 2 bytes behind
        EXTRN   DOSOPEN:FAR16, DOSCLOSE:FAR16, DOSWRITE:FAR16, DOSDEVIOCTL:FAR16
IFDEF MAC32_FWFEED
        EXTRN   DOSREAD:FAR16
ENDIF
        EXTRN   DosFlatDS:ABS
        EXTRN   _mac32_card:BYTE
        PUBLIC  _end_of_code, _end_of_data

_DATA   SEGMENT
IFDEF MAC32_FWFEED
devhdr  dw      offset DGROUP:devhdr2   ; the helper's header, first in the chain
        dw      seg devhdr2
        dw      89C0h
        dw      offset help_entry
        dw      0
        db      MAC32_HLPNAME
        dw      4 dup (0)
        dd      10h
devhdr2 dd      -1                      ; the MAC's header: the last
ELSE
devhdr  dd      -1                      ; the only header
ENDIF
        dw      89C0h                   ; char device, open/close, level 3,
                                        ; generic IOCtl
        dw      offset strategy_entry
        dw      0                       ; no IDC
        db      MAC32_DEVNAME
        dw      4 dup (0)
        dd      10h                     ; capabilities: InitComplete
devhlp  dd      0
rpsave  dd      0                       ; INIT's packet: the DOS calls may
                                        ; change ES and BX (Ernie, !917)
initok  db      0                       ; 1 once mac32_init returned 0 (or
                                        ; failed, with MAC32_FAILCALLS)
cardflat dd     offset FLAT:_mac32_card ; the IOCtl's parameter (flat; without
                                        ; "offset" a 16:16 pointer)
hfile   dw      0
action  dw      0
nwritten dw     0
IFDEF MAC32_EXT
; struct m32ext (m32ext.c): the 32-bit side reads and writes it by its flat address.
ext     LABEL   BYTE
ext_far dd      0                       ; +0   16:16 address of ext
ext_rm  dw      6 dup (0)               ; +4   RESMGR$ IDC record: real ofs/cs, protected ofs/cs, 0, data selector
ext_n   dw      0                       ; +16  entries in the script
ext_pad dw      0
ext_sc  db      SC_N * SC_SZ dup (0)    ; +20
ext_blk db      384 dup (0)             ; +188 RM structures (16:16 pointers into it)
sv_sp   dw      0
sv_bp   dw      0
sv_ent  dw      0
ENDIF
dname   db      '\DEV\MAC32$', 0
m_name  db      MAC32_DEVNAME, ': '
m_nomac db      'no \DEV\MAC32$ (PROTMAN.OS2 must load first): not installed', 13, 10
m_nomac_len equ $ - m_nomac
m_refused db    'MAC32$ refused the registration, rc '
m_refused_len equ $ - m_refused
m_rc    db      '0000', 13, 10
IFDEF MAC32_BANNER
m_banner db     MAC32_BANNER, 13, 10
m_banner_len equ $ - m_banner
ENDIF
IFDEF MAC32_FWFEED
dhelp   db      '\DEV\', MAC32_HLPNAME, 0
hhelp   dw      0
nread   dw      0
openrc  dw      0
; The helper's control block (struct mac32_fwctl in mac32.h): the 32-bit side reads and writes it by its flat address.
fwctl   LABEL   BYTE
fc_kind dw      0                       ; 1 = firmware, 2 = PNVM
fc_len  dw      0                       ; 0FFFFh = begin, 1..4096 = bytes in fc_buf, 0 = end of file
fc_rc   dw      0                       ; the 32-bit side's result: 0 = ok
fc_pad  dw      0
argsbuf db      128 dup (0)             ; the DEVICE= arguments (the 32-bit side reads /NOFW and the like)
fc_path   db    80 dup (0)              ; mac32_fwinfo: firmware file, then with C: in front
fc_path_c db    80 dup (0)
fc_alt    db    80 dup (0)              ; the alternative file name
fc_alt_c  db    80 dup (0)
fc_pnvm   db    80 dup (0)              ; PNVM file
fc_pnvm_c db    80 dup (0)
fc_buf  db      FW_BUFSZ dup (0)
ELSE
argsbuf db      128 dup (0)             ; the DEVICE= arguments
ENDIF
_DATA   ENDS

_BSS    SEGMENT
_end_of_data LABEL BYTE
_BSS    ENDS

MAINSEG SEGMENT
        ASSUME  CS:MAINSEG, DS:DGROUP

IFDEF MAC32_FWFEED
;**************************************************************************
; Function: help_entry
; Purpose : The helper device's strategy routine: INIT (the same ends as
;           the MAC's own), and the two IOCtls of MAC32_FWFEED, which run at
;           ring 0 and call the 32-bit side with the flat address of fwctl.
;**************************************************************************
help_entry PROC FAR
        pushad
        push    ds
        push    es
        mov     al, es:[bx+2]
        cmp     al, CMD_INIT
        je      he_init
        cmp     al, 10h                 ; generic IOCtl
        je      he_ioctl
he_done:
        mov     word ptr es:[bx+3], ST_DONE
        jmp     he_out
he_init:
        mov     eax, es:[bx+14]         ; the DevHlp entry
        mov     devhlp, eax
        mov     word ptr es:[bx+14], offset _end_of_code
        mov     word ptr es:[bx+16], offset DGROUP:_end_of_data
        jmp     he_done
he_ioctl:
        cmp     byte ptr es:[bx+13], HLP_IOC_CAT
        jne     he_gen
        mov     cl, es:[bx+14]          ; function 1 -> fn 3, function 2 -> fn 4
        cmp     cl, 1
        je      he_f1
        cmp     cl, 2
        jne     he_gen
        mov     di, 4
        jmp     he_call
he_f1:  mov     di, 3
he_call:
        mov     ax, ds                  ; flat address of fwctl
        xor     esi, esi
        mov     si, offset fwctl
        mov     dl, 5Bh                 ; DevHlp VirtToLin
        push    es
        push    bx
        push    di
        call    dword ptr [devhlp]
        pop     di
        pop     bx
        pop     es
        jc      he_gen
        push    eax
        push    di
        call    call32
        add     sp, 6
        jmp     he_done
he_gen: mov     word ptr es:[bx+3], ST_GENFAIL
he_out: pop     es
        pop     ds
        popad
        ret
help_entry ENDP

;**************************************************************************
; Function: feed
; Purpose : One piece (fc_kind, fc_len, fc_buf) to the helper: IOCtl 2.
;**************************************************************************
feed    PROC NEAR
        push    word ptr 0              ; DosDevIOCtl( NULL, NULL, 2, 80h, hhelp )
        push    word ptr 0
        push    word ptr 0
        push    word ptr 0
        push    word ptr 2
        push    word ptr HLP_IOC_CAT
        push    hhelp
        call    DOSDEVIOCTL
        ret
feed    ENDP

;**************************************************************************
; Function: open_try
; Purpose : DosOpen( DS:SI ) read only into hfile.
; Returns : AX - the return code, 0 = opened.
;**************************************************************************
open_try PROC NEAR
        push    ds
        push    si
        push    ds
        push    offset hfile
        push    ds
        push    offset action
        push    word ptr 0
        push    word ptr 0
        push    word ptr 0
        push    word ptr 1              ; open if it exists
        push    word ptr 40h            ; deny none, read
        push    word ptr 0
        push    word ptr 0
        call    DOSOPEN
        ret
open_try ENDP

;**************************************************************************
; Function: load_file
; Purpose : A file, in pieces, to the helper. SI = its path, DI = the same
;           with C: in front, BX = fc_kind.
; Returns : AX - 0 when the file was opened, else DosOpen's code.
;**************************************************************************
load_file PROC NEAR
        mov     fc_kind, bx
        mov     fc_rc, 0
        call    open_try
        or      ax, ax
        jz      lf_opened
        mov     openrc, ax
        cmp     byte ptr [di], 0
        je      lf_fail
        mov     si, di
        call    open_try
        or      ax, ax
        jz      lf_opened
lf_fail:
        mov     ax, openrc
        ret
lf_opened:
        mov     fc_len, 0FFFFh          ; begin
        call    feed
        cmp     fc_rc, 0
        jne     lf_close
lf_loop:
        push    hfile                   ; DosRead( hfile, fc_buf, 4096, &nread )
        push    ds
        push    offset fc_buf
        push    word ptr FW_BUFSZ
        push    ds
        push    offset nread
        call    DOSREAD
        or      ax, ax
        jnz     lf_close
        mov     ax, nread
        or      ax, ax
        jz      lf_eof
        mov     fc_len, ax
        call    feed
        cmp     fc_rc, 0
        jne     lf_close
        jmp     lf_loop
lf_eof:
        mov     fc_len, 0               ; end of file
        call    feed
lf_close:
        push    hfile
        call    DOSCLOSE
        xor     ax, ax
        ret
load_file ENDP

;**************************************************************************
; Function: fwload
; Purpose : INIT, after the registration: the helper, the file names, the
;           firmware and the PNVM file. Best effort, no messages.
;**************************************************************************
fwload  PROC NEAR
        push    ds
        push    offset dhelp
        push    ds
        push    offset hhelp
        push    ds
        push    offset action
        push    word ptr 0
        push    word ptr 0
        push    word ptr 0
        push    word ptr 1
        push    word ptr 40h
        push    word ptr 0
        push    word ptr 0
        call    DOSOPEN
        or      ax, ax
        jnz     fl_ret
        mov     fc_rc, 0
        push    word ptr 0              ; DosDevIOCtl( NULL, NULL, 1, 80h, hhelp ): the file names
        push    word ptr 0
        push    word ptr 0
        push    word ptr 0
        push    word ptr 1
        push    word ptr HLP_IOC_CAT
        push    hhelp
        call    DOSDEVIOCTL
        or      ax, ax
        jnz     fl_close
        cmp     fc_rc, 0
        jne     fl_close
        cmp     byte ptr fc_path, 0
        je      fl_close
        mov     bx, 1
        mov     si, offset fc_path
        mov     di, offset fc_path_c
        call    load_file
        or      ax, ax
        jz      fl_pnvm
        cmp     byte ptr fc_alt, 0
        je      fl_pnvm
        mov     bx, 1
        mov     si, offset fc_alt
        mov     di, offset fc_alt_c
        call    load_file
fl_pnvm:
        cmp     byte ptr fc_pnvm, 0
        je      fl_close
        mov     bx, 2
        mov     si, offset fc_pnvm
        mov     di, offset fc_pnvm_c
        call    load_file
fl_close:
        push    hhelp
        call    DOSCLOSE
fl_ret: ret
fwload  ENDP
ENDIF

IFDEF MAC32_EXT
;**************************************************************************
; Function: rm_one
; Purpose : One Resource Manager call, the way Drv32's CallRM makes it: DS:SI
;           = script entry (fn, nbytes, rc, args), the arguments C-ordered
;           onto the stack, the function in AX. The return code (AX) into rc.
;**************************************************************************
rm_one  PROC NEAR
        pushad
        push    es
        mov     sv_sp, sp
        mov     sv_bp, bp
        mov     sv_ent, si
        mov     ax, [si]                ; fn
        mov     cx, [si+2]
        inc     cx
        and     cx, 0FFFEh
        sub     sp, cx
        mov     di, sp
        push    ss
        pop     es
        shr     cx, 1
        add     si, 8
        cld
        rep     movsw
        push    cs
        push    offset rm_ret
        enter   0, 0
        sub     sp, 4
        enter   0, 0
        push    ax
        call    dword ptr ext_rm+4
rm_ret:
        mov     cx, DGROUP
        mov     ds, cx
        mov     sp, sv_sp
        mov     bp, sv_bp
        mov     si, sv_ent
        movzx   eax, ax
        mov     [si+4], eax
        pop     es
        popad
        ret
rm_one  ENDP

;**************************************************************************
; Function: run_script
; Purpose : The ext_n entries of ext_sc, in order, until one fails (rc <> 0).
;**************************************************************************
run_script PROC NEAR
        pushad
        mov     cx, ext_n
        mov     si, offset ext_sc
rs_lp:  or      cx, cx
        jz      rs_end
        push    cx
        call    rm_one
        pop     cx
        cmp     dword ptr [si+4], 0
        jne     rs_end
        add     si, SC_SZ
        dec     cx
        jmp     rs_lp
rs_end: popad
        ret
run_script ENDP

;**************************************************************************
; Function: ext_call
; Purpose : mac32_extpre (fn 5) or mac32_extnext (fn 6; the script then
;           runs) with the flat address of ext. AX = fn.
;**************************************************************************
ext_call PROC NEAR
        pushad
        push    es
        mov     di, ax
        mov     word ptr ext_far, offset ext
        mov     word ptr ext_far+2, ds
        mov     ax, ds
        xor     esi, esi
        mov     si, offset ext
        mov     dl, 5Bh                 ; DevHlp VirtToLin
        call    dword ptr [devhlp]
        jc      ec_out
        push    eax
        push    di
        call    call32
        add     sp, 6
ec_out: pop     es
        popad
        ret
ext_call ENDP

;**************************************************************************
; Function: ext_run
; Purpose : Ask for scripts and run them, until the 32-bit side has none.
;**************************************************************************
ext_run PROC NEAR
        mov     cx, 8
er_lp:  mov     ext_n, 0
        mov     ax, 6
        call    ext_call
        cmp     ext_n, 0
        je      er_end
        call    run_script
        loop    er_lp
er_end: ret
ext_run ENDP
ENDIF

;**************************************************************************
; Function: strategy_entry
; Purpose : The strategy routine: ES:BX the request packet, DS ours.
;**************************************************************************
strategy_entry PROC FAR
        pushad
        push    ds
        push    es
        mov     al, es:[bx+2]
        cmp     al, CMD_INIT
        je      st_init
        cmp     al, CMD_INITCOMPLETE
        je      st_initc
        cmp     initok, 0               ; no card: the MAC is not asked
        je      st_gen
        mov     ax, es                  ; any other: flat rp
        movzx   esi, bx
        mov     dl, 5Bh                 ; DevHlp VirtToLin
        push    es
        push    bx
        call    dword ptr [devhlp]
        pop     bx
        pop     es
        jc      st_gen
        push    eax
        push    word ptr 2              ; mac32_strategy
        call    call32
        add     sp, 6
        mov     es:[bx+3], ax
        jmp     st_out
st_gen: mov     word ptr es:[bx+3], ST_GENFAIL
        jmp     st_out
st_initc:
IFDEF MAC32_EXT
        mov     ax, 5                   ; mac32_extpre: finds RESMGR$
        call    ext_call
        call    ext_run                 ; RM: the driver and the adapter
ENDIF
        mov     ax, ds                  ; flat args
        xor     esi, esi
        mov     si, offset argsbuf
        mov     dl, 5Bh
        push    es
        push    bx
        call    dword ptr [devhlp]
        pop     bx
        pop     es
        jc      st_ic1
        push    eax
        push    word ptr 1              ; mac32_init
        call    call32
        add     sp, 6
IFNDEF MAC32_FAILCALLS
        or      eax, eax
        jnz     st_ic1
ENDIF
        mov     initok, 1
IFDEF MAC32_EXT
        test    eax, eax
        jnz     st_ic1
        call    ext_run                 ; RM: the interrupt resource, now that the line is hooked
ENDIF
st_ic1: mov     word ptr es:[bx+3], ST_DONE
        jmp     st_out
st_init:
        call    init
st_out: pop     es
        pop     ds
        popad
        ret
strategy_entry ENDP

;**************************************************************************
; Function: call32
; Purpose : 16-bit side of the thunk: (WORD fn, DWORD a1) on the stack;
;           fn 1 = mac32_init( &mac32_card, a1 ), 2 = mac32_strategy(
;           &mac32_card, a1 ).
; Returns : EAX - the function's result.
;**************************************************************************
call32  PROC NEAR
        push    bp
        mov     bp, sp
        push    ds
        push    es
        push    esi
        push    edi
        push    ebx
        push    dword ptr [bp+6]        ; a1
        movzx   eax, word ptr [bp+4]    ; fn
        push    eax
        jmp     far ptr c32_in          ; JWasm: 66h EA, a 16:32 pointer
c16_back::
        add     sp, 8
        pop     ebx
        pop     edi
        pop     esi
        pop     es
        pop     ds
        pop     bp
        ret
call32  ENDP

;**************************************************************************
; Function: init
; Purpose : INIT at ring 3 (ES:BX the packet): DevHlp, the arguments,
;           the registration.
;**************************************************************************
init    PROC NEAR
        mov     word ptr rpsave, bx
        mov     word ptr rpsave+2, es
        mov     eax, es:[bx+14]         ; the DevHlp entry
        mov     devhlp, eax
        push    es
        push    bx
        mov     si, es:[bx+18]          ; the DEVICE= line
        mov     ax, es:[bx+20]
        mov     di, offset argsbuf
        or      ax, ax
        jz      in_cpend
        mov     es, ax
in_skipn:                               ; the file name
        mov     al, es:[si]
        or      al, al
        jz      in_cpend
        cmp     al, ' '
        je      in_skips
        cmp     al, 9
        je      in_skips
        inc     si
        jmp     in_skipn
in_skips:                               ; the blanks after it
        inc     si
        mov     al, es:[si]
        cmp     al, ' '
        je      in_skips
        cmp     al, 9
        je      in_skips
        mov     cx, 127
in_copy:
        mov     al, es:[si]
        or      al, al
        jz      in_cpend
        cmp     al, 13
        je      in_cpend
        cmp     al, 10
        je      in_cpend
        mov     [di], al
        inc     si
        inc     di
        loop    in_copy
in_cpend:
        mov     byte ptr [di], 0
        pop     bx
        pop     es

        push    ds                      ; DosOpen( name, &h, &action, 0,
        push    offset dname            ;   0, 1, 40h, 0 )
        push    ds
        push    offset hfile
        push    ds
        push    offset action
        push    word ptr 0
        push    word ptr 0
        push    word ptr 0
        push    word ptr 1              ; open if it exists
        push    word ptr 40h            ; deny none, read
        push    word ptr 0
        push    word ptr 0
        call    DOSOPEN
        or      ax, ax
        jz      in_open
        mov     si, offset m_nomac
        mov     cx, m_nomac_len
        jmp     in_fail

in_open:
        push    word ptr 0              ; DosDevIOCtl( NULL, &cardflat,
        push    word ptr 0              ;   70h, 81h, h )
        push    ds
        push    offset cardflat
        push    word ptr MAC32_IOC_REGISTER
        push    word ptr MAC32_IOC_CAT
        push    hfile
        call    DOSDEVIOCTL
        push    ax
        push    hfile
        call    DOSCLOSE
        pop     ax
        or      ax, ax
        jz      in_ok
        mov     di, offset m_rc + 4     ; rc in hex
        mov     cx, 4
in_hex: dec     di
        mov     dl, al
        and     dl, 0Fh
        add     dl, '0'
        cmp     dl, '9'
        jbe     in_hex1
        add     dl, 'A' - '9' - 1
in_hex1:
        mov     [di], dl
        shr     ax, 4
        loop    in_hex
        mov     si, offset m_refused
        mov     cx, m_refused_len + 6   ; with m_rc after it
        jmp     in_fail

in_ok:
IFDEF MAC32_BANNER
        mov     si, offset m_banner
        mov     cx, m_banner_len
        call    say
ENDIF
IFDEF MAC32_FWFEED
        call    fwload
ENDIF
        les     bx, rpsave
        mov     word ptr es:[bx+14], offset _end_of_code
        mov     word ptr es:[bx+16], offset DGROUP:_end_of_data
        mov     word ptr es:[bx+3], ST_DONE
        ret

in_fail:                                ; SI, CX: the text after the name
        call    say
        les     bx, rpsave
        mov     word ptr es:[bx+14], 0
        mov     word ptr es:[bx+16], 0
        mov     word ptr es:[bx+3], ST_QUIETFAIL
        ret
init    ENDP

;**************************************************************************
; Function: say
; Purpose : One line on the screen at INIT: the device name and a text.
; Parameters: SI, CX - the text (DS) and its length.
; Notes   : The DOS calls may change ES and BX.
;**************************************************************************
say     PROC NEAR
        push    si
        push    cx
        push    word ptr 1              ; DosWrite( 1, name, 10, &n )
        push    ds
        push    offset m_name
        push    word ptr 10
        push    ds
        push    offset nwritten
        call    DOSWRITE
        pop     cx
        pop     si
        push    word ptr 1              ; DosWrite( 1, text, len, &n )
        push    ds
        push    si
        push    cx
        push    ds
        push    offset nwritten
        call    DOSWRITE
        ret
say     ENDP

_end_of_code LABEL BYTE
MAINSEG ENDS

CODE32  SEGMENT
        ASSUME  CS:CODE32, DS:NOTHING, ES:NOTHING
        EXTRN   KEE_40:NEAR, KEE_41:NEAR
        EXTRN   _mac32_init:NEAR, _mac32_strategy:NEAR
IFDEF MAC32_FWFEED
        EXTRN   _mac32_fwinfo:NEAR, _mac32_fwfeed:NEAR
ENDIF
IFDEF MAC32_EXT
        EXTRN   _mac32_extpre:NEAR, _mac32_extnext:NEAR
ENDIF

;**************************************************************************
; c32_in: the 32-bit side of call32. On entry the 16:16 stack holds fn
; and a1 (upwards).
;**************************************************************************
c32_in::
        movzx   esp, sp
        movzx   ebp, bp
        mov     ax, DosFlatDS
        mov     ds, ax
        mov     es, ax
        call    KEE_41                  ; SS:ESP flat
        cld
        mov     eax, [esp]              ; fn
        mov     ecx, [esp+4]            ; a1
        mov     edx, offset FLAT:_mac32_card
        push    ecx
        push    edx
        cmp     eax, 1
        je      ci_init
IFDEF MAC32_FWFEED
        cmp     eax, 3
        je      ci_fwinfo
        cmp     eax, 4
        je      ci_fwfeed
ENDIF
IFDEF MAC32_EXT
        cmp     eax, 5
        je      ci_extpre
        cmp     eax, 6
        je      ci_extnext
ENDIF
        call    _mac32_strategy
        add     esp, 8
        jmp     ci_back
IFDEF MAC32_FWFEED
ci_fwinfo:
        call    _mac32_fwinfo
        add     esp, 8
        jmp     ci_back
ci_fwfeed:
        call    _mac32_fwfeed
        add     esp, 8
        jmp     ci_back
ENDIF
IFDEF MAC32_EXT
ci_extpre:
        call    _mac32_extpre
        add     esp, 8
        jmp     ci_back
ci_extnext:
        call    _mac32_extnext
        add     esp, 8
        jmp     ci_back
ENDIF
ci_init:
        call    _mac32_init
        add     esp, 8
        test    eax, eax
        jz      ci_back
        mov     edx, offset FLAT:_mac32_card
        mov     ecx, [edx+CARD_SVC]
        jecxz   ci_back
        push    eax
        push    edx
        call    dword ptr [ecx+SVC_UNREGISTER]
        add     esp, 4
        pop     eax
ci_back:
        push    eax
        call    KEE_40                  ; back to the 16:16 stack
        pop     eax
        jmp     far ptr c16_back

CODE32  ENDS

        END
