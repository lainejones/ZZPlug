#!/bin/sh
# dist.sh - stage the release package in dist/ZZPlug (+ ZZPlug.info).
# Build first (build.ps1); the .lha is made on an Amiga from this tree, so the
# files get real protection bits. GPL-3.0-or-later, see LICENSE.
set -e
cd "$(dirname "$0")"
VER=$(sed -n 's/.*\$VER: ZZPlug \([0-9.]*\).*/\1/p' src/zzplug.c | head -1)
[ -n "$VER" ] || { echo "dist.sh: no version in src/zzplug.c" >&2; exit 1; }
D=dist/ZZPlug

# refuse to package a binary older than its sources (a forgotten build)
for f in out/ZZPlug out/ZZPlugPrefs out/ZZWiFi out/JoyTest out/KeyTest; do
    [ -f "$f" ] || { echo "dist.sh: missing $f - run build.ps1" >&2; exit 1; }
    if [ -n "$(find src -newer "$f" \( -name '*.c' -o -name '*.h' \) | head -1)" ]; then
        echo "dist.sh: $f is older than its sources - run build.ps1" >&2; exit 1
    fi
done

# Realtek's WiFi firmware: kept in firmware/ (not in git), shipped unchanged
# with its licence, as the licence allows
for f in firmware/rtl8712u.bin firmware/LICENCE.rtlwifi-firmware.txt; do
    [ -f "$f" ] || { echo "dist.sh: missing $f (see firmware/README.txt)" >&2; exit 1; }
done
echo "6e84ec69c300b0182c9bc8fa41e88281eeb04013c4a34c341748052c3c6a9d3d  firmware/rtl8712u.bin" | sha256sum -c --quiet - ||
    { echo "dist.sh: firmware/rtl8712u.bin is not the expected file" >&2; exit 1; }

# only the staged drawer: notes and built .lha/.adf in dist/ stay
rm -rf dist/ZZPlug dist/ZZPlug.info
mkdir -p $D/C $D/Prefs $D/Tools $D/Devs/ZZPlug
cp out/ZZPlug           $D/C/
cp out/ZZPlugPrefs out/ZZWiFi $D/Prefs/
cp out/JoyTest out/KeyTest $D/Tools/
sed "s/@VER@/$VER/" dist-src/Install_ZZPlug > $D/Install_ZZPlug
sed "s/@VER@/$VER/" dist-src/README > $D/README
cp LICENSE              $D/
# the Pi's USB bridge with what WiFi needs (the copy the host test runs)
mkdir -p $D/Pi
for f in usbbridge.py usb_protocol.py; do tr -d '\r' < test/a314bridge/bulkpoll/$f > $D/Pi/$f; done
tr -d '\r' < dist-src/Pi/install-bridge.sh > $D/Pi/install-bridge.sh
tr -d '\r' < dist-src/Pi/README > $D/Pi/README
cp test/a314bridge/upstream/LICENSE-CC0 $D/Pi/
cp firmware/rtl8712u.bin firmware/LICENCE.rtlwifi-firmware.txt $D/Devs/ZZPlug/

# icons: the committed .info files, copied as they are
I=icons
cp $I/Install_ZZPlug.info $I/README.info $D/
cp $I/ZZPlugPrefs.info $I/ZZWiFi.info $D/Prefs/
cp $I/ZZPlug.info       dist/ZZPlug.info


echo "ZZPlug $VER:"
find dist -type f | sort
