#!/bin/bash
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
GCC=$HOME/p7701-firmware-build/cross/armv5l-linux-musleabi-cross/bin/armv5l-linux-musleabi-gcc
READELF=$HOME/p7701-firmware-build/cross/armv5l-linux-musleabi-cross/bin/armv5l-linux-musleabi-readelf
CFLAGS="-O2 -Wall -Wextra -march=armv5te -mtune=arm926ej-s -mfloat-abi=soft -mtp=soft -marm -mno-unaligned-access -fno-pie -ffunction-sections -fdata-sections"
LDFLAGS="-static -no-pie -Wl,-no-pie -Wl,--build-id=none -Wl,-z,norelro -Wl,--gc-sections -Wl,--allow-multiple-definition"
"$GCC" $CFLAGS $LDFLAGS -o "$ROOT/dist/playerd" "$ROOT/src/gettp_kuser.s" "$ROOT/src/playerd.c"
"$READELF" -h "$ROOT/dist/playerd"
echo "-- interp --"
if "$READELF" -l "$ROOT/dist/playerd" | grep -q "Requesting program interpreter"; then
    echo FAIL
    exit 1
fi
echo none
ls -l "$ROOT/dist/playerd"
