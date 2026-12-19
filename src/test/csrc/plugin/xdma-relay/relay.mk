XDMA_RELAY_PLUGIN_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
FPGA_CXXFILES += $(XDMA_RELAY_PLUGIN_DIR)/xdma_relay.cpp
FPGA_CXXFLAGS += -I$(XDMA_RELAY_PLUGIN_DIR)

# The board daemons do not depend on a generated CPU profile.
FPGA_RELAY_TARGET = $(BUILD_DIR)/fpga-xdma-relay
$(FPGA_RELAY_TARGET): $(XDMA_RELAY_PLUGIN_DIR)/daemon.cc $(XDMA_RELAY_PLUGIN_DIR)/wire.h
	mkdir -p $(dir $@)
	$(CXX) -std=c++20 -O3 -pthread $< -o $@ -lzstd

.PHONY: fpga-xdma-relay
fpga-xdma-relay: $(FPGA_RELAY_TARGET)

# UVHS GBus board daemon links the vendor libuvgbus.so locally on the runtime
# host so the compute host's fpga-host has zero libuvgbus.so dependency.
GBUS_RELAY_PLUGIN_DIR := $(abspath $(XDMA_RELAY_PLUGIN_DIR)/../uvhs-gbus)
FPGA_GBUS_RELAY_TARGET = $(BUILD_DIR)/fpga-gbus-relay
$(FPGA_GBUS_RELAY_TARGET): $(XDMA_RELAY_PLUGIN_DIR)/gbus_daemon.cc $(XDMA_RELAY_PLUGIN_DIR)/wire.h \
                           $(GBUS_RELAY_PLUGIN_DIR)/z16_decode.h $(GBUS_RELAY_PLUGIN_DIR)/uvaps_gbus_runtime.h
	@if [ -z "$(strip $(GBUS_LIBUVGBUS))$(strip $(GBUS_RUNTIME_ROOT))" ]; then \
		echo "ERROR: set GBUS_LIBUVGBUS to libuvgbus.so or GBUS_RUNTIME_ROOT to a UVHS gbus_runtime directory" >&2; \
		exit 1; \
	fi
	mkdir -p $(dir $@)
	$(CXX) -std=c++20 -O3 -pthread \
		-I$(XDMA_RELAY_PLUGIN_DIR) -I$(GBUS_RELAY_PLUGIN_DIR) $< -o $@ \
		-L$(if $(strip $(GBUS_LIBUVGBUS)),$(abspath $(dir $(GBUS_LIBUVGBUS))),$(abspath $(GBUS_RUNTIME_ROOT))/lib) \
		-Wl,-rpath,$(if $(strip $(GBUS_LIBUVGBUS)),$(abspath $(dir $(GBUS_LIBUVGBUS))),$(abspath $(GBUS_RUNTIME_ROOT))/lib) \
		-luvgbus -lzstd

.PHONY: fpga-gbus-relay
fpga-gbus-relay: $(FPGA_GBUS_RELAY_TARGET)
