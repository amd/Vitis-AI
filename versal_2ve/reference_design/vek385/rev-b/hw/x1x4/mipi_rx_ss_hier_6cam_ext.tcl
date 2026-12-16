# Copyright (c) 2026 Advanced Micro Devices, Inc.
# SPDX-License-Identifier: MIT
# -----------------------------------------------
# 6-camera extension for mipi_rx_ss_hier (96716A: MIPI1/MIPI3/MIPI5 + TILE2).
# Sourced from mipi_rx_ss_hier.tcl; the 6-camera design is built only for
# FMC_CARD=96716A with DDR_LAYOUT=x1x4 (see six_cam_enabled). Other configurations
# keep the 4-camera design.
# MIPI5 (bank 712) uses SupportLevel 0 and shares X5PLL from MIPI3 (subsyst_1).

# Shared preprocess_accel / frmbuf_accel property dicts (1080p AI path)
# 6-camera design: FMC-96716A on the x1x4 DDR layout only.
proc six_cam_enabled {} {
  set ddr [expr {[info exists ::env(DDR_LAYOUT)] ? $::env(DDR_LAYOUT) : "x1x4"}]
  return [expr {$::env(FMC_CARD) eq "96716A" && $ddr eq "x1x4"}]
}

proc six_cam_preprocess_props {} {
  return [list \
    CONFIG.IBITS_OUT_X {8} \
    CONFIG.IN_HEIGHT_X {1080} \
    CONFIG.IN_WIDTH_X {1920} \
    CONFIG.NEWHEIGHT_X {1080} \
    CONFIG.NEWWIDTH_X {1920} \
    CONFIG.RGB2RGBA_X {1} \
    CONFIG.SAMPLES_PER_CLOCK_X {4} \
    CONFIG.XF_AXI_GBR_X {1} \
    CONFIG.XF_BF16_X {1} \
    CONFIG.XF_FP16_X {0} \
    CONFIG.XF_FP32_X {0} \
    CONFIG.XF_INT8_X {1} \
    CONFIG.XF_USE_URAM_X {1} \
  ]
}

# TILE2 preprocess: use BRAM to stay within device URAM budget (118 URAMs;
# 6x preprocess_accel @ URAM uses 120).
proc six_cam_preprocess_props_tile2 {} {
  return [list \
    CONFIG.IBITS_OUT_X {8} \
    CONFIG.IN_HEIGHT_X {1080} \
    CONFIG.IN_WIDTH_X {1920} \
    CONFIG.NEWHEIGHT_X {1080} \
    CONFIG.NEWWIDTH_X {1920} \
    CONFIG.RGB2RGBA_X {1} \
    CONFIG.SAMPLES_PER_CLOCK_X {4} \
    CONFIG.XF_AXI_GBR_X {1} \
    CONFIG.XF_BF16_X {1} \
    CONFIG.XF_FP16_X {0} \
    CONFIG.XF_FP32_X {0} \
    CONFIG.XF_INT8_X {1} \
    CONFIG.XF_USE_URAM_X {0} \
  ]
}

proc six_cam_frmbuf_props {} {
  return [list \
    CONFIG.AXIMM_ADDR_WIDTH_X {64} \
    CONFIG.HEIGHT_X {1080} \
    CONFIG.NPPCX_X {4} \
    CONFIG.WIDTH_X {1920} \
    CONFIG.XF_BF16_X {1} \
    CONFIG.XF_FP16_X {0} \
    CONFIG.XF_FP32_X {0} \
    CONFIG.XF_INT8_X {1} \
    CONFIG._XF_HCWNC4_X {1} \
    CONFIG._XF_HCWNC8_X {0} \
    CONFIG._XF_NCHW_X {1} \
    CONFIG._XF_NHWC_X {1} \
    CONFIG._XF_RGBA_X {1} \
  ]
}

proc six_cam_v_frmbuf_props {} {
  return [list \
    CONFIG.AXIMM_ADDR_WIDTH {64} \
    CONFIG.AXIMM_DATA_WIDTH {256} \
    CONFIG.C_M_AXI_MM_VIDEO_DATA_WIDTH {256} \
    CONFIG.HAS_BGR8 {1} \
    CONFIG.HAS_BGRX8 {1} \
    CONFIG.HAS_RGB8 {1} \
    CONFIG.HAS_RGBX8 {1} \
    CONFIG.HAS_UYVY8 {1} \
    CONFIG.HAS_Y8 {1} \
    CONFIG.HAS_YUV8 {1} \
    CONFIG.HAS_YUVX8 {1} \
    CONFIG.HAS_YUYV8 {1} \
    CONFIG.HAS_Y_UV8 {1} \
    CONFIG.HAS_Y_UV8_420 {0} \
    CONFIG.HAS_Y_U_V8 {1} \
    CONFIG.HAS_Y_U_V8_420 {0} \
    CONFIG.IS_TILE_FORMAT {0} \
    CONFIG.MAX_DATA_WIDTH {8} \
    CONFIG.MAX_NR_PLANES {3} \
    CONFIG.SAMPLES_PER_CLOCK {4} \
  ]
}

proc six_cam_axis_broadcaster_props {} {
  return [list \
    CONFIG.HAS_TKEEP {1} \
    CONFIG.HAS_TLAST {1} \
    CONFIG.HAS_TREADY {1} \
    CONFIG.HAS_TSTRB {0} \
    CONFIG.M00_TDATA_REMAP {tdata[47:0]} \
    CONFIG.M00_TUSER_REMAP {tuser[111:0]} \
    CONFIG.M01_TDATA_REMAP {tdata[47:0]} \
    CONFIG.M01_TUSER_REMAP {tuser[111:0]} \
    CONFIG.M_TDATA_NUM_BYTES {6} \
    CONFIG.M_TUSER_WIDTH {112} \
    CONFIG.S_TDATA_NUM_BYTES {6} \
    CONFIG.S_TUSER_WIDTH {112} \
    CONFIG.TDEST_WIDTH {11} \
    CONFIG.TID_WIDTH {0} \
  ]
}

proc six_cam_mipi_csi_props {} {
  return [list \
    CONFIG.CMN_NUM_LANES {4} \
    CONFIG.CMN_NUM_PIXELS {4} \
    CONFIG.CMN_PXL_FORMAT {RAW12} \
    CONFIG.CMN_VC {All} \
    CONFIG.CSI_BUF_DEPTH {8192} \
    CONFIG.C_CLOCK_MASK {39} \
    CONFIG.C_CSI_EN_ACTIVELANES {true} \
    CONFIG.C_CSI_FILTER_USERDATATYPE {true} \
    CONFIG.C_DPHY_LANES {4} \
    CONFIG.C_EXDES_BOARD {VEK280} \
    CONFIG.C_SPRT_ISP_BRIDGE {true} \
    CONFIG.DPY_EN_REG_IF {true} \
    CONFIG.DPY_LINE_RATE {1500} \
    CONFIG.SupportLevel {0} \
  ]
}

proc six_cam_create_boundary_pins {} {
  create_bd_intf_pin -mode Slave -vlnv xilinx.com:interface:mipi_phy_rtl:1.0 MIPI5
  # TILE2 dual-DDR masters (same split as TILE0/1):
  #   M16-M17: ISP NMU -> NoC_C0,   M18-M19: ISP NMU -> NoC_C1_C4
  #   M20-M23: frmbuf/accel -> C0,  M24-M27: frmbuf/accel -> C1_C4
  foreach idx {16 17 18 19 20 21 22 23 24 25 26 27} {
    create_bd_intf_pin -mode Master -vlnv xilinx.com:interface:inimm_rtl:1.0 M${idx}_INI
  }
  create_bd_intf_pin -mode Slave -vlnv xilinx.com:interface:inimm_rtl:1.0 S02_INI
  create_bd_pin -dir O -type intr tile2_isp0_fusa_irq
  create_bd_pin -dir O -type intr tile2_isp0_isp_irq
  create_bd_pin -dir O -type intr tile2_isp1_fusa_irq
  create_bd_pin -dir O -type intr tile2_isp1_isp_irq
  create_bd_pin -dir O -type intr tile2_isp_isr_irq
  create_bd_pin -dir O -type intr tile2_isp_xmpu_interrupt
}

proc six_cam_configure_visp_tile2 {visp_ss_0} {
  set_property -dict [list \
    CONFIG.C_TILE2_CONFIG {1} \
    CONFIG.C_TILE2_ENABLE {true} \
    CONFIG.C_TILE2_ISP0_CORE_CLK {600.1} \
    CONFIG.C_TILE2_ISP0_ENABLE_MP {true} \
    CONFIG.C_TILE2_ISP0_ENABLE_SP {true} \
    CONFIG.C_TILE2_ISP0_GPIO_PS_CHECK {true} \
    CONFIG.C_TILE2_ISP0_GPIO_SELECT {2} \
    CONFIG.C_TILE2_ISP0_IBA0_DATA_FORMAT {12} \
    CONFIG.C_TILE2_ISP0_IBA0_FPS {30} \
    CONFIG.C_TILE2_ISP0_IBA0_PPC {4} \
    CONFIG.C_TILE2_ISP0_IBA0_RES_HOR {3840} \
    CONFIG.C_TILE2_ISP0_IBA0_RES_VER {2160} \
    CONFIG.C_TILE2_ISP0_IBA0_VCID {0} \
    CONFIG.C_TILE2_ISP0_IIC_PS_CHECK {true} \
    CONFIG.C_TILE2_ISP0_IIC_SELECT {2} \
    CONFIG.C_TILE2_ISP0_IO_TYPE {1} \
    CONFIG.C_TILE2_ISP0_NETFPS {60} \
    CONFIG.C_TILE2_ISP0_OBA0_MP_BPP {8} \
    CONFIG.C_TILE2_ISP0_OBA0_MP_RGB888 {true} \
    CONFIG.C_TILE2_ISP0_OBA0_MP_Y {true} \
    CONFIG.C_TILE2_ISP0_OBA0_MP_YUV420 {false} \
    CONFIG.C_TILE2_ISP0_OBA0_MP_YUV422 {true} \
    CONFIG.C_TILE2_ISP0_OBA0_PPC {4} \
    CONFIG.C_TILE2_ISP0_OBA0_SP_BPP {8} \
    CONFIG.C_TILE2_ISP0_OBA0_SP_YUV420 {false} \
    CONFIG.C_TILE2_ISP0_RPU {8} \
    CONFIG.C_TILE2_ISP1_CORE_CLK {600.1} \
    CONFIG.C_TILE2_ISP1_ENABLE_MP {true} \
    CONFIG.C_TILE2_ISP1_ENABLE_SP {true} \
    CONFIG.C_TILE2_ISP1_GPIO_PS_CHECK {true} \
    CONFIG.C_TILE2_ISP1_GPIO_SELECT {2} \
    CONFIG.C_TILE2_ISP1_IBA4_DATA_FORMAT {12} \
    CONFIG.C_TILE2_ISP1_IBA4_FPS {30} \
    CONFIG.C_TILE2_ISP1_IBA4_PPC {4} \
    CONFIG.C_TILE2_ISP1_IBA4_RES_HOR {3840} \
    CONFIG.C_TILE2_ISP1_IBA4_RES_VER {2160} \
    CONFIG.C_TILE2_ISP1_IBA4_VCID {1} \
    CONFIG.C_TILE2_ISP1_IIC_PS_CHECK {true} \
    CONFIG.C_TILE2_ISP1_IIC_SELECT {2} \
    CONFIG.C_TILE2_ISP1_IO_TYPE {1} \
    CONFIG.C_TILE2_ISP1_NETFPS {60} \
    CONFIG.C_TILE2_ISP1_OBA1_MP_BPP {8} \
    CONFIG.C_TILE2_ISP1_OBA1_MP_RGB888 {true} \
    CONFIG.C_TILE2_ISP1_OBA1_MP_Y {true} \
    CONFIG.C_TILE2_ISP1_OBA1_MP_YUV420 {false} \
    CONFIG.C_TILE2_ISP1_OBA1_MP_YUV422 {true} \
    CONFIG.C_TILE2_ISP1_OBA1_PPC {4} \
    CONFIG.C_TILE2_ISP1_OBA1_SP_BPP {8} \
    CONFIG.C_TILE2_ISP1_OBA1_SP_YUV420 {false} \
    CONFIG.C_TILE2_ISP1_RPU {8} \
    CONFIG.C_TILE2_VIDIN0_TDATA_WIDTH {48} \
    CONFIG.C_TILE2_VIDIN4_TDATA_WIDTH {48} \
    CONFIG.C_TILE2_VIDOUT01_TDATA_WIDTH {96} \
    CONFIG.C_TILE2_VIDOUT02_TDATA_WIDTH {96} \
    CONFIG.C_TILE2_VIDOUT11_TDATA_WIDTH {96} \
    CONFIG.C_TILE2_VIDOUT12_TDATA_WIDTH {96} \
  ] $visp_ss_0

  set_property -dict [list \
    CONFIG.CATEGORY {noc} \
    CONFIG.MY_CATEGORY {isp} \
    CONFIG.PHYSICAL_CHANNEL {ISP_TO_NOC_NMU} \
    CONFIG.TILE_INDEX {2} \
    CONFIG.INDEX {0} \
  ] [get_bd_intf_pins $visp_ss_0/TILE2_ISP0_NMU]

  set_property -dict [list \
    CONFIG.CATEGORY {noc} \
    CONFIG.MY_CATEGORY {isp} \
    CONFIG.PHYSICAL_CHANNEL {ISP_TO_NOC_NMU} \
    CONFIG.TILE_INDEX {2} \
    CONFIG.INDEX {1} \
  ] [get_bd_intf_pins $visp_ss_0/TILE2_ISP1_NMU]

  set_property -dict [list \
    CONFIG.ADDR_WIDTH {32} \
    CONFIG.CATEGORY {noc} \
    CONFIG.MY_CATEGORY {isp} \
    CONFIG.PHYSICAL_CHANNEL {NOC_NSU_TO_ISP} \
    CONFIG.TILE_INDEX {2} \
    CONFIG.INDEX {0} \
  ] [get_bd_intf_pins $visp_ss_0/TILE2_ISP_NSU]
}

proc extend_preproc_hier_6cam {hier_name} {
  set parent_inst [current_bd_instance .]
  current_bd_instance [get_bd_cells $hier_name]

  create_bd_intf_pin -mode Slave -vlnv xilinx.com:interface:axis_rtl:1.0 s_axis_video4
  create_bd_intf_pin -mode Slave -vlnv xilinx.com:interface:axis_rtl:1.0 s_axis_video5
  create_bd_intf_pin -mode Master -vlnv xilinx.com:interface:aximm_rtl:1.0 m_axi_gmem4
  create_bd_intf_pin -mode Master -vlnv xilinx.com:interface:aximm_rtl:1.0 m_axi_gmem5
  create_bd_pin -dir O -type intr interrupt8
  create_bd_pin -dir O -type intr interrupt9
  create_bd_pin -dir O -type intr interrupt10
  create_bd_pin -dir O -type intr interrupt11

  set preprocess_accel_4 [create_bd_cell -type ip -vlnv xilinx.com:ip:preprocess_accel preprocess_accel_4]
  set_property -dict [six_cam_preprocess_props_tile2] $preprocess_accel_4
  set preprocess_accel_5 [create_bd_cell -type ip -vlnv xilinx.com:ip:preprocess_accel preprocess_accel_5]
  set_property -dict [six_cam_preprocess_props_tile2] $preprocess_accel_5
  set frmbuf_accel_4 [create_bd_cell -type ip -vlnv xilinx.com:ip:frmbuf_accel frmbuf_accel_4]
  set_property -dict [six_cam_frmbuf_props] $frmbuf_accel_4
  set frmbuf_accel_5 [create_bd_cell -type ip -vlnv xilinx.com:ip:frmbuf_accel frmbuf_accel_5]
  set_property -dict [six_cam_frmbuf_props] $frmbuf_accel_5

  # TILE2 reset GPIOs must use pins 14-17. Pins 8-11 are already used by
  # v_frmbuf_wr_0..3 in SO_frmbuf_hier; reusing 8-11 causes -EBUSY in kernel.
  foreach idx {14 15 16 17} {
    set slice_name ilslice_$idx
    create_bd_cell -type inline_hdl -vlnv xilinx.com:inline_hdl:ilslice $slice_name
    set_property -dict [list CONFIG.DIN_FROM $idx CONFIG.DIN_TO $idx CONFIG.DIN_WIDTH {32}] [get_bd_cells $slice_name]
  }

  set_property CONFIG.NUM_MI {13} [get_bd_cells smartconnect_0]

  connect_bd_intf_net [get_bd_intf_pins frmbuf_accel_4/m_axi_gmem0] [get_bd_intf_pins m_axi_gmem4]
  connect_bd_intf_net [get_bd_intf_pins frmbuf_accel_5/m_axi_gmem0] [get_bd_intf_pins m_axi_gmem5]
  connect_bd_intf_net [get_bd_intf_pins preprocess_accel_4/m_axis_video] [get_bd_intf_pins frmbuf_accel_4/s_axis_video]
  connect_bd_intf_net [get_bd_intf_pins preprocess_accel_5/m_axis_video] [get_bd_intf_pins frmbuf_accel_5/s_axis_video]
  connect_bd_intf_net [get_bd_intf_pins s_axis_video4] [get_bd_intf_pins preprocess_accel_4/s_axis_video]
  connect_bd_intf_net [get_bd_intf_pins s_axis_video5] [get_bd_intf_pins preprocess_accel_5/s_axis_video]
  connect_bd_intf_net [get_bd_intf_pins smartconnect_0/M09_AXI] [get_bd_intf_pins preprocess_accel_4/s_axi_CTRL]
  connect_bd_intf_net [get_bd_intf_pins smartconnect_0/M10_AXI] [get_bd_intf_pins preprocess_accel_5/s_axi_CTRL]
  connect_bd_intf_net [get_bd_intf_pins smartconnect_0/M11_AXI] [get_bd_intf_pins frmbuf_accel_4/s_axi_CTRL]
  connect_bd_intf_net [get_bd_intf_pins smartconnect_0/M12_AXI] [get_bd_intf_pins frmbuf_accel_5/s_axi_CTRL]

  foreach cell {preprocess_accel_4 preprocess_accel_5 frmbuf_accel_4 frmbuf_accel_5} {
    connect_bd_net [get_bd_pins clk_151] [get_bd_pins $cell/ap_clk]
  }
  connect_bd_net [get_bd_pins gpio_io_o] [get_bd_pins ilslice_14/Din] [get_bd_pins ilslice_15/Din] [get_bd_pins ilslice_16/Din] [get_bd_pins ilslice_17/Din]
  connect_bd_net [get_bd_pins ilslice_14/Dout] [get_bd_pins preprocess_accel_4/ap_rst_n]
  connect_bd_net [get_bd_pins ilslice_15/Dout] [get_bd_pins preprocess_accel_5/ap_rst_n]
  connect_bd_net [get_bd_pins ilslice_16/Dout] [get_bd_pins frmbuf_accel_4/ap_rst_n]
  connect_bd_net [get_bd_pins ilslice_17/Dout] [get_bd_pins frmbuf_accel_5/ap_rst_n]
  connect_bd_net [get_bd_pins preprocess_accel_4/interrupt] [get_bd_pins interrupt8]
  connect_bd_net [get_bd_pins preprocess_accel_5/interrupt] [get_bd_pins interrupt9]
  connect_bd_net [get_bd_pins frmbuf_accel_4/interrupt] [get_bd_pins interrupt10]
  connect_bd_net [get_bd_pins frmbuf_accel_5/interrupt] [get_bd_pins interrupt11]

  current_bd_instance $parent_inst
}

proc extend_SO_frmbuf_hier_6cam {hier_name} {
  set parent_inst [current_bd_instance .]
  current_bd_instance [get_bd_cells $hier_name]

  create_bd_intf_pin -mode Slave -vlnv xilinx.com:interface:axis_rtl:1.0 s_axis_video4
  create_bd_intf_pin -mode Slave -vlnv xilinx.com:interface:axis_rtl:1.0 s_axis_video5
  create_bd_intf_pin -mode Master -vlnv xilinx.com:interface:aximm_rtl:1.0 m_axi_mm_video4
  create_bd_intf_pin -mode Master -vlnv xilinx.com:interface:aximm_rtl:1.0 m_axi_mm_video5
  create_bd_pin -dir O -type intr interrupt4
  create_bd_pin -dir O -type intr interrupt5

  set v_frmbuf_wr_4 [create_bd_cell -type ip -vlnv xilinx.com:ip:v_frmbuf_wr v_frmbuf_wr_4]
  set_property -dict [six_cam_v_frmbuf_props] $v_frmbuf_wr_4
  set v_frmbuf_wr_5 [create_bd_cell -type ip -vlnv xilinx.com:ip:v_frmbuf_wr v_frmbuf_wr_5]
  set_property -dict [six_cam_v_frmbuf_props] $v_frmbuf_wr_5

  foreach idx {12 13 14 15} {
    set slice_name ilslice_$idx
    create_bd_cell -type inline_hdl -vlnv xilinx.com:inline_hdl:ilslice $slice_name
    set_property -dict [list CONFIG.DIN_FROM $idx CONFIG.DIN_TO $idx CONFIG.DIN_WIDTH {32}] [get_bd_cells $slice_name]
  }

  set_property CONFIG.NUM_MI {6} [get_bd_cells smartconnect_0]

  connect_bd_intf_net [get_bd_intf_pins v_frmbuf_wr_4/m_axi_mm_video] [get_bd_intf_pins m_axi_mm_video4]
  connect_bd_intf_net [get_bd_intf_pins v_frmbuf_wr_5/m_axi_mm_video] [get_bd_intf_pins m_axi_mm_video5]
  connect_bd_intf_net [get_bd_intf_pins s_axis_video4] [get_bd_intf_pins v_frmbuf_wr_4/s_axis_video]
  connect_bd_intf_net [get_bd_intf_pins s_axis_video5] [get_bd_intf_pins v_frmbuf_wr_5/s_axis_video]
  connect_bd_intf_net [get_bd_intf_pins smartconnect_0/M04_AXI] [get_bd_intf_pins v_frmbuf_wr_4/s_axi_CTRL]
  connect_bd_intf_net [get_bd_intf_pins smartconnect_0/M05_AXI] [get_bd_intf_pins v_frmbuf_wr_5/s_axi_CTRL]

  connect_bd_net [get_bd_pins clk_151] [get_bd_pins v_frmbuf_wr_4/ap_clk] [get_bd_pins v_frmbuf_wr_5/ap_clk]
  connect_bd_net [get_bd_pins Din] [get_bd_pins ilslice_12/Din] [get_bd_pins ilslice_13/Din] [get_bd_pins ilslice_14/Din] [get_bd_pins ilslice_15/Din]
  connect_bd_net [get_bd_pins ilslice_12/Dout] [get_bd_pins v_frmbuf_wr_4/ap_rst_n]
  connect_bd_net [get_bd_pins ilslice_13/Dout] [get_bd_pins v_frmbuf_wr_5/ap_rst_n]
  connect_bd_net [get_bd_pins v_frmbuf_wr_4/interrupt] [get_bd_pins interrupt4]
  connect_bd_net [get_bd_pins v_frmbuf_wr_5/interrupt] [get_bd_pins interrupt5]

  current_bd_instance $parent_inst
}

proc six_cam_add_mipi_tile2_instances {} {
  set mipi_csi2_rx_subsyst_2 [create_bd_cell -type ip -vlnv xilinx.com:ip:mipi_csi2_rx_subsystem mipi_csi2_rx_subsyst_2]
  set_property -dict [six_cam_mipi_csi_props] $mipi_csi2_rx_subsyst_2

  set axis_broadcaster_2 [create_bd_cell -type ip -vlnv xilinx.com:ip:axis_broadcaster axis_broadcaster_2]
  set_property -dict [six_cam_axis_broadcaster_props] $axis_broadcaster_2
  set_property -dict [list \
    CONFIG.HAS_TKEEP.VALUE_MODE {auto} \
    CONFIG.HAS_TLAST.VALUE_MODE {auto} \
    CONFIG.HAS_TREADY.VALUE_MODE {auto} \
    CONFIG.HAS_TSTRB.VALUE_MODE {auto} \
    CONFIG.M_TDATA_NUM_BYTES.VALUE_MODE {auto} \
    CONFIG.M_TUSER_WIDTH.VALUE_MODE {auto} \
    CONFIG.S_TDATA_NUM_BYTES.VALUE_MODE {auto} \
    CONFIG.S_TUSER_WIDTH.VALUE_MODE {auto} \
    CONFIG.TDEST_WIDTH.VALUE_MODE {auto} \
    CONFIG.TID_WIDTH.VALUE_MODE {auto} \
  ] $axis_broadcaster_2

  set ilconcat_3 [create_bd_cell -type inline_hdl -vlnv xilinx.com:inline_hdl:ilconcat ilconcat_3]
  set ilvector_logic_6 [create_bd_cell -type inline_hdl -vlnv xilinx.com:inline_hdl:ilvector_logic ilvector_logic_6]
  set_property -dict [list CONFIG.C_OPERATION {or} CONFIG.C_SIZE {1}] $ilvector_logic_6
}

proc six_cam_expand_noc_ips {axi_noc2_0 axi_noc2_1} {
  # Mirror TILE0/1 dual-DDR: each SI fans out to NoC_C0 + NoC_C1_C4 NMIs.
  # axi_noc2_0: M08/M09 -> C0, M10/M11 -> C1_C4 (NUM_NMI 12)
  # axi_noc2_1: M16-M19 -> C0, M20-M23 -> C1_C4 (NUM_NMI 24)
  # QoS: ISP/AI write 300, PO write 240, MC read 340 (~15% below prior 360/280/400).
  set_property -dict [list CONFIG.NUM_SI {6} CONFIG.NUM_MI {3} CONFIG.NUM_NSI {3} CONFIG.NUM_NMI {12} CONFIG.NUM_CLKS {10}] $axi_noc2_0
  set_property -dict [list CONFIG.NUM_SI {12} CONFIG.NUM_NMI {24}] $axi_noc2_1

  set_property -dict [list \
    CONFIG.DATA_WIDTH {128} \
    CONFIG.R_TRAFFIC_CLASS {BEST_EFFORT} \
    CONFIG.W_TRAFFIC_CLASS {ISOCHRONOUS} \
    CONFIG.CONNECTIONS {M08_INI {read_bw {24} write_bw {300} initial_boot {true} } M10_INI {read_bw {24} write_bw {300} initial_boot {true} }} \
    CONFIG.DEST_IDS {} \
    CONFIG.NOC_PARAMS {} \
    CONFIG.CATEGORY {isp} \
  ] [get_bd_intf_pins $axi_noc2_0/S04_AXI]

  set_property -dict [list \
    CONFIG.DATA_WIDTH {128} \
    CONFIG.R_TRAFFIC_CLASS {BEST_EFFORT} \
    CONFIG.W_TRAFFIC_CLASS {ISOCHRONOUS} \
    CONFIG.CONNECTIONS {M09_INI {read_bw {24} write_bw {300} initial_boot {true} } M11_INI {read_bw {24} write_bw {300} initial_boot {true} }} \
    CONFIG.DEST_IDS {} \
    CONFIG.NOC_PARAMS {} \
    CONFIG.CATEGORY {isp} \
  ] [get_bd_intf_pins $axi_noc2_0/S05_AXI]

  set_property -dict [list \
    CONFIG.DATA_WIDTH {128} \
    CONFIG.CATEGORY {isp} \
  ] [get_bd_intf_pins $axi_noc2_0/M02_AXI]

  set_property -dict [list \
    CONFIG.CONNECTIONS {M02_AXI {read_bw {340} write_bw {300} read_avg_burst {4} write_avg_burst {4} initial_boot {true} }} \
  ] [get_bd_intf_pins $axi_noc2_0/S02_INI]

  set_property -dict [list CONFIG.ASSOCIATED_BUSIF {S04_AXI}] [get_bd_pins $axi_noc2_0/aclk7]
  set_property -dict [list CONFIG.ASSOCIATED_BUSIF {S05_AXI}] [get_bd_pins $axi_noc2_0/aclk8]
  set_property -dict [list CONFIG.ASSOCIATED_BUSIF {M02_AXI}] [get_bd_pins $axi_noc2_0/aclk9]

  # frmbuf_accel_4/5 (AI) — same dual pattern as S00-S03
  set_property -dict [list \
    CONFIG.DATA_WIDTH {256} \
    CONFIG.R_TRAFFIC_CLASS {BEST_EFFORT} \
    CONFIG.W_TRAFFIC_CLASS {ISOCHRONOUS} \
    CONFIG.CONNECTIONS {M16_INI {read_bw {24} write_bw {300} } M20_INI {read_bw {24} write_bw {300} }} \
    CONFIG.DEST_IDS {} \
    CONFIG.NOC_PARAMS {} \
    CONFIG.CATEGORY {pl} \
  ] [get_bd_intf_pins $axi_noc2_1/S08_AXI]

  set_property -dict [list \
    CONFIG.DATA_WIDTH {256} \
    CONFIG.R_TRAFFIC_CLASS {BEST_EFFORT} \
    CONFIG.W_TRAFFIC_CLASS {ISOCHRONOUS} \
    CONFIG.CONNECTIONS {M17_INI {read_bw {24} write_bw {300} } M21_INI {read_bw {24} write_bw {300} }} \
    CONFIG.DEST_IDS {} \
    CONFIG.NOC_PARAMS {} \
    CONFIG.CATEGORY {pl} \
  ] [get_bd_intf_pins $axi_noc2_1/S09_AXI]

  # v_frmbuf_wr_4/5 (PO) — same dual pattern as S04-S07
  set_property -dict [list \
    CONFIG.DATA_WIDTH {256} \
    CONFIG.R_TRAFFIC_CLASS {BEST_EFFORT} \
    CONFIG.W_TRAFFIC_CLASS {ISOCHRONOUS} \
    CONFIG.CONNECTIONS {M18_INI {read_bw {24} write_bw {240} } M22_INI {read_bw {24} write_bw {240} }} \
    CONFIG.DEST_IDS {} \
    CONFIG.NOC_PARAMS {} \
    CONFIG.CATEGORY {pl} \
  ] [get_bd_intf_pins $axi_noc2_1/S10_AXI]

  set_property -dict [list \
    CONFIG.DATA_WIDTH {256} \
    CONFIG.R_TRAFFIC_CLASS {BEST_EFFORT} \
    CONFIG.W_TRAFFIC_CLASS {ISOCHRONOUS} \
    CONFIG.CONNECTIONS {M19_INI {read_bw {24} write_bw {240} } M23_INI {read_bw {24} write_bw {240} }} \
    CONFIG.DEST_IDS {} \
    CONFIG.NOC_PARAMS {} \
    CONFIG.CATEGORY {pl} \
  ] [get_bd_intf_pins $axi_noc2_1/S11_AXI]

  set_property -dict [list \
    CONFIG.ASSOCIATED_BUSIF {S00_AXI:S01_AXI:S02_AXI:S03_AXI:S04_AXI:S05_AXI:S06_AXI:S07_AXI:S08_AXI:S09_AXI:S10_AXI:S11_AXI} \
  ] [get_bd_pins $axi_noc2_1/aclk0]
}

#startgroup
#set_property -dict [list \
#  CONFIG.C_TILE0_ISP0_IBA0_DATA_FORMAT {12} \
#  CONFIG.C_TILE0_ISP1_IBA4_DATA_FORMAT {12} \
#  CONFIG.C_TILE1_ISP0_IBA0_DATA_FORMAT {12} \
#  CONFIG.C_TILE1_ISP1_IBA4_DATA_FORMAT {12} \
#] [get_bd_cells mipi_rx_ss_hier/visp_ss_0]
#endgroup
#
proc six_cam_connect_mipi_rx_hier {} {
  set visp_ss_0 [get_bd_cells visp_ss_0]
  set axi_noc2_0 [get_bd_cells axi_noc2_0]
  set axi_noc2_1 [get_bd_cells axi_noc2_1]

  six_cam_expand_noc_ips $axi_noc2_0 $axi_noc2_1
  set_property CONFIG.NUM_MI {7} [get_bd_cells smartconnect_0]
  set_property CONFIG.NUM_PORTS {21} [get_bd_cells ilconcat_0]

  connect_bd_intf_net [get_bd_intf_pins MIPI5] [get_bd_intf_pins mipi_csi2_rx_subsyst_2/mipi_phy_if]
  connect_bd_intf_net [get_bd_intf_pins mipi_csi2_rx_subsyst_2/video_out] [get_bd_intf_pins axis_broadcaster_2/S_AXIS]
  connect_bd_intf_net [get_bd_intf_pins axis_broadcaster_2/M00_AXIS] [get_bd_intf_pins $visp_ss_0/TILE2_ISP_MIPI_VIDIN0]
  connect_bd_intf_net [get_bd_intf_pins axis_broadcaster_2/M01_AXIS] [get_bd_intf_pins $visp_ss_0/TILE2_ISP_MIPI_VIDIN4]
  connect_bd_intf_net [get_bd_intf_pins smartconnect_0/M06_AXI] [get_bd_intf_pins mipi_csi2_rx_subsyst_2/csirxss_s_axi]

  # MIPI3 (mipi_csi2_rx_subsyst_1, SupportLevel 1) -> MIPI5 (subsyst_2, SupportLevel 0)
  # Same X5IO bank 712; mirrors ISP TRD hier_mipi_2 -> hier_mipi_4 shared PLL wiring.
  connect_bd_net [get_bd_pins mipi_csi2_rx_subsyst_1/clkoutphy_out] \
    [get_bd_pins mipi_csi2_rx_subsyst_2/shared_pll_clkoutphy_in]
  connect_bd_net [get_bd_pins mipi_csi2_rx_subsyst_1/pll_clkoutphy_90_out] \
    [get_bd_pins mipi_csi2_rx_subsyst_2/shared_pll_clkoutphy_90_in]
  connect_bd_net [get_bd_pins mipi_csi2_rx_subsyst_1/pll_lock_out] \
    [get_bd_pins mipi_csi2_rx_subsyst_2/shared_pll_locked_in]
  connect_bd_net [get_bd_pins mipi_csi2_rx_subsyst_1/cnts_rxwordclkhs_out] \
    [get_bd_pins mipi_csi2_rx_subsyst_2/cnts_rxwordclkhs_in]

  connect_bd_intf_net [get_bd_intf_pins $visp_ss_0/TILE2_ISP0_NMU] [get_bd_intf_pins $axi_noc2_0/S04_AXI]
  connect_bd_intf_net [get_bd_intf_pins $visp_ss_0/TILE2_ISP1_NMU] [get_bd_intf_pins $axi_noc2_0/S05_AXI]
  connect_bd_intf_net [get_bd_intf_pins $axi_noc2_0/M02_AXI] [get_bd_intf_pins $visp_ss_0/TILE2_ISP_NSU]
  connect_bd_intf_net [get_bd_intf_pins S02_INI] [get_bd_intf_pins $axi_noc2_0/S02_INI]

  # TILE2 ISP NMUs: M08/M09 -> NoC_C0, M10/M11 -> NoC_C1_C4
  connect_bd_intf_net [get_bd_intf_pins $axi_noc2_0/M08_INI] [get_bd_intf_pins M16_INI]
  connect_bd_intf_net [get_bd_intf_pins $axi_noc2_0/M09_INI] [get_bd_intf_pins M17_INI]
  connect_bd_intf_net [get_bd_intf_pins $axi_noc2_0/M10_INI] [get_bd_intf_pins M18_INI]
  connect_bd_intf_net [get_bd_intf_pins $axi_noc2_0/M11_INI] [get_bd_intf_pins M19_INI]

  connect_bd_intf_net [get_bd_intf_pins preproc_hier/m_axi_gmem4] [get_bd_intf_pins $axi_noc2_1/S08_AXI]
  connect_bd_intf_net [get_bd_intf_pins preproc_hier/m_axi_gmem5] [get_bd_intf_pins $axi_noc2_1/S09_AXI]
  connect_bd_intf_net [get_bd_intf_pins SO_frmbuf_hier/m_axi_mm_video4] [get_bd_intf_pins $axi_noc2_1/S10_AXI]
  connect_bd_intf_net [get_bd_intf_pins SO_frmbuf_hier/m_axi_mm_video5] [get_bd_intf_pins $axi_noc2_1/S11_AXI]

  # TILE2 frmbuf_accel_4/5 + v_frmbuf_wr_4/5: M16-M19 -> NoC_C0, M20-M23 -> NoC_C1_C4
  connect_bd_intf_net [get_bd_intf_pins $axi_noc2_1/M16_INI] [get_bd_intf_pins M20_INI]
  connect_bd_intf_net [get_bd_intf_pins $axi_noc2_1/M17_INI] [get_bd_intf_pins M21_INI]
  connect_bd_intf_net [get_bd_intf_pins $axi_noc2_1/M18_INI] [get_bd_intf_pins M22_INI]
  connect_bd_intf_net [get_bd_intf_pins $axi_noc2_1/M19_INI] [get_bd_intf_pins M23_INI]
  connect_bd_intf_net [get_bd_intf_pins $axi_noc2_1/M20_INI] [get_bd_intf_pins M24_INI]
  connect_bd_intf_net [get_bd_intf_pins $axi_noc2_1/M21_INI] [get_bd_intf_pins M25_INI]
  connect_bd_intf_net [get_bd_intf_pins $axi_noc2_1/M22_INI] [get_bd_intf_pins M26_INI]
  connect_bd_intf_net [get_bd_intf_pins $axi_noc2_1/M23_INI] [get_bd_intf_pins M27_INI]

  connect_bd_intf_net [get_bd_intf_pins $visp_ss_0/TILE2_ISP0_VIDOUT_PO] [get_bd_intf_pins SO_frmbuf_hier/s_axis_video4]
  connect_bd_intf_net [get_bd_intf_pins $visp_ss_0/TILE2_ISP1_VIDOUT_PO] [get_bd_intf_pins SO_frmbuf_hier/s_axis_video5]
  connect_bd_intf_net [get_bd_intf_pins $visp_ss_0/TILE2_ISP0_VIDOUT_SO] [get_bd_intf_pins preproc_hier/s_axis_video4]
  connect_bd_intf_net [get_bd_intf_pins $visp_ss_0/TILE2_ISP1_VIDOUT_SO] [get_bd_intf_pins preproc_hier/s_axis_video5]

  connect_bd_net [get_bd_pins dphy_clk_200M] [get_bd_pins mipi_csi2_rx_subsyst_2/dphy_clk_200M]
  connect_bd_net [get_bd_pins video_aclk] [get_bd_pins mipi_csi2_rx_subsyst_2/lite_aclk] [get_bd_pins mipi_csi2_rx_subsyst_2/video_aclk] [get_bd_pins axis_broadcaster_2/aclk]
  connect_bd_net [get_bd_pins video_aresetn] [get_bd_pins mipi_csi2_rx_subsyst_2/lite_aresetn] [get_bd_pins mipi_csi2_rx_subsyst_2/video_aresetn] [get_bd_pins axis_broadcaster_2/aresetn]
  connect_bd_net [get_bd_pins clk_151] [get_bd_pins $visp_ss_0/tile2_pl_isp_vidout0_clk] [get_bd_pins $visp_ss_0/tile2_pl_isp_vidout1_clk] [get_bd_pins $visp_ss_0/tile2_ref_dpll_clk]
  connect_bd_net [get_bd_pins video_aresetn] [get_bd_pins $visp_ss_0/tile2_pl_isp_rstn]
  connect_bd_net [get_bd_pins video_aclk] [get_bd_pins $visp_ss_0/tile2_pl_isp_vidin0_clk] [get_bd_pins $visp_ss_0/tile2_pl_isp_vidin4_clk]

  connect_bd_net [get_bd_pins mipi_csi2_rx_subsyst_2/csirxss_csi_irq] [get_bd_pins ilconcat_0/In14]
  connect_bd_net [get_bd_pins mipi_csi2_rx_subsyst_2/header_data] [get_bd_pins $visp_ss_0/tile2_isp_mipi_vidin0_header_data] [get_bd_pins $visp_ss_0/tile2_isp_mipi_vidin4_header_data]
  connect_bd_net [get_bd_pins mipi_csi2_rx_subsyst_2/header_valid] [get_bd_pins $visp_ss_0/tile2_isp_mipi_vidin0_header_valid] [get_bd_pins $visp_ss_0/tile2_isp_mipi_vidin4_header_valid]

  connect_bd_net [get_bd_pins SO_frmbuf_hier/interrupt4] [get_bd_pins ilconcat_0/In15]
  connect_bd_net [get_bd_pins SO_frmbuf_hier/interrupt5] [get_bd_pins ilconcat_0/In16]
  connect_bd_net [get_bd_pins preproc_hier/interrupt8] [get_bd_pins ilconcat_0/In17]
  connect_bd_net [get_bd_pins preproc_hier/interrupt9] [get_bd_pins ilconcat_0/In18]
  connect_bd_net [get_bd_pins preproc_hier/interrupt10] [get_bd_pins ilconcat_0/In19]
  connect_bd_net [get_bd_pins preproc_hier/interrupt11] [get_bd_pins ilconcat_0/In20]

  connect_bd_net [get_bd_pins $visp_ss_0/TILE2_ISP_MIPI_VIDIN0_tready] [get_bd_pins ilvector_logic_6/Op1]
  connect_bd_net [get_bd_pins $visp_ss_0/TILE2_ISP_MIPI_VIDIN4_tready] [get_bd_pins ilvector_logic_6/Op2]
  connect_bd_net [get_bd_pins ilvector_logic_6/Res] [get_bd_pins ilconcat_3/In0] [get_bd_pins ilconcat_3/In1]
  connect_bd_net [get_bd_pins ilconcat_3/dout] [get_bd_pins axis_broadcaster_2/m_axis_tready]

  connect_bd_net [get_bd_pins $visp_ss_0/tile2_isp0_fusa_irq] [get_bd_pins tile2_isp0_fusa_irq]
  connect_bd_net [get_bd_pins $visp_ss_0/tile2_isp0_isp_irq] [get_bd_pins tile2_isp0_isp_irq]
  connect_bd_net [get_bd_pins $visp_ss_0/tile2_isp1_fusa_irq] [get_bd_pins tile2_isp1_fusa_irq]
  connect_bd_net [get_bd_pins $visp_ss_0/tile2_isp1_isp_irq] [get_bd_pins tile2_isp1_isp_irq]
  connect_bd_net [get_bd_pins $visp_ss_0/tile2_isp_isr_irq] [get_bd_pins tile2_isp_isr_irq]
  connect_bd_net [get_bd_pins $visp_ss_0/tile2_isp_xmpu_interrupt] [get_bd_pins tile2_isp_xmpu_interrupt]

  connect_bd_net [get_bd_pins $visp_ss_0/tile2_nmu0_axi_clk] [get_bd_pins $axi_noc2_0/aclk7]
  connect_bd_net [get_bd_pins $visp_ss_0/tile2_nmu1_axi_clk] [get_bd_pins $axi_noc2_0/aclk8]
  connect_bd_net [get_bd_pins $visp_ss_0/tile2_nsu_axi_clk] [get_bd_pins $axi_noc2_0/aclk9]
}
