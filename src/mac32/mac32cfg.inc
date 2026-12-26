; mac32cfg.inc - IWLWIFI settings for src/mac32/mac32hdr.asm (0BSD): the device name is the
; GenMAC OID device the Wi-Fi tools open (\DEV\WRND32$)
MAC32_DEVNAME   equ     <'WRND32$ '>
; boot-time firmware: a helper device in front of it feeds the firmware files read at INIT (see mac32hdr.asm)
MAC32_FWFEED    equ     1
MAC32_HLPNAME   equ     <'IWLHLP$ '>
; MSI (ACPI.PSD) and Resource Manager registration: IDC calls made by the template at INITCOMPLETE (see mac32hdr.asm)
MAC32_EXT       equ     1
; a line on the screen at INIT, after the name, once MAC32$ took the card (interface 1.1 template)
MAC32_BANNER    equ     <'Intel WiFi (iwlwifi), 32-bit driver'>
