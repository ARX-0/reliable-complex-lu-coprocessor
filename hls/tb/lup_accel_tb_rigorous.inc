// Eigen — verification only, never synthesized.  System install at
// /usr/include/eigen3 (header-only, no extra compiler flags needed).
// MUST be included BEFORE lup_accel_main.hpp (house rule: project headers
// may define bare macros that clobber Eigen template parameters).
#include <eigen3/Eigen/Dense>

#include "lup_accel_main.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstring>
#include <functional>
#include <random>
#include <string>
#include <vector>

// =========================================================================
//  Rigorous testbench for lup_accel — parameterizable (runtime n),
//  reliability-aware complex LUP coprocessor.
//
//  Golden reference: Eigen in DOUBLE precision, everywhere.
//
//  New coverage vs the LU_Phase_1 TB:
//    - variable-n sweep: edge families at n in {2,3,5,8,13,16}, bulk
//      campaigns draw n uniformly in [2,16] per sample; frame/TLAST
//      checks use the runtime 2*n*n length
//    - condition side-channel: u_min_sq/u_max_sq vs the U diagonal
//      (double), sing_flag correctness per family (all-zero and
//      tiny-pivot families MUST flag; healthy families must NOT)
//    - MVDR application demo: adaptive weights w = R^-1 s / (s^H R^-1 s)
//      from the DUT's factors vs Eigen's solve
//    - system-level DDR ping-pong model: per-frame t_prep vs t_dut,
//      pipeline-efficiency metrics in the dashboard
//
//  Output discipline: silent on pass, full detail on failure, elaborate
//  error-statistics dashboard at the end.  main() returns 0 only if every
//  sample passed (build-script csim/cosim contract).
// =========================================================================

// Bulk sample count per randomized family.  csim handles thousands in
// seconds; for RTL cosim (build LU_Phase_2 -cosim) drop this to ~2 or the
// simulation will take hours (each sample is an up-to-512-word frame).
#define TB_BULK_SAMPLES 1000

// Near-singular threshold sent in the Config_in frame with every sample.
// Healthy test matrices keep min|u_kk|^2 well above this; the all-zero
// and tiny-pivot families fall below it and must raise sing_flag.
#define TB_SING_EPS 1e-12f

typedef std::complex<double> cd;
typedef Eigen::MatrixXcd     MatC;
typedef Eigen::VectorXcd     VecC;

// ── Stream helpers ─────────────────────────────────────────────────────────
static void stream_push(STREAM &s, float val, int last_flag)
{
    stream_word sw;
    f32_bits tx;
    tx.f    = val;
    sw.data = tx.u;
    sw.keep = 0xF;
    sw.strb = 0xF;
    sw.last = last_flag;
    sw.dest = 0;
    s.write(sw);
}

// Raw uint32 word (no float bit-cast) — for the Config_in n word
static void stream_push_u32(STREAM &s, unsigned int val, int last_flag)
{
    stream_word sw;
    sw.data = val;
    sw.keep = 0xF;
    sw.strb = 0xF;
    sw.last = last_flag;
    sw.dest = 0;
    s.write(sw);
}

// Config_in frame: word 0 = n (uint32), word 1 = sing_eps (f32 bits, TLAST)
static void push_config(STREAM &s, int n, float sing_eps)
{
    stream_push_u32(s, (unsigned int)n, 0);
    stream_push(s, sing_eps, 1);
}

// ── Global protocol / robustness counters ─────────────────────────────────
struct ProtoCounters {
    long input_residue  = 0;   // input stream not fully consumed
    long word_count     = 0;   // output frame != 2*n*n words
    long tlast          = 0;   // TLAST wrong position / missing
    long dest           = 0;   // dest != 0 on an output word
    long keepstrb       = 0;   // keep/strb != 0xF on an output word
    long nan_inf        = 0;   // non-finite output values
    long eig_skipped    = 0;   // Eigen P != I, element match not applicable
    long flag_false_pos = 0;   // sing_flag = 1 on a healthy frame
    long flag_false_neg = 0;   // sing_flag = 0 on a singular frame
    long flag_expected  = 0;   // frames where sing_flag = 1 was required
    long flag_fired_ok  = 0;   // ... and it did fire
};
static ProtoCounters g_proto;

// ── PS_AWARE_out drain — 3-word condition frame with protocol checks ──────
//    word 0 = u_min_sq (f32), word 1 = u_max_sq (f32),
//    word 2 = sing_flag (uint32, TLAST).  Also verifies Config_in was
//    fully consumed (its residue counts as input_residue).
static void drain_status(STREAM &Config_in, STREAM &PS_AWARE_out,
                         float &umin, float &umax, int &flag)
{
    if (!Config_in.empty()) {
        ++g_proto.input_residue;
        while (!Config_in.empty()) Config_in.read();
    }

    int words = 0;
    while (!PS_AWARE_out.empty() && words < 8) {
        stream_word sw = PS_AWARE_out.read();
        if (words == 0) { f32_bits rx; rx.u = sw.data; umin = rx.f; }
        if (words == 1) { f32_bits rx; rx.u = sw.data; umax = rx.f; }
        if (words == 2) { flag = (int)sw.data; }
        if (sw.last != ((words == 2) ? 1 : 0)) ++g_proto.tlast;
        if (sw.dest != 0)                      ++g_proto.dest;
        if (sw.keep != 0xF || sw.strb != 0xF)  ++g_proto.keepstrb;
        ++words;
    }
    if (words != 3) ++g_proto.word_count;
}

// ── Per-family check/tolerance profile ─────────────────────────────────────
struct Profile {
    bool   recon = true,  det = true,  solve = true,  eig = true;
    bool   mvdr  = false;
    int    expect_flag = 0;    // required sing_flag value for this family
    double tol_recon = 1e-4;   // max|L·U−A| / max|A|
    double tol_det   = 1e-3;   // relative determinant error
    double tol_solve = 1e-4;   // relative residual ||A·x−b|| / ||b||
    double tol_eig   = 1e-4;   // max|L−L_e|  and  max|U−U_e|/max|A|
    double tol_cond  = 1e-5;   // u_min/u_max vs U-diagonal (relative)
    double tol_mvdr  = 1e-4;   // MVDR weight-vector relative error
};

// Robustness-only profile: finite + protocol + cond-flag, no numeric checks.
static Profile robust_only(int expect_flag)
{
    Profile p;
    p.recon = p.det = p.solve = p.eig = false;
    p.expect_flag = expect_flag;
    return p;
}

// Exact-path profile: the elimination performs no rounding for this input.
static Profile exact_path()
{
    Profile p;
    p.tol_recon = p.tol_eig = 1e-9;
    p.tol_det   = 1e-9;
    p.tol_solve = 1e-9;
    return p;
}

// ── One metric series: vector + summary statistics ─────────────────────────
struct Stat {
    std::vector<double> v;
    void add(double x) { v.push_back(x); }
    bool empty() const { return v.empty(); }
    double vmax() const { return *std::max_element(v.begin(), v.end()); }
    double vmin() const { return *std::min_element(v.begin(), v.end()); }
    double rms() const {
        double s = 0.0;
        for (double x : v) s += x * x;
        return std::sqrt(s / (double)v.size());
    }
    double pct(double q) const {          // q in [0,1], nearest-rank
        std::vector<double> c(v);
        std::sort(c.begin(), c.end());
        size_t idx = (size_t)(q * (double)(c.size() - 1) + 0.5);
        return c[idx];
    }
};

// Metric series aggregated across all samples (for the dashboard).
struct GlobalStats {
    Stat recon, det, solve, xdiff, eigL, eigU, cond, mvdr, kappa;
} g_stats;

// Ping-pong DDR double-buffer model accumulators (microseconds).
struct PingPong {
    double prep_sum = 0.0;   // Σ t_prep      (PS fills buf_B)
    double dut_sum  = 0.0;   // Σ t_dut       (IP consumes buf_A)
    double max_sum  = 0.0;   // Σ max(t_prep, t_dut)  = ping-pong schedule
    long   frames   = 0;
} g_pp;

// Worst reconstruction offender.
struct Worst {
    double      val = -1.0;
    double      tol = 0.0;
    std::string family;
    int         index = 0, n = 0;
} g_worst;

// ── Per-family bookkeeping ─────────────────────────────────────────────────
struct FamilyResult {
    std::string id, name;
    int  n = 0, pass = 0, fail = 0;
    int  n_min = 99, n_max = 0;          // matrix orders exercised
    Stat recon;                          // recon_rel per sample (when checked)
};

// ── Family definition ──────────────────────────────────────────────────────
// gen(sample, n, A_re, A_im): fill the n×n region (rest unused)
typedef std::function<void(int, int, float[MAX_N][MAX_N], float[MAX_N][MAX_N])> Generator;
typedef std::function<int(int)> NPicker;

struct Family {
    const char *id;
    const char *name;
    int         count;
    Profile     prof;
    NPicker     n_of;
    Generator   gen;
};

// Edge families sweep these matrix orders (one sample per order).
static const int EDGE_N[6] = {2, 3, 5, 8, 13, 16};
static int edge_n(int s) { return EDGE_N[s % 6]; }

// =========================================================================
//  Generators (n×n region; full array zeroed first for determinism)
// =========================================================================

static void gen_zero(float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N])
{
    std::memset(A_re, 0, sizeof(float) * MAX_N * MAX_N);
    std::memset(A_im, 0, sizeof(float) * MAX_N * MAX_N);
}

// Random diagonally-dominant complex matrix (order n).
//   ratio     : |diag| = ratio × Σ_row |off-diag|   (row dominance margin)
//   real_only : zero imaginary parts everywhere
static void gen_dominant(std::mt19937 &rng, int n,
                         float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N],
                         double ratio, bool real_only)
{
    gen_zero(A_re, A_im);
    std::uniform_real_distribution<double> mag(0.0, 1.0);
    std::uniform_real_distribution<double> phase(0.0, 2.0 * M_PI);
    const double off_scale = 0.9 / (double)n;

    for (int i = 0; i < n; i++) {
        double row_sum = 0.0;
        for (int j = 0; j < n; j++) {
            if (i == j) continue;
            double m  = off_scale * mag(rng);
            double ph = real_only ? 0.0 : phase(rng);
            A_re[i][j] = (float)(m * std::cos(ph));
            A_im[i][j] = (float)(m * std::sin(ph));
            row_sum   += std::hypot((double)A_re[i][j], (double)A_im[i][j]);
        }
        double dmag = ratio * std::max(row_sum, 0.05);
        double dph  = real_only ? 0.0 : phase(rng);
        A_re[i][i] = (float)(dmag * std::cos(dph));
        A_im[i][i] = (float)(dmag * std::sin(dph));
    }
}

// Hermitian positive-definite covariance:  R = (1/K)·B·Bᴴ + λI,
// normalized to max element magnitude ≈ 1 (the RF beamforming use-case).
static void gen_covariance(std::mt19937 &rng, int n,
                           float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N])
{
    gen_zero(A_re, A_im);
    const int K = 2 * n;
    std::normal_distribution<double> g(0.0, 1.0);

    MatC B(n, K);
    for (int i = 0; i < n; i++)
        for (int k = 0; k < K; k++)
            B(i, k) = cd(g(rng), g(rng));

    MatC A = (B * B.adjoint()) / (double)K + 0.5 * MatC::Identity(n, n);
    double scale = A.cwiseAbs().maxCoeff();
    A /= scale;

    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++) {
            A_re[i][j] = (float)A(i, j).real();
            A_im[i][j] = (float)A(i, j).imag();
        }
}

// =========================================================================
//  Substitution solver (double precision, DUT's L and U, order n)
// =========================================================================

static VecC lu_substitute(const MatC &L, const MatC &U, const VecC &b, int n)
{
    VecC y(n), x(n);
    for (int i = 0; i < n; i++) {           // L·y = b   (unit lower)
        cd s = b(i);
        for (int j = 0; j < i; j++) s -= L(i, j) * y(j);
        y(i) = s;
    }
    for (int i = n - 1; i >= 0; i--) {      // U·x = y
        cd s = y(i);
        for (int j = i + 1; j < n; j++) s -= U(i, j) * x(j);
        x(i) = s / U(i, i);
    }
    return x;
}

// =========================================================================
//  Frame prep (timed as the PS "fill buf_B" phase of the ping-pong model)
// =========================================================================

static void prep_frame(STREAM &A_stream, const float A_re[MAX_N][MAX_N],
                       const float A_im[MAX_N][MAX_N], int n)
{
    const int nn = n * n;
    for (int i = 0; i < nn; i++)
        stream_push(A_stream, A_re[i / n][i % n], 0);
    for (int i = 0; i < nn; i++)
        stream_push(A_stream, A_im[i / n][i % n], (i == nn - 1) ? 1 : 0);
}

// =========================================================================
//  Verify one already-run sample.  Returns true on pass.
// =========================================================================

static bool verify_sample(const Family &fam, int sample, int n,
                          STREAM &A_stream, STREAM &LU_stream,
                          const float A_re[MAX_N][MAX_N],
                          const float A_im[MAX_N][MAX_N],
                          float umin, float umax, int flag,
                          FamilyResult &fr, std::mt19937 &solve_rng)
{
    const Profile &p = fam.prof;
    const int nn = n * n;
    bool ok = true;
    std::string why;
    char buf[256];

    if (!A_stream.empty()) {
        ++g_proto.input_residue;
        ok = false;
        why += "  input stream not fully consumed\n";
        while (!A_stream.empty()) A_stream.read();   // clear for next sample
    }

    // ── Drain output with full word-level protocol inspection ──────────────
    float LU_re[MAX_N][MAX_N], LU_im[MAX_N][MAX_N];
    std::memset(LU_re, 0, sizeof(LU_re));
    std::memset(LU_im, 0, sizeof(LU_im));

    int  words = 0;
    long tlast_errs = 0, dest_errs = 0, ks_errs = 0;
    while (!LU_stream.empty() && words < 2 * nn + 8) {
        stream_word sw = LU_stream.read();
        if (words < 2 * nn) {
            f32_bits rx;
            rx.u = sw.data;
            int idx = words % nn;
            if (words < nn) LU_re[idx / n][idx % n] = rx.f;
            else            LU_im[idx / n][idx % n] = rx.f;
        }
        int want_last = (words == 2 * nn - 1) ? 1 : 0;
        if (sw.last != want_last)      ++tlast_errs;
        if (sw.dest != 0)              ++dest_errs;
        if (sw.keep.to_int() != 0xF ||
            sw.strb.to_int() != 0xF)   ++ks_errs;
        ++words;
    }

    if (words != 2 * nn) {
        ++g_proto.word_count;
        ok = false;
        snprintf(buf, sizeof buf, "  output frame is %d words, expected %d (n=%d)\n",
                 words, 2 * nn, n);
        why += buf;
    }
    if (tlast_errs) { g_proto.tlast    += tlast_errs; ok = false; why += "  TLAST position error\n"; }
    if (dest_errs)  { g_proto.dest     += dest_errs;  ok = false; why += "  dest != 0 on output\n"; }
    if (ks_errs)    { g_proto.keepstrb += ks_errs;    ok = false; why += "  keep/strb != 0xF on output\n"; }

    // ── Finiteness (always checked) ────────────────────────────────────────
    long nonfinite = 0;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++)
            if (!std::isfinite(LU_re[i][j]) || !std::isfinite(LU_im[i][j]))
                ++nonfinite;
    if (!std::isfinite(umin) || !std::isfinite(umax)) ++nonfinite;
    if (nonfinite) {
        g_proto.nan_inf += nonfinite;
        ok = false;
        snprintf(buf, sizeof buf, "  %ld non-finite output values\n", nonfinite);
        why += buf;
    }

    // ── Build Eigen views (double) of input and unpacked DUT output ────────
    MatC A(n, n), L(n, n), U(n, n);
    L.setZero();
    U.setZero();
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            A(i, j) = cd((double)A_re[i][j], (double)A_im[i][j]);
            cd lu   = cd((double)LU_re[i][j], (double)LU_im[i][j]);
            if (i > j) L(i, j) = lu;      // strict lower = L
            else       U(i, j) = lu;      // diag + upper = U
        }
        L(i, i) = cd(1.0, 0.0);           // unit diagonal (implied)
    }

    double maxA = A.cwiseAbs().maxCoeff();
    double den  = (maxA > 0.0) ? maxA : 1.0;   // absolute for the zero matrix

    // ── Condition side-channel: consistency + flag correctness ─────────────
    if (nonfinite == 0) {
        double ref_min = 1e308, ref_max = 0.0;
        for (int k = 0; k < n; k++) {
            double ms = std::norm(U(k, k));
            ref_min = std::min(ref_min, ms);
            ref_max = std::max(ref_max, ms);
        }
        double emin = std::abs((double)umin - ref_min) / std::max(ref_min, 1e-300);
        double emax = std::abs((double)umax - ref_max) / std::max(ref_max, 1e-300);
        if (ref_min == 0.0) emin = std::abs((double)umin);
        if (ref_max == 0.0) emax = std::abs((double)umax);
        double econd = std::max(emin, emax);
        g_stats.cond.add(econd);
        if (econd > p.tol_cond) {
            ok = false;
            snprintf(buf, sizeof buf,
                     "  cond: u_min/u_max vs U diag rel err = %.3e (tol %.1e)\n",
                     econd, p.tol_cond);
            why += buf;
        }
        if (umin > 0.0f)
            g_stats.kappa.add(std::sqrt((double)umax / (double)umin));

        if (p.expect_flag) ++g_proto.flag_expected;
        if (flag != p.expect_flag) {
            ok = false;
            if (p.expect_flag) ++g_proto.flag_false_neg;
            else               ++g_proto.flag_false_pos;
            snprintf(buf, sizeof buf,
                     "  sing_flag = %d, expected %d (u_min_sq = %.3e, eps = %.1e)\n",
                     flag, p.expect_flag, (double)umin, (double)TB_SING_EPS);
            why += buf;
        } else if (p.expect_flag) {
            ++g_proto.flag_fired_ok;
        }
    }

    // ── Check: reconstruction  L·U ≈ A  (Eigen matmul golden) ──────────────
    if (p.recon && nonfinite == 0) {
        double err = (L * U - A).cwiseAbs().maxCoeff() / den;
        g_stats.recon.add(err);
        fr.recon.add(err);
        if (err > g_worst.val) {
            g_worst.val    = err;
            g_worst.tol    = p.tol_recon;
            g_worst.family = fam.id;
            g_worst.index  = sample;
            g_worst.n      = n;
        }
        if (err > p.tol_recon) {
            ok = false;
            snprintf(buf, sizeof buf,
                     "  recon: max|L*U-A|/max|A| = %.3e (tol %.1e)\n",
                     err, p.tol_recon);
            why += buf;
        }
    }

    // ── Eigen PartialPivLU — element match, det, solve, MVDR goldens ───────
    Eigen::PartialPivLU<MatC> plu;
    bool have_plu = false;
    if ((p.eig || p.solve || p.det || p.mvdr) && nonfinite == 0) {
        plu = Eigen::PartialPivLU<MatC>(A);
        have_plu = true;
    }

    if (p.eig && have_plu) {
        bool p_is_identity = true;
        for (int i = 0; i < n; i++)
            if (plu.permutationP().indices()(i) != i) p_is_identity = false;

        if (!p_is_identity) {
            ++g_proto.eig_skipped;    // dominant inputs shouldn't hit this
        } else {
            MatC Le = MatC(plu.matrixLU().triangularView<Eigen::UnitLower>());
            MatC Ue = MatC(plu.matrixLU().triangularView<Eigen::Upper>());
            double errL = (L - Le).cwiseAbs().maxCoeff();
            double errU = (U - Ue).cwiseAbs().maxCoeff() / den;
            g_stats.eigL.add(errL);
            g_stats.eigU.add(errU);
            if (errL > p.tol_eig || errU > p.tol_eig) {
                ok = false;
                snprintf(buf, sizeof buf,
                         "  eigen match: max|L-Le| = %.3e  max|U-Ue|/max|A| = %.3e (tol %.1e)\n",
                         errL, errU, p.tol_eig);
                why += buf;
            }
        }
    }

    if (p.det && nonfinite == 0 && have_plu) {
        cd det_A = plu.determinant();
        if (std::abs(det_A) > 1e-300) {
            cd det_U(1.0, 0.0);
            for (int k = 0; k < n; k++) det_U *= U(k, k);
            double err = std::abs(det_U - det_A) / std::abs(det_A);
            g_stats.det.add(err);
            if (err > p.tol_det) {
                ok = false;
                snprintf(buf, sizeof buf,
                         "  det: |prod(u_kk)-det(A)|/|det(A)| = %.3e (tol %.1e)\n",
                         err, p.tol_det);
                why += buf;
            }
        }
    }

    if (p.solve && nonfinite == 0 && have_plu) {
        std::normal_distribution<double> g(0.0, 1.0);
        VecC b(n);
        for (int i = 0; i < n; i++) b(i) = cd(g(solve_rng), g(solve_rng));

        VecC x     = lu_substitute(L, U, b, n);
        VecC x_eig = plu.solve(b);

        double resid = (A * x - b).norm() / b.norm();
        double xd    = (x - x_eig).norm() / std::max(x_eig.norm(), 1e-300);
        g_stats.solve.add(resid);
        g_stats.xdiff.add(xd);
        if (resid > p.tol_solve) {
            ok = false;
            snprintf(buf, sizeof buf,
                     "  solve: ||A*x-b||/||b|| = %.3e (tol %.1e)\n",
                     resid, p.tol_solve);
            why += buf;
        }
    }

    // ── MVDR beamforming demo: w = R^-1 s / (s^H R^-1 s) ───────────────────
    if (p.mvdr && nonfinite == 0 && have_plu) {
        std::uniform_real_distribution<double> theta_d(-M_PI / 3.0, M_PI / 3.0);
        double theta = theta_d(solve_rng);
        VecC s(n);
        for (int k = 0; k < n; k++) {
            double ph = M_PI * (double)k * std::sin(theta);
            s(k) = cd(std::cos(ph), std::sin(ph));
        }

        VecC x  = lu_substitute(L, U, s, n);        // R^-1 s via DUT factors
        VecC xe = plu.solve(s);                     // Eigen golden
        VecC w  = x  / (s.adjoint() * x)(0);
        VecC we = xe / (s.adjoint() * xe)(0);

        double err = (w - we).norm() / std::max(we.norm(), 1e-300);
        g_stats.mvdr.add(err);
        if (err > p.tol_mvdr) {
            ok = false;
            snprintf(buf, sizeof buf,
                     "  MVDR: ||w-w_eigen||/||w_eigen|| = %.3e (tol %.1e)\n",
                     err, p.tol_mvdr);
            why += buf;
        }
    }

    // ── Verdict (silent on pass, detail on failure, capped per family) ─────
    if (!ok && fr.fail < 5) {
        printf("FAIL  %s [%s] sample #%d (n=%d):\n%s",
               fam.id, fam.name, sample, n, why.c_str());
    } else if (!ok && fr.fail == 5) {
        printf("FAIL  %s: further failures suppressed...\n", fam.id);
    }
    return ok;
}

// =========================================================================
//  Dashboard rendering (UTF-8 aware padding so box edges stay aligned)
// =========================================================================

#define BOX_W 90   // inner width in display columns (widest row: family table, 89)

static int glyphs(const std::string &s)
{
    int n = 0;
    for (unsigned char c : s)
        if ((c & 0xC0) != 0x80) ++n;
    return n;
}

static void line(const std::string &s)
{
    int pad = BOX_W - glyphs(s);
    if (pad < 0) pad = 0;
    printf("║%s%*s║\n", s.c_str(), pad, "");
}

static std::string rule(const char *l, const char *r, const std::string &title)
{
    std::string t = title.empty() ? "" : (" " + title + " ");
    std::string s = l;
    s += t;
    int fill = BOX_W - glyphs(t);
    for (int i = 0; i < fill; i++) s += "═";
    s += r;
    return s;
}

static void stat_row(const char *label, const Stat &st)
{
    char buf[180];
    if (st.empty()) {
        snprintf(buf, sizeof buf, " %-32s        (no samples)", label);
    } else {
        snprintf(buf, sizeof buf, " %-32s %9.2e %9.2e %9.2e %9.2e",
                 label, st.vmin(), st.pct(0.50), st.pct(0.99), st.vmax());
    }
    line(buf);
}

static void print_dashboard(const std::vector<FamilyResult> &fams,
                            long total, long total_pass, long total_fail,
                            double wall_sec)
{
    char buf[220];

    printf("\n%s\n", rule("╔", "╗", "").c_str());
    line("        lup_accel  --  VERIFICATION DASHBOARD  (Eigen golden)");
    snprintf(buf, sizeof buf,
             "        parameterizable complex LUP, n = 2..%d runtime, %ld samples, %.1f s",
             MAX_N, total, wall_sec);
    line(buf);

    // ── Per-family results ──────────────────────────────────────────────
    printf("%s\n", rule("╠", "╣", "FAMILY RESULTS").c_str());
    snprintf(buf, sizeof buf, " %-4s %-25s %-7s %5s %5s %5s %10s %10s %10s",
             "ID", "family", "n", "count", "pass", "fail", "max_rel", "rms", "p99");
    line(buf);
    for (const FamilyResult &f : fams) {
        char nrng[16];
        if (f.n_min == f.n_max) snprintf(nrng, sizeof nrng, "%d", f.n_min);
        else                    snprintf(nrng, sizeof nrng, "%d..%d", f.n_min, f.n_max);
        if (f.recon.empty())
            snprintf(buf, sizeof buf, " %-4s %-25s %-7s %5d %5d %5d %10s %10s %10s",
                     f.id.c_str(), f.name.c_str(), nrng, f.n, f.pass, f.fail,
                     "-", "-", "-");
        else
            snprintf(buf, sizeof buf, " %-4s %-25s %-7s %5d %5d %5d %10.2e %10.2e %10.2e",
                     f.id.c_str(), f.name.c_str(), nrng, f.n, f.pass, f.fail,
                     f.recon.vmax(), f.recon.rms(), f.recon.pct(0.99));
        line(buf);
    }

    // ── Error distribution histogram ────────────────────────────────────
    printf("%s\n", rule("╠", "╣", "ERROR DISTRIBUTION  log10(max|L*U-A|/max|A|)").c_str());
    const int NB = 10;                       // <=1e-9 .. >1e-2, decade bins
    long bins[NB] = {0};
    for (double e : g_stats.recon.v) {
        int b;
        if (e <= 1e-9)      b = 0;
        else if (e > 1e-2)  b = NB - 1;
        else                b = 1 + (int)std::floor(std::log10(e) + 9.0);
        if (b < 0) b = 0;
        if (b > NB - 1) b = NB - 1;
        ++bins[b];
    }
    long bmax = 1;
    for (int b = 0; b < NB; b++) bmax = std::max(bmax, bins[b]);
    const char *labels[NB] = {
        "   <= 1e-9", "1e-9..1e-8", "1e-8..1e-7", "1e-7..1e-6", "1e-6..1e-5",
        "1e-5..1e-4", "1e-4..1e-3", "1e-3..1e-2", "1e-2..1e-1", "    > 1e-2"};
    for (int b = 0; b < NB; b++) {
        if (bins[b] == 0 && b != 0) continue;      // keep it compact
        int barlen = (int)((double)bins[b] / (double)bmax * 50.0 + 0.5);
        std::string bar;
        for (int i = 0; i < barlen; i++) bar += "█";
        snprintf(buf, sizeof buf, " %s %s %ld", labels[b], bar.c_str(), bins[b]);
        line(buf);
    }

    // ── Metric summary ──────────────────────────────────────────────────
    printf("%s\n", rule("╠", "╣", "METRIC SUMMARY  (min / median / p99 / max)").c_str());
    snprintf(buf, sizeof buf, " %-32s %9s %9s %9s %9s",
             "metric", "min", "median", "p99", "max");
    line(buf);
    stat_row("recon max|L*U-A|/max|A|",   g_stats.recon);
    stat_row("determinant rel error",     g_stats.det);
    stat_row("solve residual |Ax-b|/|b|", g_stats.solve);
    stat_row("solve x vs Eigen x",        g_stats.xdiff);
    stat_row("element max|L - L_eigen|",  g_stats.eigL);
    stat_row("element max|U - U_eigen|",  g_stats.eigU);
    stat_row("u_min/u_max vs U diagonal", g_stats.cond);
    stat_row("MVDR weights vs Eigen",     g_stats.mvdr);

    // ── Condition / singularity side-channel ────────────────────────────
    printf("%s\n", rule("╠", "╣", "CONDITION SIDE-CHANNEL").c_str());
    snprintf(buf, sizeof buf,
             " sing_flag required on %ld frames, fired on %ld   false-pos %ld   false-neg %ld",
             g_proto.flag_expected, g_proto.flag_fired_ok,
             g_proto.flag_false_pos, g_proto.flag_false_neg);
    line(buf);
    if (!g_stats.kappa.empty()) {
        snprintf(buf, sizeof buf,
                 " kappa_diag = sqrt(u_max/u_min): min %.2e   median %.2e   max %.2e",
                 g_stats.kappa.vmin(), g_stats.kappa.pct(0.50), g_stats.kappa.vmax());
        line(buf);
    }

    // ── Ping-pong DDR double-buffer model ───────────────────────────────
    printf("%s\n", rule("╠", "╣", "PING-PONG DDR MODEL (csim CPU-time proxy)").c_str());
    if (g_pp.frames > 0) {
        double single = g_pp.prep_sum + g_pp.dut_sum;
        double pp     = g_pp.max_sum;
        snprintf(buf, sizeof buf,
                 " frames %ld   mean t_prep %.1f us   mean t_dut %.1f us",
                 g_pp.frames, g_pp.prep_sum / g_pp.frames, g_pp.dut_sum / g_pp.frames);
        line(buf);
        snprintf(buf, sizeof buf,
                 " single-buffer %.3f s   ping-pong %.3f s   speedup %.2fx   IP utilization %.1f%%",
                 single / 1e6, pp / 1e6, single / pp, 100.0 * g_pp.dut_sum / pp);
        line(buf);
    } else {
        line(" (no frames timed)");
    }

    // ── Worst sample ────────────────────────────────────────────────────
    printf("%s\n", rule("╠", "╣", "WORST SAMPLE (reconstruction)").c_str());
    if (g_worst.val >= 0.0) {
        snprintf(buf, sizeof buf,
                 " family %s  sample #%d  n=%d   max|L*U-A|/max|A| = %.3e   (tol %.1e)",
                 g_worst.family.c_str(), g_worst.index, g_worst.n,
                 g_worst.val, g_worst.tol);
        line(buf);
    } else {
        line(" (no reconstruction-checked samples)");
    }

    // ── Verdict ─────────────────────────────────────────────────────────
    printf("%s\n", rule("╠", "╣", "").c_str());
    if (total_fail == 0)
        snprintf(buf, sizeof buf,
                 " VERDICT: PASS  --  all %ld samples passed", total_pass);
    else
        snprintf(buf, sizeof buf,
                 " VERDICT: FAIL  --  %ld of %ld samples failed", total_fail, total);
    line(buf);
    printf("%s\n", rule("╚", "╝", "").c_str());
}

// =========================================================================
//  main — build the family list, run everything, print the dashboard
// =========================================================================

int main()
{
    printf("lup_accel rigorous TB: runtime n = 2..%d, %d bulk samples/family,\n"
           "Eigen double golden, sing_eps = %.1e\n"
           "silent on pass -- failures print detail, dashboard at the end\n\n",
           MAX_N, TB_BULK_SAMPLES, (double)TB_SING_EPS);

    // Persistent streams: every sample is implicitly a back-to-back frame
    // test (residue from a bad frame poisons the next and is caught).
    STREAM A_stream, Config_in, LU_stream, PS_AWARE_out;

    // RNGs: fixed seeds for reproducibility
    std::mt19937 rng_r1(0xC0FFEE), rng_r2(0xBEEF01), rng_r3(0x5EED03);
    std::mt19937 rng_r4(0x5EED04), rng_r5(0x5EED05), rng_e(0xE06E11);
    std::mt19937 rng_m1(0x30D4A1), rng_n(0x4E4E4E);
    std::mt19937 solve_rng(0x50111E);

    std::uniform_int_distribution<int> n_bulk(2, MAX_N);
    std::uniform_int_distribution<int> n_mvdr(4, MAX_N);
    NPicker pick_bulk = [&](int) { return n_bulk(rng_n); };
    NPicker pick_mvdr = [&](int) { return n_mvdr(rng_n); };

    std::vector<Family> families;

    // ── Deterministic edge families (each swept over n = 2,3,5,8,13,16) ────
    families.push_back({"E1", "identity", 6, exact_path(), edge_n,
        [](int, int n, float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N]) {
            gen_zero(A_re, A_im);
            for (int i = 0; i < n; i++) A_re[i][i] = 1.0f;
        }});

    families.push_back({"E2", "real diagonal", 6, exact_path(), edge_n,
        [](int, int n, float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N]) {
            gen_zero(A_re, A_im);
            for (int i = 0; i < n; i++)
                A_re[i][i] = 0.1f + 0.125f * (float)i;
        }});

    families.push_back({"E3", "complex diagonal", 6, exact_path(), edge_n,
        [](int, int n, float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N]) {
            gen_zero(A_re, A_im);
            for (int i = 0; i < n; i++) {
                float ph = 0.39f * (float)(i + 1);
                A_re[i][i] = 0.95f * std::cos(ph);
                A_im[i][i] = 0.95f * std::sin(ph);
            }
        }});

    families.push_back({"E4", "upper triangular", 6, exact_path(), edge_n,
        [&rng_e](int, int n, float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N]) {
            gen_dominant(rng_e, n, A_re, A_im, 1.5, false);
            for (int i = 0; i < n; i++)
                for (int j = 0; j < i; j++)
                    A_re[i][j] = A_im[i][j] = 0.0f;       // zero below diag
        }});

    families.push_back({"E5", "unit lower triangular", 6, exact_path(), edge_n,
        [&rng_e](int, int n, float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N]) {
            gen_zero(A_re, A_im);
            std::uniform_real_distribution<double> u(-1.0, 1.0);
            for (int i = 0; i < n; i++) {
                A_re[i][i] = 1.0f;
                for (int j = 0; j < i; j++) {
                    A_re[i][j] = (float)(0.03 * u(rng_e));
                    A_im[i][j] = (float)(0.03 * u(rng_e));
                }
            }
        }});

    families.push_back({"E6", "tridiagonal dominant", 6, Profile(), edge_n,
        [](int, int n, float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N]) {
            gen_zero(A_re, A_im);
            for (int i = 0; i < n; i++) {
                float ph = 0.21f * (float)i;
                A_re[i][i] = 2.0f * std::cos(ph);
                A_im[i][i] = 2.0f * std::sin(ph);
                if (i > 0)     { A_re[i][i-1] = -0.5f; A_im[i][i-1] =  0.2f; }
                if (i < n - 1) { A_re[i][i+1] = -0.4f; A_im[i][i+1] = -0.3f; }
            }
        }});

    families.push_back({"E7", "all-zero matrix", 6,
        []{ Profile p; p.tol_recon = 1e-9; p.det = p.solve = p.eig = false;
            p.expect_flag = 1; return p; }(), edge_n,
        [](int, int, float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N]) {
            gen_zero(A_re, A_im);
        }});

    families.push_back({"E8", "tiny-pivot guard", 6, robust_only(1), edge_n,
        [&rng_e](int, int n, float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N]) {
            gen_dominant(rng_e, n, A_re, A_im, 1.5, false);
            A_re[0][0] = 1e-11f;      // magsq 1e-22 < 1e-20 -> inv = 0
            A_im[0][0] = 0.0f;
        }});

    families.push_back({"E9", "small scale x1e-3", 6, Profile(), edge_n,
        [&rng_e](int, int n, float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N]) {
            gen_dominant(rng_e, n, A_re, A_im, 1.5, false);
            for (int i = 0; i < n; i++)
                for (int j = 0; j < n; j++) { A_re[i][j] *= 1e-3f; A_im[i][j] *= 1e-3f; }
        }});

    families.push_back({"E10", "large scale x1e3", 6, Profile(), edge_n,
        [&rng_e](int, int n, float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N]) {
            gen_dominant(rng_e, n, A_re, A_im, 1.5, false);
            for (int i = 0; i < n; i++)
                for (int j = 0; j < n; j++) { A_re[i][j] *= 1e3f; A_im[i][j] *= 1e3f; }
        }});

    families.push_back({"E11", "back-to-back frames", 2, Profile(),
        [](int s) { return s == 0 ? 8 : 16; },
        [&rng_e](int, int n, float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N]) {
            gen_dominant(rng_e, n, A_re, A_im, 1.5, false);
        }});

    // ── Randomized bulk campaigns (n drawn uniformly in [2,16]) ────────────
    families.push_back({"R1", "RF random dominant", TB_BULK_SAMPLES, Profile(), pick_bulk,
        [&rng_r1](int, int n, float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N]) {
            gen_dominant(rng_r1, n, A_re, A_im, 1.5, false);
        }});

    families.push_back({"R2", "Hermitian PSD covariance", TB_BULK_SAMPLES, Profile(), pick_bulk,
        [&rng_r2](int, int n, float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N]) {
            gen_covariance(rng_r2, n, A_re, A_im);
        }});

    families.push_back({"R3", "weakly dominant (1.05x)", TB_BULK_SAMPLES,
        []{ Profile p; p.tol_recon = 1e-3; p.tol_det = 1e-2;
            p.tol_solve = 1e-3; p.tol_eig = 1e-3; return p; }(), pick_bulk,
        [&rng_r3](int, int n, float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N]) {
            gen_dominant(rng_r3, n, A_re, A_im, 1.05, false);
        }});

    families.push_back({"R4", "strongly dominant (10x)", TB_BULK_SAMPLES,
        []{ Profile p; p.tol_recon = 1e-5; return p; }(), pick_bulk,
        [&rng_r4](int, int n, float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N]) {
            gen_dominant(rng_r4, n, A_re, A_im, 10.0, false);
        }});

    families.push_back({"R5", "pure real dominant", TB_BULK_SAMPLES, Profile(), pick_bulk,
        [&rng_r5](int, int n, float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N]) {
            gen_dominant(rng_r5, n, A_re, A_im, 1.5, true);
        }});

    // ── MVDR application demo (covariance R, steering vector solve) ────────
    families.push_back({"M1", "MVDR beamforming demo", TB_BULK_SAMPLES,
        []{ Profile p; p.mvdr = true; return p; }(), pick_mvdr,
        [&rng_m1](int, int n, float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N]) {
            gen_covariance(rng_m1, n, A_re, A_im);
        }});

    // ── Run everything ─────────────────────────────────────────────────────
    std::vector<FamilyResult> results;
    long total = 0, total_pass = 0, total_fail = 0;

    auto wall0 = std::chrono::steady_clock::now();

    for (Family &fam : families) {
        printf("[ RUN ] %-4s %-26s (%d sample%s)\n",
               fam.id, fam.name, fam.count, fam.count == 1 ? "" : "s");

        FamilyResult fr;
        fr.id   = fam.id;
        fr.name = fam.name;
        fr.n    = fam.count;

        for (int s = 0; s < fam.count; s++) {
            int n = fam.n_of(s);
            fr.n_min = std::min(fr.n_min, n);
            fr.n_max = std::max(fr.n_max, n);

            float A_re[MAX_N][MAX_N], A_im[MAX_N][MAX_N];

            // Ping-pong model: t_prep = PS fills buf_B (generate + pack,
            // including the 2-word Config_in frame) ...
            auto t0 = std::chrono::steady_clock::now();
            fam.gen(s, n, A_re, A_im);
            prep_frame(A_stream, A_re, A_im, n);
            push_config(Config_in, n, TB_SING_EPS);
            auto t1 = std::chrono::steady_clock::now();

            // ... t_dut = IP consumes buf_A (all-stream: config + data in,
            // LU + condition report out)
            float umin = -1.0f, umax = -1.0f;
            int   flag = -1;
            lup_accel(A_stream, Config_in, LU_stream, PS_AWARE_out);
            drain_status(Config_in, PS_AWARE_out, umin, umax, flag);
            auto t2 = std::chrono::steady_clock::now();

            double prep_us = std::chrono::duration<double, std::micro>(t1 - t0).count();
            double dut_us  = std::chrono::duration<double, std::micro>(t2 - t1).count();
            g_pp.prep_sum += prep_us;
            g_pp.dut_sum  += dut_us;
            g_pp.max_sum  += std::max(prep_us, dut_us);
            ++g_pp.frames;

            if (verify_sample(fam, s, n, A_stream, LU_stream, A_re, A_im,
                              umin, umax, flag, fr, solve_rng))
                ++fr.pass;
            else
                ++fr.fail;
        }
        total      += fr.n;
        total_pass += fr.pass;
        total_fail += fr.fail;
        results.push_back(fr);
    }

    double wall_sec = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - wall0).count();

    print_dashboard(results, total, total_pass, total_fail, wall_sec);

    return (total_fail == 0) ? 0 : 1;
}
