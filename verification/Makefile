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

# Function under test: exp | ln (unary) | sub | eml (binary) | master (EML master formula)
FUNC      ?= exp
# master: tree depth and number of input variables
DEPTH     ?= 4
NVARS     ?= 2
# ln / eml: domain handling of y <= 0 (0 = IEEE, 1 = ln|y|, 2 = clamp to 2^-149)
LN_DOMAIN ?= 0
# eml / master: phase-bit mode (+- i*pi flag per value, G_PHASE); default on for master
PHASE     ?= $(if $(filter master,$(FUNC)),1,0)

# Model parameters, passed through to the model, e.g.
#   make exhaustive FUNC=exp PARAMS="--wf_r=34 --p_mul_frac=33"
PARAMS    ?=
N         ?= 100000
SEED      ?= 1
X         ?= 1.0
VECTORS   ?= $(BUILD_DIR)/vectors_$(FUNC)$(if $(filter eml1,$(FUNC)$(PHASE)),_phase).txt

# per function: model options, TB generics, testbench, generated packages to check
ifneq ($(filter ln eml,$(FUNC)),)
MPARAMS   := --func=$(FUNC) --domain=$(LN_DOMAIN) $(PARAMS)
SIM_GEN   := -gG_DOMAIN=$(LN_DOMAIN)
ifeq ($(FUNC)$(PHASE),eml1)
MPARAMS   += --phase=1
SIM_GEN   += -gG_PHASE=true
endif
else
MPARAMS   := --func=$(FUNC) $(PARAMS)
SIM_GEN   :=
endif
ifeq ($(FUNC),search)
TB_TOP    ?= tb_eml_search
TARGET    ?= sub
NCFG      ?= 256
TOL       ?= 16
SEARCH_DIR = $(abspath $(BUILD_DIR))/search_$(TARGET)
SIM_GEN   := -gG_DIR=$(SEARCH_DIR)
VEC_CMD    = mkdir -p $(SEARCH_DIR) && $(MODEL) search gen $(SEARCH_DIR) --target=$(TARGET) --n=$(N) \
             --ncfg=$(NCFG) --tol=$(TOL) --seed=$(SEED)
else ifeq ($(FUNC),axi)
TB_TOP    ?= tb_eml_axi
AXI_CFG   ?= 0000040000302CF
STALL     ?= 30
GAP       ?= 10
SIM_GEN   := -gG_STALL_PCT=$(STALL) -gG_GAP_PCT=$(GAP)
VEC_CMD    = $(MODEL) master vectors $(VECTORS) --depth=4 --vars=2 --phase=1 --cfg=$(AXI_CFG) \
             --n=$(N) --seed=$(SEED)
else ifeq ($(FUNC),master)
TB_TOP    ?= tb_eml_master
SIM_GEN   := -gG_DEPTH=$(DEPTH) -gG_NUM_VARS=$(NVARS) -gG_DOMAIN=$(LN_DOMAIN) \
             -gG_PHASE=$(if $(filter 1,$(PHASE)),true,false)
VEC_CMD    = $(MODEL) master vectors $(VECTORS) --depth=$(DEPTH) --vars=$(NVARS) --phase=$(PHASE) \
             --domain=$(LN_DOMAIN) --n=$(N) --seed=$(SEED) $(PARAMS)
else ifneq ($(filter sub eml,$(FUNC)),)
TB_TOP    ?= tb_fp32_binary
else
TB_TOP    ?= tb_fp32_unary
endif
VEC_CMD   ?= $(MODEL) vectors $(VECTORS) --n=$(N) --seed=$(SEED) $(MPARAMS)
PKG_FUNCS := $(if $(filter eml master axi search,$(FUNC)),exp ln,$(filter exp ln,$(FUNC)))
# widths of the generated packages: PARAMS only apply when FUNC is exp or ln itself
PKG_PARAMS = $(if $(filter exp ln,$(FUNC)),$(PARAMS))

# RTL simulation (GHDL)
GHDL      ?= ghdl
GHDL_DIR  := $(BUILD_DIR)/ghdl
GHDL_OPTS := --std=08 --workdir=.
RTL_DIR   := ../rtl
RTL_PKG   := $(RTL_DIR)/$(FUNC)_fp32_pkg.vhd
RTL_SRCS   = $(wildcard $(RTL_DIR)/*.vhd)
TB_SRCS   := $(wildcard tb/*.vhd)
BUBBLES   ?= 25

SRCS      := $(wildcard $(SRC_DIR)/*.cpp)
OBJS      := $(patsubst $(SRC_DIR)/%.cpp,$(BUILD_DIR)/%.o,$(SRCS))
DEPS      := $(OBJS:.o=.d)

.DEFAULT_GOAL := model
.PHONY: model help selftest exhaustive accuracy vectors eval tables vhdl pkg-check sim sim-all eml-trees tree clean

# EML compiler of the reference package (needs its .venv, see submodules/SymbolicRegressionPackage)
EML_COMPILER_DIR := ../submodules/SymbolicRegressionPackage/EML_toolkit/EmL_compiler
EML_PYTHON       ?= $(EML_COMPILER_DIR)/.venv/bin/python
EML_UNARY        ?= 0 2 Pi Log[x] -x Sqrt[x] Sin[x]
EML_BINARY       ?= Plus[x,y] Subtract[x,y] Times[x,y] x/y
TREE_DIR         := $(BUILD_DIR)/eml_trees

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
	@printf '%s\n' "  make exhaustive   exp/ln: all 2^32 inputs vs reference -> $(BUILD_DIR)/exhaustive_<FUNC>.txt"
	@printf '%s\n' "  make accuracy     eml: N random (x, y) vs exp(x) - ln(y) in long double"
	@printf '%s\n' "  make vectors      RTL test vectors (corners + N random) -> $(VECTORS)"
	@printf '%s\n' "  make eval X=..    trace one input (sub/eml: X=\"a b\"), float or 0xHEX"
	@printf '%s\n' "  make tables       dump constants + ROM contents -> $(BUILD_DIR)/tables_<FUNC>.txt"
	@printf '%s\n' "  make vhdl         exp/ln: (re)generate $(RTL_PKG) from the model (+ PARAMS)"
	@printf '%s\n' "  make sim          GHDL: RTL ($(RTL_DIR)) vs model vectors, bit-exact"
	@printf '%s\n' "  make sim-all      sim for exp, ln (3 domain modes), sub and eml"
	@printf '%s\n' "  make eml-trees    compile formulas to pure EML (reference compiler) and evaluate the"
	@printf '%s\n' "                    trees with the FP32 hw model vs complex reference (+ LN_DOMAIN)"
	@printf '%s\n' "  make tree T=f X.. evaluate one EML tree file/expr: X=\"--xs=lo:hi:st [--ys=..] [--verbose]\""
	@printf '%s\n' "  make clean        remove $(BUILD_DIR)/*"
	@printf '%s\n' ""
	@printf '%s\n' "Variables (current value):"
	@printf '%s\n' "  FUNC      = $(FUNC)       exp | ln | sub | eml | master | axi (eml_axi) | search (eml_search)"
	@printf '%s\n' "  TARGET    = sub         search: sub|add|mul|div|logx|expx (+ NCFG=, TOL=, N = samples)"
	@printf '%s\n' "  DEPTH     = $(DEPTH)         master: tree depth"
	@printf '%s\n' "  NVARS     = $(NVARS)         master: input variables"
	@printf '%s\n' "  LN_DOMAIN = $(LN_DOMAIN)         ln/eml: 0 = IEEE, 1 = ln|y|, 2 = clamp y<=0 to 2^-149"
	@printf '%s\n' "  PARAMS    = $(PARAMS)   model widths, e.g. \"--wf_acc=52\" (see src/*_model.hpp)"
	@printf '%s\n' "  N         = $(N)    random vectors"
	@printf '%s\n' "  SEED      = $(SEED)"
	@printf '%s\n' "  X         = $(X)"
	@printf '%s\n' "  PHASE     = $(PHASE)         eml: 1 = phase-bit mode (G_PHASE)"
	@printf '%s\n' "  BUBBLES   = $(BUBBLES)        % of idle input cycles in sim"
	@printf '%s\n' ""
	@printf '%s\n' "Reference: x87 long double expl()/logl() rounded once to FP32."

selftest: $(MODEL)
	$(MODEL) selftest $(MPARAMS)

accuracy: $(MODEL)
	$(MODEL) accuracy $(MPARAMS) --n=$(N) --seed=$(SEED)

exhaustive: $(MODEL)
	@$(MODEL) exhaustive $(MPARAMS) > $(BUILD_DIR)/exhaustive_$(FUNC).txt; st=$$?; \
		cat $(BUILD_DIR)/exhaustive_$(FUNC).txt; exit $$st

vectors: $(MODEL)
	$(VEC_CMD)

eval: $(MODEL)
	$(MODEL) eval $(X) $(MPARAMS)

tables: $(MODEL)
	$(MODEL) tables $(BUILD_DIR)/tables_$(FUNC).txt $(MPARAMS)

vhdl: $(MODEL)
	$(MODEL) vhdl $(RTL_PKG) $(MPARAMS)

# The committed packages must match the model, otherwise the sim is meaningless
pkg-check: $(MODEL)
	@for p in $(PKG_FUNCS); do \
		$(MODEL) vhdl $(BUILD_DIR)/$${p}_fp32_pkg.check.vhd --func=$$p $(PKG_PARAMS) >/dev/null && \
		cmp -s $(BUILD_DIR)/$${p}_fp32_pkg.check.vhd $(RTL_DIR)/$${p}_fp32_pkg.vhd || \
		{ echo "ERROR: $(RTL_DIR)/$${p}_fp32_pkg.vhd is out of date w.r.t. the model -> run 'make vhdl FUNC=$$p'"; exit 1; }; \
	done

sim: pkg-check vectors
	@mkdir -p $(GHDL_DIR)
	cd $(GHDL_DIR) && $(GHDL) -i $(GHDL_OPTS) $(addprefix $(CURDIR)/,$(RTL_SRCS) $(TB_SRCS))
	cd $(GHDL_DIR) && $(GHDL) -m $(GHDL_OPTS) $(TB_TOP)
	cd $(GHDL_DIR) && $(GHDL) -r $(GHDL_OPTS) $(TB_TOP) $(if $(filter master axi search,$(FUNC)),,-gG_FUNC=$(FUNC)) $(SIM_GEN) \
		$(if $(filter search,$(FUNC)),,-gG_VECTORS=$(abspath $(VECTORS))) \
		$(if $(filter axi search,$(FUNC)),,-gG_BUBBLE_PCT=$(BUBBLES)) --ieee-asserts=disable

sim-all:
	$(MAKE) sim FUNC=exp
	$(MAKE) sim FUNC=ln LN_DOMAIN=0
	$(MAKE) sim FUNC=ln LN_DOMAIN=1
	$(MAKE) sim FUNC=ln LN_DOMAIN=2
	$(MAKE) sim FUNC=sub
	$(MAKE) sim FUNC=eml LN_DOMAIN=0
	$(MAKE) sim FUNC=eml PHASE=1
	$(MAKE) sim FUNC=master N=20000
	$(MAKE) sim FUNC=axi N=5000
	$(MAKE) sim FUNC=search N=256 NCFG=64

# compile + evaluate: unary formulas on x in [-4, 4], binary on the x/y grid [-4, 4]^2
eml-trees: $(MODEL)
	@test -x $(EML_PYTHON) || { echo "ERROR: $(EML_PYTHON) missing (create the venv of the EML compiler)"; exit 1; }
	@mkdir -p $(TREE_DIR)
	@for e in $(EML_UNARY) $(EML_BINARY); do \
		f=$(CURDIR)/$(TREE_DIR)/$$(printf '%s' "$$e" | tr -c 'A-Za-z0-9' '_').txt; \
		(cd $(EML_COMPILER_DIR) && .venv/bin/python eml_compiler_v4.py "$$e" | tail -1) > $$f || exit 1; \
		case " $(EML_BINARY) " in *" $$e "*) g="--xs=-4:4:0.25 --ys=-4:4:0.25";; *) g="--xs=-4:4:0.125";; esac; \
		printf '%-16s ' "$$e"; $(MODEL) tree $$f $$g --domain=$(LN_DOMAIN) | \
			awk '/^tree:/{n=$$2; d=$$6; sub(",", "", d)} /real-valued/{r=$$NF} /rel err < 1e-4/{ok=$$(NF-2)} \
			     END{printf "nodes=%-4s depth=%-3s correct (rel err < 1e-4): %5s of %5s real-valued points\n", n, d, ok, r}'; \
	done

tree: $(MODEL)
	$(MODEL) tree $(T) $(X) --domain=$(LN_DOMAIN)

clean:
	rm -rf $(BUILD_DIR)/*
