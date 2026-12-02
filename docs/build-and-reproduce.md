# Build and reproduce

Tools: Vitis and Vivado **2025.2**; part `xc7z020clg400-1`; board files `tul.com.tw:pynq-z2`
(install via the Vivado board store). Set `VITIS_ROOT` (default `$HOME/tools/Vitis_2025/2025.2`) so
that `$VITIS_ROOT/Vivado/settings64.sh` and `$VITIS_ROOT/Vitis/settings64.sh` exist.

## 1. C simulation

```bash
make -C hls csim W=4            # 6062 samples, expect "VERDICT: PASS"
make -C hls csim-all            # W = 1,2,4,8,16 with identical numerics
```

## 2. HLS sweep and Vivado implementation (per W)

```bash
for W in 16 8 4 2 1; do
  scripts/runner.sh pipeline_W$W scripts/pipeline.sh $W   # detached, crash-retrying, memory capped
done
# or sequentially, after pipeline_W16 has finished:
scripts/sweep.sh 8 4 2 1
```

`pipeline.sh` runs `hls_build.sh` (Vitis HLS `v++ --mode hls`, clock 10 ns, uncertainty 2.7 ns,
`-DTILE_W=$W`, IP packaging), then `build.tcl` in Vivado batch mode (PYNQ-Z2 block design with the
board preset applied to the PS, two AXI DMAs, `lup_accel`; synthesis, implementation, bitstream,
`report_utilization`, `report_timing_summary`, `report_power`, XSA export), then `collect.py`, which
writes `reports/W<w>/summary.json`. Intermediate work goes to `hls_work/`, `vivado/`, `runs/`
(all git-ignored); crash dumps go to `reports/crash/`.

## 3. Tables

```bash
python3 tools/make_results_md.py     # docs/results.md and the README table
```

## 4. Board run

1. Create a Vitis 2025.2 workspace (default `build/vitis_ws`, or set `VITIS_WS`) with a platform from
   `vivado/W<w>/design_1_wrapper.xsa` and an `app_component` application; see
   `sw/baremetal/README.md`.
2. Set JP4 to JTAG, then `sw/scripts/run_terminal.sh`, `sw/scripts/run_app.sh`.
3. The application prints per-family PASS/FAIL, `sing_flag` checks, throughput and a dashboard.

Power for the table comes from Vivado `report_power` on the routed design; board-level measurements
are separate.
