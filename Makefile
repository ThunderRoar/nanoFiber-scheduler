CXX = g++
CXXFLAGS = -std=c++20 -O3 -Wall -Wextra -pthread
SRC = src/main.cpp src/switch.S

all: fiber_bench

fiber_bench: $(SRC) src/fiber_system.hpp
	$(CXX) $(CXXFLAGS) $(SRC) -o fiber_bench

# mxcsr only: fine for SSE/AVX code, leaks legacy x87 settings
fiber_bench_mxcsr: $(SRC) src/fiber_system.hpp
	$(CXX) $(CXXFLAGS) -DNF_SAVE_FPCSR=2 $(SRC) -o fiber_bench_mxcsr

# Neither: ABI-incorrect, measurement baseline only, not a library build
fiber_bench_nofp: $(SRC) src/fiber_system.hpp
	$(CXX) $(CXXFLAGS) -DNF_SAVE_FPCSR=0 $(SRC) -o fiber_bench_nofp

# -O3 like everything else, so the overflow really has to overflow
guard_test: src/guard_test.cpp src/switch.S src/fiber_system.hpp
	$(CXX) $(CXXFLAGS) src/guard_test.cpp src/switch.S -o guard_test

SWSRC = src/switch_cost.cpp src/switch.S
switch_cost: $(SWSRC) src/fiber_system.hpp
	$(CXX) $(CXXFLAGS) $(SWSRC) -o switch_cost_fp
	$(CXX) $(CXXFLAGS) -DNF_SAVE_FPCSR=2 $(SWSRC) -o switch_cost_mxcsr
	$(CXX) $(CXXFLAGS) -DNF_SAVE_FPCSR=0 $(SWSRC) -o switch_cost_none

variants: fiber_bench fiber_bench_mxcsr fiber_bench_nofp

bench: fiber_bench
	./fiber_bench

# guard_test overflow exits 0 only if the fault landed inside the guard page
test: guard_test fiber_bench
	./guard_test maps
	./guard_test overflow
	@echo "guard page OK"

clean:
	rm -f fiber_bench fiber_bench_mxcsr fiber_bench_nofp guard_test \
	      switch_cost_fp switch_cost_mxcsr switch_cost_none

.PHONY: all bench test variants switch_cost clean
