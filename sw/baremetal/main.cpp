// =========================================================================
// main.cpp — lup_accel bring-up, rigorous on-target verification, benchmark.
//
// Target: PYNQ-Z2 (Zynq-7000, ps7_cortexa9_0), standalone.
// Console: ARM DCC over JTAG (this platform has no PS UART).
//
// Flow:
//   1. Bring up DMA0 (SG), DMA1 (simple), lup_accel.
//   2. Correctness sweep — every matrix family x every edge order, then a
//      randomized campaign.  Each frame is verified against an on-target
//      double-precision golden LU (see golden_lu in main_fns.cpp).
//   3. Throughput benchmark on the healthy family.
//   4. Dashboard: per-family pass/fail + worst-case error per metric.
//
// Structured after EXAMPLES_SG/production06_main.cpp (the prior QR/MVDR
// production host) and lup_accel_tb_rigorous.inc (the HLS testbench).
// =========================================================================

#include "main.hpp"

// ── Campaign sizing ──────────────────────────────────────────────────────
// Edge orders lifted from the HLS TB's EDGE_N: smallest legal, odd, powers,
// prime, and the MAX_N capacity bound.
static const int EDGE_N[]   = { 2, 3, 5, 8, 13, 16 };
#define N_EDGE              (int)(sizeof(EDGE_N) / sizeof(EDGE_N[0]))

#define N_RANDOM            64          // randomized frames after the sweep
#define BENCH_WARMUP        5
#define BENCH_FRAMES        200
#define BENCH_N             16          // benchmark at full capacity
#define RNG_SEED            0x5EED1234u

// ── Working matrices (static: the linker script gives us an 8 KB stack) ──
static double g_A_re[MAX_N][MAX_N], g_A_im[MAX_N][MAX_N];   // input
static double g_D_re[MAX_N][MAX_N], g_D_im[MAX_N][MAX_N];   // DUT   (hardware)
static double g_G_re[MAX_N][MAX_N], g_G_im[MAX_N][MAX_N];   // golden (double)

// ── Per-family tallies ───────────────────────────────────────────────────
typedef struct {
    int frames;
    int pass;
    int fail;
} tally_t;

static tally_t g_tally[FAM_COUNT];

// ── Error statistics across all numeric-profile frames ───────────────────
static Stat g_recon, g_elem, g_det, g_solve, g_cond;

// =========================================================================
// Verify one frame end-to-end.
//   returns  1 = pass
//            0 = numeric/protocol failure (hardware still healthy, go on)
//           -1 = dispatch error or timeout -> FATAL
//
// A timeout leaves a descriptor posted to the SG ring and the IP mid-frame,
// so the hardware state is indeterminate.  Continuing would emit a storm of
// meaningless failures and bury the one real error, so the caller aborts.
// =========================================================================
#define FRAME_FATAL (-1)

static int verify_frame(family_t fam, int n, rng_t *rng, int verbose)
{
    const Profile prof = family_profile(fam);
    frame_result_t   status;
    dispatch_timing_t tm;
    char b1[FMT_SCI_LEN], b2[FMT_SCI_LEN];

    gen_matrix(fam, rng, n, g_A_re, g_A_im);

    if (run_frame(n, SING_EPS, g_A_re, g_A_im, g_D_re, g_D_im, &status, &tm) != XST_SUCCESS) {
        xil_printf("  [%s n=%2d] FATAL: frame dispatch error/timeout\r\n",
                   family_name(fam), n);
        return FRAME_FATAL;
    }

    int ok = 1;

    // ── Always: finiteness ───────────────────────────────────────────────
    if (!check_finite(n, g_D_re, g_D_im)) {
        xil_printf("  [%s n=%2d] FAIL: non-finite value in LU_stream\r\n",
                   family_name(fam), n);
        ok = 0;
    }

    // ── Always: condition side-channel protocol sanity ───────────────────
    if (status.u_max_sq < status.u_min_sq) {
        xil_printf("  [%s n=%2d] FAIL: u_max_sq < u_min_sq (%s < %s)\r\n",
                   family_name(fam), n,
                   fmt_sci((double)status.u_max_sq, b1),
                   fmt_sci((double)status.u_min_sq, b2));
        ok = 0;
    }

    // ── Always: sing_flag must match the family's expectation ────────────
    if ((int)status.sing_flag != prof.expect_flag) {
        xil_printf("  [%s n=%2d] FAIL: sing_flag=%d expected %d (u_min_sq=%s)\r\n",
                   family_name(fam), n, (int)status.sing_flag, prof.expect_flag,
                   fmt_sci((double)status.u_min_sq, b1));
        ok = 0;
    }

    // ── Numeric suite: healthy families only ─────────────────────────────
    if (prof.numeric) {
        golden_lu(n, g_A_re, g_A_im, g_G_re, g_G_im);

        const double e_recon = err_reconstruct(n, g_A_re, g_A_im, g_D_re, g_D_im);
        const double e_elem  = err_elementwise(n, g_D_re, g_D_im, g_G_re, g_G_im);
        const double e_det   = err_determinant(n, g_D_re, g_D_im, g_G_re, g_G_im);
        const double e_solve = err_solve(n, g_A_re, g_A_im, g_D_re, g_D_im);
        const double e_cond  = err_condition(n, g_D_re, g_D_im, &status);

        stat_add(&g_recon, e_recon);
        stat_add(&g_elem,  e_elem);
        stat_add(&g_det,   e_det);
        stat_add(&g_solve, e_solve);
        stat_add(&g_cond,  e_cond);

        if (e_recon > prof.tol_recon) {
            xil_printf("  [%s n=%2d] FAIL recon : %s > %s\r\n", family_name(fam), n,
                       fmt_sci(e_recon, b1), fmt_sci(prof.tol_recon, b2));
            ok = 0;
        }
        if (e_elem > prof.tol_elem) {
            xil_printf("  [%s n=%2d] FAIL elem  : %s > %s\r\n", family_name(fam), n,
                       fmt_sci(e_elem, b1), fmt_sci(prof.tol_elem, b2));
            ok = 0;
        }
        if (e_det > prof.tol_det) {
            xil_printf("  [%s n=%2d] FAIL det   : %s > %s\r\n", family_name(fam), n,
                       fmt_sci(e_det, b1), fmt_sci(prof.tol_det, b2));
            ok = 0;
        }
        if (e_solve > prof.tol_solve) {
            xil_printf("  [%s n=%2d] FAIL solve : %s > %s\r\n", family_name(fam), n,
                       fmt_sci(e_solve, b1), fmt_sci(prof.tol_solve, b2));
            ok = 0;
        }
        if (e_cond > prof.tol_cond) {
            xil_printf("  [%s n=%2d] FAIL cond  : %s > %s\r\n", family_name(fam), n,
                       fmt_sci(e_cond, b1), fmt_sci(prof.tol_cond, b2));
            ok = 0;
        }

        if (verbose && ok) {
            xil_printf("  [%s n=%2d] ok  recon=%s solve=%s\r\n",
                       family_name(fam), n, fmt_sci(e_recon, b1), fmt_sci(e_solve, b2));
        }
    } else if (verbose && ok) {
        xil_printf("  [%s n=%2d] ok  flag=%d u_min_sq=%s\r\n",
                   family_name(fam), n, (int)status.sing_flag,
                   fmt_sci((double)status.u_min_sq, b1));
    }

    g_tally[fam].frames++;
    if (ok) g_tally[fam].pass++; else g_tally[fam].fail++;
    return ok;
}

// =========================================================================
// Throughput benchmark — healthy family, full-capacity order.
// =========================================================================
static void benchmark(rng_t *rng)
{
    frame_result_t    status;
    dispatch_timing_t tm;
    char b1[FMT_SCI_LEN];

    xil_printf("\r\n-- BENCHMARK: %s, n=%d, %d frames --\r\n",
               family_name(FAM_DOMINANT), BENCH_N, BENCH_FRAMES);

    gen_matrix(FAM_DOMINANT, rng, BENCH_N, g_A_re, g_A_im);

    for (int i = 0; i < BENCH_WARMUP; i++) {
        if (run_frame(BENCH_N, SING_EPS, g_A_re, g_A_im, g_D_re, g_D_im,
                      &status, &tm) != XST_SUCCESS) {
            xil_printf("  warmup frame failed - benchmark aborted\r\n");
            return;
        }
    }

    double sum_pack = 0, sum_flush = 0, sum_trigger = 0, sum_poll = 0, sum_wall = 0;
    double sum_pingpong = 0;   // model: max(t_prep, t_dut) per frame

    const double t_start = now_us();
    for (int i = 0; i < BENCH_FRAMES; i++) {
        if (run_frame(BENCH_N, SING_EPS, g_A_re, g_A_im, g_D_re, g_D_im,
                      &status, &tm) != XST_SUCCESS) {
            xil_printf("  frame %d failed - benchmark aborted\r\n", i);
            return;
        }
        sum_pack    += tm.t_pack;
        sum_flush   += tm.t_flush;
        sum_trigger += tm.t_trigger;
        sum_poll    += tm.t_poll;
        sum_wall    += tm.t_wall;

        // Ping-pong DDR double-buffer ACCOUNTING MODEL (as in the HLS TB):
        // with two buffers the PS prepares frame k+1 while the IP consumes
        // frame k, so the schedule cost is max(t_prep, t_dut) rather than
        // their sum.  This is a projection from measured serial timings,
        // NOT a measurement of an overlapped implementation.
        const double t_prep = tm.t_pack + tm.t_flush;
        const double t_dut  = tm.t_trigger + tm.t_poll;
        sum_pingpong += (t_prep > t_dut) ? t_prep : t_dut;
    }
    const double t_end = now_us();

    const double elapsed_s  = (t_end - t_start) / 1e6;
    const double frames_ps  = (double)BENCH_FRAMES / elapsed_s;
    const double mean_wall  = sum_wall / BENCH_FRAMES;

    // Complex LU flop count ~ (8/3) n^3
    const double n3     = (double)BENCH_N * BENCH_N * BENCH_N;
    const double flops  = (8.0 / 3.0) * n3;
    const double gflops = (flops * frames_ps) / 1e9;

    const double pp_mean    = sum_pingpong / BENCH_FRAMES;
    const double pp_frames  = (pp_mean > 0.0) ? (1e6 / pp_mean) : 0.0;

    xil_printf("  mean wall     : %s us\r\n", fmt_sci(mean_wall, b1));
    xil_printf("    t_pack      : %s us\r\n", fmt_sci(sum_pack / BENCH_FRAMES, b1));
    xil_printf("    t_flush     : %s us\r\n", fmt_sci(sum_flush / BENCH_FRAMES, b1));
    xil_printf("    t_trigger   : %s us\r\n", fmt_sci(sum_trigger / BENCH_FRAMES, b1));
    xil_printf("    t_poll      : %s us\r\n", fmt_sci(sum_poll / BENCH_FRAMES, b1));
    xil_printf("  frames/s      : %s\r\n", fmt_sci(frames_ps, b1));
    xil_printf("  GFLOPS        : %s\r\n", fmt_sci(gflops, b1));
    xil_printf("  ping-pong model (projected, not measured):\r\n");
    xil_printf("    mean sched  : %s us  -> %s frames/s\r\n",
               fmt_sci(pp_mean, b1), fmt_sci(pp_frames, b1));
}

// =========================================================================
// Dashboard
// =========================================================================
static void print_stat(const char *label, const Stat *s)
{
    char b1[FMT_SCI_LEN], b2[FMT_SCI_LEN];
    if (s->count == 0) {
        xil_printf("  %s : (no samples)\r\n", label);
        return;
    }
    xil_printf("  %s : max=%s rms=%s\r\n", label,
               fmt_sci(s->max, b1), fmt_sci(stat_rms(s), b2));
}

// =========================================================================
int main(void)
{
    rng_t rng;
    int   total_pass = 0, total_fail = 0;

    xil_printf("\r\n");
    xil_printf("============================================================\r\n");
    xil_printf("  lup_accel - baremetal driver + rigorous on-target suite\r\n");
    xil_printf("  PYNQ-Z2 | Cortex-A9 | DMA0 SG + DMA1 simple | MAX_N=%d\r\n", MAX_N);
    xil_printf("============================================================\r\n\r\n");

    // The xiltimer API exposes no XTime_SetTime; the counter free-runs from
    // reset and we only ever take differences, so no zeroing is needed.

    if (hw_init() != XST_SUCCESS) {
        xil_printf("\r\nFATAL: hardware init failed\r\n");
        return -1;
    }
    if (!ip_is_idle()) {
        xil_printf("WARNING: lup_accel not idle after init\r\n");
    }
    xil_printf("\r\n");

    for (int f = 0; f < FAM_COUNT; f++) {
        g_tally[f].frames = g_tally[f].pass = g_tally[f].fail = 0;
    }
    stat_init(&g_recon); stat_init(&g_elem); stat_init(&g_det);
    stat_init(&g_solve); stat_init(&g_cond);

    rng_seed(&rng, RNG_SEED);

    int fatal = 0;

    // ── Sweep: every family x every edge order ───────────────────────────
    xil_printf("-- SWEEP: %d families x %d edge orders --\r\n", (int)FAM_COUNT, N_EDGE);
    for (int f = 0; f < FAM_COUNT && !fatal; f++) {
        for (int e = 0; e < N_EDGE && !fatal; e++) {
            const int r = verify_frame((family_t)f, EDGE_N[e], &rng, 0);
            if      (r == FRAME_FATAL) fatal = 1;
            else if (r)                total_pass++;
            else                       total_fail++;
        }
    }
    if (!fatal) xil_printf("  sweep done: %d pass, %d fail\r\n", total_pass, total_fail);

    // ── Randomized campaign: random family, random order in [2, MAX_N] ───
    if (!fatal) {
        xil_printf("\r\n-- RANDOM CAMPAIGN: %d frames --\r\n", N_RANDOM);
        int rp = 0, rf = 0;
        for (int i = 0; i < N_RANDOM && !fatal; i++) {
            const family_t fam = (family_t)(rng_u32(&rng) % (u32)FAM_COUNT);
            const int      n   = 2 + (int)(rng_u32(&rng) % (u32)(MAX_N - 1));  // [2,16]
            const int      r   = verify_frame(fam, n, &rng, 0);
            if      (r == FRAME_FATAL) fatal = 1;
            else if (r)                { rp++; total_pass++; }
            else                       { rf++; total_fail++; }
        }
        if (!fatal) xil_printf("  random done: %d pass, %d fail\r\n", rp, rf);
    }

    // ── Benchmark (skipped if the data path is already known broken) ─────
    if (!fatal) benchmark(&rng);
    else xil_printf("\r\n-- BENCHMARK SKIPPED: data path is in an indeterminate state --\r\n");

    // ── Dashboard ────────────────────────────────────────────────────────
    xil_printf("\r\n-- PER-FAMILY RESULTS --\r\n");
    for (int f = 0; f < FAM_COUNT; f++) {
        xil_printf("  %s : %3d/%3d %s\r\n",
                   family_name((family_t)f),
                   g_tally[f].pass, g_tally[f].frames,
                   (g_tally[f].fail == 0) ? "PASS" : "FAIL");
    }

    xil_printf("\r\n-- ERROR STATISTICS (numeric-profile frames) --\r\n");
    print_stat("reconstruct |LU-A|/|A|", &g_recon);
    print_stat("elementwise vs golden ", &g_elem);
    print_stat("determinant rel.      ", &g_det);
    print_stat("solve residual        ", &g_solve);
    print_stat("condition side-channel", &g_cond);

    xil_printf("\r\n============================================================\r\n");
    if (fatal) {
        xil_printf("  ABORTED: dispatch error/timeout after %d pass, %d fail\r\n",
                   total_pass, total_fail);
        xil_printf("  Suspect the S2MM arming order (see the DATAFLOW note in\r\n");
        xil_printf("  main.hpp) or the BD-ring cache attributes.\r\n");
    } else {
        xil_printf("  TOTAL: %d pass, %d fail  ->  %s\r\n",
                   total_pass, total_fail, (total_fail == 0) ? "ALL PASS" : "FAILURE");
    }
    xil_printf("============================================================\r\n");

    return (!fatal && total_fail == 0) ? 0 : 1;
}
