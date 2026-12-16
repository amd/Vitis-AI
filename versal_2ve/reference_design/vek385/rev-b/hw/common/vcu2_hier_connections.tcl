# ===========================================================================
# VCU2 top-level integration
#
# Assumes:
#   - vcu2_common_infra_bd.tcl has grown ctrl_smc / Master_NoC / the DDR NoC
#     cell and left the first free port index of each in vcu2_mi_base /
#     vcu2_nmi_base / vcu2_si_base, and the cell name in $vcu2_ddr_cell
#   - create_hier_cell_VCU_hier / VCU_hier has been instantiated
#
# Sourced from create_platform.tcl after the MIPI block.
# ===========================================================================

# ---------------------------------------------------------------------------
# Control: AXI-Lite and the reset GPIO
# ---------------------------------------------------------------------------
# Ports claimed at the top of ctrl_smc's range as grown by this subsystem, so
# nothing already connected is disturbed -- M00 is the interrupt controller,
# M01 is reserved, and MIPI takes the next block when built.
connect_bd_intf_net [get_bd_intf_pins ctrl_smc/$vcu2_mi_lite] -boundary_type upper \
  [get_bd_intf_pins VCU_hier/S_AXI_LITE]
connect_bd_intf_net [get_bd_intf_pins ctrl_smc/$vcu2_mi_gpio] -boundary_type upper \
  [get_bd_intf_pins VCU_hier/S_AXI]

# VCU_hier's control domain is ctrl_smc's own: clk_wizard_0/clk_out1_o4 at
# 100 MHz with proc_sys_reset_o4. The codec's AXI-Lite and the reset GPIO are
# the only things in it, so no new clock domain is introduced.
connect_bd_net [get_bd_pins VCU_hier/s_axi_aclk]    [get_bd_pins clk_wizard_0/clk_out1_o4]
connect_bd_net [get_bd_pins VCU_hier/s_axi_aresetn] [get_bd_pins proc_sys_reset_o4/peripheral_aresetn]

# DPLL reference: a PS PL clock, which is the only source the placer accepts
# for a VCU (see vcu2_common_infra_bd.tcl).
connect_bd_net [get_bd_pins VCU_hier/dpll_ref_clk] [get_bd_pins $vcu2_dpll_ref_pin]

# Report the frequency that actually propagated, not the one that was asked
# for. PMC_CRP_PL2_REF_CTRL_FREQMHZ is a request: the PS divider chain lands
# on what it can reach, and the IP admits only 133.33 MHz +/- 0.5%.
#
# Read FREQ_HZ from a pin rather than CONFIG.C0_REF_CLK on the IP. That
# property defaults to 133.33, so reading it back proves nothing -- a value
# that never propagated is indistinguishable from a correct one.
#
# This is a report, not a gate. Clock frequencies resolve during
# validate_bd_design, so at this point the property is often still empty, and
# erroring on that would stop a build for a check that ran too early. The real
# gate is the IP's own gate, which fires at validation and has caught a wrong
# reference before:
#   ERROR: [xilinx.com:ip:vcu2:3.0-17] VCU2 REF clock needs to be 133.33 MHz
#   (+/- 0.5%). Actual 131.58 MHz
set vcu2_ref_hz ""
foreach vcu2_refp [list $vcu2_dpll_ref_pin VCU_hier/dpll_ref_clk] {
  catch {
    set vcu2_v [get_property CONFIG.FREQ_HZ [get_bd_pins -quiet $vcu2_refp]]
    if {[string is double -strict $vcu2_v] && $vcu2_v > 0} { set vcu2_ref_hz $vcu2_v }
  }
  if {$vcu2_ref_hz ne ""} { break }
}
if {$vcu2_ref_hz eq ""} {
  puts "INFO: vcu2: dpll_ref_clk not resolved yet; vcu2:3.0-17 at\
 validate_bd_design is the gate"
} else {
  set vcu2_ref_err [expr {abs($vcu2_ref_hz - 133333333.0) / 133333333.0}]
  puts [format "INFO: vcu2: dpll_ref_clk resolved to %.3f MHz (%.3f%% from 133.333)" \
    [expr {$vcu2_ref_hz / 1e6}] [expr {$vcu2_ref_err * 100}]]
  if {$vcu2_ref_err > 0.005} {
    error [format "vcu2: dpll_ref_clk resolved to %.3f MHz, outside the\
 133.33 MHz +/- 0.5%% the IP requires" [expr {$vcu2_ref_hz / 1e6}]]
  }
}


# ---------------------------------------------------------------------------
# Register aperture: Master_NoC -> VCU_ConfigNoc -> the tile
# ---------------------------------------------------------------------------
connect_bd_intf_net [get_bd_intf_pins Master_NoC/$vcu2_nmi] -boundary_type upper \
  [get_bd_intf_pins VCU_hier/S00_INI]

# Growing NUM_NMI creates the port but does not make it reachable: every
# Master_NoC S*_AXI slave carries a CONNECTIONS dict keyed by master INI port
# name, and a port absent from that dict is not routable from that slave.
# Omit this and the PS simply cannot see the codec registers, with no error at
# build time.
#
# bd_add_connection extends each dict rather than restating it, so the PS
# slave bandwidth figures the DDR overlay sets are left alone.
#
# 300 MB/s matches the MIPI loopback value. These INIs terminate inside
# VCU_hier rather than at DDR, so they consume no DDRMC budget.
bd_add_connection vcu2 /Master_NoC/S*_AXI $vcu2_nmi \
  {read_bw {300} write_bw {300} initial_boot {true}}


# ---------------------------------------------------------------------------
# DDR masters: one data master and one MCU master per codec
# ---------------------------------------------------------------------------
# The DDR cells on this platform expose TWO memory-controller ports
# (NUM_MCP=2), so the codec's masters are spread MC_0 / MC_1 by index, the
# same way the capture ports are in mipi_rx_ss_hier_connections.tcl. Naming
# MC_0 on every port would load one MC port with all four masters.
#
# MC_n is the interleave group's handle, not a single controller: the NoC
# compiler expands one entry into one compiled path per DDRMC behind that
# port. The BD 41-2094 "duplicate NOC path" rule only bites when a SINGLE
# master fans out to two routes to the same interleaved destination, which is
# not what independent masters on different ports are.
#
# Verify in the generated .nts (hw/example_design.runs/impl_1/bd_wrapper.nts):
# every vcu2 *_AXI_nmu must appear as a Path From.
set vcu2_masters {
  {C0_DEC_M_AXI_NOC     c0_dec_m_axi_noc_clk}
  {C0_DEC_MCU_M_AXI_NOC c0_dec_mcu_m_axi_noc_clk}
  {C0_ENC_M_AXI_NOC     c0_enc_m_axi_noc_clk}
  {C0_ENC_MCU_M_AXI_NOC c0_enc_mcu_m_axi_noc_clk}
}

set vcu2_qos {read_bw {500} write_bw {500} read_avg_burst {4} write_avg_burst {4} initial_boot {true} }

# Claim aclk pins that are actually unconnected, lowest index first, rather
# than assuming the codec's clocks start where NUM_CLKS used to end. A cell
# can ship with aclk0 unconnected (see vcu2_common_infra_bd.tcl), so index
# arithmetic would leave it stranded and validate_bd_design would reject the
# design with BD 41-758.
set vcu2_aclk_pool {}
foreach vcu2_p [lsort -dictionary [get_bd_pins -quiet /$vcu2_ddr_cell/aclk*]] {
  if {[llength [get_bd_nets -quiet -of_objects $vcu2_p]] == 0} {
    lappend vcu2_aclk_pool $vcu2_p
  }
}
if {[llength $vcu2_aclk_pool] < [llength $vcu2_masters]} {
  error "vcu2: $vcu2_ddr_cell has [llength $vcu2_aclk_pool] free aclk pin(s) but\
 [llength $vcu2_masters] master(s) need clocking"
}

set vcu2_idx 0
foreach vcu2_master $vcu2_masters {
  lassign $vcu2_master vcu2_intf vcu2_clk
  set vcu2_si       [format "S%02d_AXI" [expr {$vcu2_si_base + $vcu2_idx}]]
  set vcu2_aclk_pin [lindex $vcu2_aclk_pool $vcu2_idx]
  set vcu2_aclk     [lindex [split $vcu2_aclk_pin /] end]
  set vcu2_mc       [expr {$vcu2_idx % 2 == 0 ? "MC_0" : "MC_1"}]

  set_property -dict [list CONFIG.CONNECTIONS [list $vcu2_mc $vcu2_qos]] \
    [get_bd_intf_pins /$vcu2_ddr_cell/$vcu2_si]

  connect_bd_intf_net -boundary_type upper \
    [get_bd_intf_pins VCU_hier/$vcu2_intf] [get_bd_intf_pins $vcu2_ddr_cell/$vcu2_si]

  # The codec generates these clocks; the NoC port is clocked by its master.
  connect_bd_net [get_bd_pins VCU_hier/$vcu2_clk] $vcu2_aclk_pin
  set_property CONFIG.ASSOCIATED_BUSIF $vcu2_si $vcu2_aclk_pin

  puts "INFO: vcu2: $vcu2_intf -> $vcu2_ddr_cell/$vcu2_si (clk $vcu2_aclk, $vcu2_mc)"
  incr vcu2_idx
}


# ---------------------------------------------------------------------------
# Interrupts (to ps_wizard_0 PL-to-FPD channels)
# ---------------------------------------------------------------------------
# The FPD bank is the right home and there is no contention: the base design
# connects only pl_fpd_irq0 (axi_intc_0/irq), and the MIPI capture subsystem
# uses the LPD bank exclusively. So channels 1..3 are free.
#
# PL_FPD_IRQ_USAGE must already enable CH1..CH3. vcu2_common_infra_bd.tcl
# does that, rather than relying on the MIPI infrastructure, which writes the
# same value but is only sourced at MIPI=1.
#
# Changing an index here changes the generated device tree and therefore what
# the ale2xx/ald3xx drivers bind to.
set vcu2_fpd_ch 1
foreach vcu2_irq {c0_irq_error c0_irq_enc_pintreq c0_irq_dec_pintreq} {
  connect_bd_net [get_bd_pins ps_wizard_0/pl_fpd_irq${vcu2_fpd_ch}] \
                 [get_bd_pins VCU_hier/$vcu2_irq]
  puts "INFO: vcu2: $vcu2_irq -> ps_wizard_0/pl_fpd_irq${vcu2_fpd_ch}"
  incr vcu2_fpd_ch
}


# ---------------------------------------------------------------------------
# Addresses
# ---------------------------------------------------------------------------
# Map the control windows this subsystem added -- the codec's AXI-Lite and the
# reset GPIO. The codec's view of DDR is not placed here: it needs a remap and
# an explicit offset, and vcu2_ddr_remap.tcl owns both.
assign_bd_address -quiet

# Nothing is pinned, deliberately.
#
# The codec register window does not move: 0xE8000000 is the hardened tile's
# NSU memory map, not an assign_bd_address choice, which is why the generated
# device tree reliably carries
#   encoder: ale2xx@e8040000   decoder: ald3xx@e8080000
# -- the offsets the ale2xx/ald3xx drivers, their firmware and the
# 99-vcu2-codec udev rule expect.
#
# The AXI-Lite control and GPIO windows DO float, because Vivado packs them
# after whatever else occupies the region. That is harmless: nothing binds to
# them by address, their consumers read 'reg' from the device tree. If
# something ever does need them fixed, pin them BEFORE assign_bd_address --
# afterwards the segments are already mapped and no longer appear in the
# -addressables list, so a later attempt silently matches nothing.
