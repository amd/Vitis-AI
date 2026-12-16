FILESEXTRAPATHS:prepend := "${THISDIR}/files:"

# Rev-B supports only the x1x4 DDR topology. The x1x4 base platform (MIPI=0)
# has no VCU2 video codec; this is the same rule as is_x1x4_base in
# hw/create_platform.tcl.
#   x1x4 base (MIPI=0)      -> custom_x1x4.dtsi      (single 8 GB app_bank0 over NoC_LPDDRX4, no codec pool)
#   x1x4 with VCU2 (MIPI=1) -> custom_x1x4_vcu2.dtsi (2 GB vcu2_pool + 8 GB app_bank0 over NoC_LPDDRX4)
EXTRA_DT_INCLUDE_FILES:linux += "${@bb.utils.contains('MIPI', '1', 'custom_x1x4_vcu2.dtsi', 'custom_x1x4.dtsi', d)}"
# MIPI ISP video CMA addresses (0x502 for x1x4's 16 GB NoC_LPDDRX4).
EXTRA_DT_INCLUDE_FILES:linux += "${@bb.utils.contains('MIPI', '1', 'custom_isp_x1x4.dtsi', '', d)}"
