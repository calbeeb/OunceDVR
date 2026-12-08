#!/usr/bin/env sh
set -eu

CC="${CC:-cc}"
PKG="${PKG_CONFIG:-pkg-config}"

if ! command -v "$PKG" >/dev/null 2>&1; then
    echo "Error: pkg-config not found. Install pkgconf / pkg-config first." >&2
    exit 1
fi

CFLAGS="-O2 -std=c11 -Wall -Wextra"
LIBS="-lm"

SDL_CFLAGS="$($PKG --cflags sdl2)"
SDL_LIBS="$($PKG --libs sdl2)"
FF_CFLAGS="$($PKG --cflags libavcodec libavutil libswscale)"
FF_LIBS="$($PKG --libs libavcodec libavutil libswscale)"

USB_CFLAGS=""
USB_LIBS=""
if $PKG --exists libusb-1.0; then
    USB_CFLAGS="-DHAVE_LIBUSB=1 $($PKG --cflags libusb-1.0)"
    USB_LIBS="$($PKG --libs libusb-1.0)"
    echo "Building OunceDVR (Wi-Fi/LAN + USB-C)..."
else
    echo "Building OunceDVR (Wi-Fi/LAN only; install libusb-1.0 for USB-C)..."
fi

# shellcheck disable=SC2086
"$CC" $CFLAGS $SDL_CFLAGS $FF_CFLAGS $USB_CFLAGS \
    OunceDVR.c \
    $SDL_LIBS $FF_LIBS $USB_LIBS $LIBS \
    -o OunceDVR

echo "Done! Run: ./OunceDVR"
