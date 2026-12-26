#!/bin/bash
# Build the XNU loader as a freestanding AArch64 UEFI application.
set -e
cd "$(dirname "$0")"
# the iPhone's identity for XNU, from the device tree of the builder's own IPSW (not in the repository)
[ -f identity.h ] || ./mkidentity.sh
# Compile the identity configuration, using defaults for missing files.
# Polaris reads the phone serial at boot independently of HK_SERIAL.
CONF=${IDENTITY_CONF:-../devices/${DEVICE:-polaris}/identity.conf}
if [ -f "$CONF" ]; then
	./mkidentityconf.py "$CONF" > identity_conf.h.new
	mv identity_conf.h.new identity_conf.h
else
	echo "xnuloader/build.sh: no $CONF, using identity defaults. Polaris reads its serial at boot." >&2
	./mkidentityconf.py > identity_conf.h
fi

clang --target=aarch64-unknown-windows -ffreestanding -fno-builtin -fno-stack-protector -fshort-wchar \
  -mgeneral-regs-only -O1 -Wall -Wextra -Wno-unused-parameter -c loader.c -o loader.obj
# /base: UEFI loads an image at its preferred address when that is free. The PE default (0x140000000)
# is in the middle of the phone's largest block of RAM, which XNU needs in one piece.
lld-link /subsystem:efi_application /entry:efi_main /nodefaultlib /base:0xA1000000 /out:loader.efi loader.obj
ls -la loader.efi
