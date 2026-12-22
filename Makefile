include .env

BUILD_DIR := build

# Enable MIR-to-LLVM timing and cache counters at build time.
PROFILE_LOWERING ?= 0

LLVM := ${LLVM_PATH}
# Debug LLVM path (you can change this to your debug LLVM installation path)
DEBUG_LLVM := ~/projects/llvm-debug
# Use DEBUG_LLVM if the target is debug, otherwise use the default LLVM
ifeq ($(MAKECMDGOALS),debug)
    LLVM := $(DEBUG_LLVM)
endif

LLVM_VERSION := 21
LLVM_CONFIG := $(shell \
	for config in \
		"$(LLVM)/bin/llvm-config" \
		/usr/lib/llvm21/bin/llvm-config \
		/usr/lib/llvm-21/bin/llvm-config \
		"$$(command -v llvm-config-21 2>/dev/null)" \
		"$$(brew --prefix llvm@21 2>/dev/null)/bin/llvm-config" \
		"$$(command -v llvm-config 2>/dev/null)"; do \
		if [ -x "$$config" ] && "$$config" --version | grep -q '^$(LLVM_VERSION)[.]'; then \
			echo "$$config"; \
			break; \
		fi; \
	done)

ifeq ($(strip $(LLVM_CONFIG)),)
$(error LLVM 21 not found; install llvm@21 and rerun setup.sh)
endif
CC ?= clang
CXX ?= clang++

ASAN_FLAGS := -fsanitize=address -fno-omit-frame-pointer
TSAN_FLAGS := -fsanitize=thread -fno-omit-frame-pointer

# macOS-specific settings
READLINE_PREFIX := ${READLINE_PREFIX}

LANG_SRC_DIR := lang
LANG_SRCS := $(filter-out $(LANG_SRC_DIR)/y.tab.c $(LANG_SRC_DIR)/lex.yy.c, $(wildcard $(LANG_SRC_DIR)/*.c))

LANG_SRCS += $(wildcard $(LANG_SRC_DIR)/types/*.c)
LANG_SRCS += $(wildcard $(LANG_SRC_DIR)/mir/*.c)
LANG_SRCS += $(wildcard $(LANG_SRC_DIR)/llvm/*.c)
LANG_SRCS += $(wildcard $(LANG_SRC_DIR)/backend_llvm/*.c)
LANG_SRCS += $(wildcard $(LANG_SRC_DIR)/backend_llvm/coroutines/*.c)
LANG_SRCS += $(wildcard $(LANG_SRC_DIR)/runtime/*.c)
LANG_HEADERS := $(shell find $(LANG_SRC_DIR) -name '*.h')
PERSIST_SRC := libs/persistence/ylc_persist.c
PERSIST_OBJ := $(BUILD_DIR)/ylc_persist.o
PERSIST_MIR_SRC := libs/persistence/ylc_persist_mir.c
PERSIST_MIR_OBJ := $(BUILD_DIR)/ylc_persist_mir.o

# C++ sources for coroutine pass integration
LANG_CPP_SRCS := $(wildcard $(LANG_SRC_DIR)/backend_llvm/*.cpp)
CFLAGS := -I./lang 
CFLAGS += -I./gui -I${SDL2_PATH}/include -I${SDL2_PATH}/include/SDL2 -I${SDL2_TTF_PATH}/include
CFLAGS += -Wno-error=incompatible-pointer-types


CFLAGS += -I$(READLINE_PREFIX)/include
CFLAGS += -I./lang/backend_llvm
CFLAGS += -I./lang/runtime
CFLAGS += `$(LLVM_CONFIG) --cflags`
CFLAGS += -I`$(LLVM_CONFIG) --includedir`

# Optimize the compiler independently of the generated program.
ifneq ($(MAKECMDGOALS),debug)
    CFLAGS += -O2
endif

ifeq ($(ASAN),1)
    CFLAGS += $(ASAN_FLAGS)
endif

ifeq ($(TSAN),1)
    CFLAGS += $(TSAN_FLAGS)
endif

CFLAGS += -DYLC_RUNTIME_ARCHIVE=\"$(abspath $(BUILD_DIR)/libylc_runtime.a)\"

LLVM_BIN := $(shell $(LLVM_CONFIG) --bindir)
LTO_ARCHIVE := $(BUILD_DIR)/libylc_runtime_lto.a
CFLAGS += -DYLC_LLVM_BIN=\"$(LLVM_BIN)\" -DYLC_LTO_ARCHIVE=\"$(abspath $(LTO_ARCHIVE))\"

LANG_CC := $(CC) $(CFLAGS)
LANG_CC += -g
LANG_CC += -Wall

# C++ compiler for coroutine passes
LANG_CXX := $(CXX) $(CFLAGS)
LANG_CXX += -g
LANG_CXX += -Wall
LANG_CXX += -std=c++17

LANG_LD_FLAGS := -lm
LANG_LD_FLAGS += -L$(READLINE_PREFIX)/lib -lreadline

ifeq ($(shell uname -s),Darwin)
    LANG_LD_FLAGS += -Wl,-export_dynamic
else
    LANG_LD_FLAGS += -rdynamic
endif

LANG_CC += -DLLVM_BACKEND
LANG_LD_FLAGS += -L`$(LLVM_CONFIG) --libdir`
LANG_LD_FLAGS += `$(LLVM_CONFIG) --libs --cflags --ldflags core linker bitreader bitwriter analysis executionengine mcjit interpreter native`

ifeq ($(ASAN),1)
    LANG_LD_FLAGS += -fsanitize=address
endif

ifeq ($(TSAN),1)
    LANG_LD_FLAGS += -fsanitize=thread
endif

ifeq ($(MAKECMDGOALS),debug)
  LANG_LD_FLAGS += -lz -lzstd -lc++ -lc++abi -lncurses 
endif

LEX_FILE := $(LANG_SRC_DIR)/lex.l
YACC_FILE := $(LANG_SRC_DIR)/parser.y
LEX_OUTPUT := $(LANG_SRC_DIR)/lex.yy.c
YACC_OUTPUT := $(LANG_SRC_DIR)/y.tab.c $(LANG_SRC_DIR)/y.tab.h

# Ensure y.tab.c and lex.yy.c are built before any object files that depend on them
$(LANG_OBJS): $(YACC_OUTPUT) $(LEX_OUTPUT)

LANG_OBJS := $(LANG_SRCS:$(LANG_SRC_DIR)/%.c=$(BUILD_DIR)/%.o)
LANG_OBJS += $(BUILD_DIR)/y.tab.o $(BUILD_DIR)/lex.yy.o
LANG_CPP_OBJS := $(LANG_CPP_SRCS:$(LANG_SRC_DIR)/%.cpp=$(BUILD_DIR)/%.o)
LANG_OBJS += $(LANG_CPP_OBJS)
LANG_OBJS += $(PERSIST_OBJ)
LANG_OBJS += $(PERSIST_MIR_OBJ)
RANGE_SERVER_LANG_OBJS := $(filter-out $(BUILD_DIR)/main.o,$(LANG_OBJS))
RANGE_SERVER_SRC := tools/ylc_range_server.c
RANGE_SERVER_OBJ := $(BUILD_DIR)/tools/ylc_range_server.o
RANGE_SERVER_TARGET := $(BUILD_DIR)/tools/ylc_range_server
LSP_SERVER_SRC := tools/ylc_lsp_server.c
LSP_SERVER_OBJ := $(BUILD_DIR)/tools/ylc_lsp_server.o
LSP_SERVER_TARGET := $(BUILD_DIR)/tools/ylc_lsp_server
MIR_OPERAND_METADATA_TEST_SRC := test/test_mir_operand_metadata.c
MIR_OPERAND_METADATA_TEST_OBJ := $(BUILD_DIR)/test_mir_operand_metadata.o
MIR_OPERAND_METADATA_TEST_TARGET := $(BUILD_DIR)/test_mir_operand_metadata
JSON_C_CFLAGS := $(shell pkg-config --cflags json-c 2>/dev/null)
JSON_C_LIBS := $(shell pkg-config --libs json-c 2>/dev/null)

.PHONY: all asan tsan clean engine audio_jit gui gfx test wasm serve_docs engine_bindings cor range_server lsp_server test_range_server test_range_server_tool test_lsp_server test_mir_pipeline test_mir_operand_metadata sample_timing_test persistence_test

all: $(BUILD_DIR)/ylc lsp_server

$(LANG_OBJS): Makefile

persistence_test: $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Wextra -Ilang/runtime \
		test/test_persistence.c libs/persistence/ylc_persist.c \
		-o $(BUILD_DIR)/test_persistence
	$(BUILD_DIR)/test_persistence

asan:
	$(MAKE) ASAN=1 -B all

tsan:
	$(MAKE) TSAN=1 -B all

debug: all

engine:
	@echo "######### MAKE ENGINE------------"
	$(MAKE) -C libs/engine

audio_jit: engine
	@echo "######### MAKE AUDIO_JIT------------"
	$(MAKE) -C libs/audio_jit all build/frame_runtime.o

gui: 
	@echo "######### MAKE GUI------------"
	$(MAKE) -C libs/gui

gfx:
	@echo "######### MAKE GFX------------"
	$(MAKE) -C libs/gfx


$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)
	mkdir -p $(BUILD_DIR)/backend_llvm
	mkdir -p $(BUILD_DIR)/backend_llvm/coroutines
	mkdir -p $(BUILD_DIR)/types
	mkdir -p $(BUILD_DIR)/runtime
	mkdir -p $(BUILD_DIR)/tools
	mkdir -p $(BUILD_DIR)/mir
	mkdir -p $(BUILD_DIR)/llvm

# Define Linux-specific YACC flags
ifeq ($(shell uname -s),Linux)
    LINUX_YACC_FLAGS = -Wno-yacc
else
    LINUX_YACC_FLAGS =
endif
# Build lex and yacc output files
$(YACC_OUTPUT): $(YACC_FILE)
	bison --locations -yd $(YACC_FILE) -o $(LANG_SRC_DIR)/y.tab.c

$(LEX_OUTPUT): $(LEX_FILE)
	flex --header-file=$(LANG_SRC_DIR)/lex.yy.h -o $(LEX_OUTPUT) $(LEX_FILE)

# Build language object files
$(BUILD_DIR)/%.o: $(LANG_SRC_DIR)/%.c $(LANG_HEADERS) $(YACC_OUTPUT) $(LEX_OUTPUT) | $(BUILD_DIR)
	$(LANG_CC) -c -o $@ $<

$(PERSIST_OBJ): $(PERSIST_SRC) libs/persistence/ylc_persist.h | $(BUILD_DIR)
	$(LANG_CC) -c -o $@ $<

$(PERSIST_MIR_OBJ): $(PERSIST_MIR_SRC) libs/persistence/ylc_persist.h | $(BUILD_DIR)
	$(LANG_CC) -c -o $@ $<

# Recompile lowering when profiling changes, without a clean build.
.PHONY: force_profile_lowering
$(BUILD_DIR)/.profile-lowering: force_profile_lowering | $(BUILD_DIR)
	@test "`cat $@ 2>/dev/null`" = "$(PROFILE_LOWERING)" || printf '%s\n' '$(PROFILE_LOWERING)' > $@

$(BUILD_DIR)/llvm/lowering.o: $(LANG_SRC_DIR)/llvm/lowering.c $(BUILD_DIR)/.profile-lowering $(LANG_HEADERS) $(YACC_OUTPUT) $(LEX_OUTPUT) | $(BUILD_DIR)
	$(LANG_CC) -DYLC_PROFILE_LOWERING=$(PROFILE_LOWERING) -c -o $@ $<

# Build C++ object files for coroutine passes
$(BUILD_DIR)/%.o: $(LANG_SRC_DIR)/%.cpp $(LANG_HEADERS) | $(BUILD_DIR)
	$(LANG_CXX) -c -o $@ $<

$(RANGE_SERVER_OBJ): $(RANGE_SERVER_SRC) $(LANG_HEADERS) $(YACC_OUTPUT) $(LEX_OUTPUT) | $(BUILD_DIR)
	$(LANG_CC) -c -o $@ $<

$(LSP_SERVER_OBJ): $(LSP_SERVER_SRC) $(LANG_HEADERS) $(YACC_OUTPUT) $(LEX_OUTPUT) | $(BUILD_DIR)
	$(LANG_CC) $(JSON_C_CFLAGS) -c -o $@ $<

$(MIR_OPERAND_METADATA_TEST_OBJ): $(MIR_OPERAND_METADATA_TEST_SRC) $(LANG_HEADERS) $(YACC_OUTPUT) $(LEX_OUTPUT) | $(BUILD_DIR)
	$(LANG_CC) -c -o $@ $<

# Build the final executable (use C++ linker since we have C++ objects)
# Native scripts link only runtime code; LLVM remains a compiler dependency.
$(BUILD_DIR)/libylc_runtime.a: $(BUILD_DIR)/runtime/ylc_stdlib.o $(BUILD_DIR)/runtime/type_ids.o $(BUILD_DIR)/ht.o $(BUILD_DIR)/runtime/cor.o $(BUILD_DIR)/common.o $(PERSIST_OBJ) audio_jit
	$(AR) rcs $@ $(filter %.o,$^) libs/audio_jit/build/frame_runtime.o

# Keep bitcode separate so ordinary builds need no LTO tools.
LTO_SRCS := lang/runtime/ylc_stdlib.c lang/runtime/type_ids.c lang/ht.c lang/runtime/cor.c lang/common.c $(PERSIST_SRC) libs/audio_jit/audio_jit.c
LTO_OBJS := $(LTO_SRCS:%.c=$(BUILD_DIR)/lto/%.o)

.PHONY: runtime-lto
runtime-lto: $(LTO_ARCHIVE)

$(LTO_ARCHIVE): $(LTO_OBJS)
	$(LLVM_BIN)/llvm-ar rcs $@ $^

$(BUILD_DIR)/lto/libs/audio_jit/audio_jit.o: CFLAGS += -Ilibs/engine -O3 -DYLC_AUDIO_RUNTIME_ONLY
$(LTO_OBJS): $(BUILD_DIR)/lto/%.o: %.c $(YACC_OUTPUT) $(LEX_OUTPUT) | $(BUILD_DIR)
	mkdir -p $(@D)
	$(LLVM_BIN)/clang $(CFLAGS) -DLLVM_BACKEND -fPIC -flto=full -MMD -MP -c $< -o $@

-include $(LTO_OBJS:.o=.d)

$(BUILD_DIR)/ylc: $(LANG_OBJS) | $(BUILD_DIR)/libylc_runtime.a gui
	$(LANG_CXX) -o $@ $(LANG_OBJS) $(LANG_LD_FLAGS)
ifeq ($(shell uname -s),Darwin)
	otool -L $(BUILD_DIR)/ylc
else
	ldd $(BUILD_DIR)/ylc || true
endif

$(RANGE_SERVER_TARGET): $(RANGE_SERVER_OBJ) $(RANGE_SERVER_LANG_OBJS) | $(BUILD_DIR)
	$(LANG_CXX) -o $@ $(RANGE_SERVER_OBJ) $(RANGE_SERVER_LANG_OBJS) $(LANG_LD_FLAGS)

range_server: $(RANGE_SERVER_TARGET)

$(LSP_SERVER_TARGET): $(LSP_SERVER_OBJ) $(RANGE_SERVER_LANG_OBJS) | $(BUILD_DIR)
	$(LANG_CXX) -o $@ $(LSP_SERVER_OBJ) $(RANGE_SERVER_LANG_OBJS) $(LANG_LD_FLAGS) $(JSON_C_LIBS)

lsp_server: $(LSP_SERVER_TARGET)

$(MIR_OPERAND_METADATA_TEST_TARGET): $(MIR_OPERAND_METADATA_TEST_OBJ) $(RANGE_SERVER_LANG_OBJS) | $(BUILD_DIR)
	$(LANG_CXX) -o $@ $(MIR_OPERAND_METADATA_TEST_OBJ) $(RANGE_SERVER_LANG_OBJS) $(LANG_LD_FLAGS)

test_mir_operand_metadata: $(MIR_OPERAND_METADATA_TEST_TARGET)
	$(MIR_OPERAND_METADATA_TEST_TARGET)

$(BUILD_DIR)/test_mir_function_metadata: $(BUILD_DIR)/test_mir_function_metadata.o $(RANGE_SERVER_LANG_OBJS) | $(BUILD_DIR)
	$(LANG_CXX) -o $@ $^ $(LANG_LD_FLAGS)

$(BUILD_DIR)/test_mir_function_metadata.o: test/test_mir_function_metadata.c $(LANG_HEADERS) | $(BUILD_DIR)
	$(LANG_CC) -c $< -o $@

.PHONY: test_mir_function_metadata
test_mir_function_metadata: $(BUILD_DIR)/test_mir_function_metadata
	$(BUILD_DIR)/test_mir_function_metadata

$(BUILD_DIR)/test_mir_unit: $(BUILD_DIR)/test_mir_unit.o $(RANGE_SERVER_LANG_OBJS) | $(BUILD_DIR)
	$(LANG_CXX) -o $@ $^ $(LANG_LD_FLAGS)

$(BUILD_DIR)/test_mir_unit.o: test/test_mir_unit.c $(LANG_HEADERS) | $(BUILD_DIR)
	$(LANG_CC) -c $< -o $@

.PHONY: test_mir_unit
test_mir_unit: $(BUILD_DIR)/test_mir_unit
	$(BUILD_DIR)/test_mir_unit

$(BUILD_DIR)/test_mir_codec: $(BUILD_DIR)/test_mir_codec.o $(RANGE_SERVER_LANG_OBJS) | $(BUILD_DIR)
	$(LANG_CXX) -o $@ $^ $(LANG_LD_FLAGS)

$(BUILD_DIR)/test_mir_codec.o: test/test_mir_codec.c $(LANG_HEADERS) | $(BUILD_DIR)
	$(LANG_CC) -c $< -o $@

.PHONY: test_mir_codec
test_mir_codec: $(BUILD_DIR)/test_mir_codec
	$(BUILD_DIR)/test_mir_codec

.PHONY: test_rc_cache
.PHONY: test_type_hash
test_type_hash: | $(BUILD_DIR)
	$(CC) -g -Wall -Wextra -Ilang test/test_type_hash.c lang/types/type_hash.c -o $(BUILD_DIR)/test_type_hash
	$(BUILD_DIR)/test_type_hash

test_rc_cache: | $(BUILD_DIR)
	$(LANG_CC) -ffunction-sections -fdata-sections test/test_rc_cache.c lang/types/type_hash.c lang/ht.c lang/common.c -Xlinker $(if $(filter Darwin,$(shell uname -s)),-dead_strip,--gc-sections) -o $(BUILD_DIR)/test_rc_cache
	$(BUILD_DIR)/test_rc_cache

clean:
	rm -rf $(BUILD_DIR)
	rm -f $(LEX_OUTPUT) $(YACC_OUTPUT)
	$(MAKE) -C libs/engine clean
	$(MAKE) -C libs/gui clean
	$(MAKE) -C libs/gfx clean
	$(MAKE) -C libs/audio_jit clean

test:
	$(MAKE) -C test

.PHONY: test_synth_buffers
test_synth_buffers: $(BUILD_DIR)/ylc
	python3 test/test_synth_buffers.py

sample_timing_test: $(BUILD_DIR)/ylc
	bash test/test_sample_timing.sh

test_parse:
	$(MAKE) -C test test_parse

test_typecheck:
	$(MAKE) -C test test_typecheck

test_range_server:
	$(MAKE) -C test test_range_server

test_range_server_tool: range_server
	$(MAKE) -C test test_range_server_tool

test_lsp_server: lsp_server
	$(MAKE) -C test test_lsp_server_tool

test_scripts:
	$(MAKE) -C test test_scripts

test_mir_pipeline:
	$(MAKE) -C test test_mir_pipeline

wasm:
	./build_wasm.sh
	cp lang/backend_wasm/wasm.js docs/web/wasm.js

serve_docs:
	$(MAKE) -C docs dev

audio_test:
	$(MAKE) -C libs/engine audio_test

# Jupyter kernel setup and installation
KERNEL_DIR := dev/kernel
VENV_DIR := $(KERNEL_DIR)/.venv

.PHONY: kernel-venv kernel-install kernel-uninstall kernel-clean wasm

# Create a Python virtual environment for the kernel
kernel-venv:
	@echo "Creating virtual environment for YLC kernel..."
	cd $(KERNEL_DIR) && python -m venv .venv
	@echo "Installing kernel dependencies..."
	cd $(KERNEL_DIR) && . .venv/bin/activate && pip install -e .

kernel-install: kernel-venv all
	@echo "Installing YLC kernel in Jupyter..."
	cd $(KERNEL_DIR) && . .venv/bin/activate && python -m ylc_kernel.install install --ylc-path $(shell pwd)/$(BUILD_DIR)/ylc --user
	@echo "YLC kernel installed successfully. Use 'jupyter lab' to start Jupyter."

# Uninstall the YLC kernel from Jupyter
kernel-uninstall:
	@echo "Uninstalling YLC kernel from Jupyter..."
	cd $(KERNEL_DIR) && . .venv/bin/activate && python -m ylc_kernel.install uninstall

# Clean up kernel installation files
kernel-clean: kernel-uninstall
	@echo "Cleaning up kernel files..."
	rm -rf $(VENV_DIR)
	rm -rf $(KERNEL_DIR)/*

# Combined target to build YLC and install the kernel
jupyter: $(BUILD_DIR)/ylc kernel-install
	@echo "YLC and Jupyter kernel setup complete."

$(BUILD_DIR)/test_module_abi: $(BUILD_DIR)/test_module_abi.o $(RANGE_SERVER_LANG_OBJS) | $(BUILD_DIR)
	$(LANG_CXX) -o $@ $^ $(LANG_LD_FLAGS)

$(BUILD_DIR)/test_module_abi.o: test/test_module_abi.c $(LANG_HEADERS) | $(BUILD_DIR)
	$(LANG_CC) -c $< -o $@

.PHONY: test_module_abi
test_module_abi: $(BUILD_DIR)/test_module_abi $(BUILD_DIR)/test_mir_codec
	$(BUILD_DIR)/test_module_abi
