include ../../.env

CC ?= clang
CXX ?= clang++
LLVM        = ${LLVM_PATH}
LLVM_VERSION = 21
LLVM_CONFIG = $(shell \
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

CFLAGS  = -Wall -Wextra -fPIC -g

ifeq ($(ASAN),1)
    CFLAGS += -fsanitize=address -fno-omit-frame-pointer
endif

ifeq ($(TSAN),1)
    CFLAGS += -fsanitize=thread -fno-omit-frame-pointer
endif
CFLAGS += -I../../lang
CFLAGS += -I../../lang/backend_llvm
CFLAGS += `$(LLVM_CONFIG) --cflags`

# Suppress warnings from unused Yalce include surface
CFLAGS += -Wno-unused-parameter -Wno-unused-function

LDFLAGS   = -shared
LDFLAGS  += -L`$(LLVM_CONFIG) --libdir`
LDFLAGS  += `$(LLVM_CONFIG) --ldflags --libs core linker passes`
LDFLAGS  += `$(LLVM_CONFIG) --system-libs`
LDFLAGS  += -lm

LIB_NAME    = libasyncio
DYNAMIC_LIB = $(LIB_NAME).so
BUILD_DIR   = build

C_SOURCES = asyncio.c
OBJECTS = $(patsubst %.c,$(BUILD_DIR)/%.o,$(C_SOURCES))
LOCAL_HEADERS = $(wildcard *.h)
# The plugin shares compiler structs, so header changes require recompilation.
LANG_HEADERS = $(shell find ../../lang -name '*.h')

all: $(DYNAMIC_LIB) $(LIB_NAME).ylc-plugin.so

$(DYNAMIC_LIB): $(OBJECTS)
	$(CC) $(LDFLAGS) -o $@ $^

# The .ylc-plugin.so name marks this as a compiler plugin for the module cache.
$(LIB_NAME).ylc-plugin.so: $(DYNAMIC_LIB)
	ln -sf $(DYNAMIC_LIB) $@

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: %.c $(LOCAL_HEADERS) $(LANG_HEADERS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -rf $(BUILD_DIR) $(DYNAMIC_LIB) $(LIB_NAME).ylc-plugin.so

.PHONY: all clean
