#!/bin/sh
# Puts ZZPlug's changed USB bridge on the A314's Raspberry Pi. Run it there:
#   sh install-bridge.sh          install (the old files are kept)
#   sh install-bridge.sh restore  put the old files back
# It replaces usbbridge.py and usb_protocol.py in /opt/a314, the USB bridge
# (usbhw) of A314 1.3 or newer, and restarts only the bridge.
set -e
D=${A314_DIR:-/opt/a314}
B=$D/before-zzplug
HERE=$(cd "$(dirname "$0")" && pwd)
FILES="usbbridge.py usb_protocol.py"
SUDO=; [ -w "$D" ] || SUDO=sudo

for f in $FILES; do
    [ -f "$D/$f" ] || { echo "No $D/$f here: install the A314 software's USB bridge first (A314 1.3, install-pi.sh)."; exit 1; }
done

if [ "$1" = restore ]; then
    [ -d "$B" ] || { echo "Nothing to restore: no $B."; exit 1; }
    for f in $FILES; do $SUDO cp -p "$B/$f" "$D/$f"; done
    $SUDO rm -r "$B"
    echo "The old USB bridge is back."
else
    for f in $FILES; do
        python3 -c "import ast,sys; ast.parse(open(sys.argv[1]).read())" "$HERE/$f" || { echo "$f is damaged, nothing changed."; exit 1; }
    done
    if grep -q USB_BULK_FLAG_POLL "$D/usbbridge.py"; then
        echo "This Pi's bridge already knows the WiFi poll: updating it."
    else                                    # a fresh A314 install: keep its files
        $SUDO mkdir -p "$B"
        for f in $FILES; do $SUDO cp -p "$D/$f" "$B/$f"; done
        echo "The old files are in $B."
    fi
    for f in $FILES; do
        $SUDO cp "$HERE/$f" "$D/$f.new"
        $SUDO chmod 755 "$D/$f.new"
        $SUDO mv "$D/$f.new" "$D/$f"
    done
    echo "The new USB bridge is installed."
fi
# Stop the running bridge; a314d starts it again when the Amiga next asks for
# it. a314d starts it with SIGTERM blocked, so a plain kill does nothing: KILL.
# [u] keeps the pattern from matching a command line that holds this path.
P="python.* $D/[u]sbbridge.py"
OLD=$(pgrep -f "$P" || true)
$SUDO pkill -KILL -f "$P" || true
sleep 1
for p in $OLD; do
    case $(ps -o stat= -p "$p") in ''|Z*) continue ;; esac     # gone, or only its entry is left
    echo "The old USB bridge still runs: restart the Pi to change to the new one."
    exit 1
done
echo "ZZPlug finds it again by itself within a few seconds."
