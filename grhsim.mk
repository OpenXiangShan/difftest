# GRHSIM uses the standard DiffTest DPI-C interface.
GRHSIM_BIN ?= grhsim
GRHSIM_CXX ?= clang++
GRHSIM_DIR := $(abspath $(BUILD_DIR)/grhsim-compile)
GRHSIM_TARGET := $(GRHSIM_DIR)/$(EMU_ELF_NAME)
GRHSIM_CXXFLAGS := -std=c++20 $(EMU_OPTIMIZE) -fno-strict-aliasing -Wno-psabi

ifneq ($(filter-out 0,$(EMU_THREADS)),)
$(error GRHSIM does not support EMU_THREADS)
endif
ifneq ($(filter-out 0 1,$(EMU_COVERAGE)),)
$(error GRHSIM requires EMU_COVERAGE=1 or EMU_COVERAGE=0)
endif
ifneq ($(strip $(GRHSIM_COVERAGE_FLAGS)),)
ifneq ($(EMU_COVERAGE),1)
$(error GRHSIM_COVERAGE_FLAGS requires EMU_COVERAGE=1)
endif
endif
ifeq ($(EMU_TRACE),0)
ifneq ($(strip $(GRHSIM_TRACE_FLAGS)),)
$(error GRHSIM_TRACE_FLAGS requires EMU_TRACE=fst)
endif
endif
ifneq ($(filter-out 0 1 fst FST,$(EMU_TRACE)),)
$(error GRHSIM supports FST only. Use EMU_TRACE=fst or EMU_TRACE=0)
endif
ifneq ($(filter-out 0 1,$(EMU_SNAPSHOT)),)
$(error GRHSIM requires EMU_SNAPSHOT=1 or EMU_SNAPSHOT=0)
endif

# Keep the debug APIs in the ordinary emulator. Neither feature records
# anything until the corresponding runtime option is supplied.
GRHSIM_TRACE := $(if $(filter 0,$(EMU_TRACE)),0,1)
GRHSIM_SNAPSHOT := $(if $(filter 0,$(EMU_SNAPSHOT)),0,1)
GRHSIM_FEATURES := -DWOLVRIX_GRHSIM_WAVEFORM=$(GRHSIM_TRACE) -DWOLVRIX_GRHSIM_SNAPSHOT=$(GRHSIM_SNAPSHOT)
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
GRHSIM_FEATURES += -DWOLVRIX_GRHSIM_DEEP_TRACE=1
endif
endif
ifeq ($(GRHSIM_SNAPSHOT),1)
GRHSIM_DEBUG_FLAGS += --snapshot
GRHSIM_EXTRA_SRCS += $(GRHSIM_BACKEND)/snapshot.cpp
endif
ifeq ($(EMU_COVERAGE),1)
GRHSIM_DEBUG_FLAGS += $(if $(strip $(GRHSIM_COVERAGE_FLAGS)),$(GRHSIM_COVERAGE_FLAGS),--coverage)
GRHSIM_FEATURES += -DWOLVRIX_GRHSIM_COVERAGE=1
endif

ifeq ($(GRHSIM_TRACE),1)
ifneq ($(filter-out emu-mk grhsim-gen-cpp clean clean-obj coverage,$(MAKECMDGOALS)),)
GRHSIM_FST_CFLAGS := $(if $(GRHSIM_FST_INCLUDE),-I$(GRHSIM_FST_INCLUDE),$(shell $(GRHSIM_BIN) --cflags))
GRHSIM_FST_LDFLAGS := $(if $(GRHSIM_FST_LIB),$(GRHSIM_FST_LIB) -lz,$(shell $(GRHSIM_BIN) --ldflags))
ifeq ($(and $(GRHSIM_FST_CFLAGS),$(GRHSIM_FST_LDFLAGS)),)
$(error Cannot query $(GRHSIM_BIN) --cflags or --ldflags. Install GRHSIM or set GRHSIM_FST_INCLUDE and GRHSIM_FST_LIB)
endif
GRHSIM_FEATURES += $(GRHSIM_FST_CFLAGS)
endif
endif

# Keep a single -lz after libfst. Gzip images and snapshots also use it without tracing.
GRHSIM_DEBUG_LIBS := $(or $(GRHSIM_FST_LDFLAGS),$(if $(GRHSIM_DEBUG_FLAGS),-lz),$(filter -lz,$(SIM_LDFLAGS)))
GRHSIM_COMPILE := $(GRHSIM_CXXFLAGS) $(PGO_CFLAGS) $(GRHSIM_FEATURES)
GRHSIM_LINK := $(filter-out -lz,$(SIM_LDFLAGS)) $(PGO_LDFLAGS) $(GRHSIM_LDLIBS) $(GRHSIM_DEBUG_LIBS) -ldl -pthread

.PHONY: grhsim-force grhsim-gen-cpp grhsim-build-emu emu-mk clean-obj
grhsim-force:

# Keep timestamps stable on repeated builds with the same arguments.
$(GRHSIM_DIR)/%.args: grhsim-force
	@mkdir -p $(@D)
	@printf '%s\n' '$(args)' > $@.tmp
	@cmp -s $@.tmp $@ && rm $@.tmp || mv $@.tmp $@

# Setting GRHSIM_MODEL_DIR selects an already generated model.
ifndef GRHSIM_MODEL_DIR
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
GRHSIM_SOURCES := $(sort $(SIM_VSRC)) -F $(GRHSIM_FILELIST)
else ifeq ($(CHISEL_TARGET),chirrtl)
GRHSIM_INPUTS := $(RTL_DIR)/$(SIM_TOP).fir $(sort $(SIM_VSRC))
GRHSIM_SOURCES := $(foreach layer,$(GRHSIM_FIRRTL_LAYERS),--firrtl-layer $(layer)) $(GRHSIM_INPUTS)
else
$(error GRHSIM requires CHISEL_TARGET=chirrtl or CHISEL_TARGET=systemverilog)
endif
GRHSIM_FLAGS := --cc --top-module $(SIM_TOP) --Mdir $(GRHSIM_MODEL_DIR) \
                -I$(VSRC_DIR) -I$(GEN_VSRC_DIR) -I$(RTL_DIR) $(SIM_VFLAGS)
GRHSIM_GENERATE := $(GRHSIM_BIN) $(GRHSIM_DEBUG_FLAGS) $(GRHSIM_FLAGS) $(GRHSIM_SOURCES)

$(GRHSIM_DIR)/generation.args: private args := $(GRHSIM_GENERATE)

$(GRHSIM_MODEL_DIR)/Makefile: $(GRHSIM_INPUTS) $(GEN_VSRC_DIR)/DifftestMacros.svh \
    $(RTL_INCLUDE) $(shell command -v $(GRHSIM_BIN)) $(GRHSIM_DIR)/generation.args
	@printf '\n[grhsim] Generating C++ files...\n' >> $(TIMELOG)
	set -f; WOLVRIX_GRHSIM_WAVEFORM=$(GRHSIM_TRACE) WOLVRIX_GRHSIM_SNAPSHOT=$(GRHSIM_SNAPSHOT) $(TIME_CMD) $(GRHSIM_GENERATE)
else ifeq ($(wildcard $(GRHSIM_MODEL_DIR)/grhsim_$(SIM_TOP).hpp),)
$(error Missing grhsim_$(SIM_TOP).hpp in GRHSIM_MODEL_DIR=$(GRHSIM_MODEL_DIR))
endif

GRHSIM_MK := $(GRHSIM_MODEL_DIR)/Makefile
GRHSIM_LIB := $(GRHSIM_MODEL_DIR)/libgrhsim_$(SIM_TOP).a
GRHSIM_HOST_FLAGS := $(subst \\\",\",$(EMU_CXXFLAGS)) $(GRHSIM_COMPILE) \
    -DGRHSIM -DGRHSIM_HEADER=\"grhsim_$(SIM_TOP).hpp\" -DGRHSIM_MODEL=GrhSIM_$(SIM_TOP) \
    -I$(GRHSIM_BACKEND) -I$(GRHSIM_MODEL_DIR)
GRHSIM_HOST_SRCS := $(sort $(EMU_CXXFILES) $(GRHSIM_EXTRA_SRCS))
GRHSIM_HOST_OBJS := $(addprefix $(GRHSIM_DIR)/host/,$(notdir $(GRHSIM_HOST_SRCS:.cpp=.o)))

emu-mk: grhsim-gen-cpp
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
	@grep -q 'dump_waveform(' $(GRHSIM_MODEL_DIR)/grhsim_$(SIM_TOP).hpp || \
		{ echo "Regenerate the GRHSIM model with --trace-fst or set EMU_TRACE=0"; exit 1; }
else
	@! grep -q 'dump_waveform(' $(GRHSIM_MODEL_DIR)/grhsim_$(SIM_TOP).hpp || \
		{ echo "This model requires FST. Use EMU_TRACE=fst or regenerate without --trace-fst"; exit 1; }
endif
ifeq ($(GRHSIM_SNAPSHOT),1)
	@grep -q 'save_snapshot(' $(GRHSIM_MODEL_DIR)/grhsim_$(SIM_TOP).hpp || \
		{ echo "Regenerate the GRHSIM model with --snapshot or set EMU_SNAPSHOT=0"; exit 1; }
else
	@! grep -q 'save_snapshot(' $(GRHSIM_MODEL_DIR)/grhsim_$(SIM_TOP).hpp || \
		{ echo "This model includes snapshots. Use EMU_SNAPSHOT=1 or regenerate without --snapshot"; exit 1; }
endif

ifeq ($(GRHSIM_TRACE),1)
ifneq ($(GRHSIM_TRACE_LEVEL),state-only)
	@sed -n '/^class GrhSIM_$(SIM_TOP)::Debug {/,/^};/p' $(GRHSIM_MODEL_DIR)/grhsim_$(SIM_TOP).hpp | grep -q 'dump_waveform(' || \
		{ echo "Regenerate with --trace-level $(GRHSIM_TRACE_LEVEL)"; exit 1; }
endif
endif
ifeq ($(EMU_COVERAGE),1)
	@grep -q 'write_coverage(' $(GRHSIM_MODEL_DIR)/grhsim_$(SIM_TOP).hpp || \
		{ echo "Regenerate with --coverage or set EMU_COVERAGE=0"; exit 1; }
else
	@! grep -q 'write_coverage(' $(GRHSIM_MODEL_DIR)/grhsim_$(SIM_TOP).hpp || \
		{ echo "This model includes coverage reconstruction. Use EMU_COVERAGE=1 or regenerate without coverage"; exit 1; }
endif

$(GRHSIM_LIB): $(GRHSIM_MK) $(GRHSIM_DIR)/model.args grhsim-force | grhsim-check-model
	$(MAKE) -C $(GRHSIM_MODEL_DIR) $(if $(filter %.args,$?),-B) \
		CXX="$(GRHSIM_CXX)" CXXFLAGS="$(GRHSIM_COMPILE)" GRHSIM_MODEL_PCH=1

$(GRHSIM_DIR)/host.args: private args := $(GRHSIM_CXX) $(GRHSIM_HOST_FLAGS) $(GRHSIM_LIBS) $(GRHSIM_LINK) $(GRHSIM_HOST_SRCS)

define GRHSIM_HOST_RULE
$(GRHSIM_DIR)/host/$(notdir $(1:.cpp=.o)): $(1) $(GRHSIM_DIR)/host.args $(GRHSIM_MK) | grhsim-check-model
	@mkdir -p $$(@D)
	@echo + CXX $$<
	@$$(GRHSIM_CXX) $$(GRHSIM_HOST_FLAGS) -MMD -MP -c $$< -o $$@
endef
$(foreach src,$(GRHSIM_HOST_SRCS),$(eval $(call GRHSIM_HOST_RULE,$(src))))
-include $(GRHSIM_HOST_OBJS:.o=.d)

$(GRHSIM_TARGET): $(GRHSIM_HOST_OBJS) $(GRHSIM_LIB) $(GRHSIM_LIBS) $(filter %.a,$(GRHSIM_FST_LDFLAGS)) | $(SIM_EXTRA_OBJS)
	$(GRHSIM_CXX) $(GRHSIM_HOST_OBJS) $(GRHSIM_LIB) $(GRHSIM_LIBS) $(GRHSIM_LINK) -o $@

grhsim-build-emu: $(GRHSIM_TARGET)
emu: grhsim-build-emu
	@ln -sf $(GRHSIM_TARGET) $(EMU)

clean-obj:
	$(RM) $(GRHSIM_HOST_OBJS) $(GRHSIM_HOST_OBJS:.o=.d) $(GRHSIM_TARGET)
	@if test -f "$(GRHSIM_MK)"; then $(MAKE) -C $(GRHSIM_MODEL_DIR) clean; fi

# Report existing runs without regenerating RTL or moving the raw counters.
GRHSIM_COVERAGE_BIN ?= $(GRHSIM_BIN)-coverage
COVERAGE_DATA ?= $(wildcard $(BUILD_DIR)/*.grhsim.coverage.dat)
COVERAGE_DIR ?= $(BUILD_DIR)/grhsim-coverage
.PHONY: coverage
coverage:
	@test -n "$(strip $(COVERAGE_DATA))" || { echo "No GRHSIM data. Run emu with --dump-coverage or set COVERAGE_DATA."; exit 1; }
	"$(GRHSIM_COVERAGE_BIN)" --annotate "$(COVERAGE_DIR)/annotated" --html "$(COVERAGE_DIR)" \
	    $(GRHSIM_REPORT_FLAGS) $(foreach file,$(COVERAGE_DATA),"$(file)")
