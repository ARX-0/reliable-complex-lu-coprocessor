# Verification

## Native C testbench (`hls/tb/lup_accel_tb_rigorous.inc`)

17 sample families, **6062** samples in total, every frame checked against a double-precision Eigen
reference. Edge families run at `n` in {2, 3, 5, 8, 13, 16}; bulk families draw `n` uniformly from
[2, 16] (1000 samples each).

| ID | Family |
|---|---|
| E1-E5 | identity, real diagonal, complex diagonal, upper triangular, unit lower triangular (exact paths) |
| E6 | tridiagonal dominant |
| E7 | all-zero matrix (must flag) |
| E8 | tiny-pivot guard (must flag) |
| E9, E10 | small scale (1e-3), large scale (1e3) |
| E11 | back-to-back frames (stream-state check) |
| R1-R5 | RF random dominant, Hermitian PSD covariance, weakly dominant (1.05x), strongly dominant (10x), pure real dominant |
| M1 | MVDR beamforming demo (weights `w = R^-1 s / (s^H R^-1 s)`) |

Metrics reported (min / median / p99 / max): reconstruction `max|LU - A| / max|A|`, determinant
relative error, solve residual `|Ax - b| / |b|`, solve vs. Eigen, element-wise L and U error vs.
Eigen, `u_min/u_max` vs. the U diagonal, MVDR weights vs. Eigen. Condition side channel: frames that
require `sing_flag`, frames where it fired, false positives, false negatives, and `kappa_diag`
range. Frame protocol checks: runtime frame length `2 n^2`, TLAST placement, `dest = 0`, inputs fully
consumed. A ping-pong DDR model (CPU-time proxy) is printed as well. The testbench is silent on pass
and prints detail on failure; `main()` returns 0 only if every sample passed.

`make -C hls csim-all` runs W = 1, 2, 4, 8, 16 and diffs the numeric sections of the logs
(wall-clock sections excluded) to confirm identical results.

## 5-frame cosim testbench

`lup_accel_tb_cosim.inc` runs five representative frames (identity, three dominant random, one
Hermitian PSD) for RTL co-simulation and waveform capture, and is the CI testbench.

## On-target

`sw/baremetal` repeats a verification campaign on the board: a sweep of 5 families over 6 orders,
a 64-frame randomised campaign, and a 200-frame n=16 benchmark, against an on-target double-precision
golden LU (`sw/host_test` validates that golden model natively).
