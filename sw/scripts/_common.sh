# shellcheck shell=bash
# =========================================================================
# _common.sh — shared helpers for the lup_accel hardware flow.
# Sourced by run_terminal.sh / run_app.sh / stop_session.sh. Not executable.
#
# Encodes the bring-up rules that are easy to get wrong on this board:
#   * hw_server must be restarted AFTER the board enumerates, else it caches
#     an incomplete JTAG scan in which arm_dap is simply absent.
#   * hw_server must be killed by exact PID. `pkill -f 'hw_server -S'` also
#     matches the calling shell's own command line and kills the shell.
#   * The core must be halted before ps7_init (see run_terminal.sh).
# =========================================================================

VITIS_ROOT="${VITIS_ROOT:-$HOME/tools/Vitis_2025/2025.2}"
XSDB="$VITIS_ROOT/Vitis/bin/xsdb"
HW_SERVER="$VITIS_ROOT/Vitis/bin/hw_server"
GNU_BIN="$VITIS_ROOT/gnu/aarch32/lin/gcc-arm-none-eabi/bin"

# Repo root = parent of the directory holding this file.
# REPO = repository root; PROJ = the Vitis workspace holding platform/ and
# app_component/ (create it in Vitis 2025.2 from the exported XSA; see
# sw/baremetal/README.md).  Override with VITIS_WS.
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
PROJ="${VITIS_WS:-$REPO/build/vitis_ws}"

BSP="$PROJ/platform/ps7_cortexa9_0/standalone_ps7_cortexa9_0/bsp"
ELF="$PROJ/app_component/build/app_component.elf"
BIT="$PROJ/app_component/_ide/bitstream/design_1_wrapper.bit"
PS7="$PROJ/app_component/_ide/psinit/ps7_init.tcl"

HW_PORT=3121
SESSION_DIR="${XDG_RUNTIME_DIR:-/tmp}/lup_accel_session"
FIFO="$SESSION_DIR/fifo"
XSDB_LOG="$SESSION_DIR/xsdb.log"
DCC_LOG="$SESSION_DIR/dcc.log"
PORT_FILE="$SESSION_DIR/port"
XSDB_PID_FILE="$SESSION_DIR/xsdb.pid"
HOLDER_PID_FILE="$SESSION_DIR/holder.pid"
CONSOLE_PID_FILE="$SESSION_DIR/console.pid"

BOARD_USB_ID='0403:6010'   # FT2232H on the PYNQ-Z2

# ---- output ------------------------------------------------------------
if [ -t 1 ]; then
    C_RED=$'\033[31m'; C_GRN=$'\033[32m'; C_YEL=$'\033[33m'; C_OFF=$'\033[0m'
else
    C_RED=''; C_GRN=''; C_YEL=''; C_OFF=''
fi
info()  { printf '%s\n' "==> $*"; }
ok()    { printf '%s\n' "${C_GRN}==> $*${C_OFF}"; }
warn()  { printf '%s\n' "${C_YEL}==> $*${C_OFF}" >&2; }
die()   { printf '%s\n' "${C_RED}ERROR: $*${C_OFF}" >&2; exit 1; }

# Exit 2 is reserved for "the board needs a physical power cycle".
die_powercycle() {
    printf '%s\n' "${C_RED}" >&2
    cat >&2 <<'EOF'
ERROR: the PS debug port is wedged (APB AP transaction error).

  No software reset recovers this. rst -por / -srst / -dap all report OK and
  change nothing. The debug power domain is not acknowledging power-up.

  FIX: physically power-cycle the PYNQ-Z2 (SW1 off/on, or unplug the USB
       power lead), then re-run this script.

  Check jumper JP4 is set to JTAG.
EOF
    printf '%s' "${C_OFF}" >&2
    exit 2
}

# ---- preflight ---------------------------------------------------------
preflight() {
    command -v "$XSDB"  >/dev/null 2>&1 || die "xsdb not found at $XSDB"
    [ -x "$HW_SERVER" ] || die "hw_server not found at $HW_SERVER"
    lsusb 2>/dev/null | grep -q "$BOARD_USB_ID" \
        || die "board not detected on USB ($BOARD_USB_ID). Is it powered and plugged in?"
    [ -f "$BIT" ] || die "bitstream missing: $BIT"
    [ -f "$PS7" ] || die "ps7_init.tcl missing: $PS7"
}

port_is_listening() { ss -ltn 2>/dev/null | grep -q ":$1[[:space:]]"; }

wait_for_port() {   # wait_for_port <port> <seconds>
    local p=$1 n=${2:-15} i
    for ((i = 0; i < n * 2; i++)); do
        port_is_listening "$p" && return 0
        sleep 0.5
    done
    return 1
}

# ---- hw_server ---------------------------------------------------------
kill_hw_server() {
    # Exact-name match ONLY. `pkill -f 'hw_server -S'` matches this very
    # script's command line and would kill the shell running it.
    local pids
    pids=$(pgrep -x hw_server || true)
    [ -n "$pids" ] || return 0
    info "stopping existing hw_server (pid: $(echo "$pids" | tr '\n' ' '))"
    for p in $pids; do kill "$p" 2>/dev/null || true; done
    for _ in $(seq 20); do
        pgrep -x hw_server >/dev/null || break
        sleep 0.5
    done
    pgrep -x hw_server >/dev/null && for p in $(pgrep -x hw_server); do kill -9 "$p" 2>/dev/null || true; done
    sleep 1
    return 0
}

restart_hw_server() {
    # A hw_server started BEFORE the board enumerated caches an incomplete
    # JTAG scan: arm_dap is missing and the board looks dead. Always restart.
    kill_hw_server
    if port_is_listening "$HW_PORT"; then
        die "port $HW_PORT still in use by something that is not hw_server; free it and retry"
    fi
    mkdir -p "$SESSION_DIR"
    info "starting hw_server on 127.0.0.1:$HW_PORT"
    setsid nohup "$HW_SERVER" -S -d -s "tcp:127.0.0.1:$HW_PORT" \
        >"$SESSION_DIR/hw_server.log" 2>&1 </dev/null &
    wait_for_port "$HW_PORT" 20 || die "hw_server failed to listen; see $SESSION_DIR/hw_server.log"
    ok "hw_server up"
}

# ---- DAP health (one-shot xsdb, before the persistent session) ----------
check_dap() {
    local tcl out
    tcl=$(mktemp); printf 'connect -url tcp:127.0.0.1:%s\nputs "TGT_BEGIN"\nputs [targets]\nputs "TGT_END"\n' "$HW_PORT" >"$tcl"
    out=$(timeout 120 "$XSDB" "$tcl" 2>&1); rm -f "$tcl"

    if grep -q 'transaction error' <<<"$out"; then
        warn "targets: $(grep -m1 'transaction error' <<<"$out" | sed 's/^ *//')"
        die_powercycle
    fi
    if ! grep -q 'Cortex-A9' <<<"$out"; then
        warn "xsdb saw no Cortex-A9 targets. Raw output:"
        sed 's/^/    /' <<<"$out" >&2
        die_powercycle
    fi
    ok "DAP healthy (Cortex-A9 targets visible)"
}

# ---- persistent xsdb session driven through a FIFO ----------------------
#
# jtagterminal's socket is served by the xsdb PROCESS, and xsdb's event loop
# is what drains the DCC channel. If xsdb exits, the port dies and the target
# blocks on its next DCC write. So the session must outlive this script:
# a holder process keeps the FIFO open for write so xsdb never sees EOF.

session_alive() {
    [ -f "$XSDB_PID_FILE" ] || return 1
    kill -0 "$(cat "$XSDB_PID_FILE")" 2>/dev/null
}

session_start() {
    rm -rf "$SESSION_DIR"; mkdir -p "$SESSION_DIR"
    mkfifo "$FIFO"
    : >"$XSDB_LOG"

    # Holder opens the FIFO for write and never closes it.
    setsid sh -c 'exec sleep infinity' >"$FIFO" 2>/dev/null &
    echo $! >"$HOLDER_PID_FILE"

    setsid "$XSDB" -interactive <"$FIFO" >"$XSDB_LOG" 2>&1 &
    echo $! >"$XSDB_PID_FILE"

    sleep 2
    session_alive || die "xsdb session failed to start; see $XSDB_LOG"
}

session_stop() {
    for f in "$CONSOLE_PID_FILE" "$XSDB_PID_FILE" "$HOLDER_PID_FILE"; do
        [ -f "$f" ] || continue
        local p; p=$(cat "$f")
        kill "$p" 2>/dev/null || true
    done
    sleep 1
    for f in "$CONSOLE_PID_FILE" "$XSDB_PID_FILE" "$HOLDER_PID_FILE"; do
        [ -f "$f" ] || continue
        local p; p=$(cat "$f")
        kill -9 "$p" 2>/dev/null || true
    done
    rm -f "$FIFO"
}

xsdb_raw() { printf '%s\n' "$*" >"$FIFO"; }

xsdb_wait() {   # xsdb_wait <marker> <timeout-seconds>
    local name=$1 secs=${2:-30} i
    for ((i = 0; i < secs * 2; i++)); do
        if grep -q "STEP_OK $name\$" "$XSDB_LOG" 2>/dev/null; then return 0; fi
        if grep -q "STEP_ERR $name:" "$XSDB_LOG" 2>/dev/null; then
            warn "step '$name' failed:"
            grep -m1 "STEP_ERR $name:" "$XSDB_LOG" | sed 's/^/    /' >&2
            return 1
        fi
        session_alive || { warn "xsdb session died during '$name'"; return 1; }
        sleep 0.5
    done
    warn "step '$name' timed out after ${secs}s"
    return 1
}

# Halting an already-halted core raises "Already stopped". That is not an
# error for our purposes -- we only care that the core ends up halted.
TCL_SAFE_STOP='if {[catch {stop} e]} { if {![string match -nocase "*already stopped*" $e]} { error $e } }'

# xsdb_step <name> <timeout> <tcl...>
# Wraps the command in catch{} so a failure prints its real message. A bare
# `dow` failure buries the actual error at the TOP of a long Tcl stack trace.
xsdb_step() {
    local name=$1 secs=$2; shift 2
    local cmd="$*"
    xsdb_raw "if {[catch {$cmd} e]} { puts \"STEP_ERR $name: \$e\" } else { puts \"STEP_OK $name\" }"
    xsdb_wait "$name" "$secs"
}
