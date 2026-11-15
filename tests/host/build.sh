#!/bin/sh
# Host build of the image pipeline with PSP stubs.  usage: build.sh <src dir> <out binary>
# (a copy is compiled so the stub app.h wins over the real one)
set -e
SRC=$1; OUT=$2; HERE=$(cd "$(dirname "$0")" && pwd)
B=$(mktemp -d); mkdir -p $B/third_party $B/src
cp "$HERE/inc/third_party/tiny_webp.h" $B/third_party/
cp $SRC/image.c $B/src/
for f in me_host.c me_host.h vp8fast.c vp8fast.h vp8_tables.h imgscale.c imgscale.h mebump.h mecodec.c mecodec.h jpegfast.c jpegfast.h; do [ -f $SRC/$f ] && cp $SRC/$f $B/src/ || true; done
SRCS="$B/src/image.c"; [ -f $B/src/vp8fast.c ] && SRCS="$SRCS $B/src/vp8fast.c $B/src/imgscale.c $B/src/jpegfast.c $B/src/mecodec.c $B/src/me_host.c"
gcc -O2 -std=gnu99 ${EXTRA_CFLAGS:-} -Wall -Wextra -I"$HERE/inc" -I$B/src -o $OUT "$HERE/harness.c" $SRCS -lpng -lm -lpthread
