#!/bin/sh
# Builds the vendored Media Engine custom-core library into a private prefix
# (no write access to the pspdev tree needed).
#   usage: build-me-core.sh <source dir> <prefix>
# Needs: pspdev toolchain (psp-gcc, psp-prxgen, psp-fixup-imports, psp-build-exports), cmake, xxd.
set -e
SRC=$(cd "$1" && pwd)
PREFIX=$2
mkdir -p "$PREFIX/lib" "$PREFIX/include/me-core-mapper/kernel"
PREFIX=$(cd "$PREFIX" && pwd)
if [ -z "$PSPDEV" ]; then PSPDEV=$(psp-config --pspdev-path); fi
export PSPDEV
for tool in cmake xxd psp-prxgen psp-fixup-imports psp-build-exports; do
    command -v $tool >/dev/null 2>&1 || { echo "build-me-core: '$tool' not found (see docs/WEBP-SPEED.md, Media Engine)"; exit 1; }
done
B="$SRC/build-psp"
mkdir -p "$B"
cd "$B"
cmake .. > cmake.log 2>&1 || { cat cmake.log; exit 1; }
make me-core me-core-lib
cp libme-core.a libme-core-lib.a "$PREFIX/lib/"
for h in "$SRC"/*.h; do
    case "$h" in *me-core-mapping.def.h) ;; *) cp "$h" "$PREFIX/include/me-core-mapper/" ;; esac
done
cp "$SRC"/kernel/*.h "$PREFIX/include/me-core-mapper/kernel/"
echo "build-me-core: installed to $PREFIX"
