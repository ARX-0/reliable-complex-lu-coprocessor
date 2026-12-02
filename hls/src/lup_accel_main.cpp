#include "lup_accel_main.hpp"

// =========================================================================
// lup_accel — Parameterizable, reliability-aware complex LUP coprocessor
//
// Pure 4-stream data plane (all-axis interface remodel):
//   1. Config_in stream (2 words: n, sing_eps) configures the systolic
//      array per frame — replaces the AXI-Lite scalar registers.
//   2. PS_AWARE_out stream (3 words: u_min_sq, u_max_sq, sing_flag)
//      carries the mod-of-U condition report the PS reads BEFORE
//      committing to forward substitution.
//
// Streaming shell:
//   - axis interfaces on all four streams (ap_axis<32,0,0,2> words)
//   - s_axilite control bundle carries ONLY ap_ctrl (no scalars)
//   - DATAFLOW: [read_config] ──n,eps FIFOs──► [load_and_lu] ──packed
//     LU──► [store_lu]  (scalars propagate over internal depth-2 FIFOs;
//     no code may precede the DATAFLOW region)
// =========================================================================
void lup_accel(STREAM &A_stream, STREAM &Config_in,
               STREAM &LU_stream, STREAM &PS_AWARE_out)
{
#pragma HLS INTERFACE axis      port=A_stream
#pragma HLS INTERFACE axis      port=Config_in
#pragma HLS INTERFACE axis      port=LU_stream
#pragma HLS INTERFACE axis      port=PS_AWARE_out
#pragma HLS INTERFACE s_axilite port=return    bundle=control

    DTYPE LU_real[MAX_N][MAX_N];
    DTYPE LU_imag[MAX_N][MAX_N];
#pragma HLS ARRAY_PARTITION variable=LU_real complete dim=2
#pragma HLS ARRAY_PARTITION variable=LU_imag complete dim=2

    hls::stream<int>   n_to_load("n_to_load");
    hls::stream<int>   n_to_store("n_to_store");
    hls::stream<float> eps_to_store("eps_to_store");
#pragma HLS STREAM variable=n_to_load    depth=2
#pragma HLS STREAM variable=n_to_store   depth=2
#pragma HLS STREAM variable=eps_to_store depth=2

#pragma HLS DATAFLOW

    read_config(Config_in, n_to_load, n_to_store, eps_to_store);
    load_and_lu(A_stream, LU_real, LU_imag, n_to_load);
    store_lu   (LU_real, LU_imag, LU_stream, PS_AWARE_out,
                n_to_store, eps_to_store);
}
