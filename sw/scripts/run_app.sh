#!/usr/bin/env bash
# =========================================================================
# run_app.sh — release the CPU so app_component.elf runs and prints to the
#              DCC console opened by run_terminal.sh.
#
#   ./scripts/run_app.sh            # stop -> dow ELF -> con
#   ./scripts/run_app.sh --wait     # also wait for the dashboard (headless)
#
# Safe to call repeatedly: each call re-downloads the ELF (so it picks up a
# rebuild) and runs it again, reusing the same console window and DCC port.
# Requires a live session from run_terminal.sh.
# =========================================================================
set -uo pipefail

# shellcheck source=_common.sh
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/_common.sh"

WAIT=0
for arg in "$@"; do
    case "$arg" in
        --wait)    WAIT=1 ;;
        -h|--help) sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) die "unknown option: $arg (see --help)" ;;
    esac
done

# ---- 1. require a live session -----------------------------------------
session_alive || die "no live xsdb session. Run ./scripts/run_terminal.sh first."
[ -f "$PORT_FILE" ] || die "no DCC port recorded. Run ./scripts/run_terminal.sh first."
PORT=$(cat "$PORT_FILE")
port_is_listening "$PORT" || die "DCC port $PORT is not listening. Re-run ./scripts/run_terminal.sh."
[ -f "$ELF" ] || die "ELF missing: $ELF"

# ---- 2. is anything draining the DCC channel? ---------------------------
# A DCC write blocks when nobody reads it. Releasing the core with no console
# attached stalls the app on its very first banner line.
if ! ss -tn state established 2>/dev/null | grep -q ":$PORT[[:space:]]"; then
    warn "nothing appears to be attached to the DCC console (port $PORT)."
    warn "The app will STALL on its first printf. Attach one, then re-run:"
    warn "    putty -raw 127.0.0.1 -P $PORT &"
    warn "    # or: stdbuf -o0 plink -raw -P $PORT 127.0.0.1 | tee dcc.log"
    printf '%s' "Continue anyway? [y/N] " >&2
    read -r reply
    case "$reply" in [yY]*) ;; *) exit 1 ;; esac
fi

# ---- 3. reload + release ------------------------------------------------
: >"$XSDB_LOG.run"      # marker offset so xsdb_wait sees only this run
info "halting core"
xsdb_step app_halt 30 "$TCL_SAFE_STOP"          || die "could not halt the core; see $XSDB_LOG"
info "re-downloading $(basename "$ELF")"
xsdb_step app_dow 180 "dow {$ELF}"    || die "download failed; see $XSDB_LOG"
info "releasing core"
xsdb_step app_con 30 'con'            || die "con failed; see $XSDB_LOG"

ok "app is running"

# ---- 4. optionally wait for the dashboard -------------------------------
if [ "$WAIT" -eq 1 ]; then
    if [ ! -f "$DCC_LOG" ]; then
        warn "--wait only works in --headless mode (no $DCC_LOG to read)."
        warn "Watch the PuTTY window instead."
        exit 0
    fi
    info "waiting for the dashboard (up to 90s)"
    for _ in $(seq 90); do
        if grep -qE 'TOTAL:|ABORTED:' "$DCC_LOG" 2>/dev/null; then break; fi
        sleep 1
    done
    echo
    echo "================= DCC OUTPUT ================="
    cat "$DCC_LOG"
    echo "============================================="
    if grep -q 'ALL PASS' "$DCC_LOG" 2>/dev/null; then
        ok "ALL PASS"
    elif grep -qE 'ABORTED:|FAILURE' "$DCC_LOG" 2>/dev/null; then
        die "the suite reported failures (see above)"
    else
        warn "no dashboard seen. If the console is blank the app may have stalled"
        warn "on its first DCC write, or hit a frame timeout."
    fi
else
    echo
    echo "  Watch the console window. Expect the banner, the family sweep,"
    echo "  the benchmark, then:  TOTAL: N pass, 0 fail  ->  ALL PASS"
    echo
    echo "  Re-run:  ./scripts/run_app.sh"
    echo "  Finish:  ./scripts/stop_session.sh"
    echo
fi
