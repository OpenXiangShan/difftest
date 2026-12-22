FPGA_TARGET = $(BUILD_DIR)/fpga-host
FPGA_CSRC_DIR   = $(abspath ./src/test/csrc/fpga)
FPGA_CONFIG_DIR = $(abspath ./config) # Reserve storage for xdma configuration

DMA_CHANNELS ?= 1
USE_SERIAL_PORT ?= 1

FPGA_CXXFILES  = $(SIM_CXXFILES) $(shell find $(FPGA_CSRC_DIR) -name "*.cpp")
FPGA_CXXFLAGS  = $(subst \\\",\", $(SIM_CXXFLAGS)) -I$(FPGA_CSRC_DIR) -DCONFIG_DMA_CHANNELS=$(DMA_CHANNELS) -DFPGA_HOST
FPGA_ARCH_FLAGS ?= -march=native -mtune=native
FPGA_CXXFLAGS += -std=c++20 -O3 -flto $(FPGA_ARCH_FLAGS)
FPGA_LDFLAGS   = $(SIM_LDFLAGS) -lpthread -ldl

include $(PLUGIN_CSRC_DIR)/fpga-relay/relay.mk

fpga-build: fpga-clean fpga-host

ifneq ($(FPGA_SIM), 1)
ifneq ($(USE_SERIAL_PORT), 0)
FPGA_CXXFLAGS += -DUSE_SERIAL_PORT
endif
endif

ifeq ($(USE_XDMA_DDR_LOAD), 1)
FPGA_CXXFLAGS += -DUSE_XDMA_DDR_LOAD
endif

ifeq ($(UVHS), 1)
FPGA_CXXFLAGS += -DUVHS
endif

ifeq ($(USE_XDMA_H2C), 1)
FPGA_CXXFLAGS += -DCONFIG_USE_XDMA_H2C
endif

ifeq ($(DIFFTEST_FORK_REF), 1)
ifneq ($(USE_THREAD_MEMPOOL), 1)
$(error DIFFTEST_FORK_REF requires USE_THREAD_MEMPOOL=1)
endif
endif

ifeq ($(USE_THREAD_MEMPOOL), 1)
FPGA_CXXFLAGS += -DUSE_THREAD_MEMPOOL
endif

$(FPGA_TARGET): $(FPGA_CXXFILES)
	$(CXX) $(FPGA_CXXFLAGS) $(FPGA_CXXFILES) -o $@ $(FPGA_LDFLAGS)

fpga-host: $(FPGA_TARGET)

fpga-clean:
	rm -f $(FPGA_TARGET)

RELEASE_DIR ?= $(NOOP_HOME)
fpga-release:
	bash ./scripts/fpga/release.sh $(NOOP_HOME) $(RELEASE_DIR) $(RELEASE_SUFFIX)
