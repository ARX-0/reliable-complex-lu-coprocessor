#!/usr/bin/env bash
# =========================================================================
# run_terminal.sh — bring up the PYNQ-Z2 and open a PuTTY window on the DCC
#                   console. Leaves the CPU HALTED.
#
#   ./scripts/run_terminal.sh              # rebuild, flash, open PuTTY
#   ./scripts/run_terminal.sh --headless   # use plink into a log instead
#   ./scripts/run_terminal.sh --no-build   # skip the rebuild
#
# Then:  ./scripts/run_app.sh              # releases the CPU
#
# Why two scripts: this platform has NO PS UART. bspconfig.h sets
# XPAR_STDIN_IS_CORESIGHTPS_DCC, so xil_printf goes out over the Arm Debug
# Communications Channel via JTAG. A DCC write BLOCKS when nobody is draining
# the channel, so the console must be attached before the core is released.
# =========================================================================
set -uo pipefail

# shellcheck source=_common.sh
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/_common.sh"

HEADLESS=0
DO_BUILD=1
for arg in "$@"; do
    case "$arg" in
        --headless) HEADLESS=1 ;;
        --no-build) DO_BUILD=0 ;;
        -h|--help)  sed -n '2,16p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) die "unknown option: $arg (see --help)" ;;
    esac
done
[ -n "${DISPLAY:-}" ] || HEADLESS=1

info "project: $PROJ"
preflight
# stop_session.sh removes this dir, and the build log lands here before
# session_start() would otherwise create it.
mkdir -p "$SESSION_DIR"

# ---- 1. rebuild the ELF ------------------------------------------------
if [ "$DO_BUILD" -eq 1 ]; then
    info "rebuilding app_component.elf"
    export ESW_REPO="$VITIS_ROOT/data/embeddedsw"
    export PATH="$GNU_BIN:$PATH"
    cp "$REPO"/sw/baremetal/main.cpp "$REPO"/sw/baremetal/main_fns.cpp "$REPO"/sw/baremetal/main.hpp "$PROJ/app_component/" \
        || die "workspace $PROJ/app_component missing (set VITIS_WS)"
    build_dir="$PROJ/app_component/build_cmake"
    cmake -S "$PROJ/app_component/src" -B "$build_dir" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$VITIS_ROOT/data/embeddedsw/cmake/toolchainfiles/cortexa9_toolchain.cmake" \
        -DCMAKE_MODULE_PATH="$BSP" \
        -DCMAKE_INCLUDE_PATH="$BSP/include" \
        -DCMAKE_LIBRARY_PATH="$BSP/lib" >/dev/null 2>&1 \
        || die "cmake configure failed"
    cmake --build "$build_dir" >"$SESSION_DIR/build.log" 2>&1 \
        || { sed 's/^/    /' "$SESSION_DIR/build.log" >&2; die "build failed"; }
    mkdir -p "$(dirname "$ELF")"
    cp "$build_dir/app_component.elf" "$ELF" || die "built ELF not found"
    ok "built $(basename "$ELF")"
fi
[ -f "$ELF" ] || die "ELF missing: $ELF (drop --no-build, or build it first)"

# ---- 2. hw_server + DAP health ----------------------------------------
# Tear down any previous session first: only one client may hold the DCC
# socket, and a stale xsdb would still be holding the target.
session_stop 2>/dev/null || true
restart_hw_server
check_dap            # exits 2 with power-cycle instructions if wedged

# ---- 3. persistent xsdb session ---------------------------------------
info "starting persistent xsdb session"
session_start

fail() { warn "bring-up failed at: $1"; warn "see $XSDB_LOG"; session_stop; exit 1; }

xsdb_step connect 30 "connect -url tcp:127.0.0.1:$HW_PORT"          || fail connect
xsdb_step sel_apu 20 'targets -set -nocase -filter {name =~ "APU*"}' || fail sel_apu

info "resetting system"
xsdb_step rst 60 'rst -system'                                       || fail rst
xsdb_step settle 20 'after 4000'                                     || fail settle

# HALT IS MANDATORY. rst -system does NOT stop the cores; they keep running.
# ps7_init against a running PS reprograms the PLLs under live code and wedges
# the DAP beyond software recovery.
xsdb_step sel_cpu 20 'targets -set -nocase -filter {name =~ "*ARM*Cortex-A9*#0*"}' || fail sel_cpu
xsdb_step halt    30 "$TCL_SAFE_STOP"                                          || fail halt
info "core halted"

info "ps7_init (PLLs / DDR / MIO)"
xsdb_step source_ps7 30 "source {$PS7}"                              || fail source_ps7
xsdb_step ps7_init   90 'ps7_init'                                   || fail ps7_init

info "programming bitstream (this takes a moment)"
xsdb_step sel_pl 20 'targets -set -nocase -filter {name =~ "*xc7z020*"}' || fail sel_pl
xsdb_step fpga  180 "fpga -file {$BIT}"                              || fail fpga

# ps7_post_config enables the PS->PL level shifters, so it is meaningless
# until the PL is actually configured. It must come AFTER the bitstream.
xsdb_step sel_cpu2 20 'targets -set -nocase -filter {name =~ "*ARM*Cortex-A9*#0*"}' || fail sel_cpu2
xsdb_step post_config 60 'ps7_post_config'                           || fail post_config

info "downloading $(basename "$ELF")"
xsdb_step halt2 30 "$TCL_SAFE_STOP"                                            || fail halt2
xsdb_step dow  180 "dow {$ELF}"                                      || fail dow

# ---- 4. open the DCC console ------------------------------------------
info "opening DCC terminal socket"
xsdb_raw 'if {[catch {set __p [jtagterminal -start -socket]} e]} { puts "STEP_ERR jt: $e" } else { puts "DCC_PORT=$__p"; puts "STEP_OK jt" }'
xsdb_wait jt 40 || fail jtagterminal

PORT=$(grep -oP 'DCC_PORT=\K[0-9]+' "$XSDB_LOG" | tail -1)
[ -n "$PORT" ] || fail "could not read DCC port from $XSDB_LOG"
echo "$PORT" >"$PORT_FILE"
wait_for_port "$PORT" 15 || fail "DCC port $PORT never started listening"
ok "DCC console on 127.0.0.1:$PORT"

# ---- 5. attach the console --------------------------------------------
if [ "$HEADLESS" -eq 1 ]; then
    info "attaching plink (headless) -> $DCC_LOG"
    # stdbuf -o0 is required: plink block-buffers when stdout is a pipe/file,
    # so a few hundred bytes of output would sit in the buffer and be lost.
    setsid stdbuf -o0 -e0 plink -raw -P "$PORT" 127.0.0.1 >"$DCC_LOG" 2>/dev/null </dev/null &
    echo $! >"$CONSOLE_PID_FILE"
else
    info "launching PuTTY on 127.0.0.1:$PORT"
    setsid putty -raw 127.0.0.1 -P "$PORT" >/dev/null 2>&1 </dev/null &
    echo $! >"$CONSOLE_PID_FILE"
fi
sleep 2

echo
ok "Board is flashed and the ELF is loaded. THE CORE IS HALTED."
cat <<EOF

  DCC console : 127.0.0.1:$PORT
  Console     : $([ "$HEADLESS" -eq 1 ] && echo "plink -> $DCC_LOG" || echo "PuTTY window (blank until the app runs - that is normal)")
  xsdb log    : $XSDB_LOG

  Next:   ./scripts/run_app.sh          # releases the core, app prints to the console
  Done:   ./scripts/stop_session.sh     # tear everything down

EOF
