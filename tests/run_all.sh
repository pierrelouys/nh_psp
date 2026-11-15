#!/bin/sh
# Host test suite. Needs gcc, python3 + Pillow + numpy, system libwebp, libpng-dev, ImageMagick.
# usage: tests/run_all.sh [old-harness-binary-for-PNG-comparison]
set -e
cd "$(dirname "$0")/.."
python3 tests/vp8_check.py
python3 tests/jpeg_check.py
python3 tests/scale_check.py
gcc -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined -std=gnu99 -o /tmp/nh_fuzz tests/fuzz.c src/vp8fast.c
mkdir -p /tmp/nh_fz && python3 - <<'PY'
import numpy as np
from PIL import Image
r=np.random.default_rng(9)
for i,(w,h,q) in enumerate([(97,61,30),(250,180,75),(333,301,95)]):
    y,x=np.mgrid[0:h,0:w]
    a=np.stack([128+90*np.sin(x/9+k)*np.cos(y/7)+r.normal(0,20,x.shape) for k in range(3)],-1)
    Image.fromarray(np.clip(a,0,255).astype(np.uint8)).save('/tmp/nh_fz/%d.webp'%i,'WEBP',quality=q,method=4)
PY
/tmp/nh_fuzz /tmp/nh_fz/*.webp
# the code that runs on the Media Engine: private arena, malloc forbidden
gcc -O2 -std=gnu99 -Wall -Wextra -Wno-unused-parameter -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc \
    -o /tmp/nh_mecodec tests/mecodec_driver.c src/mecodec.c src/vp8fast.c src/jpegfast.c src/imgscale.c -lm
tests/host/build.sh src /tmp/nh_harness_new
python3 tests/mecodec_check.py /tmp/nh_mecodec /tmp/nh_harness_new
python3 tests/pipeline_check.py /tmp/nh_harness_new ${1:+$1}
# host-simulated Media Engine: same mailbox protocol, a thread plays the ME
EXTRA_CFLAGS=-DNH_ME_SIMULATE tests/host/build.sh src /tmp/nh_harness_me
python3 tests/me_sim_check.py /tmp/nh_harness_new /tmp/nh_harness_me
