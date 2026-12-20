#!/bin/sh
# Host test of the software AES-128-CCMP RX decryptor (IEEE 802.11i Annex M.6.2 vector + QoS broadcast ARP +
# tamper/error checks). Compiles the real functions out of src/wlan/sta.c (CCMP_PURE_BEGIN..CCMP_PURE_END).
set -e
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
awk '/CCMP_PURE_BEGIN/{p=1;next} /CCMP_PURE_END/{p=0} p' "$here/../../src/wlan/sta.c" > "$tmp/block.inc"
cp "$here/test.c" "$tmp/test.c"
gcc -Wall -Wextra -Werror -I"$tmp" -o "$tmp/t" "$tmp/test.c"
"$tmp/t"
