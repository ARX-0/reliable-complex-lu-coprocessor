// Minimal ap_axis shim for building the C testbench OUTSIDE Vitis HLS.
// Same field names as the Xilinx type; needs ap_int.h (HLS_arbitrary_Precision_Types).
#ifndef LUP_SHIM_AP_AXI_SDATA_H
#define LUP_SHIM_AP_AXI_SDATA_H
#include "ap_int.h"
template <int D, int U, int TI, int TD>
struct ap_axis {
    ap_uint<D>                  data;
    ap_uint<(D + 7) / 8>        keep;
    ap_uint<(D + 7) / 8>        strb;
    ap_uint<(U > 0 ? U : 1)>    user;
    ap_uint<1>                  last;
    ap_uint<(TI > 0 ? TI : 1)>  id;
    ap_uint<(TD > 0 ? TD : 1)>  dest;
    ap_axis() : data(0), keep(0), strb(0), user(0), last(0), id(0), dest(0) {}
};
template <int D, int U, int TI, int TD>
using ap_axiu = ap_axis<D, U, TI, TD>;
#endif
