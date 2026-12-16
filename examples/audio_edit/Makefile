gui = ../../libs/gui
imgui = $(gui)/vendor/imgui
packages = sdl3 sndfile soxr

overwitch := $(wildcard /usr/local/include/overwitch.h /usr/include/overwitch.h)
ifneq ($(overwitch),)
ow_flags = -DEDIT_OVERWITCH -L/usr/local/lib -loverwitch -Wl,-rpath,/usr/local/lib
endif

libedit_audio.so: Makefile editor.cpp timeline.h dn2.h scarlett.h capture.h monitor.h history.h ../../engine/node.h ../../engine/sf_buffer.h $(imgui)/misc/cpp/imgui_stdlib.cpp $(gui)/libgui_imgui.so | audio_jit
	$(CXX) -std=c++17 -O3 -Wall -Wextra -fPIC -shared -I$(imgui) $(filter %.cpp,$^) \
		-L../../engine/build -lyalce_synth -lsoundio -Wl,-rpath,'$$ORIGIN/../../engine/build' \
		-L$(gui) -lgui_imgui -Wl,-rpath,'$$ORIGIN/$(gui)' \
		$(shell pkg-config --cflags --libs $(packages)) $(ow_flags) -o $@

$(gui)/libgui_imgui.so:
	$(MAKE) -C $(gui) imgui

.PHONY: audio_jit native test
audio_jit:
	$(MAKE) -C ../.. audio_jit

native: libedit_audio.so
	$(MAKE) -C ../.. build/ylc
	$(MAKE) -C ../../libs/audio_jit build/frame_runtime.o
	mkdir -p build
	cd ../.. && build/ylc -O3 --verify-ir --emit-obj examples/audio_edit/build/editor.o examples/audio_edit/editor.ylc
	$(CC) -O3 -Wno-error=incompatible-pointer-types main.c build/editor.o \
		../../lang/runtime/ylc_stdlib.c ../../lang/common.c \
		../../libs/audio_jit/build/frame_runtime.o -L. -ledit_audio -L../../engine/build -lyalce_synth \
		-Wl,-rpath,'$$ORIGIN/..:$$ORIGIN/../../../engine/build' -lsndfile -lm -o build/editor

test: native
	EDIT_OVERWITCH="$(overwitch)" python3 test.py
