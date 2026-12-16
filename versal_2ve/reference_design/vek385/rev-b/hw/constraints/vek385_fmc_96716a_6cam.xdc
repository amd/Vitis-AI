# Copyright (c) 2026 Advanced Micro Devices, Inc.
# SPDX-License-Identifier: MIT
# -----------------------------------------------
# Pin constraints for Xylon FMC-12 logiFMC-96716A card (6-camera: MIPI1 + MIPI3 + MIPI5)
# MIPI1 = Deserializer 1 (Xylon MIPI_CH1), X5IO bank 707.
# MIPI3 + MIPI5 share X5IO bank 712; BD sets MIPI5 SupportLevel 0 and takes shared PLL from MIPI3.

#MIPI1 (Xylon FMC-12 96716A card - CH1, Deserializer 1, FMC_IIC_2)
#CLK
set_property PACKAGE_PIN BD22     [get_ports "MIPI1_clk_p"]
set_property PACKAGE_PIN BD23     [get_ports "MIPI1_clk_n"]

#D0
set_property PACKAGE_PIN BC23     [get_ports "MIPI1_data_p[0]"]
set_property PACKAGE_PIN BC24     [get_ports "MIPI1_data_n[0]"]

#D1
set_property PACKAGE_PIN BF20     [get_ports "MIPI1_data_p[1]"]
set_property PACKAGE_PIN BF21     [get_ports "MIPI1_data_n[1]"]

#D2
set_property PACKAGE_PIN BD19     [get_ports "MIPI1_data_p[2]"]
set_property PACKAGE_PIN BD20     [get_ports "MIPI1_data_n[2]"]

#D3
set_property PACKAGE_PIN BE19     [get_ports "MIPI1_data_p[3]"]
set_property PACKAGE_PIN BF19     [get_ports "MIPI1_data_n[3]"]

set_property IOSTANDARD MIPI_DPHY [get_ports "MIPI1_*"]
set_property DIFF_TERM_ADV TERM_100 [get_ports "MIPI1_*"]

#MIPI3 (Xylon FMC-12 96716A card - CH3, Deserializer 3, FMC_IIC_3)

#CLK
set_property PACKAGE_PIN AR41     [get_ports "MIPI3_clk_p"]
set_property PACKAGE_PIN AT42     [get_ports "MIPI3_clk_n"]

#D0
set_property PACKAGE_PIN AU41     [get_ports "MIPI3_data_p[0]"]
set_property PACKAGE_PIN AU42     [get_ports "MIPI3_data_n[0]"]

#D1
set_property PACKAGE_PIN AV37     [get_ports "MIPI3_data_p[1]"]
set_property PACKAGE_PIN AV38     [get_ports "MIPI3_data_n[1]"]

#D2
set_property PACKAGE_PIN AU38     [get_ports "MIPI3_data_p[2]"]
set_property PACKAGE_PIN AU39     [get_ports "MIPI3_data_n[2]"]

#D3
set_property PACKAGE_PIN AR38     [get_ports "MIPI3_data_p[3]"]
set_property PACKAGE_PIN AT39     [get_ports "MIPI3_data_n[3]"]

set_property IOSTANDARD MIPI_DPHY [get_ports "MIPI3_*"]
set_property DIFF_TERM_ADV TERM_100 [get_ports "MIPI3_*"]

#MIPI5 (96716A deserializer 5, MIPI_CH5). Control stays on FMC_IIC_5, shared with deserializer 6.
# DPHY X5PLL is shared from MIPI3 (SupportLevel 0); pinout unchanged.

#CLK
set_property PACKAGE_PIN AR44     [get_ports "MIPI5_clk_p"]
set_property PACKAGE_PIN AT45     [get_ports "MIPI5_clk_n"]

#D0
set_property PACKAGE_PIN AT43     [get_ports "MIPI5_data_p[0]"]
set_property PACKAGE_PIN AR43     [get_ports "MIPI5_data_n[0]"]

#D1
set_property PACKAGE_PIN AV40     [get_ports "MIPI5_data_p[1]"]
set_property PACKAGE_PIN AV41     [get_ports "MIPI5_data_n[1]"]

#D2
set_property PACKAGE_PIN AV43     [get_ports "MIPI5_data_p[2]"]
set_property PACKAGE_PIN AV44     [get_ports "MIPI5_data_n[2]"]

#D3
set_property PACKAGE_PIN AT40     [get_ports "MIPI5_data_p[3]"]
set_property PACKAGE_PIN AR40     [get_ports "MIPI5_data_n[3]"]

set_property IOSTANDARD MIPI_DPHY [get_ports "MIPI5_*"]
set_property DIFF_TERM_ADV TERM_100 [get_ports "MIPI5_*"]

# FMC IIC (Xylon FMC-12 new FMC card)
set_property PACKAGE_PIN AN45 [get_ports FMC_IIC_2_scl_io]
set_property PACKAGE_PIN AM46 [get_ports FMC_IIC_2_sda_io]
set_property IOSTANDARD LVCMOS12 [get_ports FMC_IIC_2_s*]

set_property PACKAGE_PIN BC15 [get_ports FMC_IIC_3_scl_io]
set_property PACKAGE_PIN BC14 [get_ports FMC_IIC_3_sda_io]
set_property IOSTANDARD LVCMOS12 [get_ports FMC_IIC_3_s*]

set_property PACKAGE_PIN AP38 [get_ports FMC_IIC_5_scl_io]
set_property PACKAGE_PIN AP39 [get_ports FMC_IIC_5_sda_io]
set_property IOSTANDARD LVCMOS12 [get_ports FMC_IIC_5_s*]
