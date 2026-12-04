CROSS_COMPILE ?= arm-linux-gnueabi-
CC            := $(CROSS_COMPILE)gcc
CFLAGS        := -O2 -Wall -Wextra -std=gnu11
LDFLAGS       := -static

TARGET        := photo-frame
SRCS          := main.c

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRCS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(SRCS)
	$(CROSS_COMPILE)strip $@
	@ls -lh $@

clean:
	rm -f $(TARGET)
