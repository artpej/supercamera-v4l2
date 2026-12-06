#!/bin/sh
# Usage: sudo ./load.sh   — signe (Secure Boot, clé MOK DKMS) et charge le module.
set -e
cd "$(dirname "$0")"
K=$(uname -r)
SIGN=/usr/lib/linux-kbuild-${K%%+*}+deb13/scripts/sign-file
[ -x "$SIGN" ] || SIGN=$(ls /usr/lib/linux-kbuild-*/scripts/sign-file | tail -1)
make
"$SIGN" sha256 /var/lib/dkms/mok.key /var/lib/dkms/mok.pub supercamera.ko
modprobe videodev; modprobe videobuf2-vmalloc
rmmod supercamera 2>/dev/null || true
insmod ./supercamera.ko
echo "chargé:"; dmesg | tail -5
