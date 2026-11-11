# =============================================================================
# EML RTL - Vivado build flow (run from WSL, Vivado runs natively on Windows)
# =============================================================================
#   make            -> make implement
#   make help       -> overview of targets and variables
# =============================================================================

# ----------------------------------------------------------------------------
# User configuration (override on the command line: make synthesize PART=...)
# ----------------------------------------------------------------------------
VIVADO_DIR_WIN ?= C:\Xilinx\2025.2\Vivado\bin
TOP            ?= exp_fp32
PART           ?= xc7z020clg484-1
CLK_PORT       ?= clk
CLK_PERIOD     ?= 5.000
OOC            ?= 1
SRC_DIR        ?= rtl
GENERICS       ?=
# cmd.exe / vivado.bat split arguments at '=' and ' ': pass NAME:VALUE,NAME:VALUE (decoded in Tcl)
EMPTY          :=
SPACE          := $(EMPTY) $(EMPTY)
COMMA          := ,
GENERICS_ENC    = $(if $(strip $(GENERICS)),$(subst =,:,$(subst $(SPACE),$(COMMA),$(strip $(GENERICS)))),-)
BUILD_ROOT     ?= build
RUN            ?= $(if $(filter zynq,$(MAKECMDGOALS)),zynq,$(TOP))_$(shell date +%Y%m%d_%H%M%S)
# Zynq system (make zynq): board file (auto = newest installed ZedBoard), PL clock, last stage
BOARD          ?= auto
FCLK_MHZ       ?= 200
ZYNQ_STAGE     ?= bitstream
ZYNQ_DESIGN    ?= stream

# ----------------------------------------------------------------------------
# Derived paths (Windows <-> WSL conversion)
# ----------------------------------------------------------------------------
ROOT_DIR       := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
SCRIPT_DIR     := $(ROOT_DIR)/scripts
BUILD_TCL      := vivado_build.tcl

VIVADO_DIR_WSL := $(shell wslpath -u '$(VIVADO_DIR_WIN)' 2>/dev/null)
VIVADO_BAT_WIN := $(VIVADO_DIR_WIN)\vivado.bat

RUN_DIR        := $(ROOT_DIR)/$(BUILD_ROOT)/$(RUN)
RUN_SRC        := $(RUN_DIR)/rtl

.DEFAULT_GOAL  := implement
.PHONY: all help compile synthesize implement zynq bitbin sim clean list check-env prepare

all: implement

# ----------------------------------------------------------------------------
# Help
# ----------------------------------------------------------------------------
help:
	@printf '%s\n' "EML RTL - Vivado flow (WSL -> Windows Vivado)"
	@printf '%s\n' ""
	@printf '%s\n' "Targets:"
	@printf '%s\n' "  make              same as 'make implement'"
	@printf '%s\n' "  make compile      copy sources, create project, syntax check + RTL elaboration"
	@printf '%s\n' "  make synthesize   compile + synthesis (synth_1), reports in <run>/reports"
	@printf '%s\n' "  make implement    synthesize + place & route (impl_1), reports in <run>/reports"
	@printf '%s\n' "  make zynq         Zynq system: PS7 + AXI DMA + eml_axi -> bitstream + .xsa"
	@printf '%s\n' "                    (ZYNQ_DESIGN=stream|search, BOARD=auto|<board part>|-, FCLK_MHZ=200,"
	@printf '%s\n' "                     ZYNQ_STAGE=bd|synthesize|implement|bitstream)"
	@printf '%s\n' "  make bitbin       eml_zynq.bit -> eml_zynq.bit.bin for /dev/xdevcfg (BIT_RUN=<zynq run>, default newest)"
	@printf '%s\n' "  make sim          GHDL simulation vs C++ model (= make -C verification sim)"
	@printf '%s\n' "  make list         list previous runs in $(BUILD_ROOT)/"
	@printf '%s\n' "  make clean        remove $(BUILD_ROOT)/*"
	@printf '%s\n' "  make help         this overview"
	@printf '%s\n' ""
	@printf '%s\n' "Every invocation creates a fresh run folder: $(BUILD_ROOT)/<RUN>/"
	@printf '%s\n' "  rtl/       snapshot of $(SRC_DIR)/ used for this run"
	@printf '%s\n' "  vivado/    generated Vivado project (.xpr)"
	@printf '%s\n' "  reports/   utilization / timing / power reports"
	@printf '%s\n' "  vivado.log Vivado batch log"
	@printf '%s\n' ""
	@printf '%s\n' "Vivado always uses all host CPUs (general.maxThreads, max. 32)."
	@printf '%s\n' ""
	@printf '%s\n' "Variables (current value):"
	@printf '%s\n' "  VIVADO_DIR_WIN = $(VIVADO_DIR_WIN)"
	@printf '%s\n' "  TOP            = $(TOP)"
	@printf '%s\n' "  PART           = $(PART)  (Zedboard: Zynq-7020, speed grade -1)"
	@printf '%s\n' "  CLK_PORT       = $(CLK_PORT)     (used only if no *.xdc in $(SRC_DIR))"
	@printf '%s\n' "  CLK_PERIOD     = $(CLK_PERIOD) ns (used only if no *.xdc in $(SRC_DIR))"
	@printf '%s\n' "  OOC            = $(OOC)        (1 = out-of-context, no I/O buffers)"
	@printf '%s\n' "  SRC_DIR        = $(SRC_DIR)"
	@printf '%s\n' "  GENERICS       = $(GENERICS)   top-level generics, e.g. \"G_PHASE=true G_DOMAIN=LN_DOMAIN_ABS\""
	@printf '%s\n' "  RUN            = <TOP>_<timestamp> (override for a fixed name)"
	@printf '%s\n' ""
	@printf '%s\n' "Examples:"
	@printf '%s\n' "  make synthesize CLK_PERIOD=4.0"
	@printf '%s\n' "  make implement TOP=eml_node GENERICS=\"G_PHASE=true\""
	@printf '%s\n' "  make implement PART=xc7a100tcsg324-1     (Artix-7 proxy, same fabric as Zynq-7000 PL)"

# ----------------------------------------------------------------------------
# Flow targets
# ----------------------------------------------------------------------------
compile synthesize implement: prepare
	@echo ">>> Vivado: $@ ($(RUN))"
	cd '$(RUN_DIR)' && cmd.exe /c "$(VIVADO_BAT_WIN)" -mode batch -notrace \
		-log vivado.log -journal vivado.jou \
		-source $(BUILD_TCL) -tclargs $@ \
		"$$(wslpath -m '$(RUN_DIR)')" "$$(wslpath -m '$(RUN_SRC)')" \
		$(TOP) $(PART) $(CLK_PORT) $(CLK_PERIOD) $(OOC) $(GENERICS_ENC)
	@echo ">>> $@ done: $(BUILD_ROOT)/$(RUN)/reports"

zynq: prepare
	@cp '$(SCRIPT_DIR)/zynq_build.tcl' '$(RUN_DIR)/'
	@echo ">>> Vivado: zynq $(ZYNQ_DESIGN) $(ZYNQ_STAGE) ($(RUN), board $(BOARD), FCLK $(FCLK_MHZ) MHz)"
	cd '$(RUN_DIR)' && cmd.exe /c "$(VIVADO_BAT_WIN)" -mode batch -notrace \
		-log vivado.log -journal vivado.jou \
		-source zynq_build.tcl -tclargs $(ZYNQ_STAGE) \
		"$$(wslpath -m '$(RUN_DIR)')" "$$(wslpath -m '$(RUN_SRC)')" $(PART) $(BOARD) $(FCLK_MHZ) $(ZYNQ_DESIGN)
	@echo ">>> zynq $(ZYNQ_STAGE) done: $(BUILD_ROOT)/$(RUN)"

# raw bitstream for loading from Linux (cat eml_zynq.bit.bin > /dev/xdevcfg), see sw/eml_load.sh
BIT_RUN ?= $(notdir $(patsubst %/,%,$(dir $(lastword $(sort $(wildcard $(ROOT_DIR)/$(BUILD_ROOT)/zynq_*/eml_zynq.bit))))))
BIT_DIR  = $(ROOT_DIR)/$(BUILD_ROOT)/$(BIT_RUN)
bitbin: check-env
	@test -n '$(BIT_RUN)' -a -f '$(BIT_DIR)/eml_zynq.bit' || { echo "ERROR: no eml_zynq.bit found (BIT_RUN=$(BIT_RUN))"; exit 1; }
	@printf 'all:\n{\n  eml_zynq.bit\n}\n' > '$(BIT_DIR)/eml_zynq_bin.bif'
	cd '$(BIT_DIR)' && cmd.exe /c "$(VIVADO_DIR_WIN)\bootgen.bat" -image eml_zynq_bin.bif -arch zynq -process_bitstream bin -w on
	@ls -la '$(BIT_DIR)/eml_zynq.bit.bin'
	@echo ">>> copy $(BUILD_ROOT)/$(BIT_RUN)/eml_zynq.bit.bin and sw/eml_load.sh to the board, then: sh eml_load.sh eml_zynq.bit.bin"

prepare: check-env
	@mkdir -p '$(RUN_SRC)'
	@cp -r '$(ROOT_DIR)/$(SRC_DIR)/.' '$(RUN_SRC)/'
	@cp '$(SCRIPT_DIR)/$(BUILD_TCL)' '$(RUN_DIR)/'
	@echo ">>> Prepared $(BUILD_ROOT)/$(RUN) ($$(find '$(RUN_SRC)' -type f | wc -l) source files)"

check-env:
	@command -v cmd.exe >/dev/null || { echo "ERROR: cmd.exe not found (not running in WSL?)"; exit 1; }
	@test -n '$(VIVADO_DIR_WSL)' -a -f '$(VIVADO_DIR_WSL)/vivado.bat' || \
		{ echo "ERROR: vivado.bat not found in '$(VIVADO_DIR_WIN)' ($(VIVADO_DIR_WSL))"; exit 1; }
	@case '$(ROOT_DIR)' in /mnt/*) ;; *) echo "ERROR: repo must live on a Windows drive (/mnt/<drive>/...) so Vivado can access it"; exit 1;; esac
	@test -d '$(ROOT_DIR)/$(SRC_DIR)' || { echo "ERROR: source dir '$(SRC_DIR)' missing"; exit 1; }

# ----------------------------------------------------------------------------
# RTL simulation against the bit-accurate model (runs in WSL)
# ----------------------------------------------------------------------------
sim:
	$(MAKE) -C verification sim

# ----------------------------------------------------------------------------
# Housekeeping
# ----------------------------------------------------------------------------
list:
	@ls -1t '$(ROOT_DIR)/$(BUILD_ROOT)' 2>/dev/null || echo "(no runs)"

clean:
	rm -rf '$(ROOT_DIR)/$(BUILD_ROOT)'/*
