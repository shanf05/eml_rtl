# =============================================================================
# EML RTL - verification: bit-accurate C++ models + GHDL simulation
# =============================================================================
#   make            -> build the model (build/fp32_model)
#   make help       -> overview of targets and variables
# =============================================================================

CXX       ?= g++
CXXFLAGS  ?= -O2 -march=native
CXXFLAGS  += -std=c++17 -Wall -Wextra -pthread
SRC_DIR   := src
BUILD_DIR := build
MODEL     := $(BUILD_DIR)/fp32_model

# Function under test: exp | ln
FUNC      ?= exp
# ln only: domain handling of y <= 0 (0 = IEEE, 1 = ln|y|, 2 = clamp to 2^-149)
LN_DOMAIN ?= 0

# Model parameters, passed through to the model, e.g.
#   make exhaustive FUNC=exp PARAMS="--wf_r=34 --p_mul_frac=33"
PARAMS    ?=
N         ?= 100000
SEED      ?= 1
X         ?= 1.0
VECTORS   ?= $(BUILD_DIR)/vectors_$(FUNC).txt

ifeq ($(FUNC),ln)
MPARAMS   := --func=ln --domain=$(LN_DOMAIN) $(PARAMS)
SIM_GEN   := -gG_DOMAIN=$(LN_DOMAIN)
else
MPARAMS   := --func=$(FUNC) $(PARAMS)
SIM_GEN   :=
endif

# RTL simulation (GHDL)
GHDL      ?= ghdl
GHDL_DIR  := $(BUILD_DIR)/ghdl
GHDL_OPTS := --std=08 --workdir=.
RTL_DIR   := ../rtl
RTL_PKG   := $(RTL_DIR)/$(FUNC)_fp32_pkg.vhd
RTL_SRCS   = $(wildcard $(RTL_DIR)/*.vhd)
TB_SRCS   := $(wildcard tb/*.vhd)
TB_TOP    ?= tb_fp32_unary
BUBBLES   ?= 25

SRCS      := $(wildcard $(SRC_DIR)/*.cpp)
OBJS      := $(patsubst $(SRC_DIR)/%.cpp,$(BUILD_DIR)/%.o,$(SRCS))
DEPS      := $(OBJS:.o=.d)

.DEFAULT_GOAL := model
.PHONY: model help selftest exhaustive vectors eval tables vhdl pkg-check sim sim-all clean

model: $(MODEL)

$(MODEL): $(OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $^

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -MMD -MP -c -o $@ $<

$(BUILD_DIR):
	@mkdir -p $@

-include $(DEPS)

help:
	@printf '%s\n' "EML RTL - bit-accurate FP32 exp / ln models + RTL simulation"
	@printf '%s\n' ""
	@printf '%s\n' "Targets (all act on FUNC):"
	@printf '%s\n' "  make              build $(MODEL)"
	@printf '%s\n' "  make selftest     special values + 2M random inputs vs reference (fast)"
	@printf '%s\n' "  make exhaustive   all 2^32 inputs vs reference -> $(BUILD_DIR)/exhaustive_<FUNC>.txt"
	@printf '%s\n' "  make vectors      RTL test vectors (corners + N random) -> $(VECTORS)"
	@printf '%s\n' "  make eval X=..    trace one input through the datapath (float or 0xHEX)"
	@printf '%s\n' "  make tables       dump constants + ROM contents -> $(BUILD_DIR)/tables_<FUNC>.txt"
	@printf '%s\n' "  make vhdl         (re)generate $(RTL_PKG) from the model (+ PARAMS)"
	@printf '%s\n' "  make sim          GHDL: RTL ($(RTL_DIR)) vs model vectors, bit-exact"
	@printf '%s\n' "  make sim-all      sim for exp and ln (all three ln domain modes)"
	@printf '%s\n' "  make clean        remove $(BUILD_DIR)/*"
	@printf '%s\n' ""
	@printf '%s\n' "Variables (current value):"
	@printf '%s\n' "  FUNC      = $(FUNC)       exp | ln"
	@printf '%s\n' "  LN_DOMAIN = $(LN_DOMAIN)         ln: 0 = IEEE, 1 = ln|y|, 2 = clamp y<=0 to 2^-149"
	@printf '%s\n' "  PARAMS    = $(PARAMS)   model widths, e.g. \"--wf_acc=52\" (see src/*_model.hpp)"
	@printf '%s\n' "  N         = $(N)    random vectors"
	@printf '%s\n' "  SEED      = $(SEED)"
	@printf '%s\n' "  X         = $(X)"
	@printf '%s\n' "  BUBBLES   = $(BUBBLES)        % of idle input cycles in sim"
	@printf '%s\n' ""
	@printf '%s\n' "Reference: x87 long double expl()/logl() rounded once to FP32."

selftest: $(MODEL)
	$(MODEL) selftest $(MPARAMS)

exhaustive: $(MODEL)
	@$(MODEL) exhaustive $(MPARAMS) > $(BUILD_DIR)/exhaustive_$(FUNC).txt; st=$$?; \
		cat $(BUILD_DIR)/exhaustive_$(FUNC).txt; exit $$st

vectors: $(MODEL)
	$(MODEL) vectors $(VECTORS) --n=$(N) --seed=$(SEED) $(MPARAMS)

eval: $(MODEL)
	$(MODEL) eval $(X) $(MPARAMS)

tables: $(MODEL)
	$(MODEL) tables $(BUILD_DIR)/tables_$(FUNC).txt $(MPARAMS)

vhdl: $(MODEL)
	$(MODEL) vhdl $(RTL_PKG) $(MPARAMS)

# The committed package must match the model, otherwise the sim is meaningless
pkg-check: $(MODEL)
	@$(MODEL) vhdl $(BUILD_DIR)/$(FUNC)_fp32_pkg.check.vhd $(MPARAMS) >/dev/null
	@cmp -s $(BUILD_DIR)/$(FUNC)_fp32_pkg.check.vhd $(RTL_PKG) || \
		{ echo "ERROR: $(RTL_PKG) is out of date w.r.t. the model -> run 'make vhdl FUNC=$(FUNC)'"; exit 1; }

sim: pkg-check vectors
	@mkdir -p $(GHDL_DIR)
	cd $(GHDL_DIR) && $(GHDL) -i $(GHDL_OPTS) $(addprefix $(CURDIR)/,$(RTL_SRCS) $(TB_SRCS))
	cd $(GHDL_DIR) && $(GHDL) -m $(GHDL_OPTS) $(TB_TOP)
	cd $(GHDL_DIR) && $(GHDL) -r $(GHDL_OPTS) $(TB_TOP) -gG_FUNC=$(FUNC) $(SIM_GEN) \
		-gG_VECTORS=$(abspath $(VECTORS)) -gG_BUBBLE_PCT=$(BUBBLES) --ieee-asserts=disable

sim-all:
	$(MAKE) sim FUNC=exp
	$(MAKE) sim FUNC=ln LN_DOMAIN=0
	$(MAKE) sim FUNC=ln LN_DOMAIN=1
	$(MAKE) sim FUNC=ln LN_DOMAIN=2

clean:
	rm -rf $(BUILD_DIR)/*
