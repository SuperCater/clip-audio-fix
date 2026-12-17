#!/bin/sh
set -e
cd "$(dirname "$0")"
x86_64-w64-mingw32-gcc -O2 -s -Wall -Wextra -D__USE_MINGW_ANSI_STDIO=1 -shared -o clipaudio.dll clipaudio.c -lole32 -static-libgcc -Wl,--no-insert-timestamp
sha256sum clipaudio.dll
