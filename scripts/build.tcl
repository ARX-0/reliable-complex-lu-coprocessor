# vivado -mode batch -source build.tcl -tclargs <W>
set W [lindex $argv 0]
set HW [file normalize [file join [file dirname [info script]] ..]]
set threads 4
if {[info exists ::env(THREADS)]} { set threads $::env(THREADS) }
set_param general.maxThreads $threads
set_param board.repoPaths [list $::env(HOME)/.Xilinx/Vivado/2025.2/xhub/board_store/xilinx_board_store/XilinxBoardStore/Vivado/2025.2/boards]
set pdir $HW/vivado/W$W
set rdir $HW/reports/W$W/vivado
file mkdir $rdir
set xpr $pdir/lup_W$W.xpr

proc do_reports {} {
  global rdir pdir W
  open_run impl_1
  report_utilization -file $rdir/util.rpt
  report_utilization -hierarchical -file $rdir/util_hier.rpt
  report_timing_summary -file $rdir/timing.rpt
  report_power -file $rdir/power.rpt
  report_power -hierarchical_depth 4 -file $rdir/power_hier.rpt
  catch {report_clock_utilization -file $rdir/clock_util.rpt}
  write_hw_platform -fixed -include_bit -force $pdir/design_1_wrapper.xsa
  close_project
  set f [open $pdir/.impl_done w]; puts $f done; close $f
}

proc run_status {r} { return [get_property STATUS [get_runs $r]] }

if {[file exists $xpr] && ![file exists $pdir/.bd_done]} {
  foreach f [glob -nocomplain $pdir/*] { file delete -force $f }
}
if {[file exists $xpr]} {
  open_project $xpr
  set_property board_part tul.com.tw:pynq-z2:part0:1.0 [current_project]
  if {[string match "*write_bitstream Complete*" [run_status impl_1]]} {
    do_reports; exit 0
  }
  if {[string match "*Complete*" [run_status synth_1]] && ![string match "*ERROR*" [run_status synth_1]]} {
    launch_runs impl_1 -to_step write_bitstream -jobs $threads
  } else {
    reset_run synth_1
    launch_runs impl_1 -to_step write_bitstream -jobs $threads
  }
  wait_on_run impl_1
  if {![string match "*write_bitstream Complete*" [run_status impl_1]]} { puts "ERROR: impl failed: [run_status impl_1]"; exit 1 }
  do_reports; exit 0
}

# ---- fresh project
set ipf [string trim [read [open $HW/hls_work/W$W/ip_path.txt]]]
if {[file isdirectory $ipf]} { set iprepo $ipf } else {
  set iprepo $HW/hls_work/W$W/ip_unz
  file delete -force $iprepo; file mkdir $iprepo
  exec unzip -q -o $ipf -d $iprepo
}
create_project lup_W$W $pdir -part xc7z020clg400-1 -force
set_property board_part tul.com.tw:pynq-z2:part0:1.0 [current_project]
set_property ip_repo_paths $iprepo [current_project]
update_ip_catalog -rebuild

create_bd_design design_1
set ps [create_bd_cell -type ip -vlnv xilinx.com:ip:processing_system7 processing_system7_0]
apply_bd_automation -rule xilinx.com:bd_rule:processing_system7 -config {make_external "FIXED_IO, DDR" apply_board_preset "1" Master "Disable" Slave "Disable"} $ps
set_property -dict [list \
  CONFIG.PCW_FPGA0_PERIPHERAL_FREQMHZ 100 \
  CONFIG.PCW_USE_M_AXI_GP0 1 \
  CONFIG.PCW_USE_S_AXI_HP0 1 \
  CONFIG.PCW_USE_S_AXI_HP1 1 \
  CONFIG.PCW_USE_FABRIC_INTERRUPT 1 \
  CONFIG.PCW_IRQ_F2P_INTR 1] $ps

set dma0 [create_bd_cell -type ip -vlnv xilinx.com:ip:axi_dma axi_dma_0]
set_property -dict [list CONFIG.c_include_sg 1 CONFIG.c_sg_include_stscntrl_strm 0 CONFIG.c_sg_length_width 23 \
  CONFIG.c_include_mm2s 1 CONFIG.c_include_s2mm 1 CONFIG.c_m_axi_mm2s_data_width 32 CONFIG.c_m_axi_s2mm_data_width 32 \
  CONFIG.c_m_axis_mm2s_tdata_width 32] $dma0
set dma1 [create_bd_cell -type ip -vlnv xilinx.com:ip:axi_dma axi_dma_1]
set_property -dict [list CONFIG.c_include_sg 0 CONFIG.c_sg_length_width 23 \
  CONFIG.c_include_mm2s 1 CONFIG.c_include_s2mm 1 CONFIG.c_m_axi_mm2s_data_width 32 CONFIG.c_m_axi_s2mm_data_width 32 \
  CONFIG.c_m_axis_mm2s_tdata_width 32] $dma1
set lu [create_bd_cell -type ip -vlnv [get_property VLNV [get_ipdefs -filter {NAME == lup_accel}]] lup_accel_0]

connect_bd_intf_net [get_bd_intf_pins axi_dma_0/M_AXIS_MM2S] [get_bd_intf_pins lup_accel_0/A_stream]
connect_bd_intf_net [get_bd_intf_pins lup_accel_0/LU_stream] [get_bd_intf_pins axi_dma_0/S_AXIS_S2MM]
connect_bd_intf_net [get_bd_intf_pins axi_dma_1/M_AXIS_MM2S] [get_bd_intf_pins lup_accel_0/Config_in]
connect_bd_intf_net [get_bd_intf_pins lup_accel_0/PS_AWARE_out] [get_bd_intf_pins axi_dma_1/S_AXIS_S2MM]

set clk /processing_system7_0/FCLK_CLK0
proc auto_axi {clk master slave ic} {
  # pin to apply on: the non-PS end
  if {[string match /processing_system7_0/* $master]} { set pin $slave } else { set pin $master }
  set cfg [list Clk_master $clk Clk_slave $clk Clk_xbar $clk Master $master Slave $slave ddr_seg Auto master_apm 0]
  if {$ic ne "New"} { lappend cfg intc_ip $ic }
  apply_bd_automation -rule xilinx.com:bd_rule:axi4 -config $cfg [get_bd_intf_pins [string range $pin 1 end]]
}
proc newest_ic {before} {
  foreach c [get_bd_cells -filter {VLNV =~ "xilinx.com:ip:axi_interconnect:*" || VLNV =~ "xilinx.com:ip:smartconnect:*"}] { if {[lsearch $before $c] < 0} { return /[get_property NAME $c] } }
  return New
}
# control path: GP0 -> three slaves through one interconnect
set before [get_bd_cells -filter {VLNV =~ "xilinx.com:ip:axi_interconnect:*" || VLNV =~ "xilinx.com:ip:smartconnect:*"}]
auto_axi $clk /processing_system7_0/M_AXI_GP0 /lup_accel_0/s_axi_control New
set icc [newest_ic $before]
auto_axi $clk /processing_system7_0/M_AXI_GP0 /axi_dma_0/S_AXI_LITE $icc
auto_axi $clk /processing_system7_0/M_AXI_GP0 /axi_dma_1/S_AXI_LITE $icc
# memory path (manual SmartConnects)
set fclk [get_bd_pins processing_system7_0/FCLK_CLK0]
set rstn [get_bd_pins rst_ps7_0_100M/peripheral_aresetn]
set smc0 [create_bd_cell -type ip -vlnv xilinx.com:ip:smartconnect axi_smc_hp0]
set_property -dict [list CONFIG.NUM_SI 3 CONFIG.NUM_MI 1 CONFIG.NUM_CLKS 1] $smc0
set smc1 [create_bd_cell -type ip -vlnv xilinx.com:ip:smartconnect axi_smc_hp1]
set_property -dict [list CONFIG.NUM_SI 2 CONFIG.NUM_MI 1 CONFIG.NUM_CLKS 1] $smc1
connect_bd_intf_net [get_bd_intf_pins axi_dma_0/M_AXI_SG]   [get_bd_intf_pins axi_smc_hp0/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins axi_dma_0/M_AXI_MM2S] [get_bd_intf_pins axi_smc_hp0/S01_AXI]
connect_bd_intf_net [get_bd_intf_pins axi_dma_0/M_AXI_S2MM] [get_bd_intf_pins axi_smc_hp0/S02_AXI]
connect_bd_intf_net [get_bd_intf_pins axi_smc_hp0/M00_AXI]  [get_bd_intf_pins processing_system7_0/S_AXI_HP0]
connect_bd_intf_net [get_bd_intf_pins axi_dma_1/M_AXI_MM2S] [get_bd_intf_pins axi_smc_hp1/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins axi_dma_1/M_AXI_S2MM] [get_bd_intf_pins axi_smc_hp1/S01_AXI]
connect_bd_intf_net [get_bd_intf_pins axi_smc_hp1/M00_AXI]  [get_bd_intf_pins processing_system7_0/S_AXI_HP1]
foreach p {axi_smc_hp0/aclk axi_smc_hp1/aclk axi_dma_0/m_axi_sg_aclk axi_dma_0/m_axi_mm2s_aclk axi_dma_0/m_axi_s2mm_aclk axi_dma_1/m_axi_mm2s_aclk axi_dma_1/m_axi_s2mm_aclk processing_system7_0/S_AXI_HP0_ACLK processing_system7_0/S_AXI_HP1_ACLK} {
  if {[llength [get_bd_nets -quiet -of_objects [get_bd_pins $p]]] == 0} { connect_bd_net $fclk [get_bd_pins $p] }
}
foreach p {axi_smc_hp0/aresetn axi_smc_hp1/aresetn} { connect_bd_net $rstn [get_bd_pins $p] }
# make sure HP clocks connected
foreach p {S_AXI_HP0_ACLK S_AXI_HP1_ACLK} {
  if {[llength [get_bd_nets -quiet -of_objects [get_bd_pins processing_system7_0/$p]]] == 0} { connect_bd_net $clk [get_bd_pins processing_system7_0/$p] }
}
# interrupts
set cc [create_bd_cell -type ip -vlnv xilinx.com:ip:xlconcat xlconcat_0]
set_property CONFIG.NUM_PORTS 4 $cc
connect_bd_net [get_bd_pins lup_accel_0/interrupt] [get_bd_pins xlconcat_0/In0]
connect_bd_net [get_bd_pins axi_dma_0/mm2s_introut] [get_bd_pins xlconcat_0/In1]
connect_bd_net [get_bd_pins axi_dma_0/s2mm_introut] [get_bd_pins xlconcat_0/In2]
connect_bd_net [get_bd_pins axi_dma_1/s2mm_introut] [get_bd_pins xlconcat_0/In3]
connect_bd_net [get_bd_pins xlconcat_0/dout] [get_bd_pins processing_system7_0/IRQ_F2P]

assign_bd_address
validate_bd_design
save_bd_design
make_wrapper -files [get_files design_1.bd] -top
add_files -norecurse $pdir/lup_W$W.gen/sources_1/bd/design_1/hdl/design_1_wrapper.v
update_compile_order -fileset sources_1
set_property top design_1_wrapper [current_fileset]
save_bd_design
set f [open $pdir/.bd_done w]; close $f
launch_runs impl_1 -to_step write_bitstream -jobs $threads
wait_on_run impl_1
if {![string match "*write_bitstream Complete*" [run_status impl_1]]} { puts "ERROR: impl failed: [run_status impl_1]"; exit 1 }
do_reports
exit 0
