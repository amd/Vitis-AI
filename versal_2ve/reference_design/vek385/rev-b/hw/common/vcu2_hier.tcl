# ===========================================================================
# VCU_hier -- the VCU2 video codec hierarchy
#
# Defines the hierarchy proc only. create_platform.tcl calls
# create_hier_cell_VCU_hier after sourcing this file; the top-level wiring
# lives in vcu2_hier_connections.tcl.
#
# ---------------------------------------------------------------------------
# WHY THE CELLS ARE BUILT BY HAND RATHER THAN REUSING THE CED's VCU_hier
#
# The edf_base CED does ship a /VCU_hier, and create_platform.tcl deletes it.
# It is not a usable codec: it holds vcu2_0 and VCU_ConfigNoc and nothing else
# -- NSU_ONLY is true, so there is no codec behind the aperture, and the
# hierarchy exposes a single S00_INI with no reset path, no S_AXI_LITE and
# none of the four DDR master interfaces. Those only exist once NSU_ONLY is
# false. Reconfiguring it in place would mean adding the GPIO, the four
# slices and all of the clock/reset/NoC wiring regardless, on top of state
# this file does not control.
#
# ---------------------------------------------------------------------------
# THE RESET CELLS ARE NOT OPTIONAL
#
# vcu_gpio_reset + the ilslice cells exist to release c0_pl_enc_rst_n,
# c0_pl_dec_rst_n, c0_raw_rst_n and c0_dpll_rst_n. Omit them and the tile
# stays held in reset -- and the design STILL PASSES validate_bd_design, so
# the failure is silent and only shows up as a codec that never responds.
# C_DOUT_DEFAULT 0x0000000F releases all four at power-on.
# ===========================================================================

proc create_hier_cell_VCU_hier { parentCell nameHier } {

  if { $parentCell eq "" || $nameHier eq "" } {
    catch {common::send_gid_msg -ssname BD::TCL -id 2092 -severity "ERROR" \
      "create_hier_cell_VCU_hier() - Empty argument(s)!"}
    return
  }

  set parentObj [get_bd_cells $parentCell]
  if { $parentObj == "" } {
    catch {common::send_gid_msg -ssname BD::TCL -id 2090 -severity "ERROR" \
      "Unable to find parent cell <$parentCell>!"}
    return
  }
  if { [get_property TYPE $parentObj] ne "hier" } {
    catch {common::send_gid_msg -ssname BD::TCL -id 2091 -severity "ERROR" \
      "Parent <$parentObj> is not a hierarchy."}
    return
  }

  set oldCurInst [current_bd_instance .]
  current_bd_instance $parentObj
  set hier_obj [create_bd_cell -type hier $nameHier]
  current_bd_instance $hier_obj

  # --- interface pins ------------------------------------------------------
  # S00_INI            : from Master_NoC, the PS path to the register aperture
  # S_AXI_LITE / S_AXI : from ctrl_smc (codec control, reset GPIO)
  # C0_{ENC,DEC}_*_M_AXI_NOC : each codec's own DDR masters
  create_bd_intf_pin -mode Slave  -vlnv xilinx.com:interface:inimm_rtl:1.0 S00_INI
  create_bd_intf_pin -mode Slave  -vlnv xilinx.com:interface:aximm_rtl:1.0 S_AXI_LITE
  create_bd_intf_pin -mode Slave  -vlnv xilinx.com:interface:aximm_rtl:1.0 S_AXI
  create_bd_intf_pin -mode Master -vlnv xilinx.com:interface:aximm_rtl:1.0 C0_ENC_M_AXI_NOC
  create_bd_intf_pin -mode Master -vlnv xilinx.com:interface:aximm_rtl:1.0 C0_ENC_MCU_M_AXI_NOC
  create_bd_intf_pin -mode Master -vlnv xilinx.com:interface:aximm_rtl:1.0 C0_DEC_M_AXI_NOC
  create_bd_intf_pin -mode Master -vlnv xilinx.com:interface:aximm_rtl:1.0 C0_DEC_MCU_M_AXI_NOC

  # --- scalar pins ---------------------------------------------------------
  # The NoC clocks are OUTPUTS: the tile generates them, and they clock the
  # DDR NoC SI ports the tile drives.
  #
  # dpll_ref_clk admits exactly one frequency. The IP declares its FREQ_HZ
  # with minimum = maximum = 133333333, so 133.33 MHz is the only legal input;
  # it is not a recommended value within a range. Anything else is invalid.
  create_bd_pin -dir O -type clk  c0_enc_m_axi_noc_clk
  create_bd_pin -dir O -type clk  c0_enc_mcu_m_axi_noc_clk
  create_bd_pin -dir O -type intr c0_irq_enc_pintreq
  create_bd_pin -dir O -type clk  c0_dec_m_axi_noc_clk
  create_bd_pin -dir O -type clk  c0_dec_mcu_m_axi_noc_clk
  create_bd_pin -dir O -type intr c0_irq_dec_pintreq
  create_bd_pin -dir O -type intr c0_irq_error
  create_bd_pin -dir I -type clk  dpll_ref_clk
  create_bd_pin -dir I -type clk  s_axi_aclk
  create_bd_pin -dir I -type rst  s_axi_aresetn

  # --- VCU_ConfigNoc -------------------------------------------------------
  # Carries the register aperture from Master_NoC into the tile's NoC slave
  # port. CATEGORY vcu is what marks this as the codec's config path.
  set VCU_ConfigNoc [create_bd_cell -type ip -vlnv xilinx.com:ip:axi_noc2:1.1 VCU_ConfigNoc]
  set_property -dict [list \
    CONFIG.MI_SIDEBAND_PINS {} \
    CONFIG.NUM_NSI {1} \
    CONFIG.NUM_SI  {0} \
  ] $VCU_ConfigNoc
  set_property -dict [list CONFIG.DATA_WIDTH {128} CONFIG.CATEGORY {vcu}] \
    [get_bd_intf_pins $VCU_ConfigNoc/M00_AXI]
  set_property -dict [list \
    CONFIG.INI_STRATEGY {load} \
    CONFIG.CONNECTIONS {M00_AXI {read_bw {500} write_bw {500} read_avg_burst {4} write_avg_burst {4}}} \
  ] [get_bd_intf_pins $VCU_ConfigNoc/S00_INI]
  set_property -dict [list CONFIG.ASSOCIATED_BUSIF {M00_AXI}] \
    [get_bd_pins $VCU_ConfigNoc/aclk0]

  # --- vcu2_0 --------------------------------------------------------------
  # NSU_ONLY false is what makes this a codec rather than a bare NoC slave.
  # With it true the IP presents an aperture with nothing behind it, which is
  # what the CED ships and why reading 0xe8040000 on the stock platform hangs
  # the SoC.
  #
  # Do NOT reach for CONFIG.C_DESIGN_TOPOLOGY to select a codec subset. Its
  # value list reads exactly like that ("Encoder Only Design"), but it changes
  # nothing about the instance: diffing every CONFIG property across topologies
  # 0/1/2/3 shows only the parameter itself and a mirror named
  # NEW_PARAM_FOR_IMAGE, and every value yields the same 257 pins. It selects
  # which EXAMPLE DESIGN the IP emits. C0_ENABLE_ENCODER / C0_ENABLE_DECODER
  # are the parameters that shape the hardware -- with the decoder off the IP
  # presents 163 pins and 4 interfaces instead of 257 and 6.
  #
  # Encoder and decoder are both always on. The tile is hardened: enabling
  # both costs the same PL as enabling one, so a switch would save nothing and
  # add a configuration to test and support.
  set vcu2_0 [create_bd_cell -type ip -vlnv xilinx.com:ip:vcu2:3.0 vcu2_0]
  set_property -dict [list \
    CONFIG.NSU_ONLY                      {false} \
    CONFIG.C0_ENABLE_ENCODER             {true} \
    CONFIG.C0_ENABLE_DECODER             {true} \
    CONFIG.C0_ENABLE_SEPERATE_INTERRUPTS {true} \
  ] $vcu2_0

  # CONFIG.C0_REF_CLK ("DPLL REF CLK (in MHz)", default 133.33) is deliberately
  # NOT set. It is a derived parameter, not user-settable in a block design:
  # writing a literal fails with
  #   ERROR: [IP_Flow 19-2322] Failed to set user parameter 'C0_REF_CLK'
  # Vivado resolves it from whatever drives dpll_ref_clk, so the value follows
  # from the connection made in vcu2_hier_connections.tcl.

  # --- reset path ----------------------------------------------------------
  set vcu_gpio_reset [create_bd_cell -type ip -vlnv xilinx.com:ip:axi_gpio:2.0 vcu_gpio_reset]
  set_property -dict [list \
    CONFIG.C_ALL_OUTPUTS   {1} \
    CONFIG.C_DOUT_DEFAULT  {0x0000000F} \
    CONFIG.C_GPIO_WIDTH    {4} \
  ] $vcu_gpio_reset

  # Bit assignment: 0 encoder, 1 decoder, 2 raw, 3 DPLL. Kept as-is so any
  # existing reset-release procedure still applies.
  foreach {slice_name bit} {ilslice_vcu_enc_rst_n  0
                            ilslice_vcu_dec_rst_n  1
                            ilslice_vcu_raw_rst_n  2
                            ilslice_vcu_dpll_rst_n 3} {
    set s [create_bd_cell -type inline_hdl -vlnv xilinx.com:inline_hdl:ilslice:1.0 $slice_name]
    set_property -dict [list CONFIG.DIN_FROM $bit CONFIG.DIN_TO $bit CONFIG.DIN_WIDTH {4}] $s
  }

  # --- interface connections ----------------------------------------------
  connect_bd_intf_net [get_bd_intf_pins vcu2_0/S_AXI_LITE]           [get_bd_intf_pins S_AXI_LITE]
  connect_bd_intf_net [get_bd_intf_pins vcu_gpio_reset/S_AXI]        [get_bd_intf_pins S_AXI]
  connect_bd_intf_net [get_bd_intf_pins S00_INI]                     [get_bd_intf_pins VCU_ConfigNoc/S00_INI]
  connect_bd_intf_net [get_bd_intf_pins vcu2_0/C0_S_AXI_NOC]         [get_bd_intf_pins VCU_ConfigNoc/M00_AXI]
  connect_bd_intf_net [get_bd_intf_pins vcu2_0/C0_ENC_M_AXI_NOC]     [get_bd_intf_pins C0_ENC_M_AXI_NOC]
  connect_bd_intf_net [get_bd_intf_pins vcu2_0/C0_ENC_MCU_M_AXI_NOC] [get_bd_intf_pins C0_ENC_MCU_M_AXI_NOC]
  connect_bd_intf_net [get_bd_intf_pins vcu2_0/C0_DEC_M_AXI_NOC]     [get_bd_intf_pins C0_DEC_M_AXI_NOC]
  connect_bd_intf_net [get_bd_intf_pins vcu2_0/C0_DEC_MCU_M_AXI_NOC] [get_bd_intf_pins C0_DEC_MCU_M_AXI_NOC]

  # --- port connections ----------------------------------------------------
  connect_bd_net [get_bd_pins dpll_ref_clk]            [get_bd_pins vcu2_0/dpll_ref_clk]
  connect_bd_net [get_bd_pins vcu2_0/c0_s_axi_noc_clk] [get_bd_pins VCU_ConfigNoc/aclk0]

  connect_bd_net [get_bd_pins s_axi_aclk] \
    [get_bd_pins vcu_gpio_reset/s_axi_aclk] [get_bd_pins vcu2_0/s_axi_lite_clk]
  connect_bd_net [get_bd_pins s_axi_aresetn] \
    [get_bd_pins vcu_gpio_reset/s_axi_aresetn] [get_bd_pins vcu2_0/s_axi_lite_rst_n]

  connect_bd_net [get_bd_pins vcu2_0/c0_enc_m_axi_noc_clk]     [get_bd_pins c0_enc_m_axi_noc_clk]
  connect_bd_net [get_bd_pins vcu2_0/c0_enc_mcu_m_axi_noc_clk] [get_bd_pins c0_enc_mcu_m_axi_noc_clk]
  connect_bd_net [get_bd_pins vcu2_0/c0_irq_enc_pintreq]       [get_bd_pins c0_irq_enc_pintreq]
  connect_bd_net [get_bd_pins vcu2_0/c0_irq_error]             [get_bd_pins c0_irq_error]

  connect_bd_net [get_bd_pins vcu2_0/c0_dec_m_axi_noc_clk]     [get_bd_pins c0_dec_m_axi_noc_clk]
  connect_bd_net [get_bd_pins vcu2_0/c0_dec_mcu_m_axi_noc_clk] [get_bd_pins c0_dec_mcu_m_axi_noc_clk]
  connect_bd_net [get_bd_pins vcu2_0/c0_irq_dec_pintreq]       [get_bd_pins c0_irq_dec_pintreq]

  connect_bd_net [get_bd_pins ilslice_vcu_enc_rst_n/Dout]  [get_bd_pins vcu2_0/c0_pl_enc_rst_n]
  connect_bd_net [get_bd_pins ilslice_vcu_dec_rst_n/Dout]  [get_bd_pins vcu2_0/c0_pl_dec_rst_n]
  connect_bd_net [get_bd_pins ilslice_vcu_raw_rst_n/Dout]  [get_bd_pins vcu2_0/c0_raw_rst_n]
  connect_bd_net [get_bd_pins ilslice_vcu_dpll_rst_n/Dout] [get_bd_pins vcu2_0/c0_dpll_rst_n]

  set vcu2_slice_dins {}
  foreach vcu2_s [get_bd_cells -quiet ilslice_vcu_*] {
    lappend vcu2_slice_dins [get_bd_pins $vcu2_s/Din]
  }
  connect_bd_net [get_bd_pins vcu_gpio_reset/gpio_io_o] {*}$vcu2_slice_dins

  # Record what the DPLL resolved to (see the C0_REF_CLK note above).
  puts [format "INFO: vcu2: DPLL ref %s MHz -> encoder MCU %s MHz, decoder MCU %s MHz (reference: 950 / 918)" \
    [get_property CONFIG.C0_REF_CLK $vcu2_0] \
    [get_property CONFIG.Actual_C0_ENC_MCU_AND_CORE_CLK $vcu2_0] \
    [get_property CONFIG.Actual_C0_DEC_MCU_AND_CORE_CLK $vcu2_0]]

  current_bd_instance $oldCurInst
}
