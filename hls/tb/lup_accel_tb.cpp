// =========================================================================
//  Testbench selector for lup_accel — exactly ONE include active.
//
//  The build script compiles only inputs/lup_accel_tb.cpp as the testbench
//  (house convention, see ~/HLS_PROJECTS/UserManual.md), so this file picks
//  which TB body is built:
//
//    lup_accel_tb_rigorous.inc
//        ~6000-sample verification suite with the error-statistics
//        dashboard.  Use for 'build LU_Phase_2 -sim'.  Do NOT run cosim
//        with this active — thousands of RTL frames take hours.
//
//    lup_accel_tb_cosim.inc
//        Exactly 5 representative samples, minutes in RTL cosim.  Use for
//        'build LU_Phase_2 -cosim -trace all' to capture waveforms
//        (.wdb) for the Vivado/xsim waveform viewer.
//
//  Switch by moving the comment marker, then rerun the build stage.
// =========================================================================

 #include "lup_accel_tb_rigorous.inc"
//#include "lup_accel_tb_cosim.inc"
