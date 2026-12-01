// Just the switch, nothing else. main.cpp only does 15 reps, which can't see
// the ~1 ns between the FP modes, so this hammers it a few hundred times.
// It's all user-space work, so noise can only ever make a rep slower, which
// makes the fastest one the closest thing to the real cost.
//   ./switch_cost [cpu] [reps] [switches_per_rep]

#include "fiber_system.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <sched.h>

// So this still builds against the old fiber_system.hpp, which doesn't have
// the macro. Lets me time the old switcher on the exact same harness.
#ifndef NF_SAVE_FPCSR
#define NF_SAVE_FPCSR (-1)
#endif

namespace {

using Clock = std::chrono::steady_clock;

long g_iters = 0;

void task() {
    for (long i = 0; i < g_iters; ++i) Scheduler::get().yield();
}

double one_rep(long iters) {
    g_iters = iters;
    auto &s = Scheduler::get();
    s.spawn(task);
    s.spawn(task);
    const auto t0 = Clock::now();
    s.yield();
    const double ns = std::chrono::duration<double, std::nano>(Clock::now() - t0).count();
    return ns / static_cast<double>(iters * 2);
}

double pct(const std::vector<double> &sorted, double p) {
    const std::size_t i =
        std::min(sorted.size() - 1, static_cast<std::size_t>(p * (sorted.size() - 1)));
    return sorted[i];
}

}  // namespace

int main(int argc, char **argv) {
    const int cpu = argc > 1 ? std::atoi(argv[1]) : 0;
    const int reps = argc > 2 ? std::atoi(argv[2]) : 200;
    const long iters = argc > 3 ? std::atol(argv[3]) : 200'000;

    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0)
        std::fputs("warning: could not pin to cpu\n", stderr);

    std::printf("fiber switch cost, NF_SAVE_FPCSR=%d  (%s)\n", NF_SAVE_FPCSR,
                NF_SAVE_FPCSR == 1 ? "mxcsr + x87 control word"
                : NF_SAVE_FPCSR == 2 ? "mxcsr only"
                                     : "no FP control state");
    std::printf("  cpu %d, %d reps x %ld switches\n", cpu, reps, iters * 2);

    for (int i = 0; i < 5; ++i) one_rep(iters);

    std::vector<double> v;
    v.reserve(static_cast<std::size_t>(reps));
    for (int i = 0; i < reps; ++i) v.push_back(one_rep(iters));
    std::sort(v.begin(), v.end());

    std::printf("  min %.3f  p10 %.3f  p25 %.3f  median %.3f  p90 %.3f  max %.3f ns\n", v.front(), pct(v, 0.10), pct(v, 0.25), pct(v, 0.50), pct(v, 0.90), v.back());
    std::printf("  MIN = %.3f ns per switch\n", v.front());
    return 0;
}
