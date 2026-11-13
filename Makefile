# NHPSP
#   make             standalone EBOOT.PBP (what CI ships)
#   make PSPLINK=1   unencrypted PRX for PSPLink (see docs/psplink.md)
#
# Both modes share the same object files (the data directory is picked at
# runtime in src/paths.c), so only the final link differs. The PSPLink output
# has its own name so switching modes can never leave a stale ELF behind.
TARGET = nhpsp
OBJS = src/main.o src/http.o src/nh.o src/json.o src/ui.o src/font.o src/reader.o src/image.o src/ca_bundle.o src/webp_impl.o src/paths.o src/net.o src/timefix.o src/favorites.o src/settings.o src/diag.o

INCDIR = src
CFLAGS = -O2 -G0 -Wall -Wextra -std=c99 -fno-strict-aliasing -fno-builtin-malloc -fno-builtin-realloc -fno-builtin-free -MMD -MP
LIBS = -lintrafont -lpspgu -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -ljpeg -lpng -lgif -lz -lm -lpsprtc -lpsppower

ifeq ($(PSPLINK),1)
TARGET = nhpsp-psplink
BUILD_PRX = 1
else
EXTRA_TARGETS = EBOOT.PBP
PSP_EBOOT_TITLE = NHPSP
PSP_EBOOT_ICON = NULL
PSP_EBOOT_PIC1 = NULL
PSP_EBOOT_SND0 = NULL
endif
EXTRA_CLEAN = nhpsp-psplink.elf nhpsp-psplink.prx $(OBJS:.o=.d)

# libc time() is broken here (see src/timefix.c); route every caller to the RTC.
LDFLAGS += -Wl,--wrap=time

PSPSDK = $(shell psp-config --pspsdk-path)

include $(PSPSDK)/lib/build.mak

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
