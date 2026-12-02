// =========================================================================
//  lup_accel — 5-sample RTL co-simulation testbench (waveform capture)
//
//  Purpose: a cosim run short enough (5 frames, minutes) to make waveform
//  tracing practical.  Run with:
//
//      build LU_Phase_2 -cosim -trace all
//
//  then open the recorded database in the Vivado waveform viewer:
//
//      xsim --gui build_work/hls/sim/verilog/lup_accel.wdb
//
//  Signals worth looking at:
//    Config_in_TVALID/TREADY/TDATA/TLAST — 2-word config frame per sample
//                                          (n, then sing_eps with TLAST)
//    A_stream_TVALID/TREADY/TDATA/TLAST  — input frame handshake; frame
//                                          length changes with n (2*n*n)
//    LU_stream_TVALID/TDATA/TLAST/TDEST  — output frame, TLAST on the
//                                          final word of each frame
//    PS_AWARE_out_TVALID/TDATA/TLAST     — 3-word condition frame
//                                          (u_min_sq, u_max_sq, sing_flag)
//    ap_start / ap_done / ap_idle        — per-frame control handshake
//                                          (s_axi_control carries only these)
//
//  The 5 samples are chosen to make the traces informative:
//    1. n=4  identity            — trivial data, exact output, short frame
//    2. n=4  dominant random     — real arithmetic activity, short frame
//    3. n=8  dominant random     — mid-size frame
//    4. n=8  Hermitian PSD cov.  — the MVDR use-case input
//    5. n=16 dominant random     — full-capacity frame (512 words)
//
//  Verification per sample (Eigen double = golden): frame length, TLAST
//  position, dest, finiteness, reconstruction max|L*U-A|/max|A|, and
//  sing_flag == 0 (all five matrices are healthy).  main() returns 0 only
//  if every sample passes (cosim uses the exit code for PASS/FAIL).
// =========================================================================

// Eigen — verification only, never synthesized (include BEFORE the
// project header, house rule).
#include <eigen3/Eigen/Dense>

#include "lup_accel_main.hpp"

#include <cmath>
#include <complex>
#include <cstdio>
#include <cstring>
#include <random>

#define TB_SING_EPS 1e-12f

typedef std::complex<double> cd;
typedef Eigen::MatrixXcd     MatC;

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

// ── Generators (deterministic, fixed seeds) ────────────────────────────────
static void gen_identity(int n, float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N])
{
    std::memset(A_re, 0, sizeof(float) * MAX_N * MAX_N);
    std::memset(A_im, 0, sizeof(float) * MAX_N * MAX_N);
    for (int i = 0; i < n; i++) A_re[i][i] = 1.0f;
}

static void gen_dominant(std::mt19937 &rng, int n,
                         float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N])
{
    std::memset(A_re, 0, sizeof(float) * MAX_N * MAX_N);
    std::memset(A_im, 0, sizeof(float) * MAX_N * MAX_N);
    std::uniform_real_distribution<double> mag(0.0, 1.0);
    std::uniform_real_distribution<double> phase(0.0, 2.0 * M_PI);
    const double off_scale = 0.9 / (double)n;

    for (int i = 0; i < n; i++) {
        double row_sum = 0.0;
        for (int j = 0; j < n; j++) {
            if (i == j) continue;
            double m = off_scale * mag(rng), ph = phase(rng);
            A_re[i][j] = (float)(m * std::cos(ph));
            A_im[i][j] = (float)(m * std::sin(ph));
            row_sum   += std::hypot((double)A_re[i][j], (double)A_im[i][j]);
        }
        double dmag = 1.5 * std::max(row_sum, 0.05), dph = phase(rng);
        A_re[i][i] = (float)(dmag * std::cos(dph));
        A_im[i][i] = (float)(dmag * std::sin(dph));
    }
}

static void gen_covariance(std::mt19937 &rng, int n,
                           float A_re[MAX_N][MAX_N], float A_im[MAX_N][MAX_N])
{
    std::memset(A_re, 0, sizeof(float) * MAX_N * MAX_N);
    std::memset(A_im, 0, sizeof(float) * MAX_N * MAX_N);
    const int K = 2 * n;
    std::normal_distribution<double> g(0.0, 1.0);

    MatC B(n, K);
    for (int i = 0; i < n; i++)
        for (int k = 0; k < K; k++)
            B(i, k) = cd(g(rng), g(rng));

    MatC A = (B * B.adjoint()) / (double)K + 0.5 * MatC::Identity(n, n);
    A /= A.cwiseAbs().maxCoeff();

    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++) {
            A_re[i][j] = (float)A(i, j).real();
            A_im[i][j] = (float)A(i, j).imag();
        }
}

// ── One sample through the DUT ─────────────────────────────────────────────
static bool run_sample(int idx, const char *name, int n, double tol,
                       const float A_re[MAX_N][MAX_N],
                       const float A_im[MAX_N][MAX_N])
{
    STREAM A_stream, Config_in, LU_stream, PS_AWARE_out;
    const int nn = n * n;
    bool ok = true;

    // Config frame: n (uint32), then sing_eps (f32 bits) with TLAST
    stream_push_u32(Config_in, (unsigned int)n, 0);
    stream_push(Config_in, TB_SING_EPS, 1);

    // Input frame: real block then imag block, TLAST on the final word
    for (int i = 0; i < nn; i++)
        stream_push(A_stream, A_re[i / n][i % n], 0);
    for (int i = 0; i < nn; i++)
        stream_push(A_stream, A_im[i / n][i % n], (i == nn - 1) ? 1 : 0);

    lup_accel(A_stream, Config_in, LU_stream, PS_AWARE_out);

    if (!A_stream.empty())  { printf("    ERROR: input not consumed\n");  ok = false; }
    if (!Config_in.empty()) { printf("    ERROR: config not consumed\n"); ok = false; }

    // Drain the 3-word PS_AWARE_out condition frame with protocol checks
    float umin = -1.0f, umax = -1.0f;
    int   flag = -1;
    {
        int swords = 0, sproto = 0;
        while (!PS_AWARE_out.empty() && swords < 8) {
            stream_word sw = PS_AWARE_out.read();
            if (swords == 0) { f32_bits rx; rx.u = sw.data; umin = rx.f; }
            if (swords == 1) { f32_bits rx; rx.u = sw.data; umax = rx.f; }
            if (swords == 2) { flag = (int)sw.data; }
            if (sw.last != ((swords == 2) ? 1 : 0)) ++sproto;
            if (sw.dest != 0)                       ++sproto;
            ++swords;
        }
        if (swords != 3) { printf("    ERROR: %d status words, expected 3\n", swords); ok = false; }
        if (sproto)      { printf("    ERROR: %d status TLAST/dest errors\n", sproto); ok = false; }
    }

    // Drain with protocol checks
    float LU_re[MAX_N][MAX_N], LU_im[MAX_N][MAX_N];
    std::memset(LU_re, 0, sizeof(LU_re));
    std::memset(LU_im, 0, sizeof(LU_im));
    int words = 0, proto_errs = 0;
    while (!LU_stream.empty() && words < 2 * nn + 8) {
        stream_word sw = LU_stream.read();
        if (words < 2 * nn) {
            f32_bits rx;
            rx.u = sw.data;
            int e = words % nn;
            if (words < nn) LU_re[e / n][e % n] = rx.f;
            else            LU_im[e / n][e % n] = rx.f;
        }
        if (sw.last != ((words == 2 * nn - 1) ? 1 : 0)) ++proto_errs;
        if (sw.dest != 0)                               ++proto_errs;
        ++words;
    }
    if (words != 2 * nn) { printf("    ERROR: %d output words, expected %d\n", words, 2 * nn); ok = false; }
    if (proto_errs)      { printf("    ERROR: %d TLAST/dest errors\n", proto_errs); ok = false; }

    // Finiteness + Eigen reconstruction (double golden)
    MatC A(n, n), L(n, n), U(n, n);
    L.setZero(); U.setZero();
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            if (!std::isfinite(LU_re[i][j]) || !std::isfinite(LU_im[i][j])) ok = false;
            A(i, j) = cd(A_re[i][j], A_im[i][j]);
            cd lu   = cd(LU_re[i][j], LU_im[i][j]);
            if (i > j) L(i, j) = lu;
            else       U(i, j) = lu;
        }
        L(i, i) = cd(1.0, 0.0);
    }
    double maxA = A.cwiseAbs().maxCoeff();
    double err  = (L * U - A).cwiseAbs().maxCoeff() / (maxA > 0.0 ? maxA : 1.0);
    if (err > tol) { printf("    ERROR: recon err %.3e > tol %.1e\n", err, tol); ok = false; }
    if (flag != 0) { printf("    ERROR: sing_flag=%d on a healthy frame (u_min_sq=%.3e)\n", flag, (double)umin); ok = false; }

    printf("  %d  %-22s n=%-2d  words=%-3d  recon=%.3e  u_min_sq=%.3e  flag=%d  %s\n",
           idx, name, n, 2 * nn, err, (double)umin, flag, ok ? "PASS" : "FAIL");
    return ok;
}

// ── main: exactly 5 samples ────────────────────────────────────────────────
int main()
{
    printf("lup_accel cosim TB — 5 samples for waveform capture\n");
    printf("(full verification suite: switch lup_accel_tb.cpp to the rigorous include)\n\n");

    std::mt19937 rng(0xC051u);
    float A_re[MAX_N][MAX_N], A_im[MAX_N][MAX_N];
    int pass = 0;

    gen_identity(4, A_re, A_im);
    if (run_sample(1, "identity", 4, 1e-9, A_re, A_im)) ++pass;

    gen_dominant(rng, 4, A_re, A_im);
    if (run_sample(2, "dominant random", 4, 1e-4, A_re, A_im)) ++pass;

    gen_dominant(rng, 8, A_re, A_im);
    if (run_sample(3, "dominant random", 8, 1e-4, A_re, A_im)) ++pass;

    gen_covariance(rng, 8, A_re, A_im);
    if (run_sample(4, "Hermitian PSD cov", 8, 1e-4, A_re, A_im)) ++pass;

    gen_dominant(rng, 16, A_re, A_im);
    if (run_sample(5, "dominant random", 16, 1e-4, A_re, A_im)) ++pass;

    printf("\n%d / 5 samples passed — %s\n", pass, pass == 5 ? "PASS" : "FAIL");
    printf("waveforms (if -trace was set): build_work/hls/sim/verilog/*.wdb\n");
    return (pass == 5) ? 0 : 1;
}
