#!/bin/sh
# Builds t6cam.sys, the Tracker 6 camera-interface driver for Wine (see t6cam.c).
# Needs the mingw-w64 cross compiler and its DDK headers
# (Fedora: mingw64-gcc mingw64-headers; Debian/Ubuntu: gcc-mingw-w64-x86-64).
# Install: copy t6cam.inf to drive_c/windows/inf/ and t6cam.sys to
# drive_c/windows/system32/drivers/ in the prefix.
set -e
cd "$(dirname "$0")"
CC=${CC:-x86_64-w64-mingw32-gcc}
DDK=$($CC -print-sysroot 2>/dev/null)/mingw/include/ddk
[ -f "$DDK/ntddk.h" ] || DDK=/usr/x86_64-w64-mingw32/sys-root/mingw/include/ddk
[ -f "$DDK/ntddk.h" ] || DDK=/usr/x86_64-w64-mingw32/include/ddk
$CC -O2 -Wall -I"$DDK" -nostdlib -nostartfiles -shared \
    -Wl,--subsystem,native -Wl,--entry,DriverEntry -Wl,--image-base,0x10000 -Wl,--no-insert-timestamp \
    -o t6cam.sys t6cam.c -lntoskrnl -lhal
echo "built: t6cam.sys"
