# VEK385 (T50) — 5 DDRMC5E, single-shot CAS capture.
#   connect
#   source mc_read_ddr_bandwidth.tcl
# Optional: DDR_BW_POLL_MS 30, DDR_BW_MIN_ACTIVE_GBPS 0.2, DDR_BW_IDLE_POLLS 30, DDR_BW_CSV_INTERVAL_MS 300.

# Arms each memory controller's performance monitor in single-shot mode, so the
# read/write CAS counters accumulate until the monitor is disabled. Polls them
# over JTAG, converts CAS to bytes, and reports per-channel and total traffic.
# Capture starts on the first poll above DDR_BW_MIN_ACTIVE_GBPS and ends after
# DDR_BW_IDLE_POLLS consecutive quiet polls.

# Defaults; override any of these in xsdb before sourcing.
if {![info exists DDR_BW_POLL_MS]} { set DDR_BW_POLL_MS 30 }
if {![info exists DDR_BW_MIN_ACTIVE_GBPS]} { set DDR_BW_MIN_ACTIVE_GBPS 0.2 }
if {![info exists DDR_BW_IDLE_POLLS]} { set DDR_BW_IDLE_POLLS 30 }
if {![info exists DDR_BW_CSV_INTERVAL_MS]} { set DDR_BW_CSV_INTERVAL_MS 300 }

set PLATFORM "vek385"

# NPI base address of each DDRMC5E.
set ddr_bases {
    DDR0 0xF6540000
    DDR1 0xF6630000
    DDR2 0xF6B70000
    DDR3 0xF6EC0000
    DDR4 0xF6FA0000
}

# Per-DC register offsets from an MC base. A second data channel repeats the
# same layout DC_STRIDE higher up. Channel: {label base dc_off bytes_per_cas}
set DC0_CTRL 0x105C          ;# dc0_perf_mon
set DC0_RD   0x1070          ;# dc0_perf_mon_1: read CAS [31:0], high word at +4
set DC0_WR   0x1078          ;# dc0_perf_mon_2: write CAS [31:0], high word at +4
set DC_STRIDE 0x54

# dc0_perf_mon modes: sngl=1 so the counters run until enable is cleared, and
# dc_ilc_count_sel=0 so perf_mon_2 counts write CAS. PERF_RUN adds enable=1.
set PERF_IDLE 0x0004005E
set PERF_RUN  0x0004005F

# Read one 32-bit register and return it as a decimal integer.
proc ddr_mrd {addr} {
    set out [mrd -force $addr]
    if {![regexp {.*:\s+(\S+)} $out -> hex]} {
        error "unparsable mrd at [format 0x%08X $addr]: '$out'"
    }
    return [format %d "0x$hex"]
}

# Join a 48-bit counter pair (low word at lo_addr, high word at +4) and pull out
# its saturating-overflow flag. Returns {count overflow}.
proc ddr_count48 {lo_addr} {
    set lo [ddr_mrd $lo_addr]
    set hi [ddr_mrd [expr {$lo_addr + 4}]]
    return [list [expr {(($hi & 0xFFFF) << 32) | $lo}] [expr {($hi >> 16) & 1}]]
}

# Read read/write CAS on every channel in one pass. Each entry is
# {label rd_cas wr_cas rd_overflow wr_overflow bytes_per_cas}.
proc ddr_sample {} {
    global channels DC0_RD DC0_WR
    set s {}
    foreach ch $channels {
        set label [lindex $ch 0]
        set base  [lindex $ch 1]
        set off   [lindex $ch 2]
        set bpc   [lindex $ch 3]
        set rd [ddr_count48 [expr {$base + $DC0_RD + $off}]]
        set wr [ddr_count48 [expr {$base + $DC0_WR + $off}]]
        lappend s [list $label [lindex $rd 0] [lindex $wr 0] [lindex $rd 1] [lindex $wr 1] $bpc]
    }
    return $s
}

# Total bytes a sample represents, summed over all channels.
proc ddr_bytes {sample} {
    set n 0
    foreach e $sample {
        set n [expr {$n + ([lindex $e 1] + [lindex $e 2]) * [lindex $e 5]}]
    }
    return $n
}

target -set -filter {name =~ "*DPC*"}
puts "DPC target selected."

# Discover the channels from reg_config0: width_per_ch[19:18] gives the bus width
# (1 = 32-bit, 2 = 16-bit) and num_ch[17] says whether a second DC is populated.
# bytes_per_cas is width x 2, i.e. one CAS moves a 16-beat burst (BL16).
set channels {}
foreach {name base} $ddr_bases {
    set cfg [ddr_mrd [expr {$base + 0x0220}]]
    set wcode [expr {($cfg >> 18) & 3}]
    if {$wcode == 1} {
        set wbits 32
    } elseif {$wcode == 2} {
        set wbits 16
    } else {
        error "$name width_per_ch=$wcode (reg_config0=[format 0x%08X $cfg])"
    }
    set ndc [expr {(($cfg >> 17) & 1) + 1}]
    set bpc [expr {$wbits * 2}]
    puts "$name [format 0x%08X $cfg]: ${ndc} DC, ${wbits}-bit, ${bpc} B/CAS"
    lappend channels [list ${name}_DC0 $base 0 $bpc]
    if {$ndc == 2} {
        lappend channels [list ${name}_DC1 $base $DC_STRIDE $bpc]
    }
}

puts "$PLATFORM  poll=${DDR_BW_POLL_MS}ms (sleep leftover after mrd; 0 if over)  csv=${DDR_BW_CSV_INTERVAL_MS}ms"
puts "  active > ${DDR_BW_MIN_ACTIVE_GBPS} GB/s   stop after $DDR_BW_IDLE_POLLS idle polls"

# Unlock NPI writes (pcsr_lock), then stop periodic scrub so its reads and writes
# are not counted as workload traffic.
foreach {name base} $ddr_bases {
    mwr -force [expr {$base + 0x00C}] 0xf9e8d7c6
    mwr -force [expr {$base + 0x8A0}] 0x0
    mwr -force [expr {$base + 0xCE0}] 0x2
    mwr -force [expr {$base + 0xCE4}] 0x2
}
# Arm every monitor. sngl cannot be changed while enable is set, so clear the
# register first, program the mode, enable it, then read back to confirm.
foreach ch $channels {
    set label [lindex $ch 0]
    set ctrl [expr {[lindex $ch 1] + $DC0_CTRL + [lindex $ch 2]}]
    mwr -force $ctrl 0
    mwr -force $ctrl $PERF_IDLE
    mwr -force $ctrl $PERF_RUN
    set v [ddr_mrd $ctrl]
    if {((($v >> 18) & 1) != 1) || (($v & 1) != 1)} {
        puts "WARNING: $label ctrl=[format 0x%08X $v] (want sngl=1 enable=1)"
    }
}

# One CSV row per DDR_BW_CSV_INTERVAL_MS: MB moved per channel in that slot, the slot
# rate, and cumulative GB since capture started.
set output_file "${PLATFORM}_ddr_capture_[clock format [clock seconds] -format {%Y%m%d_%H%M%S}].csv"
set csv [open $output_file w]
set hdr "ELAPSED_MS"
foreach ch $channels { append hdr ",[lindex $ch 0]_RD_MB,[lindex $ch 0]_WR_MB" }
puts $csv "${hdr},TOTAL_RD_MB,TOTAL_WR_MB,AVG_BW_GBPS,Total_Incremental_GB"
puts "Logging -> $output_file"

# First sample seeds the rate calculation; t0_* is the baseline the totals are
# measured from and last_* tracks the most recent busy poll.
set prev [ddr_sample]
set prev_b [ddr_bytes $prev]
set prev_ms [clock milliseconds]
set seen 0
set idle 0
set t0_s $prev
set t0_ms $prev_ms
set last_s $prev
set last_ms $prev_ms

puts "Waiting for DDR traffic (> ${DDR_BW_MIN_ACTIVE_GBPS} GB/s)"

if {[catch {
    while {1} {
        set t0 [clock milliseconds]
        set cur [ddr_sample]
        set cur_ms [clock milliseconds]
        set cur_b [ddr_bytes $cur]
        # Rate over the measured gap between samples, not the nominal DDR_BW_POLL_MS.
        set dt [expr {$cur_ms - $prev_ms}]
        set rate 0.0
        if {$dt > 0} {
            set rate [expr {double($cur_b - $prev_b) / ($dt / 1000.0) / 1e9}]
        }
        set busy [expr {$rate > $DDR_BW_MIN_ACTIVE_GBPS}]

        if {!$seen} {
            if {$busy} {
                # Baseline is the previous, still-idle sample, so the ramp into
                # this poll falls inside the measured span.
                set seen 1
                set idle 0
                set t0_s $prev
                set t0_ms $prev_ms
                set last_s $cur
                set last_ms $cur_ms
                set csv_prev $prev
                set csv_ms $prev_ms
                set csv_held {}
                puts ""
                puts "Traffic detected ([format %.3f $rate] GB/s)."
            } else {
                puts -nonewline [format "\rWaiting for DDR traffic (%.3f GB/s)..." $rate]
                flush stdout
            }
        } elseif {$busy} {
            set idle 0
            set last_s $cur
            set last_ms $cur_ms
        } else {
            # Quiet polls leave last_s/last_ms alone, so they never enter the
            # reported totals or duration.
            incr idle
            if {$idle == 1} {
                puts "Waiting for idle poll..."
            }
            if {$idle >= $DDR_BW_IDLE_POLLS} { break }
        }

        if {$seen && [expr {$cur_ms - $csv_ms}] >= $DDR_BW_CSV_INTERVAL_MS} {
            set srd 0
            set swr 0
            set cum 0
            set row ""
            foreach e $cur p $csv_prev b $t0_s {
                set bpc [lindex $e 5]
                set rd [expr {([lindex $e 1] - [lindex $p 1]) * $bpc}]
                set wr [expr {([lindex $e 2] - [lindex $p 2]) * $bpc}]
                append row ",[format %.4f [expr {double($rd) / 1e6}]],[format %.4f [expr {double($wr) / 1e6}]]"
                set srd [expr {$srd + $rd}]
                set swr [expr {$swr + $wr}]
                set cum [expr {$cum + ([lindex $e 1] - [lindex $b 1] + [lindex $e 2] - [lindex $b 2]) * $bpc}]
            }
            set slot [expr {$cur_ms - $csv_ms}]
            set bw 0.0
            if {$slot > 0} {
                set bw [expr {double($srd + $swr) / ($slot / 1000.0) / 1e9}]
            }
            set line "[expr {$cur_ms - $t0_ms}]$row,[format %.4f [expr {double($srd) / 1e6}]],[format %.4f [expr {double($swr) / 1e6}]],[format %.4f $bw],[format %.4f [expr {double($cum) / 1e9}]]"
            # Hold quiet slots back and write them only if traffic returns, so the
            # idle tail at the end of a capture never reaches the file.
            if {$bw > $DDR_BW_MIN_ACTIVE_GBPS} {
                foreach h $csv_held { puts $csv $h }
                set csv_held {}
                puts $csv $line
                flush $csv
            } else {
                lappend csv_held $line
            }
            set csv_prev $cur
            set csv_ms $cur_ms
        }

        set prev $cur
        set prev_b $cur_b
        set prev_ms $cur_ms
        # Sleep only what is left of DDR_BW_POLL_MS, and skip it when the reads already
        # took longer, making DDR_BW_POLL_MS a target period rather than added delay.
        set remain [expr {$DDR_BW_POLL_MS - ([clock milliseconds] - $t0)}]
        if {$remain > 0} { after $remain }
    }
} err]} {
    puts "ERROR: $err"
}

# Park the monitors and close the log, whether the loop ended normally or errored.
foreach ch $channels {
    mwr -force [expr {[lindex $ch 1] + $DC0_CTRL + [lindex $ch 2]}] $PERF_IDLE
}
close $csv
puts "CSV saved: $output_file"

if {!$seen} {
    puts "No DDR traffic was observed."
} else {
    # Per-channel and overall totals are the last busy sample minus the baseline.
    # The average divides by that span less one DDR_BW_POLL_MS, since the baseline sits
    # one poll before traffic was first seen.
    set elapsed [expr {$last_ms - $t0_ms}]
    set tot_rd 0
    set tot_wr 0
    set tot_rdb 0
    set tot_wrb 0
    puts [format "%-12s %16s %16s %16s %12s" "CHANNEL" "READ_CAS" "WRITE_CAS" "TOTAL_CAS" "GB"]
    foreach e $last_s b $t0_s {
        set d_rd [expr {[lindex $e 1] - [lindex $b 1]}]
        set d_wr [expr {[lindex $e 2] - [lindex $b 2]}]
        set bpc [lindex $e 5]
        if {$d_rd < 0 || $d_wr < 0} { puts "WARNING: [lindex $e 0] counter decreased" }
        if {[lindex $e 3] || [lindex $e 4]} { puts "WARNING: [lindex $e 0] overflow (saturated)" }
        set db [expr {($d_rd + $d_wr) * $bpc}]
        set tot_rd [expr {$tot_rd + $d_rd}]
        set tot_wr [expr {$tot_wr + $d_wr}]
        set tot_rdb [expr {$tot_rdb + $d_rd * $bpc}]
        set tot_wrb [expr {$tot_wrb + $d_wr * $bpc}]
        puts [format "%-12s %16s %16s %16s %12.3f" [lindex $e 0] $d_rd $d_wr [expr {$d_rd + $d_wr}] [expr {double($db) / 1e9}]]
    }
    set tot [expr {$tot_rdb + $tot_wrb}]
    set bw_ms [expr {$elapsed - $DDR_BW_POLL_MS}]
    if {$bw_ms <= 0} { set bw_ms $elapsed }
    set bw_s [expr {double($bw_ms) / 1000.0}]
    puts "  Read CAS: $tot_rd Write CAS: $tot_wr Total bytes: [format %.3f [expr {double($tot) / 1e9}]] GB  (RD - [format %.3f [expr {double($tot_rdb) / 1e9}]] /WR - [format %.3f [expr {double($tot_wrb) / 1e9}]])"
    puts "  BW duration [format %.2f $bw_s] s (span minus ${DDR_BW_POLL_MS} ms)  avg [format %.3f [expr {double($tot) / $bw_s / 1e9}]] GB/s"
}
