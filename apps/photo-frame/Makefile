CROSS_COMPILE ?= arm-linux-gnueabi-
CC            := $(CROSS_COMPILE)gcc
CFLAGS        := -O2 -Wall -Wextra -std=gnu11 -Ithird_party
LDFLAGS       := -static -lm

TARGET        := photo-frame
SRCS          := main.c third_party/tjpgd.c third_party/pngle.c third_party/miniz.c

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRCS) third_party/stb_image.h third_party/tjpgd.h third_party/tjpgdcnf.h third_party/pngle.h
	$(CC) $(CFLAGS) -Wno-unused-function -o $@ $(SRCS) $(LDFLAGS)
	$(CROSS_COMPILE)strip $@
	@ls -lh $@

clean:
	rm -f $(TARGET)
