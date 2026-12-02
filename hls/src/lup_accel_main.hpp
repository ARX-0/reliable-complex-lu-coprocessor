#ifndef __LUP_ACCEL_MAIN_HPP__
#define __LUP_ACCEL_MAIN_HPP__

// ── Standard HLS headers ─────────────────────────────────────────────────
#include "ap_int.h"
#include "hls_stream.h"
#include "ap_axi_sdata.h"

// ── Dimension definitions ─────────────────────────────────────────────────
// MAX_N is the COMPILE-TIME hardware capacity (array sizes, unroll widths,
// BRAM/DSP budget — identical to LU_Phase_1's fixed N=16).  The ACTUAL
// matrix order n is a RUNTIME input written by the PS over AXI-Lite before
// each frame: 1 <= n <= MAX_N.  Frame size is 2*n*n stream words.
#define MAX_N    16
#define MAX_MAT  (MAX_N * MAX_N)

// Tile width W of the row-update datapath (compile-time). W = MAX_N is the
// spatial array (whole row updated per issue); W < MAX_N folds the update
// over MAX_N/W column slices. Must divide MAX_N. Override with -DTILE_W=<w>.
#ifndef TILE_W
#define TILE_W MAX_N
#endif
#if (MAX_N % TILE_W) != 0
#error "TILE_W must divide MAX_N"
#endif

// ── AXI-Stream word type ──────────────────────────────────────────────────
// Same word format as LU_Phase_1 / QR_DECOMP_FINAL: ap_axis<32, 0, 0, 2>.
// The 2-bit TDEST field is kept for drop-in compatibility with the same
// AXI4-Stream Switch fabric; this kernel ignores .dest on input and sets
// .dest = 0 on every output word.
typedef ap_axis<32, 0, 0, 2>     stream_word;
typedef hls::stream<stream_word> STREAM;

// ── Float <--> uint32 bit-exact reinterpret ──────────────────────────────
typedef union {
    float        f;
    unsigned int u;
} f32_bits;

typedef float DTYPE;

// =========================================================================
// Stream packing layout — pure 4-stream data plane, runtime n:
//
//   Config_in (MM2S → IP, 2 words per frame — configures the array):
//     word 0 : n         (uint32 in .data, clamped to 1..MAX_N inside)
//     word 1 : sing_eps  (f32 bit pattern via f32_bits), TLAST = 1
//
//   A_stream (MM2S → IP, 2*n*n words):
//     words        0 .. n*n-1   : A_real, row-major n×n
//     words  n*n .. 2*n*n-1     : A_imag, TLAST on the final word
//
//   LU_stream (IP → S2MM, 2*n*n words):
//     words        0 .. n*n-1   : LU_real, row-major n×n, dest = 0
//     words  n*n .. 2*n*n-1     : LU_imag, dest = 0, TLAST on final word
//
//   PS_AWARE_out (IP → S2MM, 3 words per frame — mod-of-U condition
//   report, the former AXI-Lite side-channel moved onto a stream):
//     word 0 : u_min_sq  = min_k |u_kk|^2   (f32 bits), dest = 0
//     word 1 : u_max_sq  = max_k |u_kk|^2   (f32 bits), dest = 0
//     word 2 : sing_flag = (u_min_sq < sing_eps) ? 1 : 0
//              (uint32 0/1), dest = 0, TLAST = 1
//
// Packed LU format (Doolittle, no pivoting):
//   LU[i][j] = L[i][j]  for i > j   (unit diagonal of L is implied)
//   LU[i][j] = U[i][j]  for i <= j
//
// The PS reads the PS_AWARE_out frame BEFORE attempting forward
// substitution: a cheap diagonal condition estimate
// kappa_diag = sqrt(u_max_sq/u_min_sq) is a lower bound on the true
// condition number, and the flag warns of a near-singular frame
// (including any column where the internal 1e-20 pivot guard fired,
// since that leaves a tiny u_kk).
//
// AXI-Lite carries ONLY block control (ap_start/ap_done) — no scalars.
// =========================================================================

// Top-level kernel (name must match the build-script stem 'lup_accel')
void lup_accel(STREAM &A_stream,       // matrix data in
               STREAM &Config_in,      // n + sing_eps (2-word frame)
               STREAM &LU_stream,      // packed LU out
               STREAM &PS_AWARE_out);  // u_min_sq/u_max_sq/sing_flag

// Stage declarations (implemented in lup_accel_fns.cpp)
// Scalars propagate between DATAFLOW stages over internal FIFOs (the
// canonical scalar-propagation pattern — no code may precede DATAFLOW).
void read_config(STREAM &Config_in,
                 hls::stream<int>   &n_to_load,
                 hls::stream<int>   &n_to_store,
                 hls::stream<float> &eps_to_store);
void load_and_lu(STREAM &A_stream,
                 DTYPE LU_real[MAX_N][MAX_N], DTYPE LU_imag[MAX_N][MAX_N],
                 hls::stream<int> &n_in);
void store_lu(DTYPE LU_real[MAX_N][MAX_N], DTYPE LU_imag[MAX_N][MAX_N],
              STREAM &LU_stream, STREAM &PS_AWARE_out,
              hls::stream<int> &n_in, hls::stream<float> &eps_in);

// Processing elements — identical to LU_Phase_1 (including the 1e-20
// guard in the pivot PE):
//   pivot PE     : guarded reciprocal  inv = 1/|a_kk|^2  (once per column —
//                  hoisted out of the row loop so the 16-cycle fdiv is not
//                  in the pipelined per-row path)
//   diagonal PE  : complex multiplier  m = a_ik * conj(a_kk) * inv
//   off-diag PE  : row update          a_ij -= m * a_kj
void pivot_pe_complex(
    float p_re, float p_im,     // pivot a_kk
    float &inv);                // guarded 1/|a_kk|^2 (0 if near-singular)

void diagonal_pe_complex(
    float p_re, float p_im,     // pivot a_kk
    float inv,                  // precomputed 1/|a_kk|^2 from pivot PE
    float a_re, float a_im,     // target a_ik
    float &m_re, float &m_im);  // multiplier out

void off_diagonal_pe_complex(
    float &a_re, float &a_im,   // a_ij, updated in place
    float p_re, float p_im,     // pivot-row element a_kj
    float m_re, float m_im);    // multiplier from diagonal PE

#endif // __LUP_ACCEL_MAIN_HPP__
