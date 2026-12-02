// =========================================================================
// host_test.cpp — native unit test for the pure-math half of main_fns.cpp.
//
// Compiles the golden model, matrix generators, check suite and float
// formatter with the SYSTEM g++ (no Xilinx headers, no board) so the
// reference can be proven correct BEFORE it is trusted to judge the FPGA.
//
//   g++ -DHOST_TEST -I app_component -Wall -Wextra -O1
//       -o /tmp/host_test tests/host_test.cpp app_component/main_fns.cpp
//   /tmp/host_test
//
// Exits non-zero on any failure.
// =========================================================================

#include "main.hpp"
#include <cstdio>
#include <cstring>

static int g_fail = 0;

static void ck(const char *what, int cond)
{
    printf("  [%s] %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) g_fail++;
}

static void ck_small(const char *what, double v, double tol)
{
    int ok = (v <= tol) && std::isfinite(v);
    printf("  [%s] %-38s  err=%.3e  tol=%.1e\n", ok ? "PASS" : "FAIL", what, v, tol);
    if (!ok) g_fail++;
}

static void zero(double A[MAX_N][MAX_N])
{
    for (int i = 0; i < MAX_N; i++) for (int j = 0; j < MAX_N; j++) A[i][j] = 0.0;
}

int main(void)
{
    static double A_re[MAX_N][MAX_N], A_im[MAX_N][MAX_N];
    static double L_re[MAX_N][MAX_N], L_im[MAX_N][MAX_N];

    printf("=== fmt_sci (integer-only float formatting) ===\n");
    {
        char b[FMT_SCI_LEN];
        ck("fmt_sci(0)", strcmp(fmt_sci(0.0, b), "0.000000e+00") == 0);
        ck("fmt_sci(-1.234567e-05)", strcmp(fmt_sci(-1.234567e-5, b), "-1.234567e-05") == 0);
        ck("fmt_sci nan", strcmp(fmt_sci(NAN, b), "nan") == 0);
        ck("fmt_sci inf", strcmp(fmt_sci(INFINITY, b), "inf") == 0);
    }

    printf("\n=== golden_lu: 3x3 identity ===\n");
    {
        zero(A_re); zero(A_im);
        for (int i = 0; i < 3; i++) A_re[i][i] = 1.0;
        golden_lu(3, A_re, A_im, L_re, L_im);
        ck("finite", check_finite(3, L_re, L_im));
        ck_small("identity reconstruct", err_reconstruct(3, A_re, A_im, L_re, L_im), 1e-14);
        ck_small("identity elementwise", err_elementwise(3, L_re, L_im, A_re, A_im), 1e-14);
        ck_small("det self-consistency", err_determinant(3, L_re, L_im, L_re, L_im), 1e-14);
    }

    printf("\n=== golden_lu: hand-worked real 2x2 A=[[4,3],[6,3]] ===\n");
    {
        zero(A_re); zero(A_im);
        A_re[0][0] = 4; A_re[0][1] = 3;
        A_re[1][0] = 6; A_re[1][1] = 3;
        golden_lu(2, A_re, A_im, L_re, L_im);
        // Doolittle: m = 6/4 = 1.5 ; U11 = 3 - 1.5*3 = -1.5 ; det = 4*(-1.5) = -6
        ck("U00 == 4",    fabs(L_re[0][0] - 4.0) < 1e-12);
        ck("U01 == 3",    fabs(L_re[0][1] - 3.0) < 1e-12);
        ck("L10 == 1.5",  fabs(L_re[1][0] - 1.5) < 1e-12);
        ck("U11 == -1.5", fabs(L_re[1][1] + 1.5) < 1e-12);
        ck("det == -6",   fabs(L_re[0][0] * L_re[1][1] + 6.0) < 1e-12);
        ck_small("reconstruct",    err_reconstruct(2, A_re, A_im, L_re, L_im), 1e-14);
        ck_small("solve residual", err_solve(2, A_re, A_im, L_re, L_im), 1e-12);
    }

    printf("\n=== golden_lu: complex 2x2 vs hand algebra ===\n");
    {
        zero(A_re); zero(A_im);
        // A = [[1+1i, 2],[3, 4-1i]]
        A_re[0][0]=1; A_im[0][0]=1;  A_re[0][1]=2; A_im[0][1]=0;
        A_re[1][0]=3; A_im[1][0]=0;  A_re[1][1]=4; A_im[1][1]=-1;
        golden_lu(2, A_re, A_im, L_re, L_im);
        // m = 3/(1+1i) = 1.5 - 1.5i ; U11 = (4-1i) - (1.5-1.5i)*2 = 1+2i
        ck("m_re == 1.5",  fabs(L_re[1][0] - 1.5) < 1e-12);
        ck("m_im == -1.5", fabs(L_im[1][0] + 1.5) < 1e-12);
        ck("U11_re == 1",  fabs(L_re[1][1] - 1.0) < 1e-12);
        ck("U11_im == 2",  fabs(L_im[1][1] - 2.0) < 1e-12);
        ck_small("reconstruct", err_reconstruct(2, A_re, A_im, L_re, L_im), 1e-14);
    }

    printf("\n=== singular families trip the IP's 1e-20 pivot guard ===\n");
    {
        rng_t r; rng_seed(&r, 12345);

        gen_matrix(FAM_ZERO, &r, 5, A_re, A_im);
        golden_lu(5, A_re, A_im, L_re, L_im);
        ck("zero: finite", check_finite(5, L_re, L_im));
        double umin = 1e308;
        for (int k = 0; k < 5; k++) {
            double m = L_re[k][k]*L_re[k][k] + L_im[k][k]*L_im[k][k];
            if (m < umin) umin = m;
        }
        printf("  zero: u_min_sq = %.3e\n", umin);
        ck("zero: u_min_sq < SING_EPS (must flag)", umin < (double)SING_EPS);

        gen_matrix(FAM_RANK_DEF, &r, 6, A_re, A_im);
        golden_lu(6, A_re, A_im, L_re, L_im);
        ck("rank-def: finite", check_finite(6, L_re, L_im));
        double u11 = L_re[1][1]*L_re[1][1] + L_im[1][1]*L_im[1][1];
        printf("  rank-def: |u_11|^2 = %.3e\n", u11);
        ck("rank-def: u_11 == 0 (must flag)", u11 < (double)SING_EPS);

        gen_matrix(FAM_TINY_PIVOT, &r, 7, A_re, A_im);
        ck("tiny-pivot: A[0][0] is tiny", fabs(A_re[0][0]) < 1e-13);
        golden_lu(7, A_re, A_im, L_re, L_im);
        ck("tiny-pivot: finite", check_finite(7, L_re, L_im));
        double u00 = L_re[0][0]*L_re[0][0] + L_im[0][0]*L_im[0][0];
        printf("  tiny-pivot: |u_00|^2 = %.3e\n", u00);
        ck("tiny-pivot: u_00 tiny (must flag)", u00 < (double)SING_EPS);
    }

    printf("\n=== healthy families over every edge order ===\n");
    {
        const int edge[] = {2,3,5,8,13,16};
        rng_t r; rng_seed(&r, 0x5EED1234u);
        double worst_recon = 0, worst_solve = 0, worst_umin = 1e308;

        for (int e = 0; e < 6; e++) {
            for (int rep = 0; rep < 20; rep++) {
                int n = edge[e];
                gen_matrix(FAM_DOMINANT, &r, n, A_re, A_im);
                golden_lu(n, A_re, A_im, L_re, L_im);
                if (!check_finite(n, L_re, L_im)) { g_fail++; printf("  non-finite at n=%d\n", n); }

                double er = err_reconstruct(n, A_re, A_im, L_re, L_im);
                double es = err_solve(n, A_re, A_im, L_re, L_im);
                if (er > worst_recon) worst_recon = er;
                if (es > worst_solve) worst_solve = es;

                double umin = 1e308;
                for (int k = 0; k < n; k++) {
                    double m = L_re[k][k]*L_re[k][k] + L_im[k][k]*L_im[k][k];
                    if (m < umin) umin = m;
                }
                if (umin < worst_umin) worst_umin = umin;
            }
        }
        ck_small("worst reconstruct (120 mats)",    worst_recon, 1e-12);
        ck_small("worst solve residual (120 mats)", worst_solve, 1e-12);
        printf("  smallest |u_kk|^2 seen = %.3e (SING_EPS = %.1e)\n",
               worst_umin, (double)SING_EPS);
        // Margin check: healthy frames must sit far above the flag threshold,
        // otherwise the sing_flag assertions would pass by coincidence.
        ck("healthy never dips below SING_EPS (must NOT flag)",
           worst_umin > (double)SING_EPS);
    }

    printf("\n=== real-only family stays real ===\n");
    {
        rng_t r; rng_seed(&r, 99);
        gen_matrix(FAM_DOMINANT_REAL, &r, 9, A_re, A_im);
        int all_real = 1;
        for (int i = 0; i < 9; i++) for (int j = 0; j < 9; j++)
            if (A_im[i][j] != 0.0) all_real = 0;
        ck("imag part identically zero", all_real);
        golden_lu(9, A_re, A_im, L_re, L_im);
        ck_small("reconstruct", err_reconstruct(9, A_re, A_im, L_re, L_im), 1e-12);
    }

    printf("\n=== err_condition agrees with the U diagonal ===\n");
    {
        rng_t r; rng_seed(&r, 7);
        gen_matrix(FAM_DOMINANT, &r, 8, A_re, A_im);
        golden_lu(8, A_re, A_im, L_re, L_im);
        double umin = 1e308, umax = 0;
        for (int k = 0; k < 8; k++) {
            double m = L_re[k][k]*L_re[k][k] + L_im[k][k]*L_im[k][k];
            if (m < umin) umin = m;
            if (m > umax) umax = m;
        }
        frame_result_t st;
        st.u_min_sq  = (float)umin;
        st.u_max_sq  = (float)umax;
        st.sing_flag = 0;
        ck_small("err_condition on exact input", err_condition(8, L_re, L_im, &st), 1e-6);
    }

    printf("\n============================================\n");
    printf("  host golden-model test: %s (%d failures)\n",
           g_fail ? "FAILURE" : "ALL PASS", g_fail);
    printf("============================================\n");
    return g_fail ? 1 : 0;
}
