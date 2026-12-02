# hw/ FPGA build flow (PYNQ-Z2, xc7z020clg400-1)

- scripts/runner.sh <job> <cmd...>: detached (setsid nohup) runner under systemd-run memory limits; writes runs/<job>.{pid,status,log}; on crash (rc!=0, signal, or known crash strings in log) saves reports/crash/<job>-<ts>/ and retries up to 2x with THREADS halved (commands must be resumable).
- scripts/pipeline.sh <W>: hls_build.sh -> vivado build.tcl -> collect.py, each skipped if its marker exists (hls_work/W<W>/.hls_done, vivado/W<W>/.impl_done, reports/W<W>/summary.json).
- scripts/hls_build.sh <W>: csynth + package (v++ -c, vitis-run --package). W=16 uses hls_src; W!=16 uses hls_src_param with -DTILE_W=<W> (override with env SRC).
- scripts/build.tcl: Vivado BD (PS7 + 2 AXI DMA + lup_accel), synth/impl/bitstream, reports, XSA. Resumable.
- scripts/collect.py <W>: reports/W<W>/summary.json.
- scripts/sweep.sh <W...>: waits for pipeline_W16, then runs pipeline.sh for each W in turn.

Run: `hw/scripts/runner.sh pipeline_W16 hw/scripts/pipeline.sh 16`; sweep: `hw/scripts/runner.sh sweep_rest hw/scripts/sweep.sh 4 1 2 8`.
Status: `cat hw/runs/*.status`; `tail -f hw/runs/<job>.log`.
Reports: hw/reports/W<W>/{hls,vivado,summary.json}; crashes: hw/reports/crash/. XSA/bit: hw/vivado/W<W>/.
Note: the folded W<16 sources are not on disk; hls_src_param is a macro-parameterised version.
