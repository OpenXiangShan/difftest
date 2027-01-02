#***************************************************************************************
# Copyright (c) 2020-2025 Institute of Computing Technology, Chinese Academy of Sciences
# Copyright (c) 2025 Beijing Institute of Open Source Chip (BOSC)
# Copyright (c) 2020-2021 Peng Cheng Laboratory
#
# DiffTest is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#          http://license.coscl.org.cn/MulanPSL2
#
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
#
# See the Mulan PSL v2 for more details.
#***************************************************************************************

NOOP_HOME  ?= $(abspath .)
export NOOP_HOME

CHISEL_VERSION ?=

SIM_TOP    ?= SimTop
DESIGN_DIR ?= $(NOOP_HOME)

BUILD_DIR  = $(DESIGN_DIR)/build

RTL_DIR = $(BUILD_DIR)/rtl
RTL_SUFFIX ?= sv
SIM_TOP_V = $(RTL_DIR)/$(SIM_TOP).$(RTL_SUFFIX)

# generate difftest files for non-chisel design.
.DEFAULT_GOAL := difftest_verilog

MILL_ARGS += --target systemverilog --split-verilog

ifneq ($(PROFILE), )
MILL_ARGS += --profile $(abspath $(PROFILE))
endif
ifneq ($(NUM_CORES), )
MILL_ARGS += --num-cores $(NUM_CORES)
endif
ifneq ($(CONFIG), )
MILL_ARGS += --difftest-config $(CONFIG)
endif
difftest_verilog:
	mill -i 'difftest[$(CHISEL_VERSION)].test.runMain' difftest.DifftestMain --target-dir $(RTL_DIR) $(MILL_ARGS)

TIMELOG = $(BUILD_DIR)/time.log
# Resolve `time` to a real binary: shells such as bash provide `time` only as a
# reserved word, which accepts neither -o nor the GNU report flags. `env` looks
# the binary up on PATH without going through the shell, so it stays usable when
# no well-known path exists. Then pick the richest report format the available
# implementation actually supports, and leave TIME_CMD empty if none does, so an
# unusual host loses the timings instead of failing the build.
TIME_BIN ?= $(or $(firstword $(wildcard /usr/bin/time /bin/time)),env time)
TIME_FLAGS := $(shell for f in -av -ap -a; do \
                        $(TIME_BIN) $$f -o /dev/null true >/dev/null 2>&1 && { echo $$f; break; }; \
                      done)
TIME_CMD = $(if $(TIME_FLAGS),$(TIME_BIN) $(TIME_FLAGS) -o $(TIMELOG))

# remote machine with more cores to speedup c++ build
REMOTE ?= localhost

# simulation
SIM_CONFIG_DIR = $(abspath ./config)
SIM_CSRC_DIR = $(abspath ./src/test/csrc/common)
SIM_CXXFILES = $(shell find $(SIM_CSRC_DIR) -name "*.cpp") $(shell find $(SIM_CONFIG_DIR) -name "*.cpp")
SIM_CXXFLAGS = -I$(SIM_CSRC_DIR) -I$(SIM_CONFIG_DIR)

SIM_CXXFLAGS += -DNOOP_HOME=\\\"$(NOOP_HOME)\\\"
ifeq ($(SPLITVIEW),1)
SIM_CXXFLAGS += -DCONFIG_SPLITVIEW
endif

# generated-src
GEN_CSRC_DIR  = $(BUILD_DIR)/generated-src
SIM_CXXFILES += $(shell find $(GEN_CSRC_DIR) -name "*.cpp" 2> /dev/null)
SIM_CXXFLAGS += -I$(GEN_CSRC_DIR)

PLUGIN_CSRC_DIR = $(abspath ./src/test/csrc/plugin)
PLUGIN_INC_DIR  = $(abspath $(PLUGIN_CSRC_DIR)/include)
SIM_CXXFILES   += $(shell find $(PLUGIN_CSRC_DIR)/topdown -name "*.cpp" 2> /dev/null)
SIM_CXXFLAGS   += -I$(PLUGIN_INC_DIR)

GEN_VSRC_DIR = $(BUILD_DIR)/generated-src
VSRC_DIR   = $(abspath ./src/test/vsrc/common)
SIM_VSRC = $(shell find $(VSRC_DIR) -name "*.v" -or -name "*.sv")

# Macro-controlled layer selection when RTL_DIR was emitted with
# --default-layer-specialization=none (verification/define.sv + sim.f present).
# Supported LAYERS values: none, or comma-separated keys below (case-insensitive).
# Note: when SimTop.sv uses a layered DiffTest Gateway, `difftest` (or `all`) must be enabled.
LAYERS ?= $(if $(filter 1,$(SYNTHESIS)),none,all)
LAYER_MACRO_MAP := \
  all:LAYER_ALL \
  verification:LAYER_VERIFICATION \
  assert:LAYER_ASSERT \
  assume:LAYER_ASSUME \
  cover:LAYER_COVER \
  debug:LAYER_DEBUG \
  difftest:LAYER_DIFFTEST \
  chiseldb:LAYER_CHISELDB \
  db:LAYER_CHISELDB \
  log:LAYER_LOG \
  perf:LAYER_PERF

LAYER_KNOWN_MACROS := $(foreach entry,$(LAYER_MACRO_MAP),$(word 2,$(subst :, ,$(entry))))
LAYER_EXPLICIT_FLAGS := $(addprefix +define+,$(LAYER_KNOWN_MACROS)) $(addprefix -D,$(LAYER_KNOWN_MACROS))

ifneq ($(wildcard $(RTL_DIR)/verification/define.sv),)
ifeq ($(filter $(LAYER_EXPLICIT_FLAGS),$(SIM_VFLAGS) $(PLDM_EXTRA_MACRO)),)
LAYER_TOKENS := $(filter-out none,$(shell printf '%s' "$(LAYERS)" | tr 'A-Z,' 'a-z '))
LAYER_SELECTED_MACROS := $(strip $(foreach tok,$(LAYER_TOKENS),$(patsubst $(tok):%,%,$(filter $(tok):%,$(LAYER_MACRO_MAP)))))
LAYER_UNKNOWN_TOKENS := $(strip $(foreach tok,$(LAYER_TOKENS),$(if $(filter $(tok):%,$(LAYER_MACRO_MAP)),,$(tok))))
ifneq ($(LAYER_UNKNOWN_TOKENS),)
$(error Unknown LAYERS option(s): $(LAYER_UNKNOWN_TOKENS) (supported: none $(foreach entry,$(LAYER_MACRO_MAP),$(word 1,$(subst :, ,$(entry))))))
endif
ifneq ($(LAYER_SELECTED_MACROS),)
SIM_VFLAGS += $(addprefix +define+,$(LAYER_SELECTED_MACROS))
endif
endif
ifeq ($(filter clean %-clean format %-format design-compile,$(MAKECMDGOALS)),)
ifneq ($(wildcard $(SIM_TOP_V)),)
ifneq ($(shell grep -q 'verification_debug_diffTest' $(SIM_TOP_V) && echo 1),)
ifeq ($(filter +define+LAYER_ALL -DLAYER_ALL +define+LAYER_DIFFTEST -DLAYER_DIFFTEST,$(SIM_VFLAGS) $(PLDM_EXTRA_MACRO)),)
$(error Layered $(notdir $(SIM_TOP_V)) references verification_debug_diffTest (LAYERS=$(LAYERS)); include 'difftest' (or 'all') in LAYERS, or regenerate RTL without DiffTest (e.g. --disable-always-basic-diff or DISABLE_LAYERS=1))
endif
endif
endif
endif
endif

ifneq ($(NUM_CORES),)
SIM_CXXFLAGS += -DNUM_CORES=$(NUM_CORES)
endif

# DiffTest support
DIFFTEST_CSRC_DIR = $(abspath ./src/test/csrc/difftest)
# FPGA-Difftest support
ifeq ($(FPGA),1)
$(info FPGA is enabled. ChiselDB and ConstantIn are implicitly disabled.)
WITH_CHISELDB = 0
WITH_CONSTANTIN = 0
endif

DIFFTEST_CXXFILES = $(shell find $(DIFFTEST_CSRC_DIR) -name "*.cpp")
ifeq ($(NO_DIFF), 1)
SIM_CXXFLAGS += -DCONFIG_NO_DIFFTEST
else
SIM_CXXFILES += $(DIFFTEST_CXXFILES)
SIM_CXXFLAGS += -I$(DIFFTEST_CSRC_DIR)
SIM_VFLAGS   += +define+DIFFTEST

ifeq ($(DIFFTEST_PERFCNT), 1)
SIM_CXXFLAGS += -DCONFIG_DIFFTEST_PERFCNT
endif
ifeq ($(DIFFTEST_FAST_REF), 1)
SIM_CXXFLAGS += -DCONFIG_DIFFTEST_FAST_REF
endif
ifeq ($(DIFFTEST_FORK_REF), 1)
ifneq ($(DIFFTEST_FAST_REF), 1)
$(error DIFFTEST_FORK_REF requires DIFFTEST_FAST_REF=1)
endif
SIM_CXXFLAGS += -DCONFIG_DIFFTEST_FORK_REF
endif
ifeq ($(DIFFTEST_CHECKER_PERF), 1)
SIM_CXXFLAGS += -DCONFIG_DIFFTEST_CHECKER_PERF
endif
ifeq ($(DIFFTEST_QUERY), 1)
SIM_CXXFLAGS += -DCONFIG_DIFFTEST_QUERY
SIM_LDFLAGS  += -lsqlite3
endif
endif

ifeq ($(SYNTHESIS), 1)
SIM_VFLAGS   += +define+SYNTHESIS +define+TB_NO_DPIC
else  # SYNTHESIS != 1
# DiffTest MemHelper
ifeq ($(DISABLE_DIFFTEST_RAM_DPIC), 1)
SIM_VFLAGS   += +define+DISABLE_DIFFTEST_RAM_DPIC
endif
# DiffTest FlashHelper
ifeq ($(DISABLE_DIFFTEST_FLASH_DPIC), 1)
SIM_VFLAGS   += +define+DISABLE_DIFFTEST_FLASH_DPIC
endif
# SimJTAG
ifeq ($(DISABLE_SIMJTAG_DPIC), 1)
SIM_VFLAGS   += +define+DISABLE_SIMJTAG_DPIC
endif
# Chisel-generated macro for assertion printf
ifneq ($(ASSERT_VERBOSE_COND),)
SIM_VFLAGS   += +define+ASSERT_VERBOSE_COND=$(ASSERT_VERBOSE_COND)
endif
# Chisel-generated macro for SVA
ifneq ($(STOP_COND),)
SIM_VFLAGS   += +define+STOP_COND=$(STOP_COND)
endif
endif # SYNTHESIS

# FPGA DiffTest Simulate Support
ifeq ($(FPGA_SIM), 1)
FPGA_SIM_CSRC_DIR = $(abspath ./src/test/csrc/fpga_sim)
FPGA_SIM_VSRC_DIR = $(abspath ./src/test/vsrc/fpga_sim)
SIM_CXXFILES += $(shell find $(FPGA_SIM_CSRC_DIR) -name "*.cpp")
SIM_CXXFLAGS += -I$(FPGA_SIM_CSRC_DIR) -DFPGA_SIM
SIM_LDFLAGS  += -lrt
SIM_VFLAGS   += +define+FPGA_SIM
SIM_VSRC     += $(shell find $(FPGA_SIM_VSRC_DIR) -name "*.v" -or -name "*.sv")
ifneq ($(ASYNC_CLK_2N), )
SIM_VFLAGS   += +define+ASYNC_CLK_2N=$(ASYNC_CLK_2N)
endif
endif

# OpenIOMMU owns its RTL filelist. Include it only for explicitly enabled builds.
ifeq ($(WITH_IOMMU),1)
override RTL_INCLUDE += $(abspath $(DESIGN_DIR)/OpenIOMMU/iommu_wrap.f)
endif

# Third-party RTL include files
define handle_rtl_include_path
  $(if $(wildcard $1/*), \
    -y $(abspath $1), \
    $(if $(wildcard $1), \
      $(if $(filter %.f,$1), \
        -F $(abspath $1), \
        $(abspath $1) \
      ) \
    ) \
  )
endef
ifneq ($(RTL_INCLUDE),)
SIM_VFLAGS += $(foreach p,$(RTL_INCLUDE),$(call handle_rtl_include_path,$(p)))
endif

# ChiselDB
WITH_CHISELDB ?= 1
ifeq ($(WITH_CHISELDB), 1)
SIM_CXXFILES += $(BUILD_DIR)/chisel_db.cpp
SIM_CXXFLAGS += -I$(BUILD_DIR) -DENABLE_CHISEL_DB
SIM_LDFLAGS  += -lsqlite3
ifneq ($(wildcard $(BUILD_DIR)/perfCCT.cpp),)
SIM_CXXFILES += $(BUILD_DIR)/perfCCT.cpp
endif
endif

# ConstantIn
WITH_CONSTANTIN ?= 1
ifeq ($(WITH_CONSTANTIN), 1)
SIM_CXXFILES += $(shell find $(PLUGIN_CSRC_DIR)/constantin -name "*.cpp")
SIM_CXXFILES += $(BUILD_DIR)/constantin.cpp
SIM_CXXFLAGS += -I$(BUILD_DIR) -DENABLE_CONSTANTIN
endif

ifeq ($(WITH_IPC), 1)
SIM_CXXFLAGS += -I$(BUILD_DIR) -DENABLE_IPC
endif

# REF SELECTION
REF ?= Nemu
ifneq ($(REF),)
ifneq ($(wildcard $(REF)),)
SIM_CXXFLAGS += -DREF_PROXY=LinkedProxy -DLINKED_REFPROXY_LIB=\\\"$(REF)\\\"
SIM_LDFLAGS  += $(REF)
else
SIM_CXXFLAGS += -DREF_PROXY=$(REF)Proxy
REF_HOME_VAR = $(shell echo $(REF)_HOME | tr a-z A-Z)
ifneq ($(origin $(REF_HOME_VAR)), undefined)
SIM_CXXFLAGS += -DREF_HOME=\\\"$(shell echo $$$(REF_HOME_VAR))\\\"
endif
endif
endif

# External memory backends are mutually exclusive.
MEMORY_BACKEND_COUNT := $(words $(filter 1,$(WITH_DRAMSIM3) $(WITH_MCSIM) $(WITH_EXTERNAL_MEMORY_BACKEND)))
ifneq ($(filter-out 0 1,$(MEMORY_BACKEND_COUNT)),)
$(error WITH_DRAMSIM3, WITH_MCSIM and WITH_EXTERNAL_MEMORY_BACKEND are mutually exclusive)
endif

# External memory backends must set both WITH_EXTERNAL_MEMORY_BACKEND=1 and
# EXTERNAL_MEMORY_BACKEND_MK=<path>; passing only the .mk path is ignored.
ifeq ($(WITH_EXTERNAL_MEMORY_BACKEND),1)
ifeq ($(strip $(EXTERNAL_MEMORY_BACKEND_MK)),)
$(error EXTERNAL_MEMORY_BACKEND_MK is not set)
endif
SIM_CXXFLAGS += -DWITH_EXTERNAL_MEMORY_BACKEND
include $(EXTERNAL_MEMORY_BACKEND_MK)
endif

# co-simulation with DRAMsim3
ifeq ($(WITH_DRAMSIM3),1)
ifndef DRAMSIM3_HOME
$(error DRAMSIM3_HOME is not set)
endif
SIM_CXXFLAGS += -I$(DRAMSIM3_HOME)/src
SIM_CXXFLAGS += -DWITH_DRAMSIM3 -DDRAMSIM3_CONFIG=\\\"$(DRAMSIM3_HOME)/configs/XiangShan.ini\\\" -DDRAMSIM3_OUTDIR=\\\"$(BUILD_DIR)\\\"
SIM_LDFLAGS  += -L$(DRAMSIM3_HOME)/build -ldramsim3
endif

# co-simulation with MCSim timing and DifftestMem data
ifeq ($(WITH_MCSIM),1)
ifndef MCSIM_HOME
$(error MCSIM_HOME is not set)
endif
MCSIM_LIB ?= $(MCSIM_HOME)/build-verilator-lib/libmcsim.a
MCSIM_CPU_FREQ_MHZ ?= 3000
ifeq ($(wildcard $(MCSIM_HOME)/include/mcsim_c_api.h),)
$(error MCSIM_HOME is invalid: $(MCSIM_HOME))
endif
ifeq ($(wildcard $(MCSIM_LIB)),)
$(error MCSim library is missing. Run: make -C $(MCSIM_HOME) verilator-lib)
endif
SIM_CXXFLAGS += -I$(MCSIM_HOME)/include -DWITH_MCSIM -DMCSIM_CPU_FREQ_MHZ=$(MCSIM_CPU_FREQ_MHZ)
SIM_LDFLAGS  += $(MCSIM_LIB)
endif

# out ipc info on temporary txt file, mainly applied to support qemu multi-core sampled data
ifneq ($(OUTPUT_CPI_TO_FILE),)
SIM_CXXFLAGS += -DOUTPUT_CPI_TO_FILE=$(OUTPUT_CPI_TO_FILE)
endif

ifeq ($(PMEM_CHECK),1)
SIM_CXXFLAGS += -DPMEM_CHECK
endif

ifeq ($(RELEASE),1)
SIM_CXXFLAGS += -DBASIC_DIFFTEST_ONLY
endif

# VGA support
ifeq ($(SHOW_SCREEN),1)
SIM_CXXFLAGS += $(shell sdl2-config --cflags) -DSHOW_SCREEN
SIM_LDFLAGS  += -lSDL2
endif

# GZ image support
IMAGE_GZ_COMPRESS ?= 1
ifeq ($(IMAGE_GZ_COMPRESS),0)
SIM_CXXFLAGS += -DNO_GZ_COMPRESSION
else
SIM_LDFLAGS  += -lz
endif

# ZSTD image support
ifneq ($(NO_ZSTD_COMPRESSION),)
SIM_CXXFLAGS += -DNO_ZSTD_COMPRESSION
else
SIM_LDFLAGS  += -lzstd
endif

# Elf image support
IMAGE_ELF ?= 1
ifeq ($(IMAGE_ELF),0)
SIM_CXXFLAGS += -DNO_IMAGE_ELF
endif

# spike-dasm plugin
WITH_SPIKE_DASM ?= 1
ifeq ($(WITH_SPIKE_DASM),1)
SIM_CXXFLAGS += -I$(abspath $(PLUGIN_CSRC_DIR)/spikedasm)
SIM_CXXFILES += $(shell find $(PLUGIN_CSRC_DIR)/spikedasm -name "*.cpp")
endif

# runahead support
ifeq ($(WITH_RUNAHEAD),1)
SIM_CXXFLAGS += -I$(abspath $(PLUGIN_CSRC_DIR)/runahead)
SIM_CXXFILES += $(shell find $(PLUGIN_CSRC_DIR)/runahead -name "*.cpp")
endif

# SimFrontend plugin
SIMFRONTEND_CSRC_DIR = $(abspath $(PLUGIN_CSRC_DIR)/simfrontend)
ifeq ($(ENABLE_SIMFRONTEND), 1)
SIM_CXXFILES += $(shell find $(SIMFRONTEND_CSRC_DIR) -name "*.cpp")
SIM_CXXFLAGS += -I$(SIMFRONTEND_CSRC_DIR) -DPLUGIN_SIMFRONTEND -DCPU_XIANGSHAN
endif

# Check if XFUZZ is set
ifeq ($(XFUZZ), 1)
XFUZZ_HOME_VAR = XFUZZ_HOME
ifeq ($(origin $(XFUZZ_HOME_VAR)), undefined)
$(error $(XFUZZ_HOME_VAR) is not set)
endif
FUZZER_LIB   = $(shell echo $$$(XFUZZ_HOME_VAR))/target/release/libfuzzer.a
SIM_LDFLAGS += -lrt -lpthread
endif

# Link fuzzer libraries
ifneq ($(FUZZER_LIB), )
SIM_CXXFLAGS += -DFUZZER_LIB
SIM_LDFLAGS  += $(abspath $(FUZZER_LIB))
FUZZING       = 1
endif

# Fuzzer support
ifeq ($(FUZZING),1)
SIM_CXXFLAGS += -DFUZZING
endif

# FIRRTL Coverage support
ifneq ($(FIRRTL_COVER),)
SIM_CXXFLAGS += -DFIRRTL_COVER
endif

# LLVM Sanitizer Coverage support
ifneq ($(LLVM_COVER),)
SIM_CXXFLAGS += -DLLVM_COVER
SIM_LDFLAGS  += -fsanitize-coverage=trace-pc-guard -fsanitize-coverage=pc-table
endif

ifeq ($(IOTRACE_ZSTD),1)
SIM_CXXFLAGS += -DCONFIG_IOTRACE_ZSTD
endif

# Do not allow compiler warnings
ifeq ($(CXX_NO_WARNING),1)
SIM_CXXFLAGS += -Werror
endif

include pgo.mk
include cuda.mk
include emu.mk
include vcs.mk
include uvs.mk
include galaxsim.mk
include palladium.mk
include libso.mk
include fpga.mk
include reftrace.mk
include pdb.mk

clean: vcs-clean pldm-clean fpga-clean
	rm -rf $(BUILD_DIR)

format: scala-format clang-format

design-compile:
	mill -i 'design[$(CHISEL_VERSION)].compile'

scala-format:
	mill -i mill.scalalib.scalafmt.ScalafmtModule/reformatAll __.sources

CLANG_FORMAT_VER = 18.1.4
clang-format:
ifeq ($(shell clang-format --version 2> /dev/null| cut -f3 -d' ' | tr '.' '_'), $(shell echo $(CLANG_FORMAT_VER) | tr '.' '_'))
	clang-format -i $(shell find ./src/test/csrc -name "*.cpp" -or -name "*.h" -or -name "*.inc" -or -name "*.cu")
else
	@echo "Required clang-format Version: $(CLANG_FORMAT_VER)"
	@echo "Your Version: $(shell clang-format --version)"
	@echo "Please run \"pip install --user clang-format==$(CLANG_FORMAT_VER)\", then set PATH manually"
endif

.PHONY: sim-verilog emu difftest_verilog clean format design-compile scala-format clang-format
