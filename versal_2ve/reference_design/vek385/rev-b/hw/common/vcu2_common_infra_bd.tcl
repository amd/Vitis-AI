# ===========================================================================
# VCU2 infrastructure: shared platform resources for the video codec tile
#
# Grows the base design's shared cells so the VCU2 hierarchy has somewhere to
# attach:
#   - ctrl_smc master ports for S_AXI_LITE and the reset GPIO
#   - Master_NoC master port for the PS path to the register aperture
#   - DDR NoC slave ports for the codec's own DDR masters
#   - no aggr_noc PFM withdrawal -- see the reasoning at that step
#
# Sourced from create_platform.tcl after the topology overlay and the MIPI
# block, and before vcu2_hier is instantiated. Order relative to the other
# subsystems does not matter: all of them grow shared cells rather than
# assigning totals, so they compose in any order. See hw/bd_alloc_ports.tcl.
#
# Requires $vcu2_ddr_cell, set by create_platform.tcl from DDR_LAYOUT. The DDR
# NoC cell (NoC_LPDDRX4 under x1x4) is renamed from the CED's name by the
# topology overlay, so this
# file must run after that overlay and must never name the cell directly.
#
# ---------------------------------------------------------------------------
# ALWAYS ENCODER + DECODER. NO SWITCH, NO MODES.
#
# The codec is hardened silicon: it costs ~960 CLB LUTs and zero
# BRAM/URAM/DSP whether one codec is enabled or both. Disabling the decoder
# would save nothing and buy only an extra configuration to test, document and
# support. So both are always built together.
#
# The codec has no build.cfg switch of its own. create_platform.tcl sources
# these scripts for every platform except the x1x4 base platform (x1x4 with
# MIPI=0).
# ===========================================================================

# Encoder and decoder: each contributes a data master and an MCU master.
set vcu2_num_masters 4
# One interrupt per codec, plus the shared error interrupt.
set vcu2_num_irqs    3

puts "INFO: vcu2: encoder + decoder -- $vcu2_num_masters DDR master(s),\
 $vcu2_num_irqs interrupt(s)"
puts "INFO: vcu2: DDR NoC cell = $vcu2_ddr_cell"


# --- control interconnect --------------------------------------------------
# Two masters: the codec's own S_AXI_LITE, and the AXI-GPIO that releases the
# tile resets. Both run in ctrl_smc's existing clock domain (clk_wizard_0
# clk_out1_o4, 100 MHz), so NUM_CLKS is NOT grown -- unlike MIPI, which needed
# a second domain for its 150 MHz video clock.
set vcu2_mi_base [bd_grow vcu2 ctrl_smc NUM_MI 2]
set vcu2_mi_lite [format "M%02d_AXI" $vcu2_mi_base]
set vcu2_mi_gpio [format "M%02d_AXI" [expr {$vcu2_mi_base + 1}]]

# --- Master_NoC ------------------------------------------------------------
# One master port so the PS can reach the codec register aperture through
# VCU_ConfigNoc.
#
# GROW, do not reclaim. M09_INI/M10_INI look free -- they were ISP_hier's and
# a loop in mipi_rx_ss_hier_connections.tcl strips them from every PS slave's
# CONNECTIONS dict. But that loop is inside the MIPI block, so at MIPI=0 it
# never runs and both masters remain referenced. VCU2 is built at MIPI=0 as
# well as MIPI=1, so a reclaim would be correct in one configuration and
# silently wrong in the other.
set vcu2_nmi_base [bd_grow vcu2 Master_NoC NUM_NMI 1]
set vcu2_nmi      [format "M%02d_INI" $vcu2_nmi_base]

# --- DDR NoC ---------------------------------------------------------------
# The codec's DDR masters are plain AXI, not INI, so they land on the DDR
# cell's SI ports -- a different namespace from the S*_INI ports the base
# design and the MIPI subsystem occupy, so there is no collision with either.
set vcu2_si_base [bd_grow vcu2 $vcu2_ddr_cell NUM_SI $vcu2_num_masters]

# Clocks are counted, not assumed. The cell may already carry aclk pins that
# exist but are unconnected -- harmless while there are no SI ports, but once
# any exist, validate_bd_design demands every aclk have a source:
#   ERROR: [BD 41-758] The following clock pins are not connected to a valid
#   clock source: /<ddr cell>/aclk0
# Growing by the master count and starting at the old count would strand it.
# So: find the aclk pins that are genuinely free, and grow only by the
# shortfall. The connections file then claims free pins rather than indices.
set vcu2_free_aclks {}
foreach vcu2_p [get_bd_pins -quiet /$vcu2_ddr_cell/aclk*] {
  if {[llength [get_bd_nets -quiet -of_objects $vcu2_p]] == 0} {
    lappend vcu2_free_aclks $vcu2_p
  }
}
set vcu2_aclk_shortfall [expr {$vcu2_num_masters - [llength $vcu2_free_aclks]}]
puts "INFO: vcu2: $vcu2_ddr_cell has [llength $vcu2_free_aclks] unconnected aclk pin(s),\
 needs $vcu2_num_masters"
if {$vcu2_aclk_shortfall > 0} {
  bd_grow vcu2 $vcu2_ddr_cell NUM_CLKS $vcu2_aclk_shortfall
}


# --- aggr_noc: the codec withdraws NO platform AXI ports -------------------
# The capture subsystem reaches the DDR NoC as INI ingress, the same resource
# class aggr_noc's own trunk uses, so it genuinely costs advertised PFM range.
# The codec's masters are S*_AXI, a separate class, and cost none.
#
# This platform advertises the full range and a MIPI=1 build draws zero
# BD 41-2940 on aggr_noc, so the baseline is known clean rather than merely
# unexamined. If 41-2940 ever appears on aggr_noc with the codec present, the
# premise above is wrong and must be re-derived from what the build reports --
# not patched with a withdrawal "to be safe".
puts "INFO: vcu2: aggr_noc PFM.AXI_PORT: no ports withdrawn (S*_AXI masters do\
 not consume the INI-class budget the trunk uses)"


# --- PL-to-FPD interrupt channels ------------------------------------------
# The codec raises three interrupts and they land on pl_fpd_irq1..3, so those
# channels must be enabled on ps_wizard_0. CH0 stays enabled for the base
# design's axi_intc_0.
#
# This enable belongs to VCU2 and not to the capture subsystem. The MIPI
# infrastructure writes the identical value, but create_platform.tcl sources
# it only inside the MIPI block -- so relying on it would leave the codec's
# interrupts unenabled at MIPI=0, where VCU2 is still built. So the codec's
# prerequisites must not depend on the MIPI block.
#
# PS11_CONFIG sub-keys are addressed individually, so this touches only the
# FPD channel mask and leaves PL_LPD_IRQ_USAGE and the clock keys alone. At
# MIPI=1 this runs after the MIPI write and sets the same value.
set_property -dict [list \
  CONFIG.PS11_CONFIG(PL_FPD_IRQ_USAGE) {CH0 1 CH1 1 CH2 1 CH3 1 CH4 0 CH5 0 CH6 0 CH7 0} \
] [get_bd_cells ps_wizard_0]
puts "INFO: vcu2: ps_wizard_0 PL_FPD_IRQ_USAGE CH1..CH3 enabled for the codec"


# --- DPLL reference clock --------------------------------------------------
# The codec's dpll_ref_clk declares FREQ_HZ with minimum = maximum =
# 133333333: 133.33 MHz is the only legal input, enforced at validation.
#
# It must come from the PS, not from PL fabric. A clocking wizard cannot
# supply it on this device -- the clock region holding the VCU2 tile contains
# no MMCM site at all, so an MMCM-sourced reference can never sit beside the
# tile, and the codec's own DPLLs are then refused their dedicated site pair:
#   ERROR: [Place 30-5148] A DPLL driving a VCU must be placed in the
#   dedicated site pair of the device
# That is a placement rule against hard silicon; no XDC works around it.
# Pinning the DPLLs does not help, because the constraint follows the
# reference clock's origin rather than the DPLLs themselves.
#
# So PL2 is retuned and handed to the codec. The request is 134, not 133.33:
# PMC_CRP_PL*_REF_CTRL_FREQMHZ takes whole MHz, and the PS divider chain
# resolves 134 to 133.332 MHz. That is what the AMD VCU2 reference design for
# this board does (PL1 there).
#
# PL2 is the one to take. Its only consumer was the GEM Time Stamp Unit, by a
# PS->PL->PS loop with no fabric logic on it, and the TSU is re-sourced below
# at exactly the frequency it had. PL0 feeds clk_wizard_0, PL1 is the capture
# video clock, PL3 the MIPI D-PHY -- all three carry live datapaths.

# Hand the TSU a spare clk_wizard_0 output first, so it is never unclocked.
# That instance's VCO is 2500 MHz (fixed by its 625 and 100 MHz outputs) and
# 2500/10 = 250.000 exactly, which is the frequency the TSU runs at today.
# Both topologies create clk_wizard_0 identically, so read-modify-write the
# two seven-element lists rather than restating them per topology.
set vcu2_clkwiz [get_bd_cells clk_wizard_0]
set vcu2_tsu_idx 2
set vcu2_freqs [split [get_property CONFIG.CLKOUT_REQUESTED_OUT_FREQUENCY $vcu2_clkwiz] ,]
set vcu2_used  [split [get_property CONFIG.CLKOUT_USED $vcu2_clkwiz] ,]
if {[lindex $vcu2_used $vcu2_tsu_idx] ne "false"} {
  error "vcu2: clk_wizard_0 clk_out[expr {$vcu2_tsu_idx + 1}] is already in use"
}
lset vcu2_freqs $vcu2_tsu_idx 250.000
lset vcu2_used  $vcu2_tsu_idx true
set_property -dict [list \
  CONFIG.CLKOUT_REQUESTED_OUT_FREQUENCY [join $vcu2_freqs ,] \
  CONFIG.CLKOUT_USED                    [join $vcu2_used ,] \
] $vcu2_clkwiz

# The output pin is resolved by query. clk_out1 presents as clk_out1_o4, so
# the spelling of a given output is not predictable from its index.
set vcu2_tsu_pins [get_bd_pins -quiet clk_wizard_0/clk_out[expr {$vcu2_tsu_idx + 1}]*]
if {[llength $vcu2_tsu_pins] != 1} {
  error "vcu2: expected one clk_out[expr {$vcu2_tsu_idx + 1}] pin on clk_wizard_0,\
 found: $vcu2_tsu_pins"
}
set vcu2_tsu_pin [lindex $vcu2_tsu_pins 0]

# Move the TSU across: drop the PL2 net, then re-drive the same PS input.
set vcu2_tsu_dst [get_bd_pins ps_wizard_0/emio_gem_tsu_clk_from_pl]
foreach vcu2_n [get_bd_nets -quiet -of_objects $vcu2_tsu_dst] {
  delete_bd_objs $vcu2_n
}
connect_bd_net $vcu2_tsu_pin $vcu2_tsu_dst
puts "INFO: vcu2: GEM TSU re-sourced from $vcu2_tsu_pin at 250.000 MHz (unchanged)"

# PL2 is now free. Retune it; the sub-key form touches only this one PS field.
set_property -dict [list \
  CONFIG.PS11_CONFIG(PMC_CRP_PL2_REF_CTRL_FREQMHZ) {134} \
] [get_bd_cells ps_wizard_0]

set vcu2_dpll_ref_pin ps_wizard_0/pl2_ref_clk
puts "INFO: vcu2: DPLL reference = $vcu2_dpll_ref_pin (PL2 requested 134 MHz)"
