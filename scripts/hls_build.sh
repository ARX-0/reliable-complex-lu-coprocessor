#!/bin/bash
set -e
W="$1"; S="$(cd "$(dirname "$0")" && pwd)"; HW="$(cd "$S/.." && pwd)"
D="$HW/hls_work/W$W"
source ${VITIS_ROOT:-$HOME/tools/Vitis_2025/2025.2}/Vivado/settings64.sh
source ${VITIS_ROOT:-$HOME/tools/Vitis_2025/2025.2}/Vitis/settings64.sh
SRC="${SRC:-$HW/hls/src}"
CF="syn.cflags=-DTILE_W=$W
tb.cflags=-DTILE_W=$W"
rm -rf "$D"; mkdir -p "$D"; cp -r "$SRC" "$D/src"; cp "$HW"/hls/tb/lup_accel_tb* "$D/src/"
cat > "$D/hls_config.cfg" <<CFG
part=xc7z020clg400-1

[hls]
flow_target=vivado
clock=10ns
clock_uncertainty=2.7ns
package.output.format=ip_catalog
package.output.syn=false
syn.top=lup_accel
syn.file=src/lup_accel_main.hpp
syn.file=src/lup_accel_main.cpp
syn.file=src/lup_accel_fns.cpp
tb.file=src/lup_accel_tb.cpp
tb.file=src/lup_accel_tb_rigorous.inc
tb.file=src/lup_accel_tb_cosim.inc
$CF
CFG
cd "$D"
export HLS_THREADS="${THREADS:-4}"
v++ -c --mode hls --config hls_config.cfg --work_dir comp
vitis-run --mode hls --package --config hls_config.cfg --work_dir comp
R="$HW/reports/W$W/hls"; mkdir -p "$R"
find comp -path '*syn/report*' -type f \( -name '*csynth*.rpt' -o -name '*csynth*.xml' \) -exec cp {} "$R/" \;
IP=$(find comp -path '*impl/ip*' -name '*.zip' | head -1)
[ -z "$IP" ] && IP=$(find comp -type d -path '*impl/ip' | head -1)
[ -z "$IP" ] && { echo "IP not found"; exit 1; }
echo "$(cd "$(dirname "$IP")" && pwd)/$(basename "$IP")" > ip_path.txt
ls "$R" | grep -q csynth || { echo "no csynth report"; exit 1; }
touch .hls_done; echo "[hls] done, IP: $(cat ip_path.txt)"
