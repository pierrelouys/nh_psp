TARGET = nhpsp
OBJS = src/main.o src/http.o src/nh.o src/json.o src/ui.o src/font.o src/reader.o src/image.o src/ca_bundle.o src/webp_impl.o src/diagnostics.o

INCDIR = src
DIRECT_WEBP_DIAGNOSTIC ?= 1
CFLAGS = -O2 -G0 -Wall -Wextra -std=c99 -fno-strict-aliasing -DNHPSP_DIRECT_WEBP_DIAGNOSTIC=$(DIRECT_WEBP_DIAGNOSTIC)
LIBS = -lintrafont -lpspgu -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -ljpeg -lpng -lgif -lz -lm

EXTRA_TARGETS = EBOOT.PBP
PSP_EBOOT_TITLE = NHPSP
PSP_EBOOT_ICON = NULL
PSP_EBOOT_PIC1 = NULL
PSP_EBOOT_SND0 = NULL

PSPSDK = $(shell psp-config --pspsdk-path)

include $(PSPSDK)/lib/build.mak
