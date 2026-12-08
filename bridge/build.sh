#!/bin/bash
# Builds the Linux helper (t6feed) and the Windows stand-in DLL.
set -e
# --no-insert-timestamp: the same source builds the same bytes, so "tracker6
# status" can tell an out-of-date install from a rebuild.
cd "$(dirname "$0")"
# T6FEED_LDFLAGS: the release adds -static-libstdc++ -static-libgcc (needs only libc).
g++ -O2 -Wall -std=c++17 -o t6feed t6feed.cpp -ldl ${T6FEED_LDFLAGS:-}
x86_64-w64-mingw32-gcc -O2 -Wall -shared -o MediaCaptureClientLib.dll standin.c -lsetupapi -lwinmm -static -static-libgcc -Wl,--no-insert-timestamp
x86_64-w64-mingw32-gcc -O2 -Wall -shared -o t6camctl.dll t6camctl.c -lole32 -loleaut32 -luuid -lstrmiids -static -static-libgcc -Wl,--no-insert-timestamp
x86_64-w64-mingw32-gcc -O2 -Wall -municode -mwindows -o t6start.exe t6start.c -lsetupapi -static -static-libgcc -Wl,--no-insert-timestamp
echo "built: t6feed, MediaCaptureClientLib.dll, t6camctl.dll, t6start.exe"
