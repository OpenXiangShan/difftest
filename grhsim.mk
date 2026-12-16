# GRHSIM uses the standard DiffTest DPI-C interface.
GRHSIM_BIN ?= grhsim
GRHSIM_CXX ?= clang++
GRHSIM_DIR := $(abspath $(BUILD_DIR)/grhsim-compile)
GRHSIM_TARGET := $(GRHSIM_DIR)/$(EMU_ELF_NAME)
GRHSIM_CXXFLAGS := -std=c++20 $(EMU_OPTIMIZE) -fno-strict-aliasing -Wno-psabi

ifneq ($(filter-out 0,$(EMU_TRACE) $(EMU_SNAPSHOT) $(EMU_COVERAGE) $(EMU_THREADS)),)
$(error GRHSIM does not support EMU_TRACE, EMU_SNAPSHOT, EMU_COVERAGE or EMU_THREADS)
endif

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
GRHSIM_INPUTS := $(RTL_DIR)/$(SIM_TOP).fir $(sort $(SIM_VSRC))
GRHSIM_FLAGS := --cc --top-module $(SIM_TOP) --Mdir $(GRHSIM_MODEL_DIR) \
                -I$(VSRC_DIR) -I$(GEN_VSRC_DIR) -I$(RTL_DIR) $(SIM_VFLAGS)
GRHSIM_GENERATE := $(GRHSIM_BIN) $(GRHSIM_FLAGS) $(GRHSIM_INPUTS)

$(GRHSIM_DIR)/generation.args: private args := $(GRHSIM_GENERATE)

$(GRHSIM_MODEL_DIR)/Makefile: $(GRHSIM_INPUTS) $(GEN_VSRC_DIR)/DifftestMacros.svh \
    $(RTL_INCLUDE) $(shell command -v $(GRHSIM_BIN)) $(GRHSIM_DIR)/generation.args
	@printf '\n[grhsim] Generating C++ files...\n' >> $(TIMELOG)
	$(TIME_CMD) $(GRHSIM_GENERATE)
else ifeq ($(wildcard $(GRHSIM_MODEL_DIR)/grhsim_$(SIM_TOP).hpp),)
$(error Missing grhsim_$(SIM_TOP).hpp in GRHSIM_MODEL_DIR=$(GRHSIM_MODEL_DIR))
endif

GRHSIM_MK := $(GRHSIM_MODEL_DIR)/Makefile
GRHSIM_LIB := $(GRHSIM_MODEL_DIR)/libgrhsim_$(SIM_TOP).a
GRHSIM_HOST_FLAGS := $(subst \\\",\",$(EMU_CXXFLAGS)) $(GRHSIM_CXXFLAGS) \
    -DGRHSIM -DGRHSIM_HEADER=\"grhsim_$(SIM_TOP).hpp\" -DGRHSIM_MODEL=GrhSIM_$(SIM_TOP) \
    -I$(abspath src/test/csrc/grhsim) -I$(GRHSIM_MODEL_DIR)
GRHSIM_HOST_SRCS := $(sort $(EMU_CXXFILES))
GRHSIM_HOST_OBJS := $(addprefix $(GRHSIM_DIR)/host/,$(notdir $(GRHSIM_HOST_SRCS:.cpp=.o)))

emu-mk: grhsim-gen-cpp
grhsim-gen-cpp: $(GRHSIM_MK)

# The emitted Makefile owns the translation units. A flag change also invalidates its PCH.
$(GRHSIM_DIR)/model.args: private args := $(GRHSIM_CXX) $(GRHSIM_CXXFLAGS) $(GRHSIM_MODEL_DIR)
$(GRHSIM_LIB): $(GRHSIM_MK) $(GRHSIM_DIR)/model.args grhsim-force
	$(MAKE) -C $(GRHSIM_MODEL_DIR) $(if $(filter %.args,$?),-B) \
		CXX="$(GRHSIM_CXX)" CXXFLAGS="$(GRHSIM_CXXFLAGS)" GRHSIM_MODEL_PCH=1

$(GRHSIM_DIR)/host.args: private args := $(GRHSIM_CXX) $(GRHSIM_HOST_FLAGS) $(SIM_LDFLAGS) $(GRHSIM_HOST_SRCS)

define GRHSIM_HOST_RULE
$(GRHSIM_DIR)/host/$(notdir $(1:.cpp=.o)): $(1) $(GRHSIM_DIR)/host.args $(GRHSIM_MK)
	@mkdir -p $$(@D)
	@echo + CXX $$<
	@$$(GRHSIM_CXX) $$(GRHSIM_HOST_FLAGS) -MMD -MP -c $$< -o $$@
endef
$(foreach src,$(GRHSIM_HOST_SRCS),$(eval $(call GRHSIM_HOST_RULE,$(src))))
-include $(GRHSIM_HOST_OBJS:.o=.d)

$(GRHSIM_TARGET): $(GRHSIM_HOST_OBJS) $(GRHSIM_LIB) | $(SIM_EXTRA_OBJS)
	$(GRHSIM_CXX) $^ $(SIM_LDFLAGS) -ldl -pthread -o $@

grhsim-build-emu: $(GRHSIM_TARGET)
emu: grhsim-build-emu
	@ln -sf $(GRHSIM_TARGET) $(EMU)

clean-obj:
	$(RM) $(GRHSIM_HOST_OBJS) $(GRHSIM_HOST_OBJS:.o=.d) $(GRHSIM_TARGET)
	@if test -f "$(GRHSIM_MK)"; then $(MAKE) -C $(GRHSIM_MODEL_DIR) clean; fi
