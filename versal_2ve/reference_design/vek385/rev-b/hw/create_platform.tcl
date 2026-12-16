set project_name $::env(PROJECT_NAME)
set fmc_card $::env(FMC_CARD)
set mipi $::env(MIPI)
set pre_synth false

# x1x4 base platform: DDR_LAYOUT=x1x4 with MIPI=0. It is built without the
# VCU2 video codec and without vip_mem. Worked out from the build.cfg
# switches; a switch that is not set counts as its build.cfg default. The
# MIPI=1 build returns 0 and is unaffected.
proc is_x1x4_base {} {
  foreach {sw base_value} {DDR_LAYOUT x1x4 MIPI 0} {
    if {[info exists ::env($sw)] && $::env($sw) ne $base_value} {
      return 0
    }
  }
  return 1
}
set x1x4_base [is_x1x4_base]

# Create platform project
create_project $project_name . -part $::env(CHIP_PART) -force
#set_param board.repoPaths ./boardRepo
set my_board [get_board_parts xilinx.com:vek385_1:part0:* -latest_file_version]
set_property board_part $my_board [current_project]
set vivado_path $::env(XILINX_VIVADO)

set_property platform.extensible true [current_project]
set_property ip_repo_paths ./custom_ips [current_project]
update_ip_catalog

# Force a consistent simulation model for every cell in the design.
# The added video subsystems (mipi_rx_ss_hier / hdmi_tx_ss_hier) instantiate
# several NoC IPs (axi_noc2_*) that would otherwise default to rtl and make
# validate_bd_design fail with "different Simulation Modes" (BD 41-2662).
set_property preferred_sim_model tlm [current_project]

# Import CED design and update it to add required custom changes
create_bd_design "bd" -mode batch
instantiate_example_design -template xilinx.com:design:edf_base:1.0 -design bd
update_compile_order -fileset sources_1

# Additive port allocation on shared cells. Must precede every subsystem that
# claims ports (ports/DDR overlay, sentry, MIPI, VCU2).
source bd_alloc_ports.tcl

# Config-specific hw files live under hw/x1x4/ (the only supported DDR_LAYOUT).
set ddr_cfg [expr {[info exists ::env(DDR_LAYOUT)] ? $::env(DDR_LAYOUT) : "x1x4"}]
puts "INFO: DDR_LAYOUT=$ddr_cfg (config files under hw/$ddr_cfg/)"
source $ddr_cfg/custom_pfm_ports_bd.tcl
# Apply Vitis AI specific block design customizations (NoC, LPDDR5X, DDRMC5).
source $ddr_cfg/custom_ddr_cfg_bd.tcl

# Add RPU to AIE remap settings for 16 columns (sentry mode).
# Only applied on the NPU firmware build (NPU_FW=1 in rev-b/build.cfg).
# Shared across DDR configs (sentry mode is only supported with x1x4).
if {[info exists ::env(NPU_FW)] && $::env(NPU_FW) eq "1"} {
  source common/custom_sentry_pfm_bd.tcl
}

# ===========================================================================
# Video pipeline (MIPI-RX capture) integration
#
# The edf_base CED ships with example ISP_hier and VCU_hier subsystems that are
# unused by this platform. They (and their Master_NoC INI connections) are
# removed and replaced with the mipi_rx_ss_hier video subsystem. The subsystem
# definition is kept modular in a dedicated Tcl file (mipi_rx_ss_hier.tcl),
# mirroring the reference vaiml_platform flow.
#
# NOTE: In the current edf_base design the AIE config NoC is named
#       "AIE_ConfigNoc" (it was "ConfigNoc" in the older design).
# ===========================================================================

# --- Remove the CED's ISP_hier / VCU_hier example subsystems ---------------
# ISP_hier is fed by Master_NoC M08/M09/M10, VCU_hier by Master_NoC M07.
# Delete their interface nets first, then the hierarchies themselves. This only
# frees the Master_NoC master INI ports previously driven by ISP/VCU; the base
# Master_NoC configuration (NUM_NMI, PS-slave routing) is otherwise unchanged.
# The freed M07/M08 ports are reused for the mipi loopback (M06 stays as base).
#
# VCU_hier is deleted and REBUILT further down, not simply discarded. The
# CED's version holds only vcu2_0 and VCU_ConfigNoc with NSU_ONLY true -- an
# aperture with no codec behind it, no reset path and none of the DDR master
# interfaces. vcu2_hier.tcl creates a working hierarchy under the same name.
# The codec does not reuse M07: it grows its own Master_NoC port, because
# M07/M08 are the capture loopback's and M09/M10 are only free at MIPI=1.
foreach unused_net {Master_NoC_M07_INI Master_NoC_M08_INI Master_NoC_M09_INI Master_NoC_M10_INI} {
  catch { delete_bd_objs [get_bd_intf_nets $unused_net] }
}
catch { delete_bd_objs [get_bd_cells ISP_hier] }
catch { delete_bd_objs [get_bd_cells VCU_hier] }

# --- Shared video infrastructure (NoC ports, reset, clocks, PS config) -----
if {$mipi} {
  source $ddr_cfg/mipi_video_common_infra_bd.tcl
}

# --- MIPI-RX capture subsystem (instantiation + connections) ---------------
if {$mipi} {
  source $ddr_cfg/mipi_rx_ss_hier.tcl
  create_hier_cell_mipi_rx_ss_hier / mipi_rx_ss_hier
  source $ddr_cfg/mipi_rx_ss_hier_connections.tcl
}

# ===========================================================================
# VCU2 video codec
#
# Built in every platform except the x1x4 base platform ($x1x4_base, set at
# the top of this file). It has no build.cfg switch of its own. The tile is
# hardened silicon, so building it costs ~960 CLB LUTs and no BRAM/URAM/DSP.
#
# Runs after the MIPI block only because it must follow the DDR overlay that
# renames the DDR NoC cells. It does not depend on capture: every stage grows
# shared cells rather than assigning totals, so they compose in any order.
#
# The DDR cell differs per topology and the codec's masters must reach the one
# backing the default CMA pool at 0x500_0000_0000, which is where the drivers
# allocate from.
# ===========================================================================
if {!$x1x4_base} {
  set vcu2_ddr_cell NoC_LPDDRX4
  # vcu2_ddr_remap.tcl keys its DDR segment name and remap window off this.
  set vcu2_ddr_layout $ddr_cfg
  puts "INFO: integrating the VCU2 video codec (DDR NoC cell $vcu2_ddr_cell)"
  source common/vcu2_common_infra_bd.tcl
  source common/vcu2_hier.tcl
  create_hier_cell_VCU_hier / VCU_hier
  source common/vcu2_hier_connections.tcl
} else {
  puts "INFO: VCU2 video codec not built (x1x4 base platform)"
}

# Bind the original VCU source ports before the remap script moves them onto
# VCU2_Remap_NoC.
assign_bd_address

# The codec reaches 1 TiB and the default CMA pool is above that.  The remap
# is applied on VCU2_Remap_NoC/Mxx_INI, not on MC_n.  The VCU masters see
# 0xC0_0000_0000; vcu2_ddr_remap.tcl also assigns that offset in the address
# editor so the cell's DDR segment stays a slave of the four VCU spaces.
if {!$x1x4_base} {
  source common/vcu2_ddr_remap.tcl
}

regenerate_bd_layout

# Source platform ports
set_property platform.extensible true [current_project]
set_property platform.board_id  "vek385-revb" [current_project]
set_property PFM_NAME {amd:VEK385:telluride:0.0} [get_files [current_bd_design].bd]

# Constraining AIE NSU near to 0 to 3 columns
source aie_constraints.tcl

# Allow relaxed NoC solution during BD validation (before validate_bd_design)
set_msg_config -suppress -id {Ipconfig 75-4216} -string {CRITICAL WARNING: [Ipconfig 75-4216] A NoC solution that meets the requested bandwidths could not be found}

validate_bd_design
save_bd_design

make_wrapper -files [get_files $project_name.srcs/sources_1/bd/bd/bd.bd] -top
# Remove the stale wrapper imported by the CED instantiation (it predates the
# MIPI additions and is missing the MIPI external ports). Without this, Vivado
# sees two bd_wrapper.v copies and may pick the old one for synthesis, causing
# "No ports matched 'MIPI2_*'" during implementation.
set old_wrappers [get_files -quiet bd_wrapper.v]
if {$old_wrappers ne ""} { remove_files $old_wrappers }
add_files -norecurse $project_name.gen/sources_1/bd/bd/hdl/bd_wrapper.v
add_files -norecurse $project_name.srcs/sources_1/bd/bd/bd.bd

# Ignore the CED’s imported golden NCR
# Let Vivado generate a fresh NoC solution during impl_1 for the modified platform
set_property NOC_SOLUTION_FILE "" [get_runs impl_1]
# IMX728 4x4K raises NoC bandwidth; allow relaxed solution if exact BW unavailable
set_msg_config -suppress -id {Ipconfig 75-4216} -string {CRITICAL WARNING: [Ipconfig 75-4216] A NoC solution that meets the requested bandwidths could not be found}

#Overwrite the default rtl simulations models with tlm
set_property preferred_sim_model "tlm" [current_project]
update_compile_order -fileset sources_1

#Assign all the addresses.  Validation moves the VCU DDR window under
# Excluded.  Restore 0xC0_0000_0000 and include it after that validation.
assign_bd_address
if {!$x1x4_base} {
  vcu2_assign_remap_window
}
save_bd_design

## Generate output products
generate_target all [get_files $project_name.srcs/sources_1/bd/bd/bd.bd]

# Platform exportation
set_property pfm_name {amd:vek385:example_design_pfm:0.0} [get_files -all $project_name.srcs/sources_1/bd/bd/bd.bd]
set_property platform.vendor {amd} [current_project]
set_property platform.name ${project_name}_pfm [current_project]
# Pre_synth Platform Flow applicable for non-segmented designs
if {$pre_synth} {
  puts "Generating the pre_synth xsa"
  set_property platform.platform_state "pre_synth" [current_project]
  write_hw_platform -force -file ./${project_name}_pfm.xsa

} else {

  puts "Generating the post_implementation xsa started"
  # Post_implememtation Platform
  # Synthesis Run
  launch_runs synth_1 -jobs 20
  wait_on_run synth_1
 
  # adding it as workaround for pl overlay pdi programming failure
  set_param noc.enableNOCClockGating false

  # Implementation Run
  launch_runs impl_1 -to_step write_device_image
  wait_on_run impl_1

  open_run impl_1

  # Protects the static/platform portion of the NoC solution when PL is reconfigured later for segmented boot
  
  # Generating dynamic reload extensible XSA as default hardware platform
  write_hw_platform -fixed -include_bit -force -file ./example_design_pfm_fixed.xsa
  write_hw_platform -hw -force -file ./example_design_pfm_extensible.xsa
  puts "Generation of both post_implementation fixed and extensible xsa completed"

}

exit
