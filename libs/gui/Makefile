include ../../.env

CC ?= clang
CXX ?= c++
# LLVM        = ${LLVM_PATH}
# LLVM_CONFIG = $(LLVM)/bin/llvm-config

CFLAGS  = -Wall -Wextra -fPIC -g
CFLAGS += -I../../lang
CFLAGS += -I../engine
CFLAGS += `pkg-config --cflags sdl3`

# Suppress warnings from unused Yalce include surface
CFLAGS += -Wno-unused-parameter -Wno-unused-function

LDFLAGS   = -shared
LDFLAGS  += `pkg-config --libs sdl3`

LIB_NAME    = libgui
DYNAMIC_LIB = $(LIB_NAME).so
BUILD_DIR   = build

IMGUI_DIR = vendor/imgui
IMGUI_BUILD_DIR = $(BUILD_DIR)/imgui
IMGUI_SOURCES = imgui_panel.cpp \
	$(IMGUI_DIR)/imgui.cpp \
	$(IMGUI_DIR)/imgui_draw.cpp \
	$(IMGUI_DIR)/imgui_tables.cpp \
	$(IMGUI_DIR)/imgui_widgets.cpp \
	$(IMGUI_DIR)/backends/imgui_impl_sdl3.cpp \
	$(IMGUI_DIR)/backends/imgui_impl_sdlrenderer3.cpp
IMGUI_OBJECTS = $(patsubst %.cpp,$(IMGUI_BUILD_DIR)/%.o,$(IMGUI_SOURCES))
IMGUI_CXXFLAGS = -std=c++17 -Wall -Wextra -fPIC -g
IMGUI_CXXFLAGS += -I. -I$(IMGUI_DIR) -I$(IMGUI_DIR)/backends
IMGUI_CXXFLAGS += `pkg-config --cflags sdl3`
IMGUI_LDFLAGS = -shared `pkg-config --libs sdl3`

SOURCES = gui.c
OBJECTS = $(patsubst %.c,$(BUILD_DIR)/%.o,$(SOURCES))
LOCAL_HEADERS = $(wildcard *.h)

all: $(DYNAMIC_LIB)

imgui: libgui_imgui.so

libgui_imgui.so: $(IMGUI_OBJECTS)
	$(CXX) $(IMGUI_LDFLAGS) -o $@ $^

$(DYNAMIC_LIB): $(OBJECTS)
	$(CC) $(LDFLAGS) -o $@ $^

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: %.c $(LOCAL_HEADERS) $(ENGINE_HEADERS) $(ENGINE_LIB) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(IMGUI_BUILD_DIR)/%.o: %.cpp | $(IMGUI_BUILD_DIR)
	@mkdir -p $(@D)
	$(CXX) $(IMGUI_CXXFLAGS) -c $< -o $@

$(IMGUI_BUILD_DIR):
	mkdir -p $@

clean:
	rm -rf $(BUILD_DIR) $(DYNAMIC_LIB) libgui_imgui.so

.PHONY: all clean imgui

.PHONY: test-timeline
test-timeline: ../../test/test_timeline.cpp $(filter-out $(IMGUI_BUILD_DIR)/imgui_panel.o,$(IMGUI_OBJECTS))
	$(CXX) $(IMGUI_CXXFLAGS) $^ $$(pkg-config --libs sdl3) -o $(BUILD_DIR)/test_timeline
	$(BUILD_DIR)/test_timeline
