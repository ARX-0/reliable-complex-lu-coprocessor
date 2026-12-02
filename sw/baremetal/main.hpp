#ifndef __MAIN_HPP__
#define __MAIN_HPP__

// =========================================================================
// main.hpp — Baremetal PS driver + on-target verification suite for the
//            lup_accel complex LUP coprocessor (PYNQ-Z2, Cortex-A9).
//
// Hardware (Vivado Address Editor / xparameters.h):
//   axi_dma_0    0x41E0_0000   Scatter-Gather   A_stream  <-> LU_stream
//   axi_dma_1    0x81E0_0000   Simple           Config_in <-> PS_AWARE_out
//   lup_accel_0  0x4000_0000   s_axilite: ap_ctrl ONLY (no scalar regs)
//   axi_dma_0 Data_SG -> S_AXI_HP2
//
// Stream frame protocol (authoritative: HLS_srcs/.../lup_accel_main.hpp):
//
//   Config_in    (DMA1 MM2S, 2 words)
//       word 0 : n         raw uint32   (NOT a float bit-cast)
//       word 1 : sing_eps  f32 bits, TLAST
//
//   A_stream     (DMA0 MM2S, 2*n*n words)
//       words 0     .. n*n-1   : A_real, row-major
//       words n*n   .. 2*n*n-1 : A_imag, TLAST on final word
//
//   LU_stream    (DMA0 S2MM, 2*n*n words)   packed Doolittle LU, same layout
//   PS_AWARE_out (DMA1 S2MM, 3 words)
//       word 0 : u_min_sq  f32 bits
//       word 1 : u_max_sq  f32 bits
//       word 2 : sing_flag uint32 0/1, TLAST
//
// Packed LU (Doolittle, NO pivoting):
//   LU[i][j] = L[i][j]  for i >  j   (unit L diagonal implied, not stored)
//   LU[i][j] = U[i][j]  for i <= j
//
// -- DEADLOCK HAZARD -----------------------------------------------------
// lup_accel is a #pragma HLS DATAFLOW region: read_config / load_and_lu /
// store_lu run CONCURRENTLY, and store_lu writes PS_AWARE_out BEFORE it
// writes LU_stream.  If either S2MM channel is unarmed when the IP emits,
// the AXI-Stream handshake stalls and the frame hangs forever.  Every frame
// must therefore arm BOTH receive channels before ap_start and before any
// data is pushed.  See run_frame() in main_fns.cpp.
// =========================================================================

// HOST_TEST builds the pure-math half (golden model, generators, checks)
// natively with the system g++ so the reference can be unit-tested before
// it is ever trusted to judge hardware.  No Xilinx headers in that path.
#ifndef HOST_TEST
#include "xparameters.h"
#include "xaxidma.h"
#include "xlup_accel.h"
#include "xil_cache.h"
#include "xil_printf.h"
#include "xil_io.h"
#include "xil_mmu.h"
// This BSP ships the xiltimer abstraction, not the legacy xtime_l.h.
// xiltimer.h declares XTime / XTime_GetTime; xtimer_config.h defines
// COUNTS_PER_SECOND.  There is no XTime_SetTime in this API.
#include "xiltimer.h"
#include "xtimer_config.h"
#include "xstatus.h"
#else
#include <cstdio>
#include <cstdint>
typedef uint32_t u32;
#define xil_printf printf
#endif

#include <cmath>

// -- Dimensions: must match the HLS MAX_N --------------------------------
#define MAX_N     16
#define MAX_MAT   (MAX_N * MAX_N)

// Frame word counts for a given runtime order n
#define WORDS_A(n)      (2 * (n) * (n))     // A_stream / LU_stream
#define BYTES_A(n)      (WORDS_A(n) * 4)
#define CFG_WORDS       2
#define CFG_BYTES       (CFG_WORDS * 4)
#define STATUS_WORDS    3
#define STATUS_BYTES    (STATUS_WORDS * 4)

// Near-singular threshold shipped in every Config_in frame.  The IP compares
// it against u_min_sq = min_k |u_kk|^2, so this is a SQUARED magnitude.
// Healthy diagonally-dominant frames sit many orders above it; the tiny-pivot
// and rank-deficient families fall below and must raise sing_flag.
#define SING_EPS        1e-12f

#ifndef HOST_TEST
// -- Address map ---------------------------------------------------------
#define DMA0_BASE   XPAR_XAXIDMA_0_BASEADDR     // 0x41E00000, SG
#define DMA1_BASE   XPAR_XAXIDMA_1_BASEADDR     // 0x81E00000, simple
#define IP_BASE     XPAR_XLUP_ACCEL_0_BASEADDR  // 0x40000000

// -- Scatter-Gather BD ring memory ---------------------------------------
// Descriptors are fetched by the SG engine over S_AXI_HP2 and are NOT
// coherent with the A9 D-cache, so this region must be mapped uncached.
// 0x1000_0000 is the 256 MB mark: far above the app image (DDR starts at
// 0x0010_0000) and inside the 512 MB PYNQ-Z2 DDR.  Both rings live in the
// same 1 MB TLB section, which is the granularity Xil_SetTlbAttributes uses.
#define BD_MEM_BASE       0x10000000U
#define TX_BD_SPACE_BASE  (BD_MEM_BASE)
#define RX_BD_SPACE_BASE  (BD_MEM_BASE + 0x1000U)
#define BD_SPACE_BYTES    0x1000U
#define MARK_UNCACHEABLE  0x11DE2U // Xilinx NORM_NONCACHE (W4 board run: 0x701 has desc type 01 = coarse page table -> data abort in memset of BD ring)
#endif // !HOST_TEST

// -- Bit-exact float <-> uint32 reinterpret (mirrors the HLS f32_bits) ----
typedef union {
    float f;
    u32   u;
} f32_bits;

// -- 3-word PS_AWARE_out condition report --------------------------------
typedef struct {
    float u_min_sq;     // min_k |u_kk|^2
    float u_max_sq;     // max_k |u_kk|^2
    u32   sing_flag;    // (u_min_sq < sing_eps)
} frame_result_t;

// -- Per-frame timing split (shape follows production06's dispatch_timing_t)
typedef struct {
    double t_pack;      // host-side buffer packing
    double t_flush;     // cache flush + invalidate
    double t_trigger;   // MMIO/BD writes that launch the engines
    double t_poll;      // spin waiting for completion
    double t_wall;      // total
} dispatch_timing_t;

// -- Error accumulator (compact analog of the .inc Stat dashboard) --------
typedef struct {
    double max;
    double min;
    double sumsq;
    long   count;
} Stat;

void   stat_init(Stat *s);
void   stat_add(Stat *s, double x);
double stat_rms(const Stat *s);

// -- Verification tolerance profile (mirrors lup_accel_tb_rigorous.inc) ---
typedef struct {
    int    expect_flag;   // required sing_flag for this family
    int    numeric;       // 0 => robustness-only (finite + flag), no numerics
    double tol_recon;     // max|L*U - A| / max|A|
    double tol_elem;      // max|LU_dut - LU_golden|
    double tol_det;       // relative determinant error
    double tol_solve;     // ||A*x - b|| / ||b||
    double tol_cond;      // u_min_sq / u_max_sq vs the U diagonal (relative)
} Profile;

Profile profile_exact(void);              // healthy family: full numeric suite
Profile profile_robust(int expect_flag);  // singular family: finite + flag only

// -- Matrix families (the .inc's generator set) ---------------------------
typedef enum {
    FAM_DOMINANT = 0,   // diagonally dominant complex   -> healthy, flag 0
    FAM_DOMINANT_REAL,  // diagonally dominant real-only -> healthy, flag 0
    FAM_ZERO,           // all zeros                     -> flag 1
    FAM_TINY_PIVOT,     // one tiny diagonal entry       -> flag 1
    FAM_RANK_DEF,       // duplicated row                -> flag 1
    FAM_COUNT
} family_t;

const char *family_name(family_t f);
Profile     family_profile(family_t f);

// -- Deterministic PRNG (baremetal has no <random>; runs must be reproducible)
typedef struct { u32 s; } rng_t;
void   rng_seed(rng_t *r, u32 seed);
u32    rng_u32(rng_t *r);
double rng_uniform(rng_t *r, double lo, double hi);

// -- Generators: fill A (double, row-major, MAX_N stride) -----------------
void gen_matrix(family_t fam, rng_t *rng, int n,
                double A_re[MAX_N][MAX_N], double A_im[MAX_N][MAX_N]);

// -- Golden reference: complex Doolittle LU, no pivoting, double precision.
// Reproduces the IP's |p|^2 < 1e-20 -> inv = 0 guard so near-singular
// columns degrade identically.
void golden_lu(int n,
               const double A_re[MAX_N][MAX_N], const double A_im[MAX_N][MAX_N],
               double LU_re[MAX_N][MAX_N], double LU_im[MAX_N][MAX_N]);

// -- Individual checks (return the measured error; caller applies tol) ----
int    check_finite   (int n, const double LU_re[MAX_N][MAX_N], const double LU_im[MAX_N][MAX_N]);
double err_reconstruct(int n,
                       const double A_re[MAX_N][MAX_N],  const double A_im[MAX_N][MAX_N],
                       const double LU_re[MAX_N][MAX_N], const double LU_im[MAX_N][MAX_N]);
double err_elementwise(int n,
                       const double D_re[MAX_N][MAX_N], const double D_im[MAX_N][MAX_N],
                       const double G_re[MAX_N][MAX_N], const double G_im[MAX_N][MAX_N]);
double err_determinant(int n,
                       const double D_re[MAX_N][MAX_N], const double D_im[MAX_N][MAX_N],
                       const double G_re[MAX_N][MAX_N], const double G_im[MAX_N][MAX_N]);
double err_solve      (int n,
                       const double A_re[MAX_N][MAX_N],  const double A_im[MAX_N][MAX_N],
                       const double LU_re[MAX_N][MAX_N], const double LU_im[MAX_N][MAX_N]);
double err_condition  (int n, const double LU_re[MAX_N][MAX_N], const double LU_im[MAX_N][MAX_N],
                       const frame_result_t *st);

// -- Float formatting: newlib's %f/%e drag in stdio + heap, and this app has
// an 8 KB heap.  fmt_sci renders a double as "-1.234567e-05" with integer
// math only, for xil_printf("%s").
#define FMT_SCI_LEN 24
const char *fmt_sci(double v, char *buf);

#ifndef HOST_TEST
// -- Hardware layer ------------------------------------------------------
int  hw_init(void);                 // DMAs + BD rings + IP, uncached TLB setup
int  ip_is_idle(void);

// One complete frame. Returns XST_SUCCESS, or XST_FAILURE on a poll timeout
// (a protocol bug surfaces as a timeout, never as an unbounded hang).
// A_re/A_im are narrowed to float on the wire; LU_re/LU_im receive the
// widened float results.
int  run_frame(int n, float sing_eps,
               const double A_re[MAX_N][MAX_N], const double A_im[MAX_N][MAX_N],
               double LU_re[MAX_N][MAX_N], double LU_im[MAX_N][MAX_N],
               frame_result_t *status, dispatch_timing_t *timing);

double now_us(void);
#endif // !HOST_TEST

#endif // __MAIN_HPP__
