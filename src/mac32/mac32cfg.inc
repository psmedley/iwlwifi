; mac32cfg.inc - IWLWIFI settings for src/mac32/mac32hdr.asm (0BSD): the device name is the
; GenMAC OID device the Wi-Fi tools open (\DEV\WRND32$)
MAC32_DEVNAME   equ     <'WRND32$ '>
; firmware files (interface 1.2): the template reads the files fw_name names, PROTMAN keeps them for mac32_init
MAC32_FIRMWARE  equ     1
; Resource Manager registration: an IDC call made by the template at INITCOMPLETE (see mac32hdr.asm); not in MAC32 1.2
MAC32_EXT       equ     1
; a line on the screen at INIT, after the name, once MAC32$ took the card
MAC32_BANNER    equ     <'Intel WiFi (iwlwifi), 32-bit driver'>
