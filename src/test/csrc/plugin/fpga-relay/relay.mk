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

# UVHS GBus board daemon links the vendor libuvgbus.so locally on the runtime
# host so the compute host's fpga-host has zero libuvgbus.so dependency.
GBUS_LIB_DIR := $(if $(strip $(GBUS_LIBUVGBUS)),$(abspath $(dir $(GBUS_LIBUVGBUS))),$(abspath $(GBUS_RUNTIME_ROOT))/lib)
FPGA_GBUS_RELAY_TARGET = $(BUILD_DIR)/fpga-gbus-relay
$(FPGA_GBUS_RELAY_TARGET): $(FPGA_RELAY_PLUGIN_DIR)/runtime/gbus_daemon.cpp \
                           $(FPGA_RELAY_PLUGIN_DIR)/runtime/daemon.h \
                           $(FPGA_RELAY_PLUGIN_DIR)/runtime/z16_decode.h \
                           $(FPGA_RELAY_PLUGIN_DIR)/runtime/uvaps_gbus_runtime.h \
                           $(FPGA_RELAY_PLUGIN_DIR)/wire.h
	@if [ -z "$(strip $(GBUS_LIBUVGBUS))$(strip $(GBUS_RUNTIME_ROOT))" ]; then \
		echo "ERROR: set GBUS_LIBUVGBUS to libuvgbus.so or GBUS_RUNTIME_ROOT to a UVHS gbus_runtime directory" >&2; \
		exit 1; \
	fi
	mkdir -p $(dir $@)
	$(CXX) -std=c++20 -O3 -pthread -I$(FPGA_RELAY_PLUGIN_DIR) $< -o $@ \
		-L$(GBUS_LIB_DIR) -Wl,-rpath,$(GBUS_LIB_DIR) -luvgbus -lzstd

.PHONY: fpga-gbus-relay
fpga-gbus-relay: $(FPGA_GBUS_RELAY_TARGET)
