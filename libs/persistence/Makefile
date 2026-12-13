CC ?= cc
AR ?= ar
CFLAGS ?= -O2 -g -Wall -Wextra -std=c11
CPPFLAGS ?= -I../../lang -I../../lang/backend_llvm -I../../lang/runtime
BUILD_DIR ?= build
TARGET := $(BUILD_DIR)/libylc_persist.a
OBJECTS := $(BUILD_DIR)/ylc_persist.o $(BUILD_DIR)/ylc_persist_mir.o

.PHONY: all clean

all: $(TARGET)

$(BUILD_DIR):
	mkdir -p $@

$(BUILD_DIR)/ylc_persist.o: ylc_persist.c ylc_persist.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/ylc_persist_mir.o: ylc_persist_mir.c ylc_persist.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(TARGET): $(OBJECTS)
	$(AR) rcs $@ $(OBJECTS)

clean:
	rm -rf $(BUILD_DIR)
