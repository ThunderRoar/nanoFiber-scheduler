CXX = g++
CXXFLAGS = -std=c++20 -O3 -Wall -Wextra -pthread

all: fiber_bench

fiber_bench: src/main.cpp src/switch.S
	$(CXX) $(CXXFLAGS) src/main.cpp src/switch.S -o fiber_bench

clean:
	rm -f fiber_bench