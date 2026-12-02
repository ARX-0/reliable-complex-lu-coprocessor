# =========================================================================
# diag_ddr.tcl — is the PS DDR actually usable?
#
# Run via scripts/diag_ddr.sh. Safe: it only resets, runs ps7_init, and
# writes test patterns. It does not load an ELF.
#
# Background: app_component.elf links .text at 0x00100000, which is DDR.
# `dow` failed with "Memory write error at 0x100000", and the DDR controller
# reports "normal operating mode" while retaining nothing. This script shows
# the controller registers and then walks four patterns through OCM and DDR.
#
# EXPECTED on a healthy board: every row => WORKS.
# =========================================================================

if {[info exists ::env(VITIS_WS)]} { set P $::env(VITIS_WS) } else { set P [file normalize [file join [file dirname [info script]] .. .. build vitis_ws]] }
set PS7 $P/app_component/_ide/psinit/ps7_init.tcl

proc safe_stop {} { if {[catch {stop} e]} { if {![string match -nocase "*already stopped*" $e]} { puts "  stop: $e" } } }

proc rd {name addr} {
    if {[catch {set v [lindex [mrd -value $addr 1] 0]} e]} {
        puts [format "  %-22s %-12s => ERR" $name $addr]
    } else {
        puts [format "  %-22s %-12s = 0x%08X" $name $addr $v]
    }
}

proc dump {tag} {
    puts "--- $tag ---"
    rd "DDRC ctrl"         0xF8006000   ;# bit0 = soft_rstb; expect 0x81 after init
    rd "DDRC mode_sts"     0xF8006054   ;# bits[2:0]: 001 = normal operating mode
    rd "DDRIOB DCI status" 0xF8000B74   ;# bit13 (0x2000) = DCI done
    rd "DDR_CLK_CTRL"      0xF8000124
}

proc wr_rd {addr pat} {
    if {[catch { mwr $addr $pat; set v [lindex [mrd -value $addr 1] 0] } e]} { return "ERR" }
    return [format "0x%08X" $v]
}

# Walk four patterns. A stuck-at or aliasing memory passes one and fails others.
proc memtest {name addr} {
    set r1 [wr_rd $addr 0xDEADBEEF]
    set r2 [wr_rd $addr 0xA5A5A5A5]
    set r3 [wr_rd $addr 0x00000000]
    set r4 [wr_rd $addr 0xFFFFFFFF]
    set good [expr {$r1 eq "0xDEADBEEF" && $r2 eq "0xA5A5A5A5" &&
                    $r3 eq "0x00000000" && $r4 eq "0xFFFFFFFF"}]
    puts [format "  %-22s %-12s  %s %s %s %s  => %s" \
          $name $addr $r1 $r2 $r3 $r4 [expr {$good ? "WORKS" : "BROKEN"}]]
    return $good
}

connect -url tcp:127.0.0.1:3121
puts "TARGETS:"
puts [targets]

targets -set -nocase -filter {name =~ "APU*"}
puts "== rst -system =="
rst -system
after 4000

# The halt is mandatory: rst -system does NOT stop the cores, and ps7_init
# against a running PS reprograms the PLLs under live code and wedges the DAP.
targets -set -nocase -filter {name =~ "*ARM*Cortex-A9*#0*"}
safe_stop
puts "state: [state]"

dump "BEFORE ps7_init"

puts "== ps7_init =="
source $PS7
if {[catch {ps7_init} e]} { puts "  ps7_init raised: $e" } else { puts "  ps7_init returned ok" }
dump "AFTER ps7_init"

puts ""
puts "== memory test (write 4 patterns, read each back) =="
puts "                                     DEADBEEF   A5A5A5A5   00000000   FFFFFFFF"
set ocm 1
set ddr 1
if {![memtest "OCM  low"   0x00020000]} { set ocm 0 }
if {![memtest "OCM  low"   0x0002FFF0]} { set ocm 0 }
if {![memtest "OCM  high"  0xFFFF0000]} { set ocm 0 }
if {![memtest "DDR  @1MB"  0x00100000]} { set ddr 0 }
if {![memtest "DDR  @8MB"  0x00800000]} { set ddr 0 }
if {![memtest "DDR  @128MB" 0x08000000]} { set ddr 0 }
if {![memtest "DDR  @511MB" 0x1FF00000]} { set ddr 0 }

puts ""
if {$ddr} {
    puts "RESULT: DDR OK  -- app_component.elf can be loaded at 0x00100000."
} else {
    puts "RESULT: DDR BROKEN."
    puts "  The controller may report mode_sts = normal and DCI done and still"
    puts "  retain nothing: training 'passes' against timings that do not match"
    puts "  the parts on the board."
    puts "  Check the XSA's PS7 DDR configuration:"
    puts "    unzip -p design_1_wrapper.xsa design_1.hwh |"
    puts "      grep -oE 'NAME=\"PCW_UIPARAM_DDR_(PARTNO|DEVICE_CAPACITY)\" VALUE=\"\[^\"\]*\"'"
    if {$ocm} { puts "  (OCM is healthy, so the DAP and PS core are fine.)" }
}
puts "DIAG_DDR_DONE"
