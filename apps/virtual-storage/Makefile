CC = $(CROSS_COMPILE)gcc
CFLAGS = -std=gnu11 -O2 -Wall -Wextra -Werror -D_FILE_OFFSET_BITS=64
virtual-storage: server.c
	$(CC) $(CFLAGS) -static -s -o $@ $<
