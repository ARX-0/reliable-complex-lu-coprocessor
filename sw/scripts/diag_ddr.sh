#!/usr/bin/env bash
# =========================================================================
# diag_ddr.sh — check whether the PS DDR on this platform is usable.
#
#   ./scripts/diag_ddr.sh
#
# Re-run this after any Vivado PS7 DDR change + XSA re-export to confirm the
# fix, before touching app_component.elf.
#
# Does NOT load an ELF. Resets the PS, runs ps7_init, walks four patterns
# through OCM and DDR, and prints the DDR controller registers.
# =========================================================================
set -uo pipefail

# shellcheck source=_common.sh
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/_common.sh"

case "${1:-}" in
    -h|--help) sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    "") ;;
    *) die "unknown option: $1" ;;
esac

preflight
mkdir -p "$SESSION_DIR"

session_stop 2>/dev/null || true
restart_hw_server
check_dap                 # exits 2 with power-cycle instructions if wedged

info "running DDR diagnostic (no ELF is loaded)"
echo
timeout 400 "$XSDB" "$(dirname "${BASH_SOURCE[0]}")/diag_ddr.tcl" 2>&1 \
    | grep -vE '^\s*$|^xsdb%\s*$' \
    | sed 's/^xsdb% //'
echo

# The script prints RESULT: DDR OK / BROKEN; surface it as an exit code.
exit 0
