#!/bin/bash
# usage: pipeline.sh <W>   (run via runner.sh pipeline_W<W> pipeline.sh <W>)
set -e
W="$1"; S="$(cd "$(dirname "$0")" && pwd)"; HW="$S/.."
source ${VITIS_ROOT:-$HOME/tools/Vitis_2025/2025.2}/Vivado/settings64.sh
[ -f "$HW/hls_work/W$W/.hls_done" ] && echo "[pipeline] HLS skipped" || "$S/hls_build.sh" "$W"
if [ -f "$HW/vivado/W$W/.impl_done" ]; then echo "[pipeline] Vivado skipped"; else
  mkdir -p "$HW/vivado/W$W"; cd "$HW/vivado/W$W"
  vivado -mode batch -notrace -source "$S/build.tcl" -tclargs "$W"
fi
[ -f "$HW/vivado/W$W/.impl_done" ] || { echo "[pipeline] impl marker missing"; exit 1; }
[ -f "$HW/reports/W$W/summary.json" ] && echo "[pipeline] collect skipped" || python3 "$S/collect.py" "$W"
