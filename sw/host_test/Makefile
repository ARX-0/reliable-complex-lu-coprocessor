# Host-native unit test of the bare-metal driver's golden model (no board, no Vitis).
CXX ?= g++
SRC := ../baremetal
.PHONY: test clean
test: host_test
	./host_test
host_test: host_test.cpp $(SRC)/main_fns.cpp $(SRC)/main.hpp
	$(CXX) -DHOST_TEST -I$(SRC) -Wall -Wextra -O1 -o $@ host_test.cpp $(SRC)/main_fns.cpp
clean:
	rm -f host_test
