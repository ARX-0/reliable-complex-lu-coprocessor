# Reliable Complex LU Coprocessor

[![csim](https://github.com/ARX-0/reliable-complex-lu-coprocessor/actions/workflows/csim.yml/badge.svg)](https://github.com/ARX-0/reliable-complex-lu-coprocessor/actions/workflows/csim.yml)
[![release](https://img.shields.io/github/v/release/ARX-0/reliable-complex-lu-coprocessor)](https://github.com/ARX-0/reliable-complex-lu-coprocessor/releases/latest)
[![license](https://img.shields.io/badge/license-Apache--2.0-blue)](LICENSE)

**Website:** https://arx-0.github.io/reliable-complex-lu-coprocessor/  ·  **Prebuilt bitstreams:** [v1.0 release](https://github.com/ARX-0/reliable-complex-lu-coprocessor/releases/tag/v1.0)

A reliability-aware, run-time-sized complex single-precision LU coprocessor for the Zynq-7020 (PYNQ-Z2).
It is a streaming three-stage pipeline (configuration read, elimination, write-out) built around a
triangular systolic array of pivot, diagonal and off-diagonal processing elements. The matrix order
`n` (1 to 16) is chosen per frame at run time, and a compile-time tile width `W` folds the row update
over `16/W` column slices to trade DSP/LUT area against latency. A short condition report
(`min|u_kk|^2`, `max|u_kk|^2`, near-singular flag) is emitted on its own stream *before* the packed
factors, so the host can decide whether to trust the frame before it runs substitution. The primary
use case is MVDR adaptive beamforming, where covariance matrices are factorised and solved repeatedly.

## Features

- Complex single-precision packed Doolittle LU (no pivoting), `1 <= n <= 16` chosen at run time.
- Four AXI4-Stream ports (config, matrix in, LU out, condition report) and an AXI-Lite control block
  that carries only `ap_start/ap_done`; two AXI DMAs move the data.
- Guarded pivot reciprocal (`|p|^2 < 1e-20` gives a zero multiplier) plus a diagonal scan that raises
  `sing_flag` whenever `min|u_kk|^2 < eps`; the guard/threshold rule `eps >= delta` is documented in
  [docs/architecture.md](docs/architecture.md).
- Compile-time tile width `W` in {1, 2, 4, 8, 16}; all widths give bit-identical numerics.
- 6062-sample, 17-family verification suite against a double-precision Eigen reference.
- Scripted HLS sweep, Vivado block-design/P&R/power flow for the PYNQ-Z2, and a bare-metal PS driver
  with an on-target verification campaign.

## Repository map

| Path | Contents |
|---|---|
| `hls/src/` | HLS C++ design (top `lup_accel`, `MAX_N=16`, macro `TILE_W`) |
| `hls/tb/` | Testbenches (6062-sample suite, 5-frame cosim suite) and open-header shims |
| `hls/Makefile` | `csim W=4`, `csim-all` native C simulation |
| `scripts/` | Detached runner, HLS build, Vivado block design (`build.tcl`), pipeline, sweep, `collect.py` |
| `sw/baremetal/` | PS driver for PYNQ-Z2 (DMA/BD-ring bring-up, frame protocol, verification campaign) |
| `sw/host_test/` | Host-native unit test of the driver's golden model |
| `sw/scripts/` | JTAG / DCC console bring-up helpers |
| `docs/` | Architecture, frame protocol, build-and-reproduce, verification, generated results |
| `reports/` | Synthesis / implementation reports and `summary.json` per W (synced) |
| `tools/` | `sync_from_lu_paper.sh`, `make_results_md.py` |

## Quick start

### 1. Native C simulation (no licence needed)

Needs `g++`, Eigen3 (`libeigen3-dev`) and the Xilinx HLS headers (`ap_int.h`, `hls_stream.h`,
`ap_axi_sdata.h`), e.g. from a Vitis install.

```bash
export VITIS_ROOT=$HOME/tools/Vitis_2025/2025.2     # default; or set VITIS_INCLUDE directly
make -C hls csim W=4            # 6062-sample suite, tile width 4
make -C hls csim W=4 TB=cosim   # 5-frame suite
make -C hls csim-all            # W = 1,2,4,8,16 and diff of the numeric results
```

Without Vitis, clone `https://github.com/Xilinx/HLS_arbitrary_Precision_Types` and pass
`APT_INCLUDE=<clone>/include`; the shims in `hls/tb/shims` supply `hls::stream` and `ap_axis`.

### 2. HLS + Vivado flow

```bash
export VITIS_ROOT=$HOME/tools/Vitis_2025/2025.2     # Vitis/Vivado 2025.2
scripts/runner.sh pipeline_W4 scripts/pipeline.sh 4   # HLS, block design, P&R, reports, summary.json
cat runs/pipeline_W4.status
```

See [docs/build-and-reproduce.md](docs/build-and-reproduce.md).

### 3. Running on PYNQ-Z2

Build the bare-metal application from `sw/baremetal/` (see its README), then
`sw/scripts/run_terminal.sh` and `sw/scripts/run_app.sh`. Output appears on a JTAG DCC console; the
platform has no PS UART.

## Results

<!-- RESULTS:BEGIN -->
| W | DSP | LUT | FF | BRAM (18K eq.) | WNS (ns) | Fmax (MHz) | Total power (W) | Coprocessor power (W) | Latency (cycles, HLS) |
|---|---|---|---|---|---|---|---|---|---|
| 1 | 27 | 8749 | 7579 | 32 | 0.528 | 105.6 | 1.650 | 0.167 | 151-16177 |
| 2 | 31 | 8716 | 8209 | 32 | 0.869 | 109.5 | 1.643 | 0.158 | 135-12577 |
| 4 | 51 | 10212 | 9812 | 32 | 0.902 | 109.9 | 1.666 | 0.179 | 127-10777 |
| 8 | 91 | 12894 | 12502 | 32 | 0.321 | 103.3 | 1.741 | 0.251 | 123-9877 |
| 16 | 172 | 17596 | 28656 | 32 | 0.280 | 102.9 | 2.078 | 0.583 | 119-2467 |
<!-- RESULTS:END -->

## Prebuilt hardware (v1.0)
The [v1.0 release](https://github.com/ARX-0/reliable-complex-lu-coprocessor/releases/tag/v1.0) provides, for every tile width
W = 1, 2, 4, 8, 16, a PYNQ-Z2 bitstream (`lup_accel_pynqz2_W<W>.bit`) and a hardware export with the bitstream included
(`lup_accel_pynqz2_W<W>.xsa`, for Vitis), built with Vivado 2025.2 at 100 MHz with the PYNQ-Z2 board preset, plus `SHA256SUMS`.
W = 4 is the default operating point. To run on the board, see [sw/baremetal/README.md](sw/baremetal/README.md).

## On-board validation
On a PYNQ-Z2 the W = 4 build passed **94/94 frames** of the on-target suite (30-frame order sweep and 64 random frames,
including zero, tiny-pivot and rank-deficient matrices), each checked against a double-precision LU on the processor.
Logs: [reports/board/](reports/board/). Resource, timing and power figures are post-route Vivado results (power: vectorless estimate).


Full table: [docs/results.md](docs/results.md).

## Citation

Sreejeesh S.G, R Sakthivel, Jayaraj U Kidav, Athi Ram R S, "A Reliability-Aware, Parameterizable
Complex LU Decomposition Coprocessor on FPGA for MVDR Adaptive Beamforming", NICEDT 2027, Springer
LNNS, to appear. Machine-readable metadata is in [CITATION.cff](CITATION.cff).

## Licence

Apache License 2.0, see [LICENSE](LICENSE) and [NOTICE](NOTICE).
