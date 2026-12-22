FPGA_RELAY_PLUGIN_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
FPGA_CXXFILES += $(FPGA_RELAY_PLUGIN_DIR)/host/fpga_relay.cpp
FPGA_CXXFLAGS += -I$(FPGA_RELAY_PLUGIN_DIR)

# The board daemons do not depend on a generated CPU profile.
FPGA_XDMA_RELAY_TARGET = $(BUILD_DIR)/fpga-xdma-relay
$(FPGA_XDMA_RELAY_TARGET): $(FPGA_RELAY_PLUGIN_DIR)/runtime/xdma_daemon.cpp \
                           $(FPGA_RELAY_PLUGIN_DIR)/runtime/daemon.h \
                           $(FPGA_RELAY_PLUGIN_DIR)/wire.h
	mkdir -p $(dir $@)
	$(CXX) -std=c++20 -O3 -pthread -I$(FPGA_RELAY_PLUGIN_DIR) $< -o $@ -lzstd

.PHONY: fpga-xdma-relay
fpga-xdma-relay: $(FPGA_XDMA_RELAY_TARGET)
