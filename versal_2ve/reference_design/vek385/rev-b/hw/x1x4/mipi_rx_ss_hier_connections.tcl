# ===========================================================================
# MIPI-RX capture subsystem (mipi_rx_ss_hier) connections
#
# Sourced from create_platform.tcl AFTER:
#   - mipi_rx_ss_hier has been instantiated,
#   - the Master_NoC / NoC_C0 / NoC_LPDDRX4 topology has been reconfigured,
#   - proc_sys_reset_150 has been created.
#
# FMC_CARD env var selects between 96716A (6-cam: MIPI1+MIPI3+MIPI5) and 9296A (MIPI2+MIPI6)
# ===========================================================================
set fmc_card $::env(FMC_CARD)

# Top-level MC QoS for the MIPI-RX NoC ports.
# 96716A (6x4K): internal video writes in mipi_rx_ss_hier.tcl are ISP NMU + AI
#   300 MB/s, PO / v_frmbuf_wr 240 MB/s. NoC_C0 is cut to 340 (MC0 was over budget),
#   NoC_LPDDRX4 to 400, and Master_NoC PS->DDR is scaled 500->400 below for MC0 headroom.
# 9296A (4x4K): ISP NMU + AI 450 MB/s, PO / v_frmbuf_wr 350 MB/s; all ports 500.
#   MC at 600 oversubscribes MC0 when v++ link re-compiles the NoC for platform +
#   AIE + image_processing; keep MC0 aggregate under the 16000 MB/s DDR limit.
#
# Port indices are DERIVED from the bases bd_grow returned in
# mipi_video_common_infra_bd.tcl, never written as literals. Capture uses
# offsets 0-3 (tile0) and 8-15 (tile1), plus 16-21 (tile2) on 96716A. Offsets
# 4-7 are claimed and left unconnected, which is why four ports per DDR cell
# read as unreferenced in a built design.
#
# On an unmodified CED the derived ports are:
#   NoC_C0      base 5 -> S05-S08, S13-S20, and S21-S26 on 96716A
#   NoC_LPDDRX4 base 3 -> S03-S06, S11-S18, and S19-S24 on 96716A
if {$fmc_card eq "96716A"} {
  set noc_c0_bw 340
  set noc_c1_bw 400
  set capture_nsi_offsets {0 1 2 3 8 9 10 11 12 13 14 15 16 17 18 19 20 21}
} else {
  set noc_c0_bw 500
  set noc_c1_bw 500
  set capture_nsi_offsets {0 1 2 3 8 9 10 11 12 13 14 15}
}
set capture_qos_c0 [format {read_bw {%d} write_bw {%d} read_avg_burst {4} write_avg_burst {4} initial_boot {true} } $noc_c0_bw $noc_c0_bw]
set capture_qos_x4 [format {read_bw {%d} write_bw {%d} read_avg_burst {4} write_avg_burst {4} initial_boot {true} } $noc_c1_bw $noc_c1_bw]

# NoC_C0: one MC port in use, so MC_0 on every capture port.
foreach capture_off $capture_nsi_offsets {
  set capture_pin [format "/NoC_C0/S%02d_INI" [expr {$capture_nsi_base_c0 + $capture_off}]]
  set_property -dict [list CONFIG.CONNECTIONS [list MC_0 $capture_qos_c0]] [get_bd_intf_pins $capture_pin]
}

# NoC_LPDDRX4: NUM_MCP=2, so spread across both MC ports by offset parity.
foreach capture_off $capture_nsi_offsets {
  set capture_pin [format "/NoC_LPDDRX4/S%02d_INI" [expr {$capture_nsi_base_lpddrx4 + $capture_off}]]
  set capture_mc  [expr {$capture_off % 2 == 0 ? "MC_0" : "MC_1"}]
  set_property -dict [list CONFIG.CONNECTIONS [list $capture_mc $capture_qos_x4]] [get_bd_intf_pins $capture_pin]
}

# Capture master -> DDR NoC port wiring.  Port indices come from the same
# bd_grow bases as the QoS loops above; only the offset within this
# subsystem's allocation is written here, so a shift in the CED's own port
# counts moves the QoS and the wiring together instead of apart.
#
# axi_noc2_0's M04-M07 are wired at the inner cell, so they take no
# -boundary_type upper; every other link is an upper-boundary net.
foreach capture_master {M00_INI M01_INI M02_INI M03_INI} capture_off {0 1 2 3} {
  connect_bd_intf_net -boundary_type upper [get_bd_intf_pins mipi_rx_ss_hier/$capture_master] \
    [get_bd_intf_pins [format "NoC_C0/S%02d_INI" [expr {$capture_nsi_base_c0 + $capture_off}]]]
}
foreach capture_master {M04_INI M05_INI M06_INI M07_INI} capture_off {0 1 2 3} {
  connect_bd_intf_net [get_bd_intf_pins mipi_rx_ss_hier/axi_noc2_0/$capture_master] \
    [get_bd_intf_pins [format "NoC_LPDDRX4/S%02d_INI" [expr {$capture_nsi_base_lpddrx4 + $capture_off}]]]
}
foreach capture_master {M00_INI1 M01_INI1 M02_INI1 M03_INI1 M04_INI1 M05_INI1 M06_INI1 M07_INI1} \
        capture_off {8 9 10 11 12 13 14 15} {
  connect_bd_intf_net -boundary_type upper [get_bd_intf_pins mipi_rx_ss_hier/$capture_master] \
    [get_bd_intf_pins [format "NoC_C0/S%02d_INI" [expr {$capture_nsi_base_c0 + $capture_off}]]]
}
foreach capture_master {M08_INI M09_INI M10_INI M11_INI M12_INI M13_INI M14_INI M15_INI} \
        capture_off {8 9 10 11 12 13 14 15} {
  connect_bd_intf_net -boundary_type upper [get_bd_intf_pins mipi_rx_ss_hier/$capture_master] \
    [get_bd_intf_pins [format "NoC_LPDDRX4/S%02d_INI" [expr {$capture_nsi_base_lpddrx4 + $capture_off}]]]
}

if {$fmc_card eq "96716A"} {
  # TILE2 dual-DDR (match TILE0/1): half of masters to NoC_C0, half to NoC_LPDDRX4.
  #   M16-M17 ISP + M20-M23 frmbuf/accel -> NoC_C0/S21-S26
  #   M18-M19 ISP + M24-M27 frmbuf/accel -> NoC_LPDDRX4/S19-S24
  # QoS for these six ports per cell is programmed by the offset loops above
  # (offsets 16-21), so only the wiring is done here.
  foreach capture_master {M16_INI M17_INI M20_INI M21_INI M22_INI M23_INI} \
          capture_off {16 17 18 19 20 21} {
    connect_bd_intf_net -boundary_type upper [get_bd_intf_pins mipi_rx_ss_hier/$capture_master] \
      [get_bd_intf_pins [format "NoC_C0/S%02d_INI" [expr {$capture_nsi_base_c0 + $capture_off}]]]
  }
  foreach capture_master {M18_INI M19_INI M24_INI M25_INI M26_INI M27_INI} \
          capture_off {16 17 18 19 20 21} {
    connect_bd_intf_net -boundary_type upper [get_bd_intf_pins mipi_rx_ss_hier/$capture_master] \
      [get_bd_intf_pins [format "NoC_LPDDRX4/S%02d_INI" [expr {$capture_nsi_base_lpddrx4 + $capture_off}]]]
  }
}

# --- Interrupts (to ps_wizard_0) ------------------------------------------
connect_bd_net [get_bd_pins mipi_rx_ss_hier/tile0_isp_isr_irq] [get_bd_pins ps_wizard_0/pl_lpd_irq0]
connect_bd_net [get_bd_pins ps_wizard_0/pl_lpd_irq1] [get_bd_pins mipi_rx_ss_hier/tile0_isp_xmpu_interrupt]
connect_bd_net [get_bd_pins ps_wizard_0/pl_lpd_irq2] [get_bd_pins mipi_rx_ss_hier/tile0_isp0_fusa_irq]
connect_bd_net [get_bd_pins ps_wizard_0/pl_lpd_irq3] [get_bd_pins mipi_rx_ss_hier/tile0_isp0_isp_irq]
connect_bd_net [get_bd_pins ps_wizard_0/pl_lpd_irq4] [get_bd_pins mipi_rx_ss_hier/tile0_isp1_fusa_irq]
connect_bd_net [get_bd_pins ps_wizard_0/pl_lpd_irq5] [get_bd_pins mipi_rx_ss_hier/tile0_isp1_isp_irq]
connect_bd_net [get_bd_pins mipi_rx_ss_hier/tile1_isp_isr_irq] [get_bd_pins ps_wizard_0/pl_lpd_irq6]
connect_bd_net [get_bd_pins mipi_rx_ss_hier/tile1_isp_xmpu_interrupt] [get_bd_pins ps_wizard_0/pl_lpd_irq7]
connect_bd_net [get_bd_pins ps_wizard_0/pl_lpd_irq8] [get_bd_pins mipi_rx_ss_hier/tile1_isp0_fusa_irq]
connect_bd_net [get_bd_pins ps_wizard_0/pl_lpd_irq9] [get_bd_pins mipi_rx_ss_hier/tile1_isp0_isp_irq]
connect_bd_net [get_bd_pins ps_wizard_0/pl_lpd_irq10] [get_bd_pins mipi_rx_ss_hier/tile1_isp1_fusa_irq]
connect_bd_net [get_bd_pins ps_wizard_0/pl_lpd_irq11] [get_bd_pins mipi_rx_ss_hier/tile1_isp1_isp_irq]
if {$fmc_card eq "96716A"} {
  connect_bd_net [get_bd_pins mipi_rx_ss_hier/tile2_isp_isr_irq] [get_bd_pins ps_wizard_0/pl_lpd_irq12]
  connect_bd_net [get_bd_pins mipi_rx_ss_hier/tile2_isp_xmpu_interrupt] [get_bd_pins ps_wizard_0/pl_lpd_irq13]
  connect_bd_net [get_bd_pins ps_wizard_0/pl_lpd_irq14] [get_bd_pins mipi_rx_ss_hier/tile2_isp0_fusa_irq]
  connect_bd_net [get_bd_pins ps_wizard_0/pl_lpd_irq15] [get_bd_pins mipi_rx_ss_hier/tile2_isp0_isp_irq]
  connect_bd_net [get_bd_pins ps_wizard_0/pl_lpd_irq16] [get_bd_pins mipi_rx_ss_hier/tile2_isp1_fusa_irq]
  connect_bd_net [get_bd_pins ps_wizard_0/pl_lpd_irq17] [get_bd_pins mipi_rx_ss_hier/tile2_isp1_isp_irq]
}
if {$fmc_card eq "96716A"} {
  # Match 4-cam / existing ISP FW IIC GIC IDs (SPI = 70 + pl_lpd_index):
  #   fmc_iic_2 → pl_lpd_irq20 → SPI 90 (AXI1_IIC_INTR_ID)
  #   fmc_iic_3 → pl_lpd_irq18 → SPI 88 (AXI2_IIC_INTR_ID)
  #   fmc_iic_5 → pl_lpd_irq19 → SPI 89 (AXI3_IIC_INTR_ID)
  # MIPI axi_intc irq cannot stay on 17 (TILE2) or 18 (IIC); use 21.
  connect_bd_net [get_bd_pins mipi_rx_ss_hier/iic2intc_irpt] [get_bd_pins ps_wizard_0/pl_lpd_irq20]
  connect_bd_net [get_bd_pins mipi_rx_ss_hier/iic2intc_irpt1] [get_bd_pins ps_wizard_0/pl_lpd_irq18]
  connect_bd_net [get_bd_pins mipi_rx_ss_hier/iic2intc_irpt2] [get_bd_pins ps_wizard_0/pl_lpd_irq19]
  connect_bd_net [get_bd_pins mipi_rx_ss_hier/irq] [get_bd_pins ps_wizard_0/pl_lpd_irq21]
} else {
  connect_bd_net [get_bd_pins mipi_rx_ss_hier/irq] [get_bd_pins ps_wizard_0/pl_lpd_irq20]
}

# --- External ports --------------------------------------------------------
if {$fmc_card eq "96716A"} {
  make_bd_intf_pins_external [get_bd_intf_pins mipi_rx_ss_hier/MIPI1] [get_bd_intf_pins mipi_rx_ss_hier/MIPI3] [get_bd_intf_pins mipi_rx_ss_hier/MIPI5]
  set_property name MIPI1 [get_bd_intf_ports MIPI1_0]
  set_property name MIPI3 [get_bd_intf_ports MIPI3_0]
  set_property name MIPI5 [get_bd_intf_ports MIPI5_0]

  set FMC_IIC_2 [ create_bd_intf_port -mode Master -vlnv xilinx.com:interface:iic_rtl:1.0 FMC_IIC_2 ]
  set FMC_IIC_3 [ create_bd_intf_port -mode Master -vlnv xilinx.com:interface:iic_rtl:1.0 FMC_IIC_3 ]
  set FMC_IIC_5 [ create_bd_intf_port -mode Master -vlnv xilinx.com:interface:iic_rtl:1.0 FMC_IIC_5 ]
  connect_bd_intf_net -intf_net mipi_rx_ss_hier_FMC_IIC_2 [get_bd_intf_ports FMC_IIC_2] [get_bd_intf_pins mipi_rx_ss_hier/FMC_IIC_2]
  connect_bd_intf_net -intf_net mipi_rx_ss_hier_FMC_IIC_3 [get_bd_intf_ports FMC_IIC_3] [get_bd_intf_pins mipi_rx_ss_hier/FMC_IIC_3]
  connect_bd_intf_net -intf_net mipi_rx_ss_hier_FMC_IIC_5 [get_bd_intf_ports FMC_IIC_5] [get_bd_intf_pins mipi_rx_ss_hier/FMC_IIC_5]

  connect_bd_intf_net -intf_net ps_wizard_0_LPD_AXI_PL [get_bd_intf_pins ps_wizard_0/LPD_AXI_PL] [get_bd_intf_pins mipi_rx_ss_hier/S00_AXI1]
  set lpd_clk_net [get_bd_nets -of_objects [get_bd_pins ps_wizard_0/lpd_axi_pl_aclk]]
  disconnect_bd_net $lpd_clk_net [get_bd_pins ps_wizard_0/lpd_axi_pl_aclk]
  connect_bd_net [get_bd_pins ps_wizard_0/lpd_axi_pl_aclk] [get_bd_pins ps_wizard_0/pl1_ref_clk]
} else {
  make_bd_intf_pins_external  [get_bd_intf_pins mipi_rx_ss_hier/MIPI2] [get_bd_intf_pins mipi_rx_ss_hier/MIPI6]
  set_property name MIPI2 [get_bd_intf_ports MIPI2_0]
  set_property name MIPI6 [get_bd_intf_ports MIPI6_0]
}

# --- Control / clock / reset ----------------------------------------------
connect_bd_intf_net [get_bd_intf_pins ctrl_smc/M02_AXI] -boundary_type upper [get_bd_intf_pins mipi_rx_ss_hier/S_AXI_LITE]
connect_bd_net [get_bd_pins mipi_rx_ss_hier/video_aclk] [get_bd_pins ps_wizard_0/pl1_ref_clk]
connect_bd_net [get_bd_pins mipi_rx_ss_hier/video_aresetn] [get_bd_pins proc_sys_reset_150/peripheral_aresetn]
connect_bd_net [get_bd_pins mipi_rx_ss_hier/dphy_clk_200M] [get_bd_pins ps_wizard_0/pl3_ref_clk]

# --- Master_NoC loopback (PS access path into the ISP capture subsystem) ---
# Reuse the Master_NoC master INI ports freed by the ISP_hier/VCU_hier removal
# (VCU_hier was M07, ISP_hier was M08/M09/M10). M06_INI is a base connection and
# is left untouched.
connect_bd_intf_net [get_bd_intf_pins Master_NoC/M07_INI] -boundary_type upper [get_bd_intf_pins mipi_rx_ss_hier/S00_INI]
connect_bd_intf_net [get_bd_intf_pins Master_NoC/M08_INI] -boundary_type upper [get_bd_intf_pins mipi_rx_ss_hier/S01_INI]
if {$fmc_card eq "96716A"} {
  connect_bd_intf_net [get_bd_intf_pins Master_NoC/M09_INI] -boundary_type upper [get_bd_intf_pins mipi_rx_ss_hier/S02_INI]
}

# Enable PS traffic to reach the ISP loopback WITHOUT disturbing the base
# DDR/AIE_ConfigNoc routing. Deleting the ISP_hier/VCU_hier cells removes their
# nets but leaves their QoS entries in each Master_NoC PS-slave CONNECTIONS dict,
# so for every Master_NoC S*_AXI port:
#   * 96716A only: scale CED PS→DDR QoS 500→400 on non-video master INIs (frees
#     MC0 for TILE2 dual-DDR; Vitis link previously failed MC0 16484>16000),
#   * drop the stale ISP_hier leftovers M09_INI/M10_INI (now dangling references
#     with no downstream cell; 96716A reuses M09_INI for TILE2), and
#   * force the reused video-loopback targets M07_INI/M08_INI (+M09_INI on 96716A)
#     to 240/240 on 96716A, 300/300 on 9296A (enough for PS/R52 ISP register +
#     mailbox). The removed VCU/ISP left them at 100/100, which starves the
#     PS/R52 ISP register + mailbox path and causes the intermittent R52
#     INIT_FIRMWARE mailbox timeouts (missing /proc/vsi). A plain append would
#     skip them because they are already present, so set the value explicitly.
# CONFIG.CONNECTIONS is a well-formed Tcl dict keyed by master INI port name.
foreach mnoc_si_pin [get_bd_intf_pins -quiet /Master_NoC/S*_AXI] {
  set mnoc_conn [get_property CONFIG.CONNECTIONS $mnoc_si_pin]
  # 96716A: scale CED PS→DDR QoS 500→400 in-place. Do NOT rebuild qos lists with
  # foreach/dict set — that corrupts CONNECTIONS braces and triggers
  # BD 41-3710 (Invalid NoC QoS parameter ... true\} M0x_INI).
  # Video loopback INIs are overwritten below after this replace.
  if {$fmc_card eq "96716A"} {
    set mnoc_conn [regsub -all {read_bw \{500\}} $mnoc_conn {read_bw {400}}]
    set mnoc_conn [regsub -all {write_bw \{500\}} $mnoc_conn {write_bw {400}}]
    foreach stray {M10_INI} {
      if {[dict exists $mnoc_conn $stray]} {
        set mnoc_conn [dict remove $mnoc_conn $stray]
      }
    }
    foreach vid {M07_INI M08_INI M09_INI} {
      dict set mnoc_conn $vid {read_bw {240} write_bw {240} initial_boot {true}}
    }
  } else {
    foreach stray {M09_INI M10_INI} {
      if {[dict exists $mnoc_conn $stray]} {
        set mnoc_conn [dict remove $mnoc_conn $stray]
      }
    }
    foreach vid {M07_INI M08_INI} {
      dict set mnoc_conn $vid {read_bw {300} write_bw {300} initial_boot {true}}
    }
  }
  set_property CONFIG.CONNECTIONS $mnoc_conn $mnoc_si_pin
}

# --- Top-level PL interrupt controller sensitivity -------------------------
# The edf_base axi_intc_0 leaves the interrupt kind/sensitivity unset (defaults),
# whereas the known-good design pins edge/intr/level to 0xFFFFFFFF so the
# generated device-tree interrupt types match what the drivers request and avoid
# the "irq: type mismatch" mapping failures seen at boot. Also align the exported
# platform IRQ range with the known-good design.
set_property -dict [list \
  CONFIG.C_DISABLE_SYNCHRONIZERS {0} \
  CONFIG.C_KIND_OF_EDGE {0xFFFFFFFF} \
  CONFIG.C_KIND_OF_INTR {0xFFFFFFFF} \
  CONFIG.C_KIND_OF_LVL {0xFFFFFFFF} \
  CONFIG.C_MB_CLK_NOT_CONNECTED {0} \
] [get_bd_cells /axi_intc_0]
set_property PFM.IRQ {intr {id 0 range 31}} [get_bd_cells /axi_intc_0]

# --- Physical constraints for MIPI pipeline (pin placement + ISP async) ----
# The FMC-specific XDC constrains MIPI D-PHY/GT pin placement, and isp_async.xdc
# relaxes timing for the ISP async clock-domain crossing (implementation-only).
set constrs_dir "constraints"
if {$fmc_card eq "96716A"} {
  set fmc_xdc "$constrs_dir/vek385_fmc_96716a_6cam.xdc"
} else {
  set fmc_xdc "$constrs_dir/vek385_fmc_9296a.xdc"
}
add_files -fileset constrs_1 -norecurse $fmc_xdc $constrs_dir/isp_async.xdc
import_files -fileset constrs_1 $fmc_xdc $constrs_dir/isp_async.xdc
set_property USED_IN_SYNTHESIS 0 [get_files -all $project_name.srcs/constrs_1/imports/constraints/isp_async.xdc]
