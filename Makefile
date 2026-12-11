CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O3 -fPIC -fvisibility=hidden -Wall -Wextra
LDFLAGS  ?= -shared -Wl,--no-undefined
LIBS     := -ldl -lpthread -lm

BUILD_DIR := build
PLUGIN    := $(BUILD_DIR)/step_stl_viewer.wlx
SRCS      := src/wlx_plugin.cpp src/loaders.cpp src/renderer.cpp
HDRS      := include/common.h include/wlxplugin.h src/gtk_shim.h src/mesh.h src/renderer.h

INSTALL_DIR ?= $(HOME)/.local/share/doublecmd/plugins/wlx/step_stl_viewer

.PHONY: all clean test install

all: $(PLUGIN) $(BUILD_DIR)/step_worker.js $(BUILD_DIR)/occt/occt-import-js.wasm

$(PLUGIN): $(SRCS) $(HDRS)
	@mkdir -p $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -Iinclude $(SRCS) $(LDFLAGS) -o $@ $(LIBS)

$(BUILD_DIR)/step_worker.js: src/step_worker.js
	@mkdir -p $(BUILD_DIR)
	cp src/step_worker.js $(BUILD_DIR)/step_worker.js
	chmod +x $(BUILD_DIR)/step_worker.js

$(BUILD_DIR)/occt/occt-import-js.wasm: occt/occt-import-js.js occt/occt-import-js.wasm
	@mkdir -p $(BUILD_DIR)/occt
	cp occt/occt-import-js.js occt/occt-import-js.wasm occt/license.*.txt $(BUILD_DIR)/occt/

$(BUILD_DIR)/smoke_test: tests/smoke_test.cpp src/loaders.cpp src/renderer.cpp $(HDRS)
	@mkdir -p $(BUILD_DIR)
	$(CXX) -std=c++17 -O2 -Wall -Wextra -Iinclude -Isrc tests/smoke_test.cpp src/loaders.cpp src/renderer.cpp -o $@ $(LIBS)

test: all $(BUILD_DIR)/smoke_test
	./$(BUILD_DIR)/smoke_test $(BUILD_DIR)

install: all
	./install.sh "$(INSTALL_DIR)"

clean:
	rm -rf $(BUILD_DIR)
