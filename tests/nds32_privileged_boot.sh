#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Execute the privileged/system opcode checks under qemu-system-nds32.
# Needs the Andes assembler/linker and a system-mode QEMU built for nds32.
# Prints the failure bitmask emitted over the AE3XX UART; all zeroes means
# every check passed.  The run is bounded because QEMU has no poweroff device.

set -eu

: "${NDS32_AS:=nds32le-linux-as}"
: "${NDS32_LD:=nds32le-linux-ld}"
: "${QEMU_SYSTEM:=qemu-system-nds32}"
: "${SECONDS_LIMIT:=20}"

src=$(dirname "$0")/nds32_privileged_boot.S
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

"$NDS32_AS" -march=v3 -mall-ext -mno-all-relax -o "$tmp/priv.o" "$src"
"$NDS32_LD" -Ttext=0xc000 -o "$tmp/priv.elf" "$tmp/priv.o"

set +e
output=$(timeout "$SECONDS_LIMIT" "$QEMU_SYSTEM" -M ae3xx -m 256M \
    -serial stdio -display none -kernel "$tmp/priv.elf" 2>&1)
rc=$?
set -e

printf '%s\n' "$output"
case "$output" in
    *NPRV000000*)
        echo "PASS: privileged opcode checks executed in system mode"
        exit 0
        ;;
esac
echo "FAIL: no zero failure mask (timeout rc=$rc)" >&2
exit 1
