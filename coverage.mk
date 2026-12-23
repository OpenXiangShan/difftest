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

# Report existing counters without elaborating RTL or rebuilding the emulator.
.PHONY: coverage verilator-coverage grhsim-coverage
coverage: $(if $(filter 1,$(GRHSIM)),grhsim-coverage,verilator-coverage)

VERILATOR_COVERAGE_BIN ?= verilator_coverage
GRHSIM_COVERAGE_BIN ?= $(or $(GRHSIM_BIN),grhsim)-coverage

# Keep the single-run directory name used by CI. Multiple data files describe
# one report. Never move the inputs, so a second report can reuse them.
verilator-coverage: COVERAGE_DATA ?= $(filter-out %.grhsim.coverage.dat,$(wildcard $(BUILD_DIR)/*.coverage.dat))
verilator-coverage: COVERAGE_DIR ?= $(DESIGN_DIR)/$(if $(word 2,$(COVERAGE_DATA)),verilator.coverage,$(basename $(notdir $(COVERAGE_DATA))))
verilator-coverage:
	@test -n "$(strip $(COVERAGE_DATA))" || { echo "No Verilator counters. Run emu with --dump-coverage or set COVERAGE_DATA."; exit 1; }
	"$(VERILATOR_COVERAGE_BIN)" --annotate "$(COVERAGE_DIR)" --annotate-min 1 $(foreach file,$(COVERAGE_DATA),"$(file)")
	@python3 scripts/coverage/coverage.py "$(COVERAGE_DIR)"
	@python3 scripts/coverage/statistics.py "$(COVERAGE_DIR)" > "$(COVERAGE_DIR)/coverage_$(SIM_TOP).log"

grhsim-coverage: COVERAGE_DATA ?= $(wildcard $(BUILD_DIR)/*.grhsim.coverage.dat)
grhsim-coverage: COVERAGE_DIR ?= $(BUILD_DIR)/grhsim-coverage
# JSON also works when elaboration used temporary inline Verilog sources.
grhsim-coverage:
	@test -n "$(strip $(COVERAGE_DATA))" || { echo "No GRHSIM counters. Run emu with --dump-coverage or set COVERAGE_DATA."; exit 1; }
	@mkdir -p "$(COVERAGE_DIR)"
	"$(GRHSIM_COVERAGE_BIN)" --json "$(COVERAGE_DIR)/coverage.json" $(GRHSIM_REPORT_FLAGS) \
	    $(foreach file,$(COVERAGE_DATA),"$(file)")
