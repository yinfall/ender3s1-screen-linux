CROSS_COMPILE ?= arm-linux-gnueabi-
CC            := $(CROSS_COMPILE)gcc
CFLAGS        := -O2 -Wall -Wextra -std=gnu11 -Ithird_party -Ithird_party/libjpeg
LDFLAGS       := -static -lm

TARGET        := photo-frame
LIBJPEG       := third_party/libjpeg/libjpeg.a
SRCS          := main.c third_party/pngle.c third_party/miniz.c

.PHONY: all clean

all: $(TARGET)

$(LIBJPEG):
	./build_libjpeg.sh

$(TARGET): $(SRCS) $(LIBJPEG) third_party/stb_image.h third_party/pngle.h
	$(CC) $(CFLAGS) -Wno-unused-function -o $@ $(SRCS) $(LIBJPEG) $(LDFLAGS)
	$(CROSS_COMPILE)strip $@
	@ls -lh $@

clean:
	rm -f $(TARGET)
