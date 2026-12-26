#!/usr/bin/env bash
set -euo pipefail
export ADB_LIBUSB=0
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN="$SCRIPT_DIR/build/arcs-mini3-herdr.bin"

if [ ! -f "$BIN" ]; then
    echo "ERROR: $BIN not found. Run 'bash build.sh' first."
    exit 1
fi

SERIAL=$(adb devices | awk 'NR>1 && $2=="device" {print $1; exit}')
if [ -z "$SERIAL" ]; then
    echo "ERROR: No ADB device found."
    exit 1
fi

if [[ "$SERIAL" != BOOT-* ]]; then
    echo "[1/3] Entering recovery from $SERIAL..."
    adb -s "$SERIAL" shell recovery || true
    BOOT_SERIAL=""
    for i in $(seq 1 30); do
        BOOT_SERIAL=$(adb devices | awk 'NR>1 && $2=="device" && $1 ~ /^BOOT-/ {print $1; exit}')
        if [ -n "$BOOT_SERIAL" ]; then
            break
        fi
        sleep 1
    done
    if [ -z "$BOOT_SERIAL" ]; then
        echo "ERROR: Timed out waiting for BOOT-* device"
        adb devices -l
        exit 1
    fi
else
    BOOT_SERIAL="$SERIAL"
fi

echo "[2/3] Flashing $BIN -> /RAW/NAND/600000 on $BOOT_SERIAL..."
adb -s "$BOOT_SERIAL" push "$BIN" /RAW/NAND/600000

echo "[3/3] Restarting board..."
adb -s "$BOOT_SERIAL" shell reboot hard || adb -s "$BOOT_SERIAL" reboot || true
echo "DONE"
