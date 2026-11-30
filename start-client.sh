#!/bin/sh
set -eu

cd -- "$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)"
if [ ! -f tunnel.ini ]; then
    echo "Copy tunnel.example.ini to tunnel.ini next to this launcher and fill it in." >&2
    exit 2
fi

if [ -x ./tunnel ]; then
    exec ./tunnel join --config tunnel.ini
fi

program=./tunnel.exe
if [ ! -f "$program" ]; then
    program=./build/Release/tunnel.exe
fi
if [ ! -f "$program" ]; then
    echo "Place a Windows build (tunnel.exe and the EOS DLL) next to this launcher or in build/Release." >&2
    exit 2
fi
if ! command -v wine >/dev/null 2>&1; then
    echo "Wine is required to run the Windows build on Linux." >&2
    exit 2
fi
exec wine "$program" join --config tunnel.ini
