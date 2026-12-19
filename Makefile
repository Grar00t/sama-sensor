CC=gcc
CFLAGS=-O2 -std=gnu11 -Wall -D_POSIX_C_SOURCE=199309L -D_GNU_SOURCE
LISTENER_CFLAGS=-O2 -std=c11 -Wall -Wextra -Werror -Iinclude

.PHONY: all clean
all: live_sync listener_16k trb1_capture live_sys_c

live_sync: src/live_sync.c
	$(CC) $(CFLAGS) src/live_sync.c -o live_sync -lportaudio -lm

listener_16k: src/listener_16k.c include/niyah_vad.h include/tarab_udp.h
	$(CC) $(LISTENER_CFLAGS) src/listener_16k.c -o listener_16k -pthread -lportaudio -lm

trb1_capture: src/trb1_capture.c include/niyah_vad.h include/tarab_udp.h
	$(CC) $(LISTENER_CFLAGS) src/trb1_capture.c -o trb1_capture -pthread -lm

live_sys_c: src/live_sys.c
	$(CC) $(LISTENER_CFLAGS) src/live_sys.c -o live_sys_c -lm

clean:
	rm -f live_sync listener_16k trb1_capture live_sys_c
