#!/bin/sh
# Usage: sudo ./install-dkms.sh
# Installe le module via DKMS (compilé et signé avec la clé MOK DKMS à chaque
# nouveau noyau) et le charge. Remplace load.sh pour un usage permanent.
set -e
cd "$(dirname "$0")"
V=0.1
rmmod supercamera 2>/dev/null || true
dkms remove supercamera/$V --all 2>/dev/null || true
rm -rf /usr/src/supercamera-$V
mkdir /usr/src/supercamera-$V
cp Makefile supercamera.c dkms.conf /usr/src/supercamera-$V/
dkms install supercamera/$V
modprobe supercamera
echo "OK:"; dkms status supercamera; ls /dev/video*
