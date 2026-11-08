# =============================================================================
# EML RTL - verification: bit-accurate C++ model of the FP32 e^x datapath
# =============================================================================
#   make            -> build the model (build/exp_model)
#   make help       -> overview of targets and variables
# =============================================================================

CXX       ?= g++
CXXFLAGS  ?= -O2 -march=native
CXXFLAGS  += -std=c++17 -Wall -Wextra -pthread
SRC_DIR   := src
BUILD_DIR := build
MODEL     := $(BUILD_DIR)/exp_model

# Model parameters, passed through to the model, e.g.
#   make exhaustive PARAMS="--wf_r=34 --p_mul_frac=33"
PARAMS    ?=
N         ?= 100000
SEED      ?= 1
X         ?= 1.0
VECTORS   ?= $(BUILD_DIR)/vectors.txt

# RTL simulation (GHDL)
GHDL      ?= ghdl
GHDL_DIR  := $(BUILD_DIR)/ghdl
GHDL_OPTS := --std=08 --workdir=.
RTL_DIR   := ../src
RTL_PKG   := $(RTL_DIR)/exp_fp32_pkg.vhd
RTL_SRCS   = $(wildcard $(RTL_DIR)/*.vhd)
TB_SRCS   := $(wildcard tb/*.vhd)
TB_TOP    ?= tb_exp_fp32
BUBBLES   ?= 25

SRCS      := $(wildcard $(SRC_DIR)/*.cpp)
OBJS      := $(patsubst $(SRC_DIR)/%.cpp,$(BUILD_DIR)/%.o,$(SRCS))
DEPS      := $(OBJS:.o=.d)

.DEFAULT_GOAL := model
.PHONY: model help selftest exhaustive vectors eval tables vhdl pkg-check sim clean

model: $(MODEL)

$(MODEL): $(OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $^

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -MMD -MP -c -o $@ $<

$(BUILD_DIR):
	@mkdir -p $@

-include $(DEPS)

help:
	@printf '%s\n' "EML RTL - bit-accurate FP32 e^x model"
	@printf '%s\n' ""
	@printf '%s\n' "Targets:"
	@printf '%s\n' "  make              build $(MODEL)"
	@printf '%s\n' "  make selftest     special values + 2M random inputs vs reference (fast)"
	@printf '%s\n' "  make exhaustive   all 2^32 inputs vs reference -> $(BUILD_DIR)/exhaustive.txt"
	@printf '%s\n' "  make vectors      RTL test vectors (corners + N random) -> $(VECTORS)"
	@printf '%s\n' "  make eval X=..    trace one input through the datapath (float or 0xHEX)"
	@printf '%s\n' "  make tables       dump constants + ROM contents -> $(BUILD_DIR)/tables.txt"
	@printf '%s\n' "  make vhdl         (re)generate $(RTL_PKG) from the model (+ PARAMS)"
	@printf '%s\n' "  make sim          GHDL: RTL ($(RTL_DIR)) vs model vectors, bit-exact""
	@printf '%s\n' "  make clean        remove $(BUILD_DIR)/*"
	@printf '%s\n' ""
	@printf '%s\n' "Variables (current value):"
	@printf '%s\n' "  PARAMS  = $(PARAMS)   model widths, e.g. \"--wf_r=34 --ftz\" (see src/exp_fp32_model.hpp)"
	@printf '%s\n' "  N       = $(N)     random vectors"
	@printf '%s\n' "  BUBBLES = $(BUBBLES)        % of idle input cycles in sim"
	@printf '%s\n' "  SEED    = $(SEED)"
	@printf '%s\n' "  X       = $(X)"
	@printf '%s\n' ""
	@printf '%s\n' "Reference: x87 long double expl() rounded once to FP32."

selftest: $(MODEL)
	$(MODEL) selftest $(PARAMS)

exhaustive: $(MODEL)
	@$(MODEL) exhaustive $(PARAMS) > $(BUILD_DIR)/exhaustive.txt; st=$$?; \
		cat $(BUILD_DIR)/exhaustive.txt; exit $$st

vectors: $(MODEL)
	$(MODEL) vectors $(VECTORS) --n=$(N) --seed=$(SEED) $(PARAMS)

vhdl: $(MODEL)
	$(MODEL) vhdl $(RTL_PKG) $(PARAMS)

# The committed package must match the model, otherwise the sim is meaningless
pkg-check: $(MODEL)
	@$(MODEL) vhdl $(BUILD_DIR)/exp_fp32_pkg.check.vhd $(PARAMS) >/dev/null
	@cmp -s $(BUILD_DIR)/exp_fp32_pkg.check.vhd $(RTL_PKG) || \
		{ echo "ERROR: $(RTL_PKG) is out of date w.r.t. the model -> run 'make vhdl'"; exit 1; }

sim: pkg-check vectors
	@mkdir -p $(GHDL_DIR)
	cd $(GHDL_DIR) && $(GHDL) -i $(GHDL_OPTS) $(addprefix $(CURDIR)/,$(RTL_SRCS) $(TB_SRCS))
	cd $(GHDL_DIR) && $(GHDL) -m $(GHDL_OPTS) $(TB_TOP)
	cd $(GHDL_DIR) && $(GHDL) -r $(GHDL_OPTS) $(TB_TOP) -gG_VECTORS=$(abspath $(VECTORS)) \
		-gG_BUBBLE_PCT=$(BUBBLES) --ieee-asserts=disable

eval: $(MODEL)
	$(MODEL) eval $(X) $(PARAMS)

tables: $(MODEL)
	$(MODEL) tables $(BUILD_DIR)/tables.txt $(PARAMS)

clean:
	rm -rf $(BUILD_DIR)/*
