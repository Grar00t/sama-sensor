CC=gcc
CFLAGS=-O2 -std=gnu11 -Wall -D_POSIX_C_SOURCE=199309L -D_GNU_SOURCE
LISTENER_CFLAGS=-O2 -std=c11 -Wall -Wextra -Werror -Iinclude
TESTS=tests/test_udp tests/test_vad

.PHONY: all clean test
all: live_sync listener_16k trb1_capture live_sys_c

live_sync: src/live_sync.c
	$(CC) $(CFLAGS) src/live_sync.c -o live_sync -lportaudio -lm

listener_16k: src/listener_16k.c include/niyah_vad.h include/tarab_udp.h
	$(CC) $(LISTENER_CFLAGS) src/listener_16k.c -o listener_16k -pthread -lportaudio -lm

trb1_capture: src/trb1_capture.c include/niyah_vad.h include/tarab_udp.h
	$(CC) $(LISTENER_CFLAGS) src/trb1_capture.c -o trb1_capture -pthread -lm

live_sys_c: src/live_sys.c
	$(CC) $(LISTENER_CFLAGS) src/live_sys.c -o live_sys_c -lm

test: $(TESTS)
	./tests/test_udp
	./tests/test_vad

tests/test_udp: tests/test_udp.c include/tarab_udp.h
	$(CC) $(LISTENER_CFLAGS) tests/test_udp.c -o $@

tests/test_vad: tests/test_vad.c include/niyah_vad.h
	$(CC) $(LISTENER_CFLAGS) tests/test_vad.c -o $@ -lm

clean:
	rm -f live_sync listener_16k trb1_capture live_sys_c niyah_live_sync $(TESTS)

# Optional, not in `make all`: needs NATIVE's engine built (libniyah.a).
NIYAH_INC ?= /home/user/Projects/NATIVE/engine/include
NIYAH_LIB ?= /home/user/Projects/NATIVE/build/engine/libniyah.a
niyah_live_sync: src/niyah_live_sync.c include/tarab_udp.h
	$(CC) $(LISTENER_CFLAGS) -I$(NIYAH_INC) src/niyah_live_sync.c $(NIYAH_LIB) -lm -o $@
