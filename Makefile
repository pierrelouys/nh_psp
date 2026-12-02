# NHPSP
# Use all available host cores for local/CI builds.
NPROC ?= $(shell nproc 2>/dev/null || echo 1)
MAKEFLAGS += -j$(NPROC)

#   make             standalone EBOOT.PBP (what CI ships)
#   make PSPLINK=1   unencrypted PRX for PSPLink (see docs/psplink.md)
#
# Both modes share the same object files (the data directory is picked at
# runtime in src/paths.c), so only the final link differs. The PSPLink output
# has its own name so switching modes can never leave a stale ELF behind.
TARGET = nhpsp
OBJS = src/main.o src/http.o src/nh.o src/json.o src/ui.o src/font.o src/naga10_data.o src/naga10_map.o src/reader.o src/image.o src/ca_bundle.o src/ca_core.o src/route.o src/webp_impl.o src/vp8fast.o src/imgscale.o src/jpegfast.o src/mecodec.o src/me_host.o src/paths.o src/net.o src/timefix.o src/favorites.o src/settings.o src/diag.o src/memprof.o src/memory.o src/search_history.o

# Logging default for a fresh settings.txt: 1 = on, 0 = off (build.sh release passes 0).
NH_LOG_DEFAULT ?= 1

INCDIR = src
CFLAGS = -O2 -G0 -Wall -Wextra -std=c99 -fno-strict-aliasing -fno-builtin-malloc -fno-builtin-realloc -fno-builtin-free -MMD -MP -DNH_LOG_DEFAULT=$(NH_LOG_DEFAULT)
LIBS = -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -ljpeg -lpng -lgif -lz -lm -lpspgu -lpspjpeg -lpsppower

ifeq ($(PSPLINK),1)
TARGET = nhpsp-psplink
BUILD_PRX = 1
else
EXTRA_TARGETS = EBOOT.PBP
PSP_EBOOT_TITLE = NHPSP
PSP_EBOOT_ICON = ICON0.png
PSP_EBOOT_PIC1 = NULL
PSP_EBOOT_SND0 = NULL
endif
EXTRA_CLEAN = $(ME_PREFIX) $(ME_DIR)/build-psp nhpsp-psplink.elf nhpsp-psplink.prx $(OBJS:.o=.d)

# libc time() is broken here (see src/timefix.c); route every caller to the RTC.
LDFLAGS += -Wl,-Map=nhpsp.map -Wl,--wrap=time -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=free

# Request the expanded PSP user-memory mode in PARAM.SFO by default.
# Can be overridden explicitly with `make PSP_LARGE_MEMORY=0`.
PSP_LARGE_MEMORY ?= 1

# Media Engine decode offload (custom firmware only; the app falls back to the
# CPU at runtime when the ME cannot be used). `make ME_DECODE=0` builds without it.
ME_DECODE ?= 1
ME_DIR = third_party/psp-media-engine-custom-core
ME_PREFIX = third_party/me-core-install
ifeq ($(ME_DECODE),1)
CFLAGS += -DNH_USE_ME=1 -I$(ME_PREFIX)/include
LDFLAGS += -L$(ME_PREFIX)/lib
LIBS := -lme-core -lme-core-lib $(LIBS)
endif

PSPSDK = $(shell psp-config --pspsdk-path)

include $(PSPSDK)/lib/build.mak

# Build date, time and timezone, printed as the first line of nhpsp.log. Regenerated on every make run
# (only when the text changes), so diag.o is rebuilt and relinked with the current stamp.
.PHONY: FORCE
FORCE:
src/build_stamp.h: FORCE
	@printf '#define NH_BUILD_STAMP "%s"\n' "$$(date '+%Y-%m-%d %H:%M:%S %Z (UTC%z)')" > $@.tmp; \
	if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv $@.tmp $@; fi
src/diag.o: src/build_stamp.h

ifeq ($(ME_DECODE),1)
# Builds the vendored Media Engine custom-core library into a private prefix (no write access to the
# pspdev tree needed). Needs: pspdev toolchain (psp-prxgen, psp-fixup-imports, psp-build-exports), cmake, xxd.
ME_DIR_ABS = $(abspath $(ME_DIR))
ME_PREFIX_ABS = $(abspath $(ME_PREFIX))
$(ME_PREFIX)/lib/libme-core.a:
	@for tool in cmake xxd psp-prxgen psp-fixup-imports psp-build-exports; do \
		command -v $$tool >/dev/null 2>&1 || { echo "ME core build: '$$tool' not found"; exit 1; }; \
	done
	mkdir -p $(ME_PREFIX_ABS)/lib $(ME_PREFIX_ABS)/include/me-core-mapper/kernel $(ME_DIR_ABS)/build-psp
	cd $(ME_DIR_ABS)/build-psp && PSPDEV="$${PSPDEV:-$$(psp-config --pspdev-path)}" && export PSPDEV && \
		{ cmake .. > cmake.log 2>&1 || { cat cmake.log; exit 1; }; } && \
		$(MAKE) -j$(NPROC) me-core me-core-lib && \
		cp libme-core.a libme-core-lib.a $(ME_PREFIX_ABS)/lib/
	for h in $(ME_DIR_ABS)/*.h; do \
		case "$$h" in *me-core-mapping.def.h) ;; *) cp "$$h" $(ME_PREFIX_ABS)/include/me-core-mapper/ ;; esac; \
	done
	cp $(ME_DIR_ABS)/kernel/*.h $(ME_PREFIX_ABS)/include/me-core-mapper/kernel/
src/me_host.o: $(ME_PREFIX)/lib/libme-core.a
# the ME headers use the plain `asm` keyword
src/me_host.o: CFLAGS += -std=gnu99
nhpsp.elf nhpsp-psplink.elf: $(ME_PREFIX)/lib/libme-core.a
endif

# tiny_webp.h is not stored in the repo. CI copies it in before building; for
# local builds it is fetched on first use.
TINY_WEBP_URL ?= https://raw.githubusercontent.com/justus2510/tiny-webp/master/tiny_webp.h
third_party/tiny_webp.h:
	mkdir -p third_party
	curl -fsSL $(TINY_WEBP_URL) -o $@.tmp
	mv $@.tmp $@
src/image.o src/webp_impl.o: third_party/tiny_webp.h

# Rebuild objects when app.h (or any header) changes.
-include $(OBJS:.o=.d)
