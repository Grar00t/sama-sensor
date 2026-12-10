CC=gcc
CFLAGS=-O2 -std=gnu11 -Wall -D_POSIX_C_SOURCE=199309L -D_GNU_SOURCE
live_sync: src/live_sync.c
	$(CC) $(CFLAGS) src/live_sync.c -o live_sync -lportaudio -lm
clean:
	rm -f live_sync
