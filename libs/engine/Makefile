# engine/Makefile
include ../../.env

BUILD_DIR := ./build
SRCS := $(wildcard *.c)
OBJS := $(SRCS:%.c=$(BUILD_DIR)/%.o)
CONFIG_OBJ := $(BUILD_DIR)/ylc_config.o
OBJS += $(CONFIG_OBJ)
COMPILER_OPTIONS := -O3 -g -fPIC
COMPILER_OPTIONS += -MMD -MP
AUDIO_PROFILE ?= 0
ifeq ($(AUDIO_PROFILE),1)
    COMPILER_OPTIONS += -DYLC_AUDIO_PROFILE_BUILD
endif
PROFILE_STAMP := $(BUILD_DIR)/.audio-profile-$(AUDIO_PROFILE)
DEPS := $(OBJS:.o=.d)
RENDER_SRCS := render_split.c render_workers.c audio_profile.c audio_clock.c audio_affinity.c

ifeq ($(ASAN),1)
    COMPILER_OPTIONS += -fsanitize=address -fno-omit-frame-pointer \
                        -DYLC_CONFIG_WEAK
endif

ifeq ($(TSAN),1)
    COMPILER_OPTIONS += -fsanitize=thread -fno-omit-frame-pointer
endif

LDFLAGS := -lsoundio -lm -lsndfile -lfftw3 -lxml2

ifeq ($(ASAN),1)
    LDFLAGS += -fsanitize=address
endif

ifeq ($(TSAN),1)
    LDFLAGS += -fsanitize=thread
endif

ifeq ($(shell uname -s),Darwin)
    LDFLAGS += -lpthread
    FRAMEWORKS = -framework opengl \
                 -framework CoreMIDI \
                 -framework cocoa \
                 -framework CoreAudio \
                 -framework AudioToolbox \
                 -framework CoreFoundation
else
    LDFLAGS += -ldl -lstdc++ -lpthread
    FRAMEWORKS = -lasound
endif

COMPILER_OPTIONS += -I../../lang/ -I$(LIBXML2_PATH)/include/libxml2

CC ?= clang

SHARED_LIB_TARGET := $(BUILD_DIR)/libyalce_synth.so

.PHONY: all clean ylc_bindings test

all: $(SHARED_LIB_TARGET)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

# Recompile instrumented callers when switching modes without a clean.
$(PROFILE_STAMP): | $(BUILD_DIR)
	rm -f $(BUILD_DIR)/.audio-profile-*
	touch $@

$(addprefix $(BUILD_DIR)/,audio_profile.o audio_loop.o engine_core.o render_workers.o): $(PROFILE_STAMP)

# Build engine object files
$(BUILD_DIR)/%.o: %.c | $(BUILD_DIR)
	$(CC) $(COMPILER_OPTIONS) -c -o $@ $<

$(CONFIG_OBJ): ../../lang/config.c ../../lang/config.h | $(BUILD_DIR)
	$(CC) $(COMPILER_OPTIONS) -c -o $@ $<

-include $(DEPS)

ylc_bindings:
	@echo "engine bindings are currently curated in bindings/*.ylc"

# Build the shared library
$(SHARED_LIB_TARGET): $(OBJS)
	$(CC) $(if $(filter Darwin,$(shell uname -s)),-dynamiclib,-shared) -o $@ $^ $(LDFLAGS) $(FRAMEWORKS)
ifeq ($(shell uname -s),Darwin)
	install_name_tool -id @rpath/libyalce_synth.so $@
endif

test: | $(BUILD_DIR)
	$(CC) -g -I. -o $(BUILD_DIR)/test_audio_affinity test/test_audio_affinity.c -lpthread
	$(BUILD_DIR)/test_audio_affinity
	$(CC) -g -DYLC_AUDIO_PROFILE_BUILD -I. -o $(BUILD_DIR)/test_render_workers test/test_render_workers.c audio_profile.c audio_clock.c -lm -lpthread
	$(BUILD_DIR)/test_render_workers
	$(CC) -g -DYLC_AUDIO_PROFILE_BUILD -I. -o $(BUILD_DIR)/test_audio_profile test/test_audio_profile.c
	$(BUILD_DIR)/test_audio_profile
	$(CC) -g -I. -o $(BUILD_DIR)/test_audio_clock test/test_audio_clock.c -lpthread -lm
	$(BUILD_DIR)/test_audio_clock
	$(CC) -g -I. -I../../lang/ -o $(BUILD_DIR)/test_scheduling test/test_scheduling.c -lm -lpthread
	$(BUILD_DIR)/test_scheduling
	$(CC) -g -I. -I../../lang/ -o $(BUILD_DIR)/test_scheduler_invariants test/test_scheduler_invariants.c -lm -lpthread
	$(BUILD_DIR)/test_scheduler_invariants
	$(CC) -g -I. -o $(BUILD_DIR)/test_audio_loop_utils \
		test/test_audio_loop_utils.c audio_loop_utils.c -lsoundio -lm
	$(BUILD_DIR)/test_audio_loop_utils
	$(CC) -g -ffunction-sections -fdata-sections -I. -I../../lang/ \
		-o $(BUILD_DIR)/test_hw_inputs test/test_hw_inputs.c audio_loop_utils.c record_history.c $(RENDER_SRCS) \
		-Xlinker $(if $(filter Darwin,$(shell uname -s)),-dead_strip,--gc-sections) -lsoundio -lsndfile -lm -lpthread
	$(BUILD_DIR)/test_hw_inputs
	$(CC) -g -ffunction-sections -fdata-sections -I. -I../../lang/ \
		-o $(BUILD_DIR)/test_sf_selection test/test_sf_selection.c $(RENDER_SRCS) \
		-Xlinker $(if $(filter Darwin,$(shell uname -s)),-dead_strip,--gc-sections) -lsndfile -lm -lpthread
	$(BUILD_DIR)/test_sf_selection
	$(CC) -g -DYLC_AUDIO_PROFILE_BUILD -ffunction-sections -fdata-sections -I. -I../../lang/ \
		-o $(BUILD_DIR)/test_recorder test/test_recorder.c record_history.c $(RENDER_SRCS) \
		-Xlinker $(if $(filter Darwin,$(shell uname -s)),-dead_strip,--gc-sections) -lsndfile -lm -lpthread
	$(BUILD_DIR)/test_recorder

	$(CC) -g -ffunction-sections -fdata-sections -I. -I../../lang/ \
		-o $(BUILD_DIR)/test_record_history test/test_record_history.c \
		-Xlinker $(if $(filter Darwin,$(shell uname -s)),-dead_strip,--gc-sections) -lsndfile -lm -lpthread
	$(BUILD_DIR)/test_record_history

ifneq ($(shell uname -s),Darwin)
test: test_midi

.PHONY: test_midi test_midi_live
test_midi_live: | $(BUILD_DIR)
	$(CC) -g -I. -I../../lang/ -o $(BUILD_DIR)/test_midi_live \
		test/test_midi_live.c audio_clock.c -lasound -lpthread -lm
	$(BUILD_DIR)/test_midi_live

test_midi: | $(BUILD_DIR)
	$(CC) -g -Wall -Wextra -I. -o $(BUILD_DIR)/test_midi_sysex \
		test/test_midi_sysex.c -lasound
	$(BUILD_DIR)/test_midi_sysex
	$(CC) -g -I. -I../../lang/ -o $(BUILD_DIR)/test_midi_linux \
		test/test_midi_linux.c -lasound -lpthread -lm
	$(BUILD_DIR)/test_midi_linux
endif

audio_test: $(OBJS)
	$(CC) $(LDFLAGS) $(FRAMEWORKS) $(OBJS) -o $(BUILD_DIR)/engine_test
	$(BUILD_DIR)/engine_test

clean:
	rm -rf $(BUILD_DIR)
