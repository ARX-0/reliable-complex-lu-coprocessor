#include "lup_accel_main.hpp"

// =========================================================================
//  Gaussian-elimination PEs — identical to LU_Phase_1 (lu_decomp_fns.cpp),
//  including the 1e-20 near-singular guard.  See LU_Phase_1 for the full
//  QR-array analogy commentary.
// =========================================================================

void pivot_pe_complex(
    float p_re, float p_im,
    float &inv)
{
#pragma HLS INLINE
    // Guarded reciprocal of |pivot|^2 — computed ONCE per column so the
    // 16-cycle fdiv stays out of the pipelined per-row path.
    float magsq = p_re * p_re + p_im * p_im;

    if (magsq < 1e-20f) {
        // Singular / near-singular pivot: a zero reciprocal makes every
        // multiplier in this column zero, so the array keeps flowing.
        // The tiny u_kk this leaves behind is what the store-stage
        // condition scan reports to the PS via sing_flag.
        inv = 0.0f;
    } else {
        inv = 1.0f / magsq;
    }
}

void diagonal_pe_complex(
    float p_re, float p_im,
    float inv,
    float a_re, float a_im,
    float &m_re, float &m_im)
{
#pragma HLS INLINE
    // m = a / p = a * conj(p) * (1/|p|^2)   — multiplies only, no divide
    m_re = (a_re * p_re + a_im * p_im) * inv;
    m_im = (a_im * p_re - a_re * p_im) * inv;
}

void off_diagonal_pe_complex(
    float &a_re, float &a_im,
    float p_re, float p_im,
    float m_re, float m_im)
{
#pragma HLS INLINE
    // a -= m * p   (complex fused multiply-subtract)
    a_re -= m_re * p_re - m_im * p_im;
    a_im -= m_re * p_im + m_im * p_re;
}

// =========================================================================
//  DATAFLOW STAGE 0 — read_config
//
//  Reads the 2-word Config_in frame (word 0: n as uint32, word 1:
//  sing_eps as f32 bits, TLAST) and forwards the scalars to the other
//  stages over internal FIFOs — the canonical DATAFLOW scalar-propagation
//  pattern.  The defensive clamp lives here: an out-of-range n from the
//  PS must not hang the stream handshake (the DMA transfer length and n
//  must agree).
// =========================================================================
void read_config(STREAM &Config_in,
                 hls::stream<int>   &n_to_load,
                 hls::stream<int>   &n_to_store,
                 hls::stream<float> &eps_to_store)
{
#pragma HLS INLINE off

    stream_word sw_n   = Config_in.read();
    stream_word sw_eps = Config_in.read();     // TLAST here — counted, no check

    int n_c = (int)sw_n.data;
    if (n_c < 1)     n_c = 1;
    if (n_c > MAX_N) n_c = MAX_N;

    f32_bits eps;
    eps.u = sw_eps.data;

    n_to_load.write(n_c);
    n_to_store.write(n_c);
    eps_to_store.write(eps.f);
}

// =========================================================================
//  DATAFLOW STAGE 1 — load_and_lu (runtime-n version)
//
//  Phase 0: zero-init the full MAX_N×MAX_N working arrays (one row per
//           cycle across the 16 column banks).  Keeps the j >= n region
//           deterministic — those cells are carried through the unrolled
//           update PEs but never emitted.
//  Phase 1: read n*n real words then n*n imag words.  Row/col counters
//           replace the compile-time i/N, i%N of LU_Phase_1 — a runtime
//           divide/modulo would synthesize an integer divider into the
//           II=1 read loops.
//  Phase 2: column-wise elimination, LU_Phase_1's exact loop structure
//           (pivot PE hoisted per column, pivot-row register cache, row
//           register buffer, PIPELINE II=2 on the row loop, full UNROLL
//           of the MAX_N-wide update) with runtime bounds k < n-1,
//           i < n.  The unrolled j loop keeps its constant MAX_N bound —
//           required for UNROLL — and the j >= n lanes harmlessly update
//           zero-initialized cells.
//
//  LOOP_TRIPCOUNT pragmas give the synthesis report latency RANGES
//  instead of '?' for the variable-bound loops (they do not affect RTL).
// =========================================================================
void load_and_lu(STREAM &A_stream,
                 DTYPE LU_real[MAX_N][MAX_N], DTYPE LU_imag[MAX_N][MAX_N],
                 hls::stream<int> &n_in)
{
#pragma HLS INLINE off

    const int n = n_in.read();     // pre-clamped by read_config

    DTYPE A_re[MAX_N][MAX_N];
    DTYPE A_im[MAX_N][MAX_N];
#pragma HLS ARRAY_PARTITION variable=A_re complete dim=2
#pragma HLS ARRAY_PARTITION variable=A_im complete dim=2

    const int nn = n * n;

    // ── Phase 0: zero-init all banks, one row per cycle ────────────────────
init_zero:
    for (int i = 0; i < MAX_N; i++) {
#pragma HLS PIPELINE II=1
init_zero_row:
        for (int j = 0; j < MAX_N; j++) {
#pragma HLS UNROLL
            A_re[i][j] = 0.0f;
            A_im[i][j] = 0.0f;
        }
    }

    // ── Phase 1a: read A_real block (words 0..n*n-1) ───────────────────────
    int r = 0, c = 0;
read_A_real:
    for (int i = 0; i < nn; i++) {
#pragma HLS LOOP_TRIPCOUNT min=1 max=256
#pragma HLS PIPELINE II=1
        stream_word sw = A_stream.read();
        f32_bits rx;
        rx.u = sw.data;
        A_re[r][c] = rx.f;
        if (c == n - 1) { c = 0; r++; } else { c++; }
    }

    // ── Phase 1b: read A_imag block (words n*n..2*n*n-1) ───────────────────
    r = 0; c = 0;
read_A_imag:
    for (int i = 0; i < nn; i++) {
#pragma HLS LOOP_TRIPCOUNT min=1 max=256
#pragma HLS PIPELINE II=1
        stream_word sw = A_stream.read();
        f32_bits rx;
        rx.u = sw.data;
        A_im[r][c] = rx.f;
        if (c == n - 1) { c = 0; r++; } else { c++; }
        // sw.last == 1 on the final word — counted loop, no check needed
    }

    // ── Phase 2: column-wise systolic elimination, runtime bound ───────────
process_cols:
    for (int k = 0; k < n - 1; k++) {
#pragma HLS LOOP_TRIPCOUNT min=1 max=15
#pragma HLS loop_flatten off

        // ── Pivot PE: guarded reciprocal, once per column ──────────────
        float p_re = A_re[k][k];
        float p_im = A_im[k][k];
        float inv;
        pivot_pe_complex(p_re, p_im, inv);

        // ── Cache pivot row k into registers (one read per bank) ───────
        float pr_re[MAX_N], pr_im[MAX_N];
#pragma HLS ARRAY_PARTITION variable=pr_re complete dim=1
#pragma HLS ARRAY_PARTITION variable=pr_im complete dim=1
cache_pivot_row:
        for (int j = 0; j < MAX_N; j++) {
#pragma HLS UNROLL
            pr_re[j] = A_re[k][j];
            pr_im[j] = A_im[k][j];
        }

#if TILE_W < MAX_N
        // ── Folded row update: TILE_W lanes swept over MAX_N/TILE_W column
        //    slices, one slice issued every two cycles.  A fresh register
        //    row buffer per row: no recurrence is carried between rows.
process_rows_folded:
        for (int i = k + 1; i < n; i++) {
#pragma HLS LOOP_TRIPCOUNT min=1 max=15
            float row_re[MAX_N], row_im[MAX_N];
#pragma HLS ARRAY_PARTITION variable=row_re complete dim=1
#pragma HLS ARRAY_PARTITION variable=row_im complete dim=1
load_row_f:
            for (int j = 0; j < MAX_N; j++) {
#pragma HLS UNROLL
                row_re[j] = A_re[i][j];
                row_im[j] = A_im[i][j];
            }
            float m_re, m_im;
            diagonal_pe_complex(p_re, p_im, inv, row_re[k], row_im[k], m_re, m_im);
            row_re[k] = m_re;
            row_im[k] = m_im;
fold_slices:
            for (int jb = 0; jb < MAX_N / TILE_W; jb++) {
#pragma HLS PIPELINE II=2
fold_lanes:
                for (int jj = 0; jj < TILE_W; jj++) {
#pragma HLS UNROLL
                    const int j = jb * TILE_W + jj;
                    if (j > k) {
                        off_diagonal_pe_complex(row_re[j], row_im[j],
                                                pr_re[j], pr_im[j], m_re, m_im);
                    }
                }
            }
store_row_f:
            for (int j = 0; j < MAX_N; j++) {
#pragma HLS UNROLL
                A_re[i][j] = row_re[j];
                A_im[i][j] = row_im[j];
            }
        }
#else
process_rows:
        for (int i = k + 1; i < n; i++) {
#pragma HLS LOOP_TRIPCOUNT min=1 max=15
            // II=2 is the resource-fit floor for MAX_N=16 on xc7z020
            // (measured in LU_Phase_1: II=1 needs ~322 DSP / 103% LUT).
#pragma HLS PIPELINE II=2
            // ── Row buffer: exactly ONE load and ONE store per bank per
            //    iteration (uniform 1R+1W port pattern — see LU_Phase_1).
            float row_re[MAX_N], row_im[MAX_N];
#pragma HLS ARRAY_PARTITION variable=row_re complete dim=1
#pragma HLS ARRAY_PARTITION variable=row_im complete dim=1

load_row:
            for (int j = 0; j < MAX_N; j++) {
#pragma HLS UNROLL
                row_re[j] = A_re[i][j];
                row_im[j] = A_im[i][j];
            }

            // Diagonal PE: multiplier from the register copy of a_ik
            float m_re, m_im;
            diagonal_pe_complex(
                p_re, p_im, inv,            // pivot + precomputed reciprocal
                row_re[k], row_im[k],       // target a_ik
                m_re, m_im);

            // Store the L multiplier in place (packed LU format)
            row_re[k] = m_re;
            row_im[k] = m_im;

process_off_diags:
            for (int j = 0; j < MAX_N; j++) {
#pragma HLS UNROLL
                if (j > k) {
                    off_diagonal_pe_complex(
                        row_re[j], row_im[j],     // a_ij (updated in registers)
                        pr_re[j], pr_im[j],       // cached pivot-row a_kj
                        m_re, m_im);
                }
            }

store_row:
            for (int j = 0; j < MAX_N; j++) {
#pragma HLS UNROLL
                A_re[i][j] = row_re[j];
                A_im[i][j] = row_im[j];
            }
        }
#endif
    }

    // ── Phase 3: copy packed LU to the stage-output arrays ────────────────
    //  Fixed MAX_N bound (row per cycle); rows/cols >= n carry zeros and
    //  are never emitted by store_lu.
extract_LU:
    for (int i = 0; i < MAX_N; i++) {
#pragma HLS PIPELINE II=1
extract_LU_row:
        for (int j = 0; j < MAX_N; j++) {
#pragma HLS UNROLL
            LU_real[i][j] = A_re[i][j];
            LU_imag[i][j] = A_im[i][j];
        }
    }
}

// =========================================================================
//  DATAFLOW STAGE 2 — store_lu (runtime-n version + condition scan)
//
//  Phase 0: n-cycle diagonal scan — min/max |u_kk|^2 and the near-singular
//           flag.  This is the "read the diagonal of U during write-out"
//           side-channel: 2 multiplies + 1 add + 2 compares per cycle,
//           no divide, no sqrt (kappa_diag = sqrt(max/min) is PS-side).
//  Phase 0b: 3-word PS_AWARE_out frame (u_min_sq, u_max_sq, sing_flag,
//           TLAST on the flag word) — the condition side-channel, now a
//           stream instead of AXI-Lite registers.  Emitted BEFORE the LU
//           blocks so the PS can read the condition report at the
//           earliest opportunity.
//  Phase 1: write n*n real words then n*n imag words, dest = 0, TLAST on
//           word 2*n*n-1.  Row/col counters as in load_and_lu.
// =========================================================================
void store_lu(DTYPE LU_real[MAX_N][MAX_N], DTYPE LU_imag[MAX_N][MAX_N],
              STREAM &LU_stream, STREAM &PS_AWARE_out,
              hls::stream<int> &n_in, hls::stream<float> &eps_in)
{
#pragma HLS INLINE off

    const int   n        = n_in.read();
    const float sing_eps = eps_in.read();

    // ── Phase 0: condition scan over the U diagonal ────────────────────────
    //  Written as a 1-deep software pipeline (n+1 iterations): iteration k
    //  REGISTERS diag element k (pre/pim) and computes |u_{k-1,k-1}|^2 from
    //  the PREVIOUS iteration's registers.  Two timing paths through this
    //  loop otherwise break the 7.3 ns effective budget (measured):
    //    - 16-bank sparsemux (runtime [k][k]) chained into the fmul input
    //      (7.997 ns) — fixed by the pre/pim staging registers;
    //    - the fcmp -> select min/max recurrence (8.695 ns) — fixed by
    //      comparing BIT PATTERNS instead: |u_kk|^2 is always >= 0, and
    //      IEEE-754 ordering on non-negative floats equals unsigned-int
    //      ordering of their bit patterns, so a ~1.5 ns integer compare
    //      replaces the 5.4 ns fcmp core (bit-exact same result).
    //  Cost: <=17 iterations x II=2, once per frame — noise next to the
    //  ~1900-cycle elimination.
    unsigned int mn_u = 0x7F7FFFFFu;    // FLT_MAX bit pattern
    unsigned int mx_u = 0x00000000u;    // 0.0f
    float pre = 0.0f, pim = 0.0f;
diag_scan:
    for (int k = 0; k <= n; k++) {
#pragma HLS LOOP_TRIPCOUNT min=2 max=17
#pragma HLS PIPELINE II=2
        if (k > 0) {                    // stage B: registered operands only
            f32_bits mb;
            mb.f = pre * pre + pim * pim;
            if (mb.u < mn_u) mn_u = mb.u;
            if (mb.u > mx_u) mx_u = mb.u;
        }
        if (k < n) {                    // stage A: bank read -> register
            pre = LU_real[k][k];
            pim = LU_imag[k][k];
        }
    }
    f32_bits mnb, mxb;
    mnb.u = mn_u;
    mxb.u = mx_u;

    // ── Phase 0b: PS_AWARE_out condition frame ─────────────────────────────
    {
        stream_word sw;
        sw.keep = 0xF;
        sw.strb = 0xF;
        sw.dest = 0;

        sw.data = mnb.u;                              // word 0: u_min_sq
        sw.last = 0;
        PS_AWARE_out.write(sw);

        sw.data = mxb.u;                              // word 1: u_max_sq
        sw.last = 0;
        PS_AWARE_out.write(sw);

        sw.data = (mnb.f < sing_eps) ? 1u : 0u;       // word 2: sing_flag
        sw.last = 1;
        PS_AWARE_out.write(sw);
    }

    const int nn = n * n;

    // ── Phase 1a: LU_real block, dest = 0 ─────────────────────────────────
    int r = 0, c = 0;
store_LU_real:
    for (int i = 0; i < nn; i++) {
#pragma HLS LOOP_TRIPCOUNT min=1 max=256
#pragma HLS PIPELINE II=1
        stream_word sw;
        f32_bits tx;
        tx.f    = LU_real[r][c];
        sw.data = tx.u;
        sw.keep = 0xF;
        sw.strb = 0xF;
        sw.dest = 0;
        sw.last = 0;
        LU_stream.write(sw);
        if (c == n - 1) { c = 0; r++; } else { c++; }
    }

    // ── Phase 1b: LU_imag block, dest = 0, TLAST on final word ────────────
    r = 0; c = 0;
store_LU_imag:
    for (int i = 0; i < nn; i++) {
#pragma HLS LOOP_TRIPCOUNT min=1 max=256
#pragma HLS PIPELINE II=1
        stream_word sw;
        f32_bits tx;
        tx.f    = LU_imag[r][c];
        sw.data = tx.u;
        sw.keep = 0xF;
        sw.strb = 0xF;
        sw.dest = 0;
        sw.last = (i == nn - 1) ? 1 : 0;   // TLAST on word 2*n*n-1
        LU_stream.write(sw);
        if (c == n - 1) { c = 0; r++; } else { c++; }
    }
}
