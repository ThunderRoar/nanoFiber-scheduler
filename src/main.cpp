#include "fiber_system.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

// One operation per figure, each labelled with what it actually does. A fiber
// yield is a register swap; a condvar handoff is a blocking sleep/wake. The old
// version of this file compared those two and called the ratio a context switch
// speedup, which is the whole reason this got rewritten.

namespace
{

    using Clock = std::chrono::steady_clock;

    constexpr int kWarmup = 2;
    constexpr int kReps = 15;
    constexpr long kFiberIters = 1'000'000;
    constexpr long kYieldIters = 200'000;
    constexpr long kCondIters = 100'000;
    constexpr long kCondCrossIters = 20'000;

    // Avoid cpu 0, it soaks up most of the IRQ load. Avoid adjacent ids too,
    // cpu0/cpu1 are usually SMT siblings of the same physical core.
    int g_cpu_a = 2;
    int g_cpu_b = 4;

    double ns_since(Clock::time_point t0)
    {
        return std::chrono::duration<double, std::nano>(Clock::now() - t0).count();
    }

    bool pin_self(int cpu)
    {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(cpu, &set);
        return sched_setaffinity(0, sizeof(set), &set) == 0;
    }

    bool pin_thread(std::thread &t, int cpu)
    {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(cpu, &set);
        return pthread_setaffinity_np(t.native_handle(), sizeof(set), &set) == 0;
    }

    long ctx_switches()
    {
        rusage ru{};
        getrusage(RUSAGE_SELF, &ru);
        return ru.ru_nvcsw + ru.ru_nivcsw;
    }

    struct Stat
    {
        double median, p10, p90, lo, hi;
    };

    Stat summarise(std::vector<double> v)
    {
        if (v.empty())
            return {0, 0, 0, 0, 0};
        std::sort(v.begin(), v.end());
        const std::size_t n = v.size();
        const double med = (n % 2) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
        auto at = [&](double p)
        {
            return v[std::min(n - 1, static_cast<std::size_t>(p * (n - 1)))];
        };
        return {med, at(0.10), at(0.90), v.front(), v.back()};
    }

    // A dependent add chain retires at exactly 1/cycle, so timing one tells us the
    // real core clock. Needed because under a hypervisor the clock wanders by more
    // than the thing we're measuring, which makes ns useless and cycles the only
    // number you can compare across runs.
    volatile uint64_t g_probe_sink = 0;

    double probe_ghz(uint64_t n)
    {
        uint64_t x = 1;
        const auto t0 = Clock::now();
        for (uint64_t i = 0; i < n; ++i)
            asm volatile("addq $1, %0" : "+r"(x));
        const double el = ns_since(t0);
        g_probe_sink = x;
        return static_cast<double>(n) / el;
    }

    void report(const std::string &label, const Stat &ns, const Stat &cyc, const std::string &note)
    {
        std::printf("  %-32s %8.1f  %7.1f-%-8.1f %7.1f   %s\n", label.c_str(), ns.median,
                    ns.p10, ns.p90, cyc.median, note.c_str());
    }

    // Pin both before checking either, no short-circuiting, and die if it fails.
    // An unpinned peer quietly turns figure 4 into two threads on two CPUs, which
    // barely hands off at all and would read faster than figure 3.
    void pin_pair_or_die(std::thread &a, std::thread &b, int cpu1, int cpu2)
    {
        const bool p1 = pin_thread(a, cpu1);
        const bool p2 = pin_thread(b, cpu2);
        if (!p1 || !p2)
        {
            std::printf("FATAL: could not pin threads to cpu %d/%d\n", cpu1, cpu2);
            std::fflush(stdout);
            std::abort();
        }
    }

    long g_fiber_iters = 0;

    void fiber_task()
    {
        auto &s = Scheduler::get(); // hoisted: the static guard reload is not the subject
        for (long i = 0; i < g_fiber_iters; ++i)
            s.yield();
    }

    // An actual do-nothing syscall. sched_yield with no peer still drags a
    // whole __schedule() pass along, so it isn't the syscall floor by itself.
    double bench_null_syscall(long iters)
    {
        const auto t0 = Clock::now();
        for (long i = 0; i < iters; ++i)
            syscall(SYS_getppid);
        return ns_since(t0) / static_cast<double>(iters);
    }

    double bench_fiber_once(long iters, long *switches_out)
    {
        g_fiber_iters = iters;
        auto &s = Scheduler::get();
        s.spawn(fiber_task);
        s.spawn(fiber_task);

        const long before = ctx_switches();
        const auto t0 = Clock::now();
        s.yield();
        const double elapsed = ns_since(t0);
        *switches_out = ctx_switches() - before;

        return elapsed / static_cast<double>(iters * 2);
    }

    // Each thread times its own loop and nothing else, which keeps spawn and
    // join out of the measurement. They overlap on the same window, and
    // 2*iters yields happen inside it.
    struct YieldRunner
    {
        std::atomic<int> ready{0};
        std::atomic<bool> go{false};
        double elapsed_ns[2] = {0, 0};

        void body(int idx, long iters)
        {
            ready.fetch_add(1);
            while (!go.load(std::memory_order_acquire))
            {
            }
            const auto t0 = Clock::now();
            for (long i = 0; i < iters; ++i)
                sched_yield();
            elapsed_ns[idx] = ns_since(t0);
        }
    };

    double bench_yield_solo(long iters)
    {
        YieldRunner r;
        std::thread t([&]
                      { r.body(0, iters); });
        if (!pin_thread(t, g_cpu_a))
            std::fputs("  warning: pin failed\n", stderr);
        while (r.ready.load() < 1)
        {
        }
        r.go.store(true, std::memory_order_release);
        t.join();
        return r.elapsed_ns[0] / static_cast<double>(iters);
    }

    // Both threads on the SAME logical cpu, so every yield has somebody to
    // switch to. Two SMT siblings would just run side by side and never hand
    // off, which is why the pair can't be cpu0/cpu1.
    double bench_yield_paired(long iters, long *switches_out)
    {
        YieldRunner r;
        std::thread t1([&]
                       { r.body(0, iters); });
        std::thread t2([&]
                       { r.body(1, iters); });
        pin_pair_or_die(t1, t2, g_cpu_a, g_cpu_a);
        while (r.ready.load() < 2)
        {
        }

        const long before = ctx_switches();
        r.go.store(true, std::memory_order_release);
        t1.join();
        t2.join();
        *switches_out = ctx_switches() - before;

        return std::max(r.elapsed_ns[0], r.elapsed_ns[1]) / static_cast<double>(iters * 2);
    }

    struct CondRunner
    {
        std::mutex mtx;
        std::condition_variable cv;
        bool turn = false;
        std::atomic<int> ready{0};
        std::atomic<bool> go{false};
        double elapsed_ns[2] = {0, 0};

        void body(int idx, bool my_turn, long iters)
        {
            ready.fetch_add(1);
            while (!go.load(std::memory_order_acquire))
            {
            }
            const auto t0 = Clock::now();
            for (long i = 0; i < iters; ++i)
            {
                {
                    std::unique_lock<std::mutex> lk(mtx);
                    cv.wait(lk, [&]
                            { return turn == my_turn; });
                    turn = !turn;
                }
                // Unlock first, then notify. Notify while holding it and the
                // thread we just woke immediately blocks on the mutex we still
                // own and goes back to sleep. Old version did exactly that.
                cv.notify_one();
            }
            elapsed_ns[idx] = ns_since(t0);
        }
    };

    double bench_condvar(long iters, int cpu1, int cpu2, long *switches_out)
    {
        CondRunner r;
        std::thread t1([&]
                       { r.body(0, false, iters); });
        std::thread t2([&]
                       { r.body(1, true, iters); });
        pin_pair_or_die(t1, t2, cpu1, cpu2);
        while (r.ready.load() < 2)
        {
        }

        const long before = ctx_switches();
        r.go.store(true, std::memory_order_release);
        t1.join();
        t2.join();
        *switches_out = ctx_switches() - before;

        return std::max(r.elapsed_ns[0], r.elapsed_ns[1]) / static_cast<double>(iters * 2);
    }

    uintptr_t g_rsp_normal = 0, g_rsp_fiber = 0;

    __attribute__((noinline)) void record_rsp_mod16(uintptr_t *out)
    {
        void *sp;
        asm volatile("movq %%rsp, %0" : "=r"(sp));
        *out = reinterpret_cast<uintptr_t>(sp) % 16;
    }

    bool self_test()
    {
        bool ok = true;

        record_rsp_mod16(&g_rsp_normal);
        Scheduler::get().spawn([]
                               { record_rsp_mod16(&g_rsp_fiber); });
        Scheduler::get().yield();
        // Bail out here rather than falling through. The SSE check below
        // segfaults on a misaligned stack, so we'd crash before anyone got to
        // see the failure we just found.
        if (g_rsp_normal != g_rsp_fiber)
        {
            std::printf("  FAIL stack alignment: normal=%zu fiber=%zu (skew %zd bytes)\n",
                        g_rsp_normal, g_rsp_fiber,
                        static_cast<ssize_t>(g_rsp_fiber - g_rsp_normal));
            return false;
        }
        std::printf("  ok   stack alignment matches an ordinary call (rsp%%16=%zu)\n",
                    g_rsp_normal);

        // snprintf spills SSE regs to 16-byte-aligned slots with movaps, so a
        // misaligned stack blows up right here
        static bool printf_ok = false;
        Scheduler::get().spawn([]
                               {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%f %f %d", 1.5, 2.5, 7);
        printf_ok = (std::string(buf) == "1.500000 2.500000 7"); });
        Scheduler::get().yield();
        std::printf("  %s varargs/SSE call from inside a fiber\n", printf_ok ? "ok  " : "FAIL");
        ok &= printf_ok;

        {
            static uint32_t seen_in_b = 0;
            uint32_t original = 0;
            asm volatile("stmxcsr %0" : "=m"(original));
            Scheduler::get().spawn([]
                                   {
            uint32_t cw;
            asm volatile("stmxcsr %0" : "=m"(cw));
            cw = (cw & ~0x6000u) | 0x2000u;  // round toward -inf
            asm volatile("ldmxcsr %0" : : "m"(cw));
            Scheduler::get().yield(); });
            Scheduler::get().spawn([]
                                   { asm volatile("stmxcsr %0" : "=m"(seen_in_b)); });
            Scheduler::get().yield();
            const bool leaked = (seen_in_b & 0x6000u) != (original & 0x6000u);
#if NF_SAVE_FPCSR
            std::printf("  %s mxcsr rounding mode does not leak across fibers\n",
                        leaked ? "FAIL" : "ok  ");
            ok &= !leaked;
#else
            // No save in this build, so check the leak IS there. Otherwise the
            // test quietly passes in the one build where the bug is real.
            std::printf("  %s mxcsr leak IS present, as expected with the save disabled\n",
                        leaked ? "ok  " : "FAIL");
            ok &= leaked;
#endif
        }

#if NF_SAVE_FPCSR == 1
        {
            static uint16_t seen_in_b = 0;
            uint16_t original = 0;
            asm volatile("fnstcw %0" : "=m"(original));
            Scheduler::get().spawn([]
                                   {
            uint16_t cw;
            asm volatile("fnstcw %0" : "=m"(cw));
            cw = static_cast<uint16_t>((cw & ~0x0C00u) | 0x0400u);
            asm volatile("fldcw %0" : : "m"(cw));
            Scheduler::get().yield(); });
            Scheduler::get().spawn([]
                                   { asm volatile("fnstcw %0" : "=m"(seen_in_b)); });
            Scheduler::get().yield();
            const bool no_leak = (seen_in_b & 0x0C00u) == (original & 0x0C00u);
            std::printf("  %s x87 rounding mode does not leak across fibers\n",
                        no_leak ? "ok  " : "FAIL");
            ok &= no_leak;
        }
#else
        std::printf("  skip x87 control word not preserved at this level\n");
#endif

        // Two fibers that finish without yielding. The second one starts fresh,
        // so it lands in fiber_entry_point instead of coming back through
        // yield(). That's the only ordering that catches a missed reap, and
        // every check above happens to pair a yielding fiber with a short one.
        Scheduler::get().spawn([] {});
        Scheduler::get().spawn([] {});
        Scheduler::get().yield();
        const std::size_t after_noop = Scheduler::get().live();
        std::printf("  %s finished fibers reclaimed across a fresh-fiber switch "
                    "(%zu live)\n",
                    after_noop == 0 ? "ok  " : "FAIL", after_noop);
        ok &= (after_noop == 0);

        // Yielding with an empty queue shouldn't strand the fiber
        static int resumes = 0;
        Scheduler::get().spawn([]
                               {
        for (int i = 0; i < 3; ++i) {
            ++resumes;
            Scheduler::get().yield();
        } });
        int guard = 0;
        while (Scheduler::get().live() && guard++ < 64)
            Scheduler::get().yield();
        const bool drained = (resumes == 3 && Scheduler::get().live() == 0);
        std::printf("  %s fiber yielding into an empty queue stays resumable "
                    "(%d resumes)\n",
                    drained ? "ok  " : "FAIL", resumes);
        ok &= drained;

        const std::size_t live = Scheduler::get().live();
        std::printf("  %s all finished fibers reclaimed (%zu live)\n",
                    live == 0 ? "ok  " : "FAIL", live);
        ok &= (live == 0);

        return ok;
    }

} // namespace

int main(int argc, char **argv)
{
    if (argc > 1)
        g_cpu_a = std::atoi(argv[1]);
    if (argc > 2)
        g_cpu_b = std::atoi(argv[2]);

    std::printf("nanoFiber benchmark\n");
    std::printf("  FP control state saved in switch: %s (NF_SAVE_FPCSR=%d)\n",
                NF_SAVE_FPCSR == 1   ? "mxcsr + x87 control word"
                : NF_SAVE_FPCSR == 2 ? "mxcsr only"
                                     : "none",
                NF_SAVE_FPCSR);
    std::printf("  shared CPU for paired thread tests: %d; second CPU: %d\n", g_cpu_a,
                g_cpu_b);
    std::printf("  %d reps after %d warmup\n\n", kReps, kWarmup);

    std::printf("Correctness checks\n");
    if (!self_test())
    {
        std::printf("\nself-test failed; benchmark numbers would be meaningless\n");
        return 1;
    }
    std::printf("\n");

    if (!pin_self(g_cpu_a))
        std::fputs("warning: could not pin main thread\n", stderr);

    // Derive everything inside the rep, not afterwards. Subtracting or dividing
    // two separately-sorted medians pairs up numbers from different reps taken
    // at different clock speeds, and the answer comes out badly wrong.
    std::vector<double> fib, solo, paired, cond_same, cond_cross, nullsc, ghz;
    std::vector<double> c_fib, c_solo, c_paired, c_cond, c_ks;
    std::vector<double> ks, r_yield, r_ks, r_cond;
    long sw_fib = 0, sw_paired = 0, sw_cond = 0, sink = 0;
    long tot_paired = 0, tot_cond = 0, reps_fib_dirty = 0, worst_fib_sw = 0;

    for (int r = 0; r < kWarmup + kReps; ++r)
    {
        const bool keep = (r >= kWarmup);
        const double hz = probe_ghz(20'000'000);
        const double a = bench_fiber_once(kFiberIters, &sw_fib);
        const double n0 = bench_null_syscall(kYieldIters);
        const double b = bench_yield_solo(kYieldIters);
        const double c = bench_yield_paired(kYieldIters, &sw_paired);
        const double d = bench_condvar(kCondIters, g_cpu_a, g_cpu_a, &sw_cond);
        const double e = bench_condvar(kCondCrossIters, g_cpu_a, g_cpu_b, &sink);

        if (keep)
        {
            ghz.push_back(hz);
            fib.push_back(a);
            nullsc.push_back(n0);
            solo.push_back(b);
            paired.push_back(c);
            cond_same.push_back(d);
            cond_cross.push_back(e);

            c_fib.push_back(a * hz);
            c_solo.push_back(b * hz);
            c_paired.push_back(c * hz);
            c_cond.push_back(d * hz);

            ks.push_back(c - b);
            c_ks.push_back((c - b) * hz);
            r_yield.push_back(c / a);
            r_ks.push_back((c - b) / a);
            r_cond.push_back(d / a);

            tot_paired += sw_paired;
            tot_cond += sw_cond;
            if (sw_fib > 0)
                ++reps_fib_dirty;
            worst_fib_sw = std::max(worst_fib_sw, sw_fib);
        }
        std::printf("  %s %2d/%d  (%.2f GHz)\n", keep ? "rep   " : "warmup",
                    keep ? r - kWarmup + 1 : r + 1, keep ? kReps : kWarmup, hz);
        std::fflush(stdout);
    }

    const Stat s_ghz = summarise(ghz);
    std::printf("\nMeasured core clock: median %.2f GHz, range %.2f - %.2f\n",
                s_ghz.median, s_ghz.lo, s_ghz.hi);
    if (s_ghz.hi / s_ghz.lo > 1.15)
        std::printf("  NOTE: clock moved %.0f%% across reps, so ns figures are only\n"
                    "  valid at the clock they were taken at. Prefer the cycle column.\n",
                    100.0 * (s_ghz.hi / s_ghz.lo - 1.0));

    std::printf("\nResults                            ns med   ns p10-p90      cycles\n");
    report("1. fiber yield (user space)", summarise(fib), summarise(c_fib),
           "no kernel involvement");
    report("2. null syscall (getppid)", summarise(nullsc), Stat{}, "syscall floor");
    report("3. sched_yield, no peer", summarise(solo), summarise(c_solo),
           "syscall + scheduler pass, no switch");
    report("4. sched_yield, peer same CPU", summarise(paired), summarise(c_paired),
           "syscall + scheduler + real switch");
    report("5. condvar handoff, same CPU", summarise(cond_same), summarise(c_cond),
           "blocking sleep/wake");
    report("5b. condvar handoff, 2 CPUs", summarise(cond_cross), Stat{},
           "blocking sleep/wake, hypervisor-dominated");

    const Stat s_ks = summarise(ks), s_cks = summarise(c_ks);
    const Stat s_ry = summarise(r_yield), s_rk = summarise(r_ks), s_rc = summarise(r_cond);

    std::printf("\nDerived (each computed per rep, then summarised)\n");
    std::printf("  kernel context switch alone (4 - 3):  %7.1f ns  [%.1f-%.1f]  %7.1f cyc\n",
                s_ks.median, s_ks.p10, s_ks.p90, s_cks.median);
    std::printf("  fiber vs. full sched_yield (4/1):     %7.0fx   [%.0f-%.0f]\n",
                s_ry.median, s_ry.p10, s_ry.p90);
    std::printf("  fiber vs. kernel switch alone:        %7.0fx   [%.0f-%.0f]\n",
                s_rk.median, s_rk.p10, s_rk.p90);
    std::printf("  fiber vs. blocking condvar (5/1):    %7.0fx   [%.0f-%.0f]\n",
                s_rc.median, s_rc.p10, s_rc.p90);

    std::printf("\nValidation: kernel context switches counted via getrusage\n");
    const long want_p = kReps * 2 * kYieldIters, want_c = kReps * 2 * kCondIters;
    const bool ok_p = tot_paired >= want_p * 98 / 100;
    const bool ok_c = std::labs(tot_cond - want_c) <= want_c / 100;
    const bool ok_f = (reps_fib_dirty * 10 <= kReps);
    std::printf("  %s fiber loop: %ld of %d reps saw any kernel switch (worst %ld)\n",
                ok_f ? "ok  " : "WARN", reps_fib_dirty, kReps, worst_fib_sw);
    std::printf("  %s sched_yield pair: %ld switches for %ld yields (%.2f%%)\n",
                ok_p ? "ok  " : "WARN", tot_paired, want_p, 100.0 * tot_paired / want_p);
    std::printf("  %s condvar: %ld switches for %ld handoffs (%.2f%%)\n",
                ok_c ? "ok  " : "WARN", tot_cond, want_c, 100.0 * tot_cond / want_c);
    std::printf("\n  Figure 1 performing ~0 kernel switches is what makes it a\n");
    std::printf("  different operation from 4 and 5, not a faster version of them.\n");

    return (ok_p && ok_c && ok_f) ? 0 : 2;
}
