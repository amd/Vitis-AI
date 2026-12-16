# ===========================================================================
# bd_grow -- additive resource allocation on shared block-design cells
#
# Every subsystem layered on top of the edf_base CED (the DDR topology
# overlay, the MIPI capture subsystem, the VCU2 codec) needs ports on the same
# handful of shared cells: ctrl_smc, Master_NoC, aggr_noc, and the DDR NoC
# cells -- NoC_C0 / NoC_LPDDRX4.
#
# *** GROW. NEVER ASSIGN. ***
#
# A subsystem that sets an absolute total -- CONFIG.NUM_NSI {19} -- is
# asserting two things it cannot know: what the base design had, and that no
# other subsystem ran first. Both assumptions break silently:
#
#   - The base is instantiate_example_design -template
#     xilinx.com:design:edf_base:1.0. Its contents are NOT in this repo, so a
#     base port count cannot be read from the tree at all -- only observed
#     after a build. If a CED refresh changes one, an absolute total either
#     strands base connections or overwrites them. Nothing warns.
#   - Two subsystems claiming ports on one cell must run in a fixed order, and
#     the later one must know what the earlier one took. Reverse them and ports
#     are silently stranded -- no error, and an exported platform that is wrong.
#
# Growing relatively removes both. A subsystem asks for N more ports, is told
# where its block starts, and never names an absolute index.
#
# Note the DDR cells are RENAMED by the topology overlay (CED NoC_C0_C1 ->
# NoC_C0, NoC_C2_C3 -> NoC_LPDDRX4 or NoC_C1_C2, NoC_C4 -> NoC_C3_C4), so any
# caller naming a DDR cell must run after that overlay.
#
# Sourced by create_platform.tcl before any subsystem that allocates ports.
# ===========================================================================

# Grow $cell's CONFIG.$prop by $delta.
#
# Returns the count as it was BEFORE growing, which is also the index of the
# first port this caller may claim. Build port names from it with
#   [format "S%02d_INI" $base] / [format "M%02d_AXI" [expr {$base + 1}]]
# and never from a literal.
#
# $tag prefixes the log line so the build log shows who took what.
proc bd_grow {tag cell prop delta} {
  if {$delta <= 0} {
    error "bd_grow: $tag asked for a non-positive delta ($delta) on $cell CONFIG.$prop"
  }
  set cur [get_property CONFIG.$prop [get_bd_cells $cell]]
  set new [expr {$cur + $delta}]
  set_property CONFIG.$prop $new [get_bd_cells $cell]
  puts "INFO: $tag: $cell CONFIG.$prop $cur -> $new (+$delta)"
  return $cur
}

# Add one QoS entry, keyed by master INI port name, to every slave port matched
# by $slave_glob -- without restating the entries already there.
#
# Growing NUM_NMI creates a master port but does not make it reachable: each
# slave carries a CONFIG.CONNECTIONS dict keyed by master port name, and a
# master absent from that dict is not routable from that slave. There is no
# error for the omission, so this step is easy to forget and invisible when
# missed.
#
# Reading-modifying-writing the dict matters as much as the addition. Writing a
# literal dict silently drops whatever an earlier subsystem added to the same
# slave, which is the same class of bug as assigning an absolute port count.
proc bd_add_connection {tag slave_glob master_ini qos} {
  set n 0
  foreach pin [get_bd_intf_pins -quiet $slave_glob] {
    set conn [get_property CONFIG.CONNECTIONS $pin]
    dict set conn $master_ini $qos
    set_property CONFIG.CONNECTIONS $conn $pin
    incr n
  }
  puts "INFO: $tag: advertised $master_ini on $n slave port(s) matching $slave_glob"
  return $n
}
