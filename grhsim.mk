#***************************************************************************************
# Copyright (c) 2020-2026 Institute of Computing Technology, Chinese Academy of Sciences
# Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)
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

# GRHSIM uses the standard DiffTest DPI-C interface.
GRHSIM_BIN ?= grhsim
GRHSIM_CXX ?= clang++
GRHSIM_DIR := $(abspath $(BUILD_DIR)/grhsim-compile)
GRHSIM_TARGET := $(GRHSIM_DIR)/$(EMU_ELF_NAME)
GRHSIM_CXXFLAGS := -std=c++20 $(EMU_OPTIMIZE) -fno-strict-aliasing -Wno-psabi

ifneq ($(filter-out 0 1,$(EMU_COVERAGE)),)
$(error GRHSIM requires EMU_COVERAGE=1 or EMU_COVERAGE=0)
endif
ifneq ($(strip $(GRHSIM_COVERAGE_FLAGS)),)
ifneq ($(EMU_COVERAGE),1)
$(error GRHSIM_COVERAGE_FLAGS requires EMU_COVERAGE=1)
endif
endif
ifneq ($(filter-out 0 1 fst FST,$(EMU_TRACE)),)
$(error GRHSIM supports FST only. Use EMU_TRACE=1, EMU_TRACE=fst or EMU_TRACE=0)
endif
GRHSIM_TRACE := $(if $(filter 1 fst FST,$(EMU_TRACE)),1,0)
ifneq ($(strip $(GRHSIM_TRACE_FLAGS)),)
ifneq ($(GRHSIM_TRACE),1)
$(error GRHSIM_TRACE_FLAGS requires EMU_TRACE=1 or EMU_TRACE=fst)
endif
endif
ifneq ($(filter-out 0 1,$(EMU_SNAPSHOT)),)
$(error GRHSIM requires EMU_SNAPSHOT=1 or EMU_SNAPSHOT=0)
endif
GRHSIM_FEATURES := -DGRHSIM_WAVEFORM=$(GRHSIM_TRACE)
GRHSIM_SNAPSHOT := $(if $(filter 1,$(EMU_SNAPSHOT)),1,0)
GRHSIM_FEATURES += -DGRHSIM_SNAPSHOT=$(GRHSIM_SNAPSHOT)
ifeq ($(GRHSIM_SNAPSHOT),1)
GRHSIM_DEBUG_FLAGS += --snapshot
endif
ifeq ($(EMU_COVERAGE),1)
GRHSIM_DEBUG_FLAGS += $(if $(strip $(GRHSIM_COVERAGE_FLAGS)),$(GRHSIM_COVERAGE_FLAGS),--coverage)
GRHSIM_FEATURES += -DGRHSIM_COVERAGE=1
else
GRHSIM_FEATURES += -DGRHSIM_COVERAGE=0
endif
GRHSIM_BACKEND := $(abspath src/test/csrc/grhsim)
ifeq ($(GRHSIM_TRACE),1)
GRHSIM_TRACE_LEVEL ?= $(if $(filter 1,$(EMU_TRACE_ALL))$(filter --trace-all,$(GRHSIM_TRACE_FLAGS)),all,default)
ifneq ($(words $(filter state-only default all,$(GRHSIM_TRACE_LEVEL))),1)
$(error GRHSIM_TRACE_LEVEL must be state-only, default or all)
endif
ifneq ($(words $(GRHSIM_TRACE_LEVEL)),1)
$(error Select a single GRHSIM_TRACE_LEVEL)
endif
GRHSIM_DEBUG_FLAGS += --trace-fst --trace-level $(GRHSIM_TRACE_LEVEL) $(GRHSIM_TRACE_FLAGS)
ifneq ($(GRHSIM_TRACE_LEVEL),state-only)
GRHSIM_DEEP_TRACE := 1
endif
endif

ifeq ($(GRHSIM_TRACE),1)
ifneq ($(filter-out emu-mk grhsim-gen-cpp clean clean-obj grhsim-clean-obj coverage grhsim-coverage verilator-coverage,$(MAKECMDGOALS)),)
GRHSIM_FST_CFLAGS := $(if $(GRHSIM_FST_INCLUDE),-I$(GRHSIM_FST_INCLUDE),$(shell $(GRHSIM_BIN) --cflags))
GRHSIM_FST_LDFLAGS := $(if $(GRHSIM_FST_LIB),$(GRHSIM_FST_LIB) -lz,$(shell $(GRHSIM_BIN) --ldflags))
ifeq ($(and $(GRHSIM_FST_CFLAGS),$(GRHSIM_FST_LDFLAGS)),)
$(error Cannot query $(GRHSIM_BIN) --cflags or --ldflags. Install GRHSIM or set GRHSIM_FST_INCLUDE and GRHSIM_FST_LIB)
endif
GRHSIM_FEATURES += $(GRHSIM_FST_CFLAGS)
endif
endif

# Keep a single -lz after libfst. Gzip images also use it without tracing.
GRHSIM_DEBUG_LIBS := $(or $(GRHSIM_FST_LDFLAGS),$(if $(GRHSIM_DEBUG_FLAGS),-lz),$(filter -lz,$(SIM_LDFLAGS)))
GRHSIM_COMPILE := $(GRHSIM_CXXFLAGS) $(PGO_CFLAGS) $(GRHSIM_FEATURES)
GRHSIM_LINK := $(filter-out -lz,$(SIM_LDFLAGS)) $(PGO_LDFLAGS) $(GRHSIM_LDLIBS) $(GRHSIM_DEBUG_LIBS) -ldl -pthread

.PHONY: grhsim-force grhsim-gen-cpp grhsim-build-emu grhsim-emu grhsim-clean-obj emu-grhsim emu-mk clean-obj
grhsim-force:

# Keep timestamps stable on repeated builds with the same arguments.
$(GRHSIM_DIR)/%.args: grhsim-force
	@mkdir -p $(@D)
	@printf '%s\n' '$(args)' > $@.tmp
	@cmp -s $@.tmp $@ && rm $@.tmp || mv $@.tmp $@

# Setting GRHSIM_MODEL_DIR selects an already generated model.
ifndef GRHSIM_MODEL_DIR
GRHSIM_LOCAL_MODEL := 1
GRHSIM_MODEL_DIR := $(GRHSIM_DIR)/model
CHISEL_TARGET ?= chirrtl
ifeq ($(CHISEL_TARGET),systemverilog)
# The RAM generator adds modules after firtool writes filelist.f. Track the
# complete split RTL directory, including additions and removals.
GRHSIM_RTL := $(wildcard $(abspath $(RTL_DIR))/*.sv $(abspath $(RTL_DIR))/*.v)
GRHSIM_FILELIST := $(GRHSIM_DIR)/rtl.f
$(GRHSIM_FILELIST): grhsim-force $(SIM_TOP_V)
	@mkdir -p $(@D)
	@for f in "$(abspath $(RTL_DIR))"/*.sv "$(abspath $(RTL_DIR))"/*.v; do \
		if test -f "$$f"; then printf '%s\n' "$$f"; fi; done > $@.tmp
	@cmp -s $@.tmp $@ && rm $@.tmp || mv $@.tmp $@

GRHSIM_INPUTS := $(GRHSIM_RTL) $(GRHSIM_FILELIST) $(sort $(SIM_VSRC))
GRHSIM_SOURCES := $(sort $(SIM_VSRC)) $(if $(wildcard $(RTL_DIR)/verification/define.sv),-F $(RTL_DIR)/sim.f,-F $(GRHSIM_FILELIST))
else ifeq ($(CHISEL_TARGET),chirrtl)
GRHSIM_LAYER_MAP := \
  all:Verification.* \
  verification:Verification \
  assert:Verification.Assert \
  assume:Verification.Assume \
  cover:Verification.Cover \
  debug:Verification.Debug \
  difftest:Verification.Debug.DiffTest \
  chiseldb:Verification.Debug.ChiselDB \
  db:Verification.Debug.ChiselDB \
  log:Verification.Debug.Log \
  perf:Verification.Debug.Perf

ifeq ($(strip $(GRHSIM_FIRRTL_LAYERS)),)
ifneq ($(filter command environment,$(firstword $(origin LAYERS))),)
GRHSIM_LAYER_TOKENS := $(filter-out none,$(shell printf '%s' "$(LAYERS)" | tr 'A-Z,' 'a-z '))
GRHSIM_LAYER_UNKNOWN := $(strip $(foreach tok,$(GRHSIM_LAYER_TOKENS),$(if $(filter $(tok):%,$(GRHSIM_LAYER_MAP)),,$(tok))))
ifneq ($(GRHSIM_LAYER_UNKNOWN),)
$(error Unknown LAYERS option(s): $(GRHSIM_LAYER_UNKNOWN) (supported: none $(foreach entry,$(GRHSIM_LAYER_MAP),$(word 1,$(subst :, ,$(entry))))))
endif
GRHSIM_FIRRTL_LAYERS := $(strip $(foreach tok,$(GRHSIM_LAYER_TOKENS),$(patsubst $(tok):%,%,$(filter $(tok):%,$(GRHSIM_LAYER_MAP)))))
endif
endif

GRHSIM_INPUTS := $(RTL_DIR)/$(SIM_TOP).fir $(sort $(SIM_VSRC))
GRHSIM_SOURCES := $(foreach layer,$(GRHSIM_FIRRTL_LAYERS),--firrtl-layer $(layer)) $(GRHSIM_INPUTS)
else
$(error GRHSIM requires CHISEL_TARGET=chirrtl or CHISEL_TARGET=systemverilog)
endif
GRHSIM_FLAGS := --cc --top-module $(SIM_TOP) --Mdir $(GRHSIM_MODEL_DIR) \
                +define+GRHSIM -I$(VSRC_DIR) -I$(GEN_VSRC_DIR) -I$(RTL_DIR) $(SIM_VFLAGS)
ifneq ($(filter-out 0 1,$(EMU_THREADS)),)
GRHSIM_THREADS_DPI ?= none
GRHSIM_FLAGS += --threads $(EMU_THREADS) --threads-dpi $(GRHSIM_THREADS_DPI)
endif
GRHSIM_GENERATE := $(GRHSIM_BIN) $(GRHSIM_DEBUG_FLAGS) $(GRHSIM_FLAGS) $(GRHSIM_SOURCES)

# The launcher does not emit a depfile. Track the search directories too,
# so adding or removing a header changes the generation arguments.
GRHSIM_HEADERS := $(shell find $(VSRC_DIR) $(GEN_VSRC_DIR) $(RTL_DIR) -type f \( -name '*.svh' -o -name '*.vh' \) 2>/dev/null | sort)
GRHSIM_EXTERNAL := $(filter-out %.f,$(RTL_INCLUDE))
ifneq ($(strip $(GRHSIM_EXTERNAL)),)
GRHSIM_EXTERNAL += $(shell find -L $(GRHSIM_EXTERNAL) -type f \( -name '*.v' -o -name '*.sv' -o -name '*.vh' -o -name '*.svh' \) | sort)
endif
# File lists may contain nested -f/-F, -y or +incdir+ paths outside the tree.
# Let GRHSIM resolve their full semantics on every invocation.
GRHSIM_INPUTS += $(GRHSIM_HEADERS) $(GRHSIM_EXTERNAL) $(if $(filter %.f,$(RTL_INCLUDE)),grhsim-force)
$(GRHSIM_DIR)/generation.args: private args := $(GRHSIM_GENERATE) $(GRHSIM_HEADERS) $(GRHSIM_EXTERNAL)

$(GRHSIM_MODEL_DIR)/Makefile: $(GRHSIM_INPUTS) $(GEN_VSRC_DIR)/DifftestMacros.svh \
    $(RTL_INCLUDE) $(shell command -v $(GRHSIM_BIN)) $(GRHSIM_DIR)/generation.args
	@printf '\n[grhsim] Generating C++ files...\n' >> $(TIMELOG)
	set -f; $(TIME_CMD) $(GRHSIM_GENERATE)
else ifeq ($(wildcard $(GRHSIM_MODEL_DIR)/grhsim_$(SIM_TOP).hpp),)
$(error Missing grhsim_$(SIM_TOP).hpp in GRHSIM_MODEL_DIR=$(GRHSIM_MODEL_DIR))
endif

GRHSIM_MK := $(GRHSIM_MODEL_DIR)/$(if $(GRHSIM_LOCAL_MODEL),Makefile,grhsim_$(SIM_TOP).hpp)
GRHSIM_LIB := $(GRHSIM_MODEL_DIR)/libgrhsim_$(SIM_TOP).a
GRHSIM_HOST_FLAGS := -DGRHSIM_DEEP_TRACE=$(or $(GRHSIM_DEEP_TRACE),0) $(subst \\\",\",$(EMU_CXXFLAGS)) $(GRHSIM_COMPILE) \
    -DGRHSIM -DGRHSIM_HEADER=\"grhsim_$(SIM_TOP).hpp\" -DGRHSIM_MODEL=GrhSIM_$(SIM_TOP) \
    -I$(GRHSIM_BACKEND) -I$(GRHSIM_MODEL_DIR)
GRHSIM_HOST_SRCS := $(sort $(EMU_CXXFILES))
grhsim_host_obj = $(GRHSIM_DIR)/host/$(patsubst $(CURDIR)/%,%,$(abspath $(1:.cpp=.o)))
GRHSIM_HOST_OBJS := $(foreach src,$(GRHSIM_HOST_SRCS),$(call grhsim_host_obj,$(src)))

grhsim-gen-cpp: $(GRHSIM_MK)

# The emitted Makefile owns the translation units. A flag change also invalidates its PCH.
$(GRHSIM_DIR)/model.args: private args := $(GRHSIM_CXX) $(GRHSIM_COMPILE) $(GRHSIM_MODEL_DIR)
.PHONY: grhsim-check-model
grhsim-check-model: $(GRHSIM_MK)
ifeq ($(GRHSIM_TRACE),1)
	@test -z "$(GRHSIM_FST_INCLUDE)" || test -f "$(GRHSIM_FST_INCLUDE)/fstapi.h" || \
		{ echo "Missing fstapi.h in GRHSIM_FST_INCLUDE"; exit 1; }
	@test -z "$(GRHSIM_FST_LIB)" || test -s "$(GRHSIM_FST_LIB)" || \
		{ echo "Install GRHSIM with libfst or set GRHSIM_FST_INCLUDE and GRHSIM_FST_LIB"; exit 1; }
endif

ifdef GRHSIM_LOCAL_MODEL
$(GRHSIM_LIB): $(GRHSIM_MK) $(GRHSIM_DIR)/model.args grhsim-force | grhsim-check-model
	$(MAKE) -C $(GRHSIM_MODEL_DIR) $(if $(filter %.args,$?),-B) \
		CXX="$(GRHSIM_CXX)" CXXFLAGS="$(GRHSIM_COMPILE)" GRHSIM_MODEL_PCH=1
else
$(GRHSIM_LIB):
	@echo "Missing prebuilt archive $@. Build it in GRHSIM_MODEL_DIR before reuse." >&2
	@exit 1
endif

$(GRHSIM_DIR)/host.args: private args := $(GRHSIM_CXX) $(GRHSIM_HOST_FLAGS) $(GRHSIM_LIBS) $(GRHSIM_LINK) $(GRHSIM_HOST_SRCS)

define GRHSIM_HOST_RULE
$(call grhsim_host_obj,$(1)): $(1) $(GRHSIM_DIR)/host.args $(GRHSIM_MK) | grhsim-check-model
	@mkdir -p $$(@D)
	@echo + CXX $$<
	@$$(GRHSIM_CXX) $$(GRHSIM_HOST_FLAGS) -MMD -MP -c $$< -o $$@
endef
$(foreach src,$(GRHSIM_HOST_SRCS),$(eval $(call GRHSIM_HOST_RULE,$(src))))
-include $(GRHSIM_HOST_OBJS:.o=.d)

$(GRHSIM_TARGET): $(GRHSIM_HOST_OBJS) $(GRHSIM_LIB) $(GRHSIM_LIBS) $(filter %.a,$(GRHSIM_FST_LDFLAGS)) $(SIM_EXTRA_OBJS)
	$(GRHSIM_CXX) $(GRHSIM_HOST_OBJS) $(GRHSIM_LIB) $(GRHSIM_LIBS) $(GRHSIM_LINK) -o $@

grhsim-build-emu: $(GRHSIM_TARGET)
ifdef PGO_WORKLOAD
grhsim-emu: grhsim-gen-cpp
	@mkdir -p $(GRHSIM_DIR)
	$(MAKE) pgo-build PGO_CLEAN_OBJ=grhsim-clean-obj PGO_BUILD_TARGET=grhsim-build-emu \
	    PGO_TARGET=$(GRHSIM_TARGET) PGO_EMU_DIR=$(GRHSIM_DIR)
else
grhsim-emu: grhsim-build-emu
endif

grhsim-clean-obj:
	$(RM) $(GRHSIM_HOST_OBJS) $(GRHSIM_HOST_OBJS:.o=.d) $(GRHSIM_TARGET)
ifdef GRHSIM_LOCAL_MODEL
	@if test -f "$(GRHSIM_MK)"; then $(MAKE) -C $(GRHSIM_MODEL_DIR) clean; fi
endif
