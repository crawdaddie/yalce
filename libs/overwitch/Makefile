CC ?= cc
CFLAGS ?= -O2 -g
CPPFLAGS += -I/usr/local/include -I../../lang $(shell pkg-config --cflags jack samplerate)
CFLAGS += -std=gnu11 -Wall -Wextra -fPIC
LDLIBS := -L/usr/local/lib -loverwitch $(shell pkg-config --libs jack samplerate) -lpthread
ENGINE := ../../engine/build/libyalce_synth.so
RPATH := -Wl,-rpath,'$$ORIGIN/../../engine/build' -Wl,-rpath,/usr/local/lib

.PHONY: all test midi
all: liboverwitch_ylc.so midi

midi:
	$(MAKE) -C ../midi

$(ENGINE):
	$(MAKE) -C ../../engine

liboverwitch_ylc.so: Makefile overbridge.c overbridge.h stream.c stream.h $(ENGINE)
	$(CC) $(CPPFLAGS) $(CFLAGS) -shared -o $@ overbridge.c stream.c \
		-L../../engine/build -lyalce_synth $(LDLIBS) $(RPATH)

test: all
	$(MAKE) -C ../midi test
	$(CC) $(CPPFLAGS) $(CFLAGS) -o /tmp/yalce-overbridge-test test_overbridge.c \
		-L../../engine/build -lyalce_synth -lpthread -lm \
		-Wl,-rpath,'$(abspath ../../engine/build)'
	/tmp/yalce-overbridge-test
	$(CC) $(CPPFLAGS) $(CFLAGS) -o /tmp/yalce-dn2-stream-test test_stream.c \
		$(LDLIBS) -Wl,-rpath,/usr/local/lib
	/tmp/yalce-dn2-stream-test
	cd ../.. && build/ylc --test libs/overwitch/test_binding.ylc
	cd ../.. && build/ylc --test libs/midi/test_dn2_midi.ylc
	cd ../.. && python3 test/test_dn2_init.py
