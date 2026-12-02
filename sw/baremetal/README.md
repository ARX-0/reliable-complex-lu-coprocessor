# Bare-metal PS driver (PYNQ-Z2)

`main.hpp` (address map, frame protocol, types), `main_fns.cpp` (DMA/BD-ring/IP bring-up, per-frame
dispatch, golden LU, checks), `main.cpp` (sweep, randomised campaign, benchmark, dashboard).
Protocol details: [../../docs/frame-protocol.md](../../docs/frame-protocol.md).

## What it does

1. Brings up DMA0 (scatter-gather BD rings), DMA1 (simple) and the IP.
2. Sweep: 5 matrix families x edge orders {2, 3, 5, 8, 13, 16}.
3. Randomised campaign: 64 frames, random family and `n` in [2, 16].
4. Benchmark: 200 frames at `n=16` (latency split, frames/s, GFLOPS).
5. Dashboard with per-family pass/fail and worst-case error.

Healthy families (`dominant-complex`, `dominant-real`) get the full numeric suite and must report
`sing_flag = 0`; `zero-matrix`, `tiny-pivot`, `rank-deficient` must report `sing_flag = 1`.
Tolerances: reconstruction, elementwise vs golden and solve residual 1e-4, determinant 1e-3.

## Build (Vitis 2025.2, CMake/Ninja)

Create a platform from the exported XSA (`ps7_cortexa9_0`, standalone) and an application component
`app_component` in a workspace (set `VITIS_WS`, default `build/vitis_ws`); copy these three sources
into `app_component/`. Its `src/UserConfig.cmake` should list `../main.cpp` and `../main_fns.cpp`
with include dir `..`. Then:

```bash
V=${VITIS_ROOT:-$HOME/tools/Vitis_2025/2025.2}
WS=${VITIS_WS:-build/vitis_ws}
BSP=$WS/platform/ps7_cortexa9_0/standalone_ps7_cortexa9_0/bsp
export ESW_REPO=$V/data/embeddedsw
export PATH=$V/gnu/aarch32/lin/gcc-arm-none-eabi/bin:$PATH
cmake -S $WS/app_component/src -B build/app -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=$V/data/embeddedsw/cmake/toolchainfiles/cortexa9_toolchain.cmake \
  -DCMAKE_MODULE_PATH=$BSP -DCMAKE_INCLUDE_PATH=$BSP/include -DCMAKE_LIBRARY_PATH=$BSP/lib
cmake --build build/app          # -> build/app/app_component.elf
```

`../scripts/run_terminal.sh` performs the copy and build for you.

Build notes:
- The BSP is compiled with `-DSDT`: use the base-address overloads (`XAxiDma_LookupConfig(UINTPTR)`,
  `XLup_accel_Initialize(inst, UINTPTR)`).
- The BSP ships `xiltimer`, not `xtime_l.h`; `XTime_SetTime` does not exist.
- The vendor `xparameters.h` contains `#define XPS_BOARD_PYNQ-Z2`, which triggers an unavoidable
  `-Wall` warning under C++.
- Stack and heap are 8 KB each, so all buffers are `static` and `fmt_sci()` avoids newlib float printf.

## Host test

`make -C ../host_test test` builds the pure-math half with `-DHOST_TEST` and checks the golden model
(hand-worked 2x2 cases, singular families, 120 random matrices, margins for `sing_flag`).

## Running

The platform has no PS UART: `xil_printf` goes over the ARM debug communications channel (DCC) via
JTAG. A DCC write blocks if nobody drains it, so the console must be attached before the core is
released. `../scripts/run_terminal.sh` flashes the bitstream and ELF, starts a long-lived xsdb session
serving the console socket (and opens PuTTY or `plink`), and leaves the CPU halted;
`../scripts/run_app.sh` releases it. `../scripts/stop_session.sh` tears the session down.

Guardrails encoded in the scripts: `stop` the cores before `ps7_init` (running it against a live PS
wedges the debug port until a power cycle); `ps7_post_config` after `fpga -file`; restart `hw_server`
after the board enumerates and kill it by exact PID; attach the console before `con`.
Console attach by hand: `putty -raw 127.0.0.1 -P "$(cat ${XDG_RUNTIME_DIR:-/tmp}/lup_accel_session/port)"`.

## Historical issue: DDR (fixed)

An early XSA declared the PYNQ-Z2 board but left the PS7 DDR at Vivado's default part, so DDR trained
"successfully" yet retained no data and `dow` failed with a memory write error at `0x100000`.
`../scripts/diag_ddr.sh` diagnoses this (OCM works, DDR does not). The block design in this
repository applies the PYNQ-Z2 board preset to the PS, which fixes it; the script is kept as a
sanity check after any PS7 change (expect `RESULT: DDR OK`).

## On-board result (v1.0, W = 4)
With the v1.0 hardware export (PYNQ-Z2 board preset applied, so PS DDR works), the application passed **94/94 frames** (30-frame order sweep + 64 random frames over five families) against the on-target double-precision golden LU; see `reports/board/`.

Notes from that run:
- Console output goes to **PS UART0** (`/dev/ttyUSB1`, 115200 8N1) with this XSA, not to the JTAG DCC.
- `MARK_UNCACHEABLE` is `0x11DE2` (normal, non-cacheable section). The earlier value `0x701` is a coarse-page-table descriptor and caused a data abort while clearing the BD ring.
- Known issue: the benchmark timer printed zero elapsed time in this build (xiltimer not ticking), so throughput/latency figures from the board are not reported; use the HLS/RTL-simulation latencies in `reports/`.
