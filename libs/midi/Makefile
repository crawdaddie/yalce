CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -fPIC
ENGINE := ../../engine/build/libyalce_synth.so

.PHONY: all test
all: libdn2_midi.so

$(ENGINE):
	$(MAKE) -C ../../engine

libdn2_midi.so: dn2_midi.c $(ENGINE)
	$(CC) $(CFLAGS) -shared -o $@ dn2_midi.c -L../../engine/build -lyalce_synth \
		-Wl,-rpath,'$$ORIGIN/../../engine/build'

test: all
	$(CC) $(CFLAGS) -o /tmp/yalce-dn2-midi-test test_dn2.c
	/tmp/yalce-dn2-midi-test
