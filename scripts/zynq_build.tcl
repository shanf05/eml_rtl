# -----------------------------------------------------------------------------
# zynq_build.tcl - Zynq-7000 system around the EML master formula
#
# Usage (called by `make zynq`, from inside the run directory):
#   vivado -mode batch -source zynq_build.tcl -tclargs \
#          <stage> <run_dir> <src_dir> <part> <board_part|auto|-> <fclk_mhz> <design>
#   stage : bd | synthesize | implement | bitstream
#   design: stream (eml_axi + AXI DMA, inference on DDR data)
#           search (eml_search, on-chip symbolic-regression engine, AXI-Lite only)
#
# design "search": ps7 M_AXI_GP0 -> interconnect -> eml_0/s_axi (0x43C0_0000),
#                  eml_0/o_irq -> xlconcat -> IRQ_F2P[0]   (eml_0 = rtl/eml_search_bd.vhd)
# design "stream", block design "eml_bd":
#   ps7 (M_AXI_GP0, S_AXI_HP0 64 bit, FCLK_CLK0, IRQ_F2P)
#     M_AXI_GP0 -> interconnect -> axi_dma/S_AXI_LITE   (0x4040_0000)
#                               -> eml_0/s_axi          (0x43C0_0000)
#     axi_dma M_AXI_MM2S / M_AXI_S2MM -> interconnect -> S_AXI_HP0 (DDR)
#     axi_dma M_AXIS_MM2S -> eml_0/s_axis ; eml_0/m_axis -> axi_dma S_AXIS_S2MM
#     (eml_0 = module reference of rtl/eml_axi_bd.vhd, VHDL-93 shell of eml_axi)
#     axi_dma mm2s_introut, s2mm_introut -> xlconcat -> IRQ_F2P[1:0]
# Everything runs on FCLK_CLK0 (default 150 MHz; Vivado sets IO PLL 1200 MHz / 4 / 2 = 150 MHz exactly).
#
# Without a ZedBoard board file the PS7 is configured manually (DDR3 MT41K128M16,
# 32 bit, UART1 on MIO 48/49). Those DDR board-delay values are a fallback and are
# NOT verified - install the ZedBoard board file before running on hardware.
# -----------------------------------------------------------------------------

if {[llength $argv] != 7} {
    puts "ERROR: expected 7 arguments, got [llength $argv]: $argv"
    exit 1
}
lassign $argv stage run_dir src_dir part board fclk design
if {$board eq "-"} { set board "" }
if {$design ni {stream search}} {
    puts "ERROR: design must be stream or search, got '$design'"
    exit 1
}

proc fail {msg} {
    puts "ERROR: $msg"
    exit 1
}

# connect a pin only if the AXI automation did not already do it
proc connect_if_free {src dst} {
    if {[llength [get_bd_nets -quiet -of_objects [get_bd_pins $dst]]] == 0} {
        connect_bd_net [get_bd_pins $src] [get_bd_pins $dst]
    }
}

set jobs [expr {[info exists ::env(NUMBER_OF_PROCESSORS)] ? $::env(NUMBER_OF_PROCESSORS) : 4}]
set jobs [expr {max(1, min(32, $jobs))}]
set_param general.maxThreads $jobs
set report_dir [file join $run_dir reports]
file mkdir $report_dir
puts "INFO: zynq design=$design stage=$stage part=$part board=[expr {$board eq "" ? "none" : $board}] fclk=${fclk}MHz jobs=$jobs"

# -----------------------------------------------------------------------------
# project + RTL sources
# -----------------------------------------------------------------------------
create_project -force eml_zynq [file join $run_dir vivado] -part $part
set_property target_language VHDL [current_project]

set have_board 0
if {$board eq "auto"} {                                   # newest installed ZedBoard board file
    set board [lindex [lsort [get_board_parts -quiet *zedboard*]] end]
    if {$board ne ""} { puts "INFO: using board part $board" }
}
if {$board ne ""} {
    if {[llength [get_board_parts -quiet $board]] == 0} {
        puts "WARNING: board part '$board' is not installed -> manual PS7 configuration (DDR values UNVERIFIED)"
    } else {
        set_property board_part $board [current_project]
        set have_board 1
    }
} else {
    puts "WARNING: no board part given -> manual PS7 configuration (DDR values UNVERIFIED)"
}

set vhdl [lsort [glob -nocomplain -directory $src_dir *.vhd]]
if {[llength $vhdl] == 0} { fail "no VHDL sources in $src_dir" }
add_files -norecurse $vhdl
set_property file_type {VHDL 2008} [get_files $vhdl]
# module-reference shells must be plain VHDL (IP integrator rejects VHDL-2008 tops)
set_property file_type {VHDL} [get_files -quiet *eml_axi_bd.vhd]
set_property file_type {VHDL} [get_files -quiet *eml_search_bd.vhd]
update_compile_order -fileset sources_1

# -----------------------------------------------------------------------------
# block design
# -----------------------------------------------------------------------------
create_bd_design eml_bd

set ps7 [create_bd_cell -type ip -vlnv xilinx.com:ip:processing_system7:5.5 ps7]
if {$have_board} {
    apply_bd_automation -rule xilinx.com:bd_rule:processing_system7 \
        -config {make_external "FIXED_IO, DDR" apply_board_preset "1" Master "Disable" Slave "Disable"} $ps7
} else {
    set_property -dict [list \
        CONFIG.PCW_CRYSTAL_PERIPHERAL_FREQMHZ {33.333333} \
        CONFIG.PCW_PRESET_BANK0_VOLTAGE {LVCMOS 3.3V} \
        CONFIG.PCW_PRESET_BANK1_VOLTAGE {LVCMOS 1.8V} \
        CONFIG.PCW_UIPARAM_DDR_PARTNO {MT41K128M16 JT-125} \
        CONFIG.PCW_UIPARAM_DDR_BUS_WIDTH {32 Bit} \
        CONFIG.PCW_UIPARAM_DDR_TRAIN_WRITE_LEVEL {1} \
        CONFIG.PCW_UIPARAM_DDR_TRAIN_READ_GATE {1} \
        CONFIG.PCW_UIPARAM_DDR_TRAIN_DATA_EYE {1} \
        CONFIG.PCW_UIPARAM_DDR_BOARD_DELAY0 {0.410} \
        CONFIG.PCW_UIPARAM_DDR_BOARD_DELAY1 {0.411} \
        CONFIG.PCW_UIPARAM_DDR_BOARD_DELAY2 {0.341} \
        CONFIG.PCW_UIPARAM_DDR_BOARD_DELAY3 {0.358} \
        CONFIG.PCW_UIPARAM_DDR_DQS_TO_CLK_DELAY_0 {0.025} \
        CONFIG.PCW_UIPARAM_DDR_DQS_TO_CLK_DELAY_1 {0.028} \
        CONFIG.PCW_UIPARAM_DDR_DQS_TO_CLK_DELAY_2 {-0.009} \
        CONFIG.PCW_UIPARAM_DDR_DQS_TO_CLK_DELAY_3 {-0.061} \
        CONFIG.PCW_UART1_PERIPHERAL_ENABLE {1} \
        CONFIG.PCW_UART1_UART1_IO {MIO 48 .. 49} \
    ] $ps7
    apply_bd_automation -rule xilinx.com:bd_rule:processing_system7 \
        -config {make_external "FIXED_IO, DDR" apply_board_preset "0" Master "Disable" Slave "Disable"} $ps7
}
set_property -dict [list \
    CONFIG.PCW_FPGA0_PERIPHERAL_FREQMHZ $fclk \
    CONFIG.PCW_USE_M_AXI_GP0 {1} \
    CONFIG.PCW_USE_FABRIC_INTERRUPT {1} \
    CONFIG.PCW_IRQ_F2P_INTR {1} \
] $ps7
puts "INFO: FCLK0 requested ${fclk} MHz, actual [get_property CONFIG.PCW_ACT_FPGA0_PERIPHERAL_FREQMHZ $ps7] MHz"
set clk "/ps7/FCLK_CLK0"

if {$design eq "stream"} {
    set_property -dict [list CONFIG.PCW_USE_S_AXI_HP0 {1} CONFIG.PCW_S_AXI_HP0_DATA_WIDTH {64}] $ps7

    set dma [create_bd_cell -type ip -vlnv xilinx.com:ip:axi_dma:7.1 axi_dma]
    set_property -dict [list \
        CONFIG.c_include_sg {0} \
        CONFIG.c_sg_length_width {26} \
        CONFIG.c_m_axi_mm2s_data_width {64} \
        CONFIG.c_m_axis_mm2s_tdata_width {64} \
        CONFIG.c_m_axi_s2mm_data_width {64} \
        CONFIG.c_s_axis_s2mm_tdata_width {64} \
        CONFIG.c_mm2s_burst_size {64} \
        CONFIG.c_s2mm_burst_size {64} \
    ] $dma

    if {[catch {create_bd_cell -type module -reference eml_axi_bd eml_0} err]} {
        fail "module reference eml_axi_bd failed: $err"
    }

    # AXI4-Lite control (PS -> DMA, PS -> eml_0) and DMA memory ports (-> HP0)
    apply_bd_automation -rule xilinx.com:bd_rule:axi4 \
        -config [list Clk_master $clk Clk_slave $clk Clk_xbar $clk Master /ps7/M_AXI_GP0 Slave /axi_dma/S_AXI_LITE \
                      intc_ip {New AXI Interconnect} master_apm {0}] [get_bd_intf_pins axi_dma/S_AXI_LITE]
    apply_bd_automation -rule xilinx.com:bd_rule:axi4 \
        -config [list Clk_master $clk Clk_slave $clk Clk_xbar $clk Master /ps7/M_AXI_GP0 Slave /eml_0/s_axi \
                      intc_ip {Auto} master_apm {0}] [get_bd_intf_pins eml_0/s_axi]
    apply_bd_automation -rule xilinx.com:bd_rule:axi4 \
        -config [list Clk_master $clk Clk_slave $clk Clk_xbar $clk Master /axi_dma/M_AXI_MM2S Slave /ps7/S_AXI_HP0 \
                      intc_ip {New AXI Interconnect} master_apm {0}] [get_bd_intf_pins ps7/S_AXI_HP0]
    apply_bd_automation -rule xilinx.com:bd_rule:axi4 \
        -config [list Clk_master $clk Clk_slave $clk Clk_xbar $clk Master /axi_dma/M_AXI_S2MM Slave /ps7/S_AXI_HP0 \
                      intc_ip {Auto} master_apm {0}] [get_bd_intf_pins axi_dma/M_AXI_S2MM]

    # streams
    connect_bd_intf_net [get_bd_intf_pins axi_dma/M_AXIS_MM2S] [get_bd_intf_pins eml_0/s_axis]
    connect_bd_intf_net [get_bd_intf_pins eml_0/m_axis] [get_bd_intf_pins axi_dma/S_AXIS_S2MM]
} else {
    if {[catch {create_bd_cell -type module -reference eml_search_bd eml_0} err]} {
        fail "module reference eml_search_bd failed: $err"
    }
    apply_bd_automation -rule xilinx.com:bd_rule:axi4 \
        -config [list Clk_master $clk Clk_slave $clk Clk_xbar $clk Master /ps7/M_AXI_GP0 Slave /eml_0/s_axi \
                      intc_ip {New AXI Interconnect} master_apm {0}] [get_bd_intf_pins eml_0/s_axi]
}

# clock, reset of the EML core
connect_if_free ps7/FCLK_CLK0 eml_0/aclk
set rst [lindex [get_bd_cells -filter {VLNV =~ *proc_sys_reset*}] 0]
if {$rst eq ""} { fail "no proc_sys_reset created by the AXI automation" }
connect_if_free $rst/peripheral_aresetn eml_0/aresetn

# interrupts: stream = 2 DMA interrupts, search = eml_search done
set irq [create_bd_cell -type ip -vlnv xilinx.com:ip:xlconcat:2.1 irq_concat]
if {$design eq "stream"} {
    set_property CONFIG.NUM_PORTS {2} $irq
    connect_bd_net [get_bd_pins axi_dma/mm2s_introut] [get_bd_pins irq_concat/In0]
    connect_bd_net [get_bd_pins axi_dma/s2mm_introut] [get_bd_pins irq_concat/In1]
} else {
    set_property CONFIG.NUM_PORTS {1} $irq
    connect_bd_net [get_bd_pins eml_0/o_irq] [get_bd_pins irq_concat/In0]
}
connect_bd_net [get_bd_pins irq_concat/dout] [get_bd_pins ps7/IRQ_F2P]

# addresses
assign_bd_address
if {$design eq "stream"} {
    set_property offset 0x40400000 [get_bd_addr_segs -quiet {ps7/Data/SEG_axi_dma_Reg}]
    set_property range 64K         [get_bd_addr_segs -quiet {ps7/Data/SEG_axi_dma_Reg}]
}
foreach seg [get_bd_addr_segs -quiet -of_objects [get_bd_addr_spaces ps7/Data] -filter {NAME =~ *eml_0*}] {
    set_property offset 0x43C00000 $seg
    set_property range 4K $seg
}

validate_bd_design
save_bd_design

# address map report
set fh [open [file join $report_dir address_map.txt] w]
foreach seg [get_bd_addr_segs -of_objects [get_bd_addr_spaces ps7/Data]] {
    puts $fh [format "%-40s 0x%08X  %s" [get_property NAME $seg] [get_property OFFSET $seg] [get_property RANGE $seg]]
}
close $fh
write_bd_tcl -force [file join $run_dir eml_bd_recreate.tcl]

set bd_file [get_files eml_bd.bd]
generate_target all $bd_file
set wrapper [make_wrapper -files $bd_file -top]
add_files -norecurse $wrapper
set_property top eml_bd_wrapper [current_fileset]
update_compile_order -fileset sources_1

if {$stage eq "bd"} {
    puts "INFO: block design created successfully"
    exit 0
}

# -----------------------------------------------------------------------------
# synthesis / implementation / bitstream (threads injected into the child runs)
# -----------------------------------------------------------------------------
set threads_tcl [file join $run_dir threads.tcl]
set fh [open $threads_tcl w]
puts $fh "set_param general.maxThreads $jobs"
close $fh
set_property STEPS.SYNTH_DESIGN.TCL.PRE $threads_tcl [get_runs synth_1]
foreach step {INIT_DESIGN OPT_DESIGN PLACE_DESIGN PHYS_OPT_DESIGN ROUTE_DESIGN WRITE_BITSTREAM} {
    set_property STEPS.${step}.TCL.PRE $threads_tcl [get_runs impl_1]
}

launch_runs synth_1 -jobs $jobs
wait_on_run synth_1
if {[get_property PROGRESS [get_runs synth_1]] ne "100%"} {
    fail "synthesis failed - see [get_property DIRECTORY [get_runs synth_1]]/runme.log"
}
open_run synth_1
report_utilization -file [file join $report_dir synth_utilization.rpt]
close_design
if {$stage eq "synthesize"} {
    puts "INFO: synthesis finished successfully"
    exit 0
}

set to_step [expr {$stage eq "bitstream" ? "write_bitstream" : "route_design"}]
launch_runs impl_1 -to_step $to_step -jobs $jobs
wait_on_run impl_1
if {[get_property PROGRESS [get_runs impl_1]] ne "100%"} {
    fail "implementation failed - see [get_property DIRECTORY [get_runs impl_1]]/runme.log"
}

open_run impl_1
report_utilization    -file [file join $report_dir impl_utilization.rpt]
report_utilization    -hierarchical -file [file join $report_dir impl_utilization_hier.rpt]
report_timing_summary -file [file join $report_dir impl_timing_summary.rpt] -max_paths 10
report_power          -file [file join $report_dir impl_power.rpt]
report_drc            -file [file join $report_dir impl_drc.rpt]
set wns [get_property SLACK [get_timing_paths -max_paths 1 -nworst 1 -setup]]
set whs [get_property SLACK [get_timing_paths -max_paths 1 -nworst 1 -hold]]
puts "INFO: implementation finished, WNS = $wns ns, WHS = $whs ns"

if {$stage eq "bitstream"} {
    set bit [glob -nocomplain [file join [get_property DIRECTORY [get_runs impl_1]] *.bit]]
    if {[llength $bit] == 0} { fail "no bitstream generated" }
    file copy -force [lindex $bit 0] [file join $run_dir eml_zynq.bit]
    write_hw_platform -fixed -include_bit -force -file [file join $run_dir eml_zynq.xsa]
    puts "INFO: bitstream: [file join $run_dir eml_zynq.bit]"
    puts "INFO: hardware platform: [file join $run_dir eml_zynq.xsa]"
}
exit 0
