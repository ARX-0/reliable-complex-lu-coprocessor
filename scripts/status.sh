#!/usr/bin/env bash
# Live status of the unattended hardware sweep: progress bar from the flow's own
# completion markers, job states, memory, newest Vivado/HLS log.
# Usage: hw/scripts/status.sh   (Ctrl-C to quit; read-only, safe to run any time)
HW="$(cd "$(dirname "$0")/.." && pwd)"
WS="16 4 1 2 8"
STAGES="HLS BD SYNTH IMPL REPORT"
mark() {  # mark <W> <stage> -> 0 if done
  local W=$1 V="$HW/vivado/W$1"
  case $2 in
    HLS)    [ -f "$HW/hls_work/W$W/.hls_done" ] ;;
    BD)     [ -f "$V/.bd_done" ] ;;
    SYNTH)  [ -f "$V/lup_W$W.runs/synth_1/__synthesis_is_complete__" ] ;;
    IMPL)   [ -f "$V/.impl_done" ] ;;
    REPORT) [ -f "$HW/reports/W$W/summary.json" ] ;;
  esac
}
bar() {  # bar <done> <total> <width>
  local d=$1 t=$2 w=$3 f=$(( $1 * $3 / $2 ))
  printf '[%s%s] %3d%%  (%d/%d steps)' "$(printf '%*s' $f '' | tr ' ' '#')" "$(printf '%*s' $((w-f)) '' | tr ' ' '-')" $(( d * 100 / t )) $d $t
}
while true; do
  clear
  echo "=== lup_accel hardware sweep  $(date '+%F %T') ==="
  done_n=0; total=0; rows=""; active=0
  for W in $WS; do
    row=$(printf '  W=%-3s' "$W"); current=""
    for S in $STAGES; do
      total=$((total+1))
      if mark $W $S; then done_n=$((done_n+1)); row+=$(printf ' [x]%-7s' "$S")
      elif [ $active = 0 ]; then active=1; current=$S; row+=$(printf ' [>]%-7s' "$S")
      else row+=$(printf ' [ ]%-7s' "$S"); fi
    done
    rows+="$row"$'\n'
  done
  total=$((total+1)); cos="[ ] COSIM W=4"
  if ls "$HW"/reports/W4/cosim/*.rpt >/dev/null 2>&1; then done_n=$((done_n+1)); cos="[x] COSIM W=4"; fi
  echo; echo "  overall $(bar $done_n $total 40)"
  echo; printf '%s' "$rows"; echo "  $cos"
  echo; echo "--- jobs (hw/runs/*.status)"
  for f in "$HW"/runs/*.status; do [ -f "$f" ] && printf '  %-14s %s\n' "$(basename "$f" .status)" "$(cat "$f")"; done
  echo; echo "--- memory"; free -h | sed -n '1,3p' | sed 's/^/  /'
  echo; echo "--- vivado/HLS processes"
  ps -eo pid,etime,rss,args --sort=-rss | grep -E '[v]ivado|[v]itis|[v]\+\+|[x]sim' | head -3 | awk '{printf "  pid %s  up %s  %.1f GB  %s %s\n",$1,$2,$3/1048576,$4,$5}'
  [ -d "$HW/reports/crash" ] && { echo; echo "--- CRASHES"; ls "$HW/reports/crash" | sed 's/^/  /'; }
  LOG=$(find "$HW/vivado" "$HW/hls_work" -name 'runme.log' -o -name 'vivado.log' -o -name '*.steps.log' -o -name 'vitis_hls.log' 2>/dev/null | xargs -r ls -t 2>/dev/null | head -1)
  echo; echo "--- newest log: ${LOG#$HW/}"
  [ -n "$LOG" ] && tail -n 16 "$LOG" | cut -c1-150 | sed 's/^/  /'
  sleep 10
done
