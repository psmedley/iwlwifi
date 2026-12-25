; mac32cfg.inc - IWLWIFI settings for src/mac32/mac32hdr.asm (0BSD): the device name is the
; GenMAC OID device the Wi-Fi tools open (\DEV\WRND32$)
MAC32_DEVNAME   equ     <'WRND32$ '>
; boot-time firmware: a helper device in front of it feeds the firmware files read at INIT (see mac32hdr.asm)
MAC32_FWFEED    equ     1
MAC32_HLPNAME   equ     <'IWLHLP$ '>
; MSI (ACPI.PSD) and Resource Manager registration: IDC calls made by the template at INITCOMPLETE (see mac32hdr.asm)
MAC32_EXT       equ     1
