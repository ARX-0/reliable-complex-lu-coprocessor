#!/usr/bin/env bash
# =========================================================================
# stop_session.sh — tear down the hardware session.
#
#   ./scripts/stop_session.sh              # close console + xsdb
#   ./scripts/stop_session.sh --hw-server  # also stop hw_server
#
# The target keeps running whatever was last loaded; this only detaches the
# host side.
# =========================================================================
set -uo pipefail

# shellcheck source=_common.sh
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/_common.sh"

KILL_HW=0
for arg in "$@"; do
    case "$arg" in
        --hw-server) KILL_HW=1 ;;
        -h|--help)   sed -n '2,10p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) die "unknown option: $arg (see --help)" ;;
    esac
done

if session_alive; then
    info "stopping xsdb session (pid $(cat "$XSDB_PID_FILE"))"
else
    info "no live xsdb session"
fi

# Close the DCC socket cleanly if the session still answers.
if session_alive && [ -p "$FIFO" ]; then
    xsdb_raw 'catch {jtagterminal -stop}'
    sleep 1
fi

session_stop
ok "console + xsdb stopped"

if [ "$KILL_HW" -eq 1 ]; then
    kill_hw_server
    if port_is_listening "$HW_PORT"; then
        warn "port $HW_PORT still listening"
    else
        ok "hw_server stopped, port $HW_PORT free"
    fi
else
    pgrep -x hw_server >/dev/null \
        && info "hw_server left running (pass --hw-server to stop it)"
fi

rm -rf "$SESSION_DIR"
ok "session directory removed"
