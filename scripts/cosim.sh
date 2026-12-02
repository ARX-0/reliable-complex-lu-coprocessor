#!/bin/bash
# RTL cosim for W (default 4). Waits for hls_work/W<W>/.hls_done.
set -e
W="${1:-4}"; S="$(cd "$(dirname "$0")" && pwd)"; HW="$(cd "$S/.." && pwd)"
while [ ! -f "$HW/hls_work/W$W/.hls_done" ]; do sleep 30; done
D="$HW/hls_work/W${W}_cosim"; R="$HW/reports/W$W/cosim"
source ${VITIS_ROOT:-$HOME/tools/Vitis_2025/2025.2}/Vitis/settings64.sh
if [ ! -f "$D/.cosim_done" ]; then
  rm -rf "$D"; mkdir -p "$D" "$R"; cp -r "$HW/hls_work/W$W/src" "$D/src"
  sed -i 's|^ *#include "lup_accel_tb_rigorous.inc"|//#include "lup_accel_tb_rigorous.inc"|; s|^ *//#include "lup_accel_tb_cosim.inc"|#include "lup_accel_tb_cosim.inc"|' "$D/src/lup_accel_tb.cpp"
  grep -n '#include "lup_accel_tb' "$D/src/lup_accel_tb.cpp"
  cp "$HW/hls_work/W$W/hls_config.cfg" "$D/hls_config.cfg"
  printf 'cosim.rtl=verilog\ncosim.trace_level=none\n' >> "$D/hls_config.cfg"
  cd "$D"
  v++ -c --mode hls --config hls_config.cfg --work_dir comp
  vitis-run --mode hls --cosim --config hls_config.cfg --work_dir comp
  find comp -name '*cosim.rpt' -exec cp {} "$R/" \;
  ls "$R" | grep -q rpt || { echo "no cosim report"; exit 1; }
  touch .cosim_done
fi
python3 -I "$S/cosim_collect.py" "$W"
