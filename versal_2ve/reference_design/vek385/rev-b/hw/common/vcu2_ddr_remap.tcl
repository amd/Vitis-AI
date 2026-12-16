# ===========================================================================
# VCU2 DDR remap through an inter-NoC hop
#
# The VCU2 codec has four 40-bit AXI masters.  The default CMA begins at
# 0x500_0000_0000 (5 TiB), which does not fit in a 40-bit master.  Each master
# is given a window at 0xC0_0000_0000 spanning the DDR behind the topology's
# NoC cell.  That base is inside the 40-bit aperture, so the address editor can
# keep $vcu2_ddr_cell/$vcu2_ddr_seg as a slave of the VCU masters.  The NMU
# remaps 0xC0_0000_0000 to 0x500_0000_0000.
# A window at 0x8_0000_0000 leaves those segments out of the address editor
# and the design does not complete.
#
# A direct VCU -> $vcu2_ddr_cell/Sxx_AXI -> MC_n route cannot carry
# CONFIG.REMAPS:
# MC_0/MC_1 are DDRMC destinations, not remap-capable NoC master interfaces.
# Vivado consequently discards CONFIG.REMAPS keyed by MC_n with IP_Flow
# 19-11715.  This script inserts VCU2_Remap_NoC:
#
#   VCU_hier AXI -> VCU2_Remap_NoC/Sxx_AXI
#                  -> VCU2_Remap_NoC/Mxx_INI [CONFIG.REMAPS]
#                  -> $vcu2_ddr_cell/Sxx_INI -> MC_0 or MC_1 -> LPDDR
#
# The four source NMUs must stay on the VCU-dedicated sites.  Without
# CONFIG.PHYSICAL_LOC, NoC placement can choose an unreachable site and routing
# fails at VCU2DECCLK0.
#
#   VCU2_Remap_NoC/S00_AXI -> NOC2_NMU128_X49Y3
#   VCU2_Remap_NoC/S01_AXI -> NOC2_NMU128_X50Y3
#   VCU2_Remap_NoC/S02_AXI -> NOC2_NMU128_X49Y4
#   VCU2_Remap_NoC/S03_AXI -> NOC2_NMU128_X50Y4
#
# Those sites are the x1x4 ones.
#
# Source this after:
#   source common/vcu2_common_infra_bd.tcl
#   source common/vcu2_hier.tcl
#   create_hier_cell_VCU_hier / VCU_hier
#   source common/vcu2_hier_connections.tcl
#   assign_bd_address
#
# Requires bd_alloc_ports.tcl and variables set by the VCU setup:
#   vcu2_ddr_layout, vcu2_ddr_cell, vcu2_si_base, vcu2_num_masters,
#   vcu2_masters.
#
# SOFTWARE CONTRACT
# The window spans the whole of the DDR behind $vcu2_ddr_cell, so every
# address in that cell is reachable through the remap.  The codec drives
# 0xC0_0000_0000-based addresses; the NMU translates the window to physical
# 0x500_0000_0000.  The kernel must hand the tile addresses in the same
# 0xC0_0000_0000 window, so whatever device-tree binding is used has to apply
# the identical from/to/size as $vcu2_remap_from / _to / _size below.  A
# mismatch yields addresses the NoC does not route, and nothing reports it.
# update_vcu2_dtsi.py reads these values back out of this file, keyed by
# DDR_LAYOUT, which is why they are kept as literals it can parse.
# ===========================================================================

foreach vcu2_req {vcu2_ddr_layout vcu2_ddr_cell vcu2_si_base \
                  vcu2_num_masters vcu2_masters} {
  if {![info exists $vcu2_req]} {
    error "vcu2-remap: $vcu2_req not set by the caller"
  }
}

set vcu2_remap_cell VCU2_Remap_NoC
set vcu2_remap_from 0xC000000000
set vcu2_remap_to   0x50000000000

# DDR segment behind $vcu2_ddr_cell, and a window spanning the whole of the
# DDR behind it.  Kept as plain per-layout literals because
# update_vcu2_dtsi.py parses vcu2_remap_size_<layout> out of this file to emit
# the matching device-tree window, and it cannot evaluate TCL.
set vcu2_ddr_seg_x1x4      DDR_CH1x4
set vcu2_remap_size_x1x4   0x400000000

if {![info exists vcu2_ddr_seg_$vcu2_ddr_layout] ||
    ![info exists vcu2_remap_size_$vcu2_ddr_layout]} {
  error "vcu2-remap: no DDR segment or window for DDR_LAYOUT=$vcu2_ddr_layout"
}
set vcu2_ddr_seg    [set vcu2_ddr_seg_$vcu2_ddr_layout]
set vcu2_remap_size [set vcu2_remap_size_$vcu2_ddr_layout]

set vcu2_qos {read_bw {500} write_bw {500} read_avg_burst {4} write_avg_burst {4} initial_boot {true}}
# Sites reached by the direct VCU masters in the no-remap x1x4 solution.
set vcu2_remap_locs {NOC2_NMU128_X49Y3 NOC2_NMU128_X50Y3 NOC2_NMU128_X49Y4 NOC2_NMU128_X50Y4}
set vcu2_remap_rejects_before [get_msg_config -id {IP_Flow 19-11715} -count]

if {$vcu2_num_masters != [llength $vcu2_masters]} {
  error "vcu2-remap: vcu2_num_masters ($vcu2_num_masters) does not match vcu2_masters"
}
if {$vcu2_ddr_layout eq "x1x4" && $vcu2_num_masters != [llength $vcu2_remap_locs]} {
  error "vcu2-remap: $vcu2_num_masters VCU masters but [llength $vcu2_remap_locs] NMU locations"
}

# A GUI retry sources this file again after the first pass has already created
# the remap NoC and removed the direct VCU nets.  Delete that cell so the
# connections below are rebuilt from the current BD.
if {[llength [get_bd_cells -quiet /$vcu2_remap_cell]] != 0} {
  delete_bd_objs [get_bd_cells /$vcu2_remap_cell]
  puts "INFO: vcu2-remap: removed existing /$vcu2_remap_cell before rebuilding it"
}

# A dedicated axi_noc2 provides remap-capable Mxx_INI outputs.  NUM_MI is 0 so
# the IP does not create a default M00_AXI NSU.  One NoC clock domain per VCU
# master preserves the source clocks used by the direct path.
set vcu2_remap_noc [create_bd_cell -type ip -vlnv xilinx.com:ip:axi_noc2:1.1 $vcu2_remap_cell]
set_property -dict [list \
  CONFIG.NUM_SI   $vcu2_num_masters \
  CONFIG.NUM_MI   0 \
  CONFIG.NUM_NMI  $vcu2_num_masters \
  CONFIG.NUM_CLKS $vcu2_num_masters \
] $vcu2_remap_noc

# The DDR NoC cell receives the remapped transactions over INI, not over the
# direct AXI SI ports initially allocated by vcu2_common_infra_bd.tcl.  A
# repeated source reuses the INI ports freed by deleting the previous remap
# NoC instead of growing another set.
proc vcu2_free_nsi {cell} {
  set free {}
  foreach pin [lsort -dictionary [get_bd_intf_pins -quiet /$cell/S*_INI]] {
    if {[llength [get_bd_intf_nets -quiet -of_objects $pin]] == 0} {
      lappend free $pin
    }
  }
  return $free
}
set vcu2_free_nsi [vcu2_free_nsi $vcu2_ddr_cell]
set vcu2_nsi_shortfall [expr {$vcu2_num_masters - [llength $vcu2_free_nsi]}]
if {$vcu2_nsi_shortfall > 0} {
  bd_grow vcu2-remap $vcu2_ddr_cell NUM_NSI $vcu2_nsi_shortfall
  set vcu2_free_nsi [vcu2_free_nsi $vcu2_ddr_cell]
}
if {[llength $vcu2_free_nsi] < $vcu2_num_masters} {
  error "vcu2-remap: $vcu2_ddr_cell has [llength $vcu2_free_nsi] free INI slave(s), need $vcu2_num_masters"
}
set vcu2_ddr_pins [lrange $vcu2_free_nsi end-[expr {$vcu2_num_masters - 1}] end]

set vcu2_i 0
foreach vcu2_master $vcu2_masters {
  lassign $vcu2_master vcu2_intf vcu2_clk

  set vcu2_direct_si [format "S%02d_AXI" [expr {$vcu2_si_base + $vcu2_i}]]
  set vcu2_remap_si  [format "S%02d_AXI" $vcu2_i]
  set vcu2_remap_mi  [format "M%02d_INI" $vcu2_i]
  set vcu2_ddr_pin   [lindex $vcu2_ddr_pins $vcu2_i]
  set vcu2_ddr_nsi   [lindex [split $vcu2_ddr_pin /] end]
  set vcu2_mc        [expr {$vcu2_i % 2 == 0 ? "MC_0" : "MC_1"}]
  set vcu2_remap_clk [format "aclk%d" $vcu2_i]

  set vcu2_direct_pin [get_bd_intf_pins /$vcu2_ddr_cell/$vcu2_direct_si]
  set vcu2_remap_pin  [get_bd_intf_pins /$vcu2_remap_cell/$vcu2_remap_si]
  set vcu2_vcu_pin    [get_bd_intf_pins /VCU_hier/$vcu2_intf]
  set vcu2_vcu_clk    [get_bd_pins /VCU_hier/$vcu2_clk]
  set vcu2_clk_pin    [get_bd_pins /$vcu2_remap_cell/$vcu2_remap_clk]

  foreach {label object} [list \
    "direct DDR SI" $vcu2_direct_pin \
    "remap NoC SI"  $vcu2_remap_pin \
    "DDR NoC NSI"   $vcu2_ddr_pin \
    "VCU master"    $vcu2_vcu_pin \
    "VCU clock"     $vcu2_vcu_clk \
    "remap clock"   $vcu2_clk_pin \
  ] {
    if {[llength $object] != 1} {
      error "vcu2-remap: missing $label for VCU master $vcu2_intf"
    }
  }

  # The first source removes the direct VCU -> DDR NoC net.  A repeated
  # source finds the VCU master already disconnected because deleting the
  # previous remap NoC removed that net.
  set vcu2_direct_net [get_bd_intf_nets -quiet -of_objects $vcu2_vcu_pin]
  if {[llength $vcu2_direct_net] > 1} {
    error "vcu2-remap: VCU_hier/$vcu2_intf is on [llength $vcu2_direct_net] nets"
  }
  if {[llength $vcu2_direct_net] == 1} {
    delete_bd_objs $vcu2_direct_net
  }

  # Clear a stale direct-path MC_n remap.  MC_n is not a legal REMAPS key.
  set_property CONFIG.REMAPS {} $vcu2_direct_pin
  set_property CONFIG.CONNECTIONS {} $vcu2_direct_pin

  # Mxx_INI is a real outgoing NoC interface, so it is a legal REMAPS key.
  set_property -dict [list \
    CONFIG.CONNECTIONS [list $vcu2_remap_mi $vcu2_qos] \
    CONFIG.REMAPS [list $vcu2_remap_mi \
      [list [list $vcu2_remap_from $vcu2_remap_to $vcu2_remap_size]]] \
  ] $vcu2_remap_pin

  # Lock this NMU to the VCU-dedicated site used by the direct path.
  if {$vcu2_ddr_layout eq "x1x4"} {
    set vcu2_remap_loc [lindex $vcu2_remap_locs $vcu2_i]
    set_property CONFIG.PHYSICAL_LOC $vcu2_remap_loc $vcu2_remap_pin
  }

  connect_bd_intf_net -boundary_type upper $vcu2_vcu_pin $vcu2_remap_pin
  connect_bd_intf_net \
    [get_bd_intf_pins /$vcu2_remap_cell/$vcu2_remap_mi] $vcu2_ddr_pin

  # The remapped address reaches the selected DDRMC port on the DDR NoC.
  set_property -dict [list CONFIG.CONNECTIONS [list $vcu2_mc $vcu2_qos]] \
    $vcu2_ddr_pin

  # Preserve one clock domain per VCU master.
  connect_bd_net $vcu2_vcu_clk $vcu2_clk_pin
  set_property CONFIG.ASSOCIATED_BUSIF $vcu2_remap_si $vcu2_clk_pin

  puts "INFO: vcu2-remap: $vcu2_intf -> $vcu2_remap_cell/$vcu2_remap_si ->\
 $vcu2_remap_mi -> $vcu2_ddr_cell/$vcu2_ddr_nsi -> $vcu2_mc\
 remap $vcu2_remap_from -> $vcu2_remap_to size $vcu2_remap_size"
  incr vcu2_i
}

# vcu2_common_infra_bd.tcl grew NUM_SI by four for the original direct
# VCU_hier -> DDR NoC/Sxx_AXI path.  An unconnected Sxx_AXI remains an NMU
# resource, so leaving those ports instantiated creates eight VCU_NMU_2s
# against a device limit of four.
set_property CONFIG.NUM_SI $vcu2_si_base [get_bd_cells $vcu2_ddr_cell]
puts "INFO: vcu2-remap: restored $vcu2_ddr_cell CONFIG.NUM_SI to $vcu2_si_base;\
 removed the four obsolete direct VCU NMUs"

# The x1x4 platform advertises S04_AXI onward.  PFM requires every preceding
# SI port to be declared when a later platform port exists.
set vcu2_pfm_cell [get_bd_cells $vcu2_ddr_cell]
set vcu2_pfm_axi [get_property PFM.AXI_PORT $vcu2_pfm_cell]
set vcu2_pfm_prefix {}
set vcu2_pfm_attrs {sptag LPDDR23}
foreach {vcu2_pfm_port vcu2_pfm_value} $vcu2_pfm_axi {
  if {$vcu2_pfm_port eq "S04_AXI"} {
    set vcu2_pfm_attrs $vcu2_pfm_value
    break
  }
}
for {set vcu2_pfm_i 0} {$vcu2_pfm_i < $vcu2_num_masters} {incr vcu2_pfm_i} {
  set vcu2_pfm_port [format "S%02d_AXI" $vcu2_pfm_i]
  if {[lsearch -exact $vcu2_pfm_axi $vcu2_pfm_port] < 0} {
    lappend vcu2_pfm_prefix $vcu2_pfm_port $vcu2_pfm_attrs
  }
}
if {[llength $vcu2_pfm_prefix] != 0} {
  set_property PFM.AXI_PORT [concat $vcu2_pfm_prefix $vcu2_pfm_axi] $vcu2_pfm_cell
  puts "INFO: vcu2-remap: restored PFM prefix ports S00_AXI..S03_AXI on $vcu2_ddr_cell"
}

assign_bd_address

# assign_bd_address excludes the DDR segment from the 40-bit VCU spaces
# because its physical base is 0x500_0000_0000.  Force the window explicitly
# -- offset $vcu2_remap_from, range $vcu2_remap_size -- on Code0_C0,
# Code1_C0, DecData_C0 and EncData_C0.  The NMU remap above is what turns that
# master offset into 0x500_0000_0000.

proc vcu2_assign_remap_window {} {
  set vcu2_seg [get_bd_addr_segs -quiet \
    $::vcu2_ddr_cell/DDR_MC_PORTS/$::vcu2_ddr_seg]
  if {[llength $vcu2_seg] != 1} {
    error "vcu2-remap: missing $::vcu2_ddr_cell/DDR_MC_PORTS/$::vcu2_ddr_seg"
  }
  foreach vcu2_space {Code0_C0 Code1_C0 DecData_C0 EncData_C0} {
    set vcu2_as [get_bd_addr_spaces -quiet VCU_hier/vcu2_0/$vcu2_space]
    if {[llength $vcu2_as] != 1} {
      error "vcu2-remap: missing address space VCU_hier/vcu2_0/$vcu2_space"
    }
    assign_bd_address -offset $::vcu2_remap_from -range $::vcu2_remap_size \
      -target_address_space $vcu2_as $vcu2_seg -force
    # validate_bd_design leaves this segment under Excluded because the DDR
    # slave base is 0x500_0000_0000.  Including it keeps the 0xC0_0000_0000
    # master window assigned in the address editor.
    set vcu2_excl [get_bd_addr_segs -quiet -excluded -of_objects $vcu2_as \
      -filter "NAME =~ *$::vcu2_ddr_seg*"]
    if {[llength $vcu2_excl] == 1} {
      include_bd_addr_seg $vcu2_excl
    }
    set vcu2_excl [get_bd_addr_segs -quiet -excluded -of_objects $vcu2_as \
      -filter "NAME =~ *$::vcu2_ddr_seg*"]
    if {[llength $vcu2_excl] != 0} {
      error "vcu2-remap: $vcu2_space still has $::vcu2_ddr_seg excluded"
    }
    puts "INFO: vcu2-remap: $vcu2_space offset $::vcu2_remap_from range\
 $::vcu2_remap_size -> $vcu2_seg included"
  }
}
vcu2_assign_remap_window

validate_bd_design

set vcu2_remap_rejects_after [get_msg_config -id {IP_Flow 19-11715} -count]
if {$vcu2_remap_rejects_after > $vcu2_remap_rejects_before} {
  error "vcu2-remap: [expr {$vcu2_remap_rejects_after - $vcu2_remap_rejects_before}] new IP_Flow 19-11715 remap rejection(s)"
}
puts "INFO: vcu2-remap: installed $vcu2_num_masters VCU DMA remap(s) of\
 [expr {$vcu2_remap_size / 1024 / 1024 / 1024}] GiB each ($vcu2_remap_from ->\
 $vcu2_remap_to); verify VCU2_Remap_NoC NMUs and remap windows in\
 impl_1/bd_wrapper.nts."
