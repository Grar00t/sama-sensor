CC=gcc
CFLAGS=-O2 -std=c11 -Wall
live_sync: src/live_sync.c
	$(CC) $(CFLAGS) src/live_sync.c -o live_sync -lportaudio -lm
clean:
	rm -f live_sync
