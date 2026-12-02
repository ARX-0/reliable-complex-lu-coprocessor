# Native C simulation of lup_accel (no Vitis license needed, only the HLS headers).
#
#   make csim W=4            run the testbench for tile width W (1,2,4,8,16)
#   make csim W=4 TB=cosim   use the 5-frame testbench instead of the 6062-sample suite
#   make csim-all            W = 1,2,4,8,16, then diff the numeric sections of the logs
#
# Headers: by default the Vitis install ($VITIS_ROOT, default $HOME/tools/Vitis_2025/2025.2).
# Override VITIS_INCLUDE=<dir containing ap_int.h, hls_stream.h, ap_axi_sdata.h>, or give
# APT_INCLUDE=<Xilinx/HLS_arbitrary_Precision_Types/include> to use the open-source
# ap_int headers plus the shims in tb/shims (hls::stream, ap_axis).
# The testbench needs Eigen3 (apt install libeigen3-dev).
SHELL := /bin/bash
W  ?= 4
TB ?= rigorous
VITIS_ROOT    ?= $(HOME)/tools/Vitis_2025/2025.2
VITIS_INCLUDE ?= $(VITIS_ROOT)/Vitis/include
CXX      ?= g++
ifdef APT_INCLUDE
HDR_INC := -I$(APT_INCLUDE) -Itb/shims
else
HDR_INC := -I$(VITIS_INCLUDE)
endif
BUILD := build/W$(W)-$(TB)
LOGDIR := build
CXXFLAGS ?= -O2 -std=c++14 -w

.PHONY: csim csim-all clean
csim:
	@mkdir -p $(BUILD)
	@echo '#include "lup_accel_tb_$(TB).inc"' > $(BUILD)/tb_select.cpp
	$(CXX) $(CXXFLAGS) -DTILE_W=$(W) $(HDR_INC) -Isrc -Itb \
	    src/lup_accel_main.cpp src/lup_accel_fns.cpp $(BUILD)/tb_select.cpp -o $(BUILD)/csim
	set -o pipefail; $(BUILD)/csim | tee $(LOGDIR)/csim_W$(W)-$(TB).log

csim-all:
	@for w in 1 2 4 8 16; do $(MAKE) --no-print-directory csim W=$$w TB=$(TB) > /dev/null || { echo "W=$$w FAILED"; exit 1; }; echo "W=$$w pass"; done
	@# Drop the wall-clock based sections before comparing: only numerics must match.
	@for w in 1 2 4 8 16; do grep -v -E 'PING-PONG|t_prep|single-buffer|INFO \[HLS SIM\]|[0-9] (us|ms|s)\b' $(LOGDIR)/csim_W$$w-$(TB).log > $(LOGDIR)/numeric_W$$w-$(TB).txt; done
	@for w in 1 2 8 16; do diff -q $(LOGDIR)/numeric_W4-$(TB).txt $(LOGDIR)/numeric_W$$w-$(TB).txt || { echo "numeric mismatch W=4 vs W=$$w"; exit 1; }; done
	@echo "csim-all: all tile widths pass with identical numeric results"

clean:
	rm -rf build
