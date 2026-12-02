// =========================================================================
// main_fns.cpp — lup_accel host driver + on-target verification internals.
//
// Two halves:
//   1. Pure math (always compiled, also under -DHOST_TEST for native unit
//      testing): PRNG, matrix generators, the double-precision golden LU,
//      the check suite, stats, and float formatting.
//   2. Hardware (#ifndef HOST_TEST): DMA/BD-ring/IP bring-up and the
//      per-frame dispatch.
//
// See main.hpp for the stream protocol and the DATAFLOW deadlock hazard.
// =========================================================================

#include "main.hpp"
#include <cstring>

// =========================================================================
// Section 1 — small complex helpers (double)
// =========================================================================

static inline void cmul(double a_re, double a_im, double b_re, double b_im,
                        double *r_re, double *r_im)
{
    *r_re = a_re * b_re - a_im * b_im;
    *r_im = a_re * b_im + a_im * b_re;
}

static inline double cabs2(double re, double im) { return re * re + im * im; }

// =========================================================================
// Section 2 — Stat accumulator
// =========================================================================

void stat_init(Stat *s)
{
    s->max   = -1e308;
    s->min   =  1e308;
    s->sumsq =  0.0;
    s->count =  0;
}

void stat_add(Stat *s, double x)
{
    if (x > s->max) s->max = x;
    if (x < s->min) s->min = x;
    s->sumsq += x * x;
    s->count++;
}

double stat_rms(const Stat *s)
{
    if (s->count == 0) return 0.0;
    return sqrt(s->sumsq / (double)s->count);
}

// =========================================================================
// Section 3 — Tolerance profiles (mirror lup_accel_tb_rigorous.inc)
// =========================================================================

Profile profile_exact(void)
{
    Profile p;
    p.expect_flag = 0;
    p.numeric     = 1;
    p.tol_recon   = 1e-4;
    p.tol_elem    = 1e-4;
    p.tol_det     = 1e-3;
    p.tol_solve   = 1e-4;
    p.tol_cond    = 1e-5;
    return p;
}

// Robustness-only: the matrix is singular by construction, so determinant,
// solve and condition-ratio checks are meaningless.  We still require the
// hardware to produce finite output, honour the frame protocol, and raise
// sing_flag.
Profile profile_robust(int expect_flag)
{
    Profile p;
    p.expect_flag = expect_flag;
    p.numeric     = 0;
    p.tol_recon   = 0.0;
    p.tol_elem    = 0.0;
    p.tol_det     = 0.0;
    p.tol_solve   = 0.0;
    p.tol_cond    = 0.0;
    return p;
}

const char *family_name(family_t f)
{
    switch (f) {
    case FAM_DOMINANT:      return "dominant-complex";
    case FAM_DOMINANT_REAL: return "dominant-real   ";
    case FAM_ZERO:          return "zero-matrix     ";
    case FAM_TINY_PIVOT:    return "tiny-pivot      ";
    case FAM_RANK_DEF:      return "rank-deficient  ";
    default:                return "unknown         ";
    }
}

Profile family_profile(family_t f)
{
    switch (f) {
    case FAM_DOMINANT:
    case FAM_DOMINANT_REAL:
        return profile_exact();          // healthy: must NOT flag
    case FAM_ZERO:
    case FAM_TINY_PIVOT:
    case FAM_RANK_DEF:
    default:
        return profile_robust(1);        // singular: MUST flag
    }
}

// =========================================================================
// Section 4 — Deterministic PRNG (xorshift32)
// =========================================================================

void rng_seed(rng_t *r, u32 seed) { r->s = seed ? seed : 0xDEADBEEFu; }

u32 rng_u32(rng_t *r)
{
    u32 x = r->s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    r->s = x;
    return x;
}

double rng_uniform(rng_t *r, double lo, double hi)
{
    double t = (double)rng_u32(r) / 4294967296.0;   // [0,1)
    return lo + (hi - lo) * t;
}

// =========================================================================
// Section 5 — Matrix generators
//
// The IP performs Doolittle elimination with NO pivoting, so the "healthy"
// families must be strictly diagonally dominant: that guarantees every
// pivot is well away from zero without row exchanges.
// =========================================================================

static void gen_dominant(rng_t *rng, int n,
                         double A_re[MAX_N][MAX_N], double A_im[MAX_N][MAX_N],
                         int real_only)
{
    for (int i = 0; i < n; i++) {
        double row_sum = 0.0;
        for (int j = 0; j < n; j++) {
            if (i == j) continue;
            double re = rng_uniform(rng, -1.0, 1.0);
            double im = real_only ? 0.0 : rng_uniform(rng, -1.0, 1.0);
            A_re[i][j] = re;
            A_im[i][j] = im;
            row_sum += sqrt(cabs2(re, im));
        }
        // |a_ii| > sum_{j!=i} |a_ij|  =>  strict diagonal dominance
        A_re[i][i] = row_sum + rng_uniform(rng, 1.0, 2.0);
        A_im[i][i] = real_only ? 0.0 : rng_uniform(rng, -0.1, 0.1);
    }
}

void gen_matrix(family_t fam, rng_t *rng, int n,
                double A_re[MAX_N][MAX_N], double A_im[MAX_N][MAX_N])
{
    // Always start from a clean full-size canvas: rows/cols >= n are never
    // streamed, but leaving stale values there makes debugging miserable.
    for (int i = 0; i < MAX_N; i++)
        for (int j = 0; j < MAX_N; j++) { A_re[i][j] = 0.0; A_im[i][j] = 0.0; }

    switch (fam) {
    case FAM_DOMINANT:
        gen_dominant(rng, n, A_re, A_im, 0);
        break;

    case FAM_DOMINANT_REAL:
        gen_dominant(rng, n, A_re, A_im, 1);
        break;

    case FAM_ZERO:
        // Already all zeros. Every pivot trips the 1e-20 guard.
        break;

    case FAM_TINY_PIVOT:
        gen_dominant(rng, n, A_re, A_im, 0);
        // Pivot 0 is chosen deliberately: A[0][0] is consumed by the very
        // first column, before any update can perturb it, so the tiny value
        // is guaranteed to reach the pivot PE and trip the guard.
        A_re[0][0] = 1e-14;
        A_im[0][0] = 0.0;
        break;

    case FAM_RANK_DEF:
        gen_dominant(rng, n, A_re, A_im, 0);
        // Duplicate row 0 into row 1.  Column 0 eliminates row 1 to exactly
        // zero, so u_11 == 0 and the guard fires on column 1.
        for (int j = 0; j < n; j++) {
            A_re[1][j] = A_re[0][j];
            A_im[1][j] = A_im[0][j];
        }
        break;

    default:
        break;
    }
}

// =========================================================================
// Section 6 — Golden reference: complex Doolittle LU, no pivoting.
//
// Bit-for-bit structural twin of load_and_lu() in lup_accel_fns.cpp,
// including the guarded reciprocal:
//     magsq < 1e-20  =>  inv = 0  =>  every multiplier in the column is 0,
// which leaves a tiny u_kk behind for the condition scan to report.
// Computed in double so it can arbitrate the float hardware.
// =========================================================================

void golden_lu(int n,
               const double A_re[MAX_N][MAX_N], const double A_im[MAX_N][MAX_N],
               double LU_re[MAX_N][MAX_N], double LU_im[MAX_N][MAX_N])
{
    for (int i = 0; i < MAX_N; i++)
        for (int j = 0; j < MAX_N; j++) {
            LU_re[i][j] = (i < n && j < n) ? A_re[i][j] : 0.0;
            LU_im[i][j] = (i < n && j < n) ? A_im[i][j] : 0.0;
        }

    for (int k = 0; k < n - 1; k++) {
        const double p_re  = LU_re[k][k];
        const double p_im  = LU_im[k][k];
        const double magsq = cabs2(p_re, p_im);
        const double inv   = (magsq < 1e-20) ? 0.0 : (1.0 / magsq);

        for (int i = k + 1; i < n; i++) {
            const double a_re = LU_re[i][k];
            const double a_im = LU_im[i][k];

            // m = a * conj(p) * inv
            const double m_re = (a_re * p_re + a_im * p_im) * inv;
            const double m_im = (a_im * p_re - a_re * p_im) * inv;

            LU_re[i][k] = m_re;   // L multiplier stored in place
            LU_im[i][k] = m_im;

            for (int j = k + 1; j < n; j++) {
                double t_re, t_im;
                cmul(m_re, m_im, LU_re[k][j], LU_im[k][j], &t_re, &t_im);
                LU_re[i][j] -= t_re;
                LU_im[i][j] -= t_im;
            }
        }
    }
}

// =========================================================================
// Section 7 — Check suite
// =========================================================================

int check_finite(int n, const double LU_re[MAX_N][MAX_N], const double LU_im[MAX_N][MAX_N])
{
    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++) {
            if (!std::isfinite(LU_re[i][j])) return 0;
            if (!std::isfinite(LU_im[i][j])) return 0;
        }
    return 1;
}

// max|L*U - A| / max|A|, where L and U are unpacked from the DUT's own
// output.  This is the strongest check that needs no golden model at all.
double err_reconstruct(int n,
                       const double A_re[MAX_N][MAX_N],  const double A_im[MAX_N][MAX_N],
                       const double LU_re[MAX_N][MAX_N], const double LU_im[MAX_N][MAX_N])
{
    double max_a = 0.0, max_d = 0.0;

    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++) {
            double m = sqrt(cabs2(A_re[i][j], A_im[i][j]));
            if (m > max_a) max_a = m;
        }

    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            double s_re = 0.0, s_im = 0.0;
            // (L*U)_ij = sum_k L_ik * U_kj ; L unit-diagonal, k <= min(i,j)
            for (int k = 0; k <= (i < j ? i : j); k++) {
                double l_re, l_im;
                if (k == i) { l_re = 1.0; l_im = 0.0; }          // implied unit L
                else        { l_re = LU_re[i][k]; l_im = LU_im[i][k]; }

                const double u_re = LU_re[k][j];
                const double u_im = LU_im[k][j];

                double t_re, t_im;
                cmul(l_re, l_im, u_re, u_im, &t_re, &t_im);
                s_re += t_re;
                s_im += t_im;
            }
            double d = sqrt(cabs2(s_re - A_re[i][j], s_im - A_im[i][j]));
            if (d > max_d) max_d = d;
        }
    }

    if (max_a < 1e-300) return 0.0;      // zero matrix: nothing to normalise by
    return max_d / max_a;
}

double err_elementwise(int n,
                       const double D_re[MAX_N][MAX_N], const double D_im[MAX_N][MAX_N],
                       const double G_re[MAX_N][MAX_N], const double G_im[MAX_N][MAX_N])
{
    double max_d = 0.0;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++) {
            double d = sqrt(cabs2(D_re[i][j] - G_re[i][j], D_im[i][j] - G_im[i][j]));
            if (d > max_d) max_d = d;
        }
    return max_d;
}

// det(A) = prod_k U_kk   (Doolittle: det(L) == 1)
static void det_of(int n, const double LU_re[MAX_N][MAX_N], const double LU_im[MAX_N][MAX_N],
                   double *d_re, double *d_im)
{
    double r = 1.0, m = 0.0;
    for (int k = 0; k < n; k++) {
        double t_re, t_im;
        cmul(r, m, LU_re[k][k], LU_im[k][k], &t_re, &t_im);
        r = t_re; m = t_im;
    }
    *d_re = r; *d_im = m;
}

double err_determinant(int n,
                       const double D_re[MAX_N][MAX_N], const double D_im[MAX_N][MAX_N],
                       const double G_re[MAX_N][MAX_N], const double G_im[MAX_N][MAX_N])
{
    double dd_re, dd_im, dg_re, dg_im;
    det_of(n, D_re, D_im, &dd_re, &dd_im);
    det_of(n, G_re, G_im, &dg_re, &dg_im);

    const double mag_g = sqrt(cabs2(dg_re, dg_im));
    if (mag_g < 1e-300) return 0.0;      // singular reference: skip
    return sqrt(cabs2(dd_re - dg_re, dd_im - dg_im)) / mag_g;
}

// Solve A*x = b for b = A*ones using the DUT's LU, then report the true
// residual ||A*x - b|| / ||b||.  Exercises forward+back substitution, i.e.
// exactly what the PS does downstream of this accelerator.
double err_solve(int n,
                 const double A_re[MAX_N][MAX_N],  const double A_im[MAX_N][MAX_N],
                 const double LU_re[MAX_N][MAX_N], const double LU_im[MAX_N][MAX_N])
{
    double b_re[MAX_N], b_im[MAX_N];
    double y_re[MAX_N], y_im[MAX_N];
    double x_re[MAX_N], x_im[MAX_N];

    // b = A * ones
    for (int i = 0; i < n; i++) {
        double s_re = 0.0, s_im = 0.0;
        for (int j = 0; j < n; j++) { s_re += A_re[i][j]; s_im += A_im[i][j]; }
        b_re[i] = s_re; b_im[i] = s_im;
    }

    // Forward: L*y = b  (L unit lower-triangular)
    for (int i = 0; i < n; i++) {
        double s_re = b_re[i], s_im = b_im[i];
        for (int j = 0; j < i; j++) {
            double t_re, t_im;
            cmul(LU_re[i][j], LU_im[i][j], y_re[j], y_im[j], &t_re, &t_im);
            s_re -= t_re; s_im -= t_im;
        }
        y_re[i] = s_re; y_im[i] = s_im;
    }

    // Back: U*x = y
    for (int i = n - 1; i >= 0; i--) {
        double s_re = y_re[i], s_im = y_im[i];
        for (int j = i + 1; j < n; j++) {
            double t_re, t_im;
            cmul(LU_re[i][j], LU_im[i][j], x_re[j], x_im[j], &t_re, &t_im);
            s_re -= t_re; s_im -= t_im;
        }
        const double u_re = LU_re[i][i], u_im = LU_im[i][i];
        const double mag  = cabs2(u_re, u_im);
        if (mag < 1e-300) return 1e300;             // singular: caller's tol will fail
        // x = s / u = s * conj(u) / |u|^2
        x_re[i] = (s_re * u_re + s_im * u_im) / mag;
        x_im[i] = (s_im * u_re - s_re * u_im) / mag;
    }

    // Residual ||A*x - b|| / ||b||
    double num = 0.0, den = 0.0;
    for (int i = 0; i < n; i++) {
        double s_re = 0.0, s_im = 0.0;
        for (int j = 0; j < n; j++) {
            double t_re, t_im;
            cmul(A_re[i][j], A_im[i][j], x_re[j], x_im[j], &t_re, &t_im);
            s_re += t_re; s_im += t_im;
        }
        num += cabs2(s_re - b_re[i], s_im - b_im[i]);
        den += cabs2(b_re[i], b_im[i]);
    }
    if (den < 1e-300) return 0.0;
    return sqrt(num) / sqrt(den);
}

// The IP's diag_scan reports min/max |u_kk|^2 over the U diagonal.  Recompute
// it from the DUT's own LU output and compare: this validates the
// PS_AWARE_out side-channel against the LU_stream it was derived from.
double err_condition(int n, const double LU_re[MAX_N][MAX_N], const double LU_im[MAX_N][MAX_N],
                     const frame_result_t *st)
{
    double umin = 1e308, umax = 0.0;
    for (int k = 0; k < n; k++) {
        double m = cabs2(LU_re[k][k], LU_im[k][k]);
        if (m < umin) umin = m;
        if (m > umax) umax = m;
    }

    const double e_min = fabs(umin - (double)st->u_min_sq) / (umin > 1e-300 ? umin : 1.0);
    const double e_max = fabs(umax - (double)st->u_max_sq) / (umax > 1e-300 ? umax : 1.0);
    return (e_min > e_max) ? e_min : e_max;
}

// =========================================================================
// Section 8 — Float formatting without stdio
//
// newlib's %f/%e pull in the full stdio float engine and malloc, and this
// app links with an 8 KB heap.  Render "-1.234567e-05" with integer math.
// =========================================================================

const char *fmt_sci(double v, char *buf)
{
    if (std::isnan(v)) { buf[0]='n'; buf[1]='a'; buf[2]='n'; buf[3]='\0'; return buf; }
    if (std::isinf(v)) {
        int i = 0;
        if (v < 0) buf[i++] = '-';
        buf[i++]='i'; buf[i++]='n'; buf[i++]='f'; buf[i]='\0';
        return buf;
    }

    int neg = (v < 0.0);
    double a = neg ? -v : v;
    int e = 0;

    if (a != 0.0) {
        while (a >= 10.0) { a /= 10.0; e++; }
        while (a <  1.0)  { a *= 10.0; e--; }
    }

    long m = (long)(a * 1e6 + 0.5);       // 6 fractional digits, rounded
    if (m >= 10000000L) { m /= 10; e++; } // rounding carried into a new decade

    int i = 0;
    if (neg) buf[i++] = '-';
    buf[i++] = (char)('0' + (int)(m / 1000000L));
    buf[i++] = '.';
    long frac = m % 1000000L;
    for (long d = 100000L; d >= 1L; d /= 10L)
        buf[i++] = (char)('0' + (int)((frac / d) % 10L));

    buf[i++] = 'e';
    int en = e;
    if (en < 0) { buf[i++] = '-'; en = -en; } else { buf[i++] = '+'; }
    if (en >= 100) buf[i++] = (char)('0' + (en / 100));
    buf[i++] = (char)('0' + (en / 10) % 10);
    buf[i++] = (char)('0' + (en % 10));
    buf[i]   = '\0';
    return buf;
}

// =========================================================================
// Section 9 — Hardware layer
// =========================================================================
#ifndef HOST_TEST

#define ALIGN_UP64(x)   (((x) + 63U) & ~63U)

// Bounded spin: a protocol bug must surface as a timeout, never a silent hang.
#define POLL_TIMEOUT    200000000U

static XAxiDma    g_dma0;    // SG   : A_stream / LU_stream
static XAxiDma    g_dma1;    // simple: Config_in / PS_AWARE_out
static XLup_accel g_ip;

// DMA buffers stay cached (we flush/invalidate explicitly).  Each is padded
// to a multiple of 64 B and 64 B-aligned: the A9 line is 32 B, and an
// invalidate over a partial line would discard a neighbour's dirty data.
static u32 g_tx_a[2 * MAX_MAT]  __attribute__((aligned(64)));   // 2048 B
static u32 g_rx_lu[2 * MAX_MAT] __attribute__((aligned(64)));   // 2048 B
static u32 g_tx_cfg[16]         __attribute__((aligned(64)));   //   64 B, 2 used
static u32 g_rx_status[16]      __attribute__((aligned(64)));   //   64 B, 3 used

double now_us(void)
{
    XTime t;
    XTime_GetTime(&t);
    return (double)t / ((double)COUNTS_PER_SECOND / 1000000.0);
}

int ip_is_idle(void) { return (int)XLup_accel_IsIdle(&g_ip); }

// ── SG ring setup ────────────────────────────────────────────────────────
// Pattern from EXAMPLES_SG/xaxidma_example_sg_poll.c (TxSetup/RxSetup).
// One BD per direction is enough: a full frame is 2*16*16*4 = 2048 B, far
// below the 2^26-1 byte per-BD limit implied by SG_LENGTH_WIDTH = 26.
static int ring_setup(XAxiDma_BdRing *ring, UINTPTR bd_base)
{
    XAxiDma_Bd tmpl;
    int status;

    XAxiDma_BdRingIntDisable(ring, XAXIDMA_IRQ_ALL_MASK);
    XAxiDma_BdRingSetCoalesce(ring, 1, 0);

    int bd_count = XAxiDma_BdRingCntCalc(XAXIDMA_BD_MINIMUM_ALIGNMENT, BD_SPACE_BYTES);

    status = XAxiDma_BdRingCreate(ring, bd_base, bd_base,
                                  XAXIDMA_BD_MINIMUM_ALIGNMENT, bd_count);
    if (status != XST_SUCCESS) {
        xil_printf("  BdRingCreate failed @0x%08x (%d)\r\n",
                   (unsigned)bd_base, status);
        return XST_FAILURE;
    }

    XAxiDma_BdClear(&tmpl);
    status = XAxiDma_BdRingClone(ring, &tmpl);
    if (status != XST_SUCCESS) {
        xil_printf("  BdRingClone failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    status = XAxiDma_BdRingStart(ring);
    if (status != XST_SUCCESS) {
        xil_printf("  BdRingStart failed (%d)\r\n", status);
        return XST_FAILURE;
    }
    return XST_SUCCESS;
}

static int init_dma0_sg(void)
{
    XAxiDma_Config *cfg = XAxiDma_LookupConfig(DMA0_BASE);
    if (!cfg) {
        xil_printf("DMA0: LookupConfig failed @0x%08x\r\n", (unsigned)DMA0_BASE);
        return XST_FAILURE;
    }
    if (XAxiDma_CfgInitialize(&g_dma0, cfg) != XST_SUCCESS) {
        xil_printf("DMA0: CfgInitialize failed\r\n");
        return XST_FAILURE;
    }
    if (!XAxiDma_HasSg(&g_dma0)) {
        xil_printf("DMA0: ERROR - not in SG mode (block design mismatch)\r\n");
        return XST_FAILURE;
    }

    if (ring_setup(XAxiDma_GetTxRing(&g_dma0), TX_BD_SPACE_BASE) != XST_SUCCESS) return XST_FAILURE;
    if (ring_setup(XAxiDma_GetRxRing(&g_dma0), RX_BD_SPACE_BASE) != XST_SUCCESS) return XST_FAILURE;

    xil_printf("DMA0: SG init OK (base=0x%08x, TX BD@0x%08x, RX BD@0x%08x)\r\n",
               (unsigned)DMA0_BASE, (unsigned)TX_BD_SPACE_BASE, (unsigned)RX_BD_SPACE_BASE);
    return XST_SUCCESS;
}

static int init_dma1_simple(void)
{
    XAxiDma_Config *cfg = XAxiDma_LookupConfig(DMA1_BASE);
    if (!cfg) {
        xil_printf("DMA1: LookupConfig failed @0x%08x\r\n", (unsigned)DMA1_BASE);
        return XST_FAILURE;
    }
    if (XAxiDma_CfgInitialize(&g_dma1, cfg) != XST_SUCCESS) {
        xil_printf("DMA1: CfgInitialize failed\r\n");
        return XST_FAILURE;
    }
    if (XAxiDma_HasSg(&g_dma1)) {
        xil_printf("DMA1: ERROR - in SG mode, expected simple\r\n");
        return XST_FAILURE;
    }

    XAxiDma_IntrDisable(&g_dma1, XAXIDMA_IRQ_ALL_MASK, XAXIDMA_DMA_TO_DEVICE);
    XAxiDma_IntrDisable(&g_dma1, XAXIDMA_IRQ_ALL_MASK, XAXIDMA_DEVICE_TO_DMA);

    xil_printf("DMA1: simple init OK (base=0x%08x)\r\n", (unsigned)DMA1_BASE);
    return XST_SUCCESS;
}

static int init_ip(void)
{
    if (XLup_accel_Initialize(&g_ip, IP_BASE) != XST_SUCCESS) {
        xil_printf("IP: Initialize failed @0x%08x\r\n", (unsigned)IP_BASE);
        return XST_FAILURE;
    }
    xil_printf("IP : lup_accel init OK (base=0x%08x, idle=%d)\r\n",
               (unsigned)IP_BASE, ip_is_idle());
    return XST_SUCCESS;
}

int hw_init(void)
{
    // The SG engine fetches descriptors over S_AXI_HP2 with no cache
    // coherency.  Map the BD region non-cacheable BEFORE creating the rings;
    // both rings sit in the same 1 MB TLB section.
    Xil_SetTlbAttributes(TX_BD_SPACE_BASE, MARK_UNCACHEABLE);
    Xil_SetTlbAttributes(RX_BD_SPACE_BASE, MARK_UNCACHEABLE);

    if (init_dma0_sg()     != XST_SUCCESS) return XST_FAILURE;
    if (init_dma1_simple() != XST_SUCCESS) return XST_FAILURE;
    if (init_ip()          != XST_SUCCESS) return XST_FAILURE;
    return XST_SUCCESS;
}

// ── Per-frame dispatch ───────────────────────────────────────────────────
//
// Ordering is load-bearing.  lup_accel is a DATAFLOW region whose store_lu
// stage writes PS_AWARE_out BEFORE LU_stream.  Both receive channels are
// therefore armed before ap_start and before a single word is pushed; the
// alternative is a stalled AXI-Stream handshake and a dead frame.
int run_frame(int n, float sing_eps,
              const double A_re[MAX_N][MAX_N], const double A_im[MAX_N][MAX_N],
              double LU_re[MAX_N][MAX_N], double LU_im[MAX_N][MAX_N],
              frame_result_t *status, dispatch_timing_t *timing)
{
    const int      nn      = n * n;
    const u32      bytes_a = (u32)BYTES_A(n);
    const u32      flush_a = ALIGN_UP64(bytes_a);
    XAxiDma_BdRing *tx_ring = XAxiDma_GetTxRing(&g_dma0);
    XAxiDma_BdRing *rx_ring = XAxiDma_GetRxRing(&g_dma0);
    XAxiDma_Bd     *bd;
    int             st;

    const double t0 = now_us();

    // ── 1. Pack: A_real block then A_imag block, row-major ───────────────
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            f32_bits re, im;
            re.f = (float)A_re[i][j];
            im.f = (float)A_im[i][j];
            g_tx_a[i * n + j]      = re.u;
            g_tx_a[nn + i * n + j] = im.u;
        }
    }
    // Config frame: n as a RAW uint32, sing_eps as f32 BITS.  Transposing
    // these two is the classic way to make the IP clamp n to 1 and hang.
    f32_bits eps; eps.f = sing_eps;
    g_tx_cfg[0] = (u32)n;
    g_tx_cfg[1] = eps.u;

    const double t1 = now_us();

    // ── 2. Cache maintenance ─────────────────────────────────────────────
    Xil_DCacheFlushRange((UINTPTR)g_tx_a,   flush_a);
    Xil_DCacheFlushRange((UINTPTR)g_tx_cfg, 64);
    Xil_DCacheInvalidateRange((UINTPTR)g_rx_lu,     flush_a);
    Xil_DCacheInvalidateRange((UINTPTR)g_rx_status, 64);

    const double t2 = now_us();

    // ── 3. Arm DMA0 S2MM (LU_stream) — SG ────────────────────────────────
    st = XAxiDma_BdRingAlloc(rx_ring, 1, &bd);
    if (st != XST_SUCCESS) { xil_printf("  RX BdRingAlloc failed (%d)\r\n", st); return XST_FAILURE; }
    XAxiDma_BdSetBufAddr(bd, (UINTPTR)g_rx_lu);
    XAxiDma_BdSetLength(bd, bytes_a, rx_ring->MaxTransferLen);
    XAxiDma_BdSetCtrl(bd, 0);
    XAxiDma_BdSetId(bd, (UINTPTR)g_rx_lu);
    st = XAxiDma_BdRingToHw(rx_ring, 1, bd);
    if (st != XST_SUCCESS) { xil_printf("  RX BdRingToHw failed (%d)\r\n", st); return XST_FAILURE; }

    // ── 4. Arm DMA1 S2MM (PS_AWARE_out) — simple ─────────────────────────
    st = XAxiDma_SimpleTransfer(&g_dma1, (UINTPTR)g_rx_status,
                                STATUS_BYTES, XAXIDMA_DEVICE_TO_DMA);
    if (st != XST_SUCCESS) { xil_printf("  DMA1 S2MM arm failed (%d)\r\n", st); return XST_FAILURE; }

    // ── 5. ap_start (no auto-restart: one pulse per frame) ───────────────
    XLup_accel_Start(&g_ip);

    // ── 6. Push Config_in (DMA1 MM2S) ────────────────────────────────────
    st = XAxiDma_SimpleTransfer(&g_dma1, (UINTPTR)g_tx_cfg,
                                CFG_BYTES, XAXIDMA_DMA_TO_DEVICE);
    if (st != XST_SUCCESS) { xil_printf("  DMA1 MM2S send failed (%d)\r\n", st); return XST_FAILURE; }

    // ── 7. Push A_stream (DMA0 MM2S) — TXSOF|TXEOF asserts TLAST ─────────
    st = XAxiDma_BdRingAlloc(tx_ring, 1, &bd);
    if (st != XST_SUCCESS) { xil_printf("  TX BdRingAlloc failed (%d)\r\n", st); return XST_FAILURE; }
    XAxiDma_BdSetBufAddr(bd, (UINTPTR)g_tx_a);
    XAxiDma_BdSetLength(bd, bytes_a, tx_ring->MaxTransferLen);
    XAxiDma_BdSetCtrl(bd, XAXIDMA_BD_CTRL_TXSOF_MASK | XAXIDMA_BD_CTRL_TXEOF_MASK);
    XAxiDma_BdSetId(bd, (UINTPTR)g_tx_a);
    st = XAxiDma_BdRingToHw(tx_ring, 1, bd);   // this launches the transfer
    if (st != XST_SUCCESS) { xil_printf("  TX BdRingToHw failed (%d)\r\n", st); return XST_FAILURE; }

    const double t3 = now_us();

    // ── 8. Poll for completion, bounded ──────────────────────────────────
    u32 spin;

    // DMA0 TX
    int done = 0;
    for (spin = 0; spin < POLL_TIMEOUT && !done; spin++)
        done = (XAxiDma_BdRingFromHw(tx_ring, XAXIDMA_ALL_BDS, &bd) > 0);
    if (!done) { xil_printf("  TIMEOUT: DMA0 MM2S (A_stream) never completed\r\n"); return XST_FAILURE; }
    XAxiDma_BdRingFree(tx_ring, 1, bd);

    // DMA0 RX
    done = 0;
    for (spin = 0; spin < POLL_TIMEOUT && !done; spin++)
        done = (XAxiDma_BdRingFromHw(rx_ring, XAXIDMA_ALL_BDS, &bd) > 0);
    if (!done) { xil_printf("  TIMEOUT: DMA0 S2MM (LU_stream) never completed\r\n"); return XST_FAILURE; }
    XAxiDma_BdRingFree(rx_ring, 1, bd);

    // DMA1 both directions
    for (spin = 0; spin < POLL_TIMEOUT && XAxiDma_Busy(&g_dma1, XAXIDMA_DMA_TO_DEVICE); spin++) { }
    if (spin >= POLL_TIMEOUT) { xil_printf("  TIMEOUT: DMA1 MM2S (Config_in)\r\n"); return XST_FAILURE; }

    for (spin = 0; spin < POLL_TIMEOUT && XAxiDma_Busy(&g_dma1, XAXIDMA_DEVICE_TO_DMA); spin++) { }
    if (spin >= POLL_TIMEOUT) { xil_printf("  TIMEOUT: DMA1 S2MM (PS_AWARE_out)\r\n"); return XST_FAILURE; }

    // Read ap_done to clear it, so the next ap_start is accepted.  Reaching
    // here means both DMAs drained, so ap_done is expected imminently; a
    // timeout would mean the ap_ctrl handshake is broken, not the data path.
    for (spin = 0; spin < POLL_TIMEOUT && !XLup_accel_IsDone(&g_ip); spin++) { }
    if (spin >= POLL_TIMEOUT) {
        xil_printf("  TIMEOUT: lup_accel ap_done never asserted\r\n");
        return XST_FAILURE;
    }

    const double t4 = now_us();

    // ── 9. Invalidate and unpack ─────────────────────────────────────────
    Xil_DCacheInvalidateRange((UINTPTR)g_rx_lu,     flush_a);
    Xil_DCacheInvalidateRange((UINTPTR)g_rx_status, 64);

    for (int i = 0; i < MAX_N; i++)
        for (int j = 0; j < MAX_N; j++) { LU_re[i][j] = 0.0; LU_im[i][j] = 0.0; }

    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            f32_bits re, im;
            re.u = g_rx_lu[i * n + j];
            im.u = g_rx_lu[nn + i * n + j];
            LU_re[i][j] = (double)re.f;
            LU_im[i][j] = (double)im.f;
        }
    }

    f32_bits umin, umax;
    umin.u = g_rx_status[0];
    umax.u = g_rx_status[1];
    status->u_min_sq  = umin.f;
    status->u_max_sq  = umax.f;
    status->sing_flag = g_rx_status[2];

    const double t5 = now_us();

    timing->t_pack    = t1 - t0;
    timing->t_flush   = t2 - t1;
    timing->t_trigger = t3 - t2;
    timing->t_poll    = t4 - t3;
    timing->t_wall    = t5 - t0;

    return XST_SUCCESS;
}

#endif // !HOST_TEST
