# Architecture

Top function: `lup_accel` (`hls/src/lup_accel_main.cpp`). `MAX_N = 16` is the compile-time capacity;
the order `n` (1..16) arrives per frame.

## Pipeline (`#pragma HLS DATAFLOW`)

```
Config_in --> [read_config] --n, eps FIFOs--> [load_and_lu] --LU banks--> [store_lu] --> PS_AWARE_out, LU_stream
A_stream  -----------------------------------^
```

1. **read_config** reads the 2-word config frame (`n` as raw uint32, `eps` as f32 bits), clamps
   `n` to `[1, MAX_N]` (an out-of-range `n` must not hang the stream handshake) and forwards both
   scalars over depth-2 internal FIFOs.
2. **load_and_lu** zero-initialises the 16x16 working arrays, reads `n*n` real then `n*n` imaginary
   words, then runs column-wise elimination for `k = 0 .. n-2`:
   - *pivot PE*: guarded reciprocal `inv = 1/|a_kk|^2` once per column (the 16-cycle divide stays out
     of the pipelined row path);
   - *diagonal PE*: multiplier `m = a_ik * conj(a_kk) * inv` (multiplies only);
   - *off-diagonal PE*: `a_ij <- a_ij - m * a_kj` for `j > k`.
   The multiplier is stored in place, giving the packed format `LU[i][j] = L[i][j]` for `i > j`
   (unit diagonal implied) and `U[i][j]` for `i <= j`.
3. **store_lu** scans the diagonal of U, writes the 3-word condition report, then streams the packed
   LU (`n*n` real words, `n*n` imaginary words).

## Working memory banking

The real and imaginary working arrays are partitioned completely along the column dimension
(`ARRAY_PARTITION complete dim=2`): 16 column banks per component. A whole row is therefore read or
written in one cycle (one load and one store per bank per row iteration), which is what lets the
update PEs run on registers. Lanes with `j >= n` update zero-initialised cells and are never emitted.

## Ping-pong hand-off

`load_and_lu` and `store_lu` communicate through the `LU_real/LU_imag` arrays. Inside a DATAFLOW
region HLS implements such producer-consumer arrays as ping-pong buffers, so `store_lu` can stream
frame *f* while `load_and_lu` already ingests frame *f+1*. The testbench reports a ping-pong
accounting model (per-frame prepare time vs. DUT time); it is a model, not a measurement of overlapped
hardware execution.

## Tile folding

With `W = 16` the whole row update is one unrolled 16-lane issue per row (PIPELINE II=2, the
resource-fit floor on xc7z020). With `W < 16` the update is folded over `16/W` column slices
(`fold_slices`, II=2 per slice, `W` unrolled lanes). Each row still gets a fresh register row buffer, so
no recurrence is carried between rows. The same arithmetic is applied in the same order per element,
so all `W` give bit-identical results (checked by `make -C hls csim-all`). Latency grows roughly with
`16/W`; DSP/LUT shrink with `W`.

## Condition report

During the diagonal scan the stage computes `|u_kk|^2 = re^2 + im^2` for each `k < n`, then:

$$u_{\min}^2 = \min_k |u_{kk}|^2,\qquad u_{\max}^2 = \max_k |u_{kk}|^2,\qquad
\text{sing\_flag} = [\,u_{\min}^2 < \varepsilon\,]$$

The values are non-negative floats, so the scan compares their IEEE-754 bit patterns as unsigned
integers (identical ordering, shorter timing path than a float compare). The host can form
`kappa_diag = sqrt(u_max^2 / u_min^2)`, a lower bound on the true condition number. The report is
emitted on `PS_AWARE_out` *before* the LU words.

## Guard semantics and the eps >= delta rule

The pivot PE applies a hard guard with threshold $\delta = 10^{-20}$ on $|a_{kk}|^2$:

$$\text{inv} = \begin{cases}0 & |a_{kk}|^2 < \delta\\ 1/|a_{kk}|^2 & \text{otherwise}\end{cases}$$

A guarded column gets all-zero multipliers, so the array keeps flowing instead of producing
inf/NaN, and the tiny $u_{kk}$ left behind is what the scan sees. Because the report flags
$u_{\min}^2 < \varepsilon$, every guarded column is flagged **iff $\varepsilon \ge \delta$**: then
$|u_{kk}|^2 < \delta \le \varepsilon$. Choosing $\varepsilon < \delta$ would let a column be silently
zeroed without raising the flag, so the host must always send $\varepsilon \ge 10^{-20}$ (the
testbench and driver use $10^{-12}$). The last pivot ($k = n-1$) is never eliminated against but is
included in the scan.
