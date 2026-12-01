# High-Performance C++ User Space Fiber Scheduler

A lightweight task scheduler for C++ that switches between tasks about **85x
faster than the operating system can switch threads** — roughly 5 nanoseconds
instead of 400.

It does this by never asking the kernel for help. Switching is 21 instructions
of x86-64 assembly that save a few CPU registers, swap the stack pointer, and
return.

---

## What problem it solves

When the OS switches from one thread to another, it has to enter the kernel,
save the registers the outgoing thread was using, decide what to run next, and
come back out. That costs a few hundred nanoseconds — fine if it happens
occasionally, expensive if you're switching between thousands of small tasks.

A **fiber** avoids all of it. Two fibers live inside the same thread, so
switching between them never leaves user space. No system call, no kernel, no
privilege change.

The trade-off is that fibers are *cooperative*: a fiber runs until it
voluntarily calls `yield()`. Nothing can interrupt it. That makes fibers a good
fit for lots of small tasks that hand off often, and a bad fit for tasks that
might run away with the CPU.

## Results

Intel Core i7-1255U, Ubuntu 22.04 (WSL2), g++ 11.4 at `-O3`, threads pinned to
specific CPUs, idle machine. 15 repetitions after 2 warmups; figures below are
medians across five runs. Reproduce with `make bench`.

| # | What's being measured | Median |
|---|---|---|
| 1 | **Fiber switch** — stays in user space | **~4.9 ns** |
| 2 | Null system call (`getppid`) — the syscall floor | ~84 ns |
| 3 | `sched_yield()` with nothing else to run — syscall + scheduler, no switch | ~186 ns |
| 4 | `sched_yield()` with another thread on the same CPU — a real switch | ~600 ns |
| 5 | Mutex + condition variable handoff, same CPU — thread sleeps and is woken | ~1,060 ns |

Run-to-run these drift by 10–15% with machine load, in step with each other.

Subtracting (3) from (4) isolates the kernel switch itself, since that removes
the system call *and* the scheduler pass that happens either way:

| Comparison | Result |
|---|---|
| **A kernel context switch on its own** | **~408 ns** |
| Fiber switch vs. that kernel switch | **~85x cheaper** |
| Fiber switch vs. a full `sched_yield` round-trip | ~123x cheaper |
| Fiber switch vs. a blocking condition-variable handoff | ~213x cheaper |

**~85x is the figure to quote**, since it compares one switch against one
switch. The larger numbers compare against operations that include a system
call or a sleep/wake on top. Precision is roughly ±15%.

Note that (3) is *not* the cost of a system call — `sched_yield()` with nothing
runnable still runs a full scheduler pass internally. Row (2) is there to show
the real floor: ~84 ns against ~186 ns.

In CPU cycles rather than nanoseconds — which matters here, see below — the
fiber switch is **~17–25 cycles** and the isolated kernel switch
**~1,400–2,100**.

### How these numbers were checked

**The kernel counts switches for us.** Each measurement is bracketed by
`getrusage()`, which reports how many context switches the kernel actually
performed. The fiber loop shows **zero** in most repetitions and never more than
one — against the two million switches it claims to have made. The thread
measurements come back at 99.95–100.00% of their expected counts. The benchmark
prints these counts and exits non-zero if any of them falls outside tolerance.

That's the point worth remembering: a fiber switch isn't a faster kernel
switch, it's an operation that doesn't involve the kernel at all. The occasional
stray count is the OS preempting the benchmark itself, not the switch doing
kernel work.

**The nanosecond figures are only valid at the clock they were taken at.** On
this machine the measured clock ranged from about 1.4 GHz up to the chip's
~3.9 GHz ceiling within a single run — under WSL2 you can pin to a virtual CPU
but not to a physical
core, so the hypervisor moves you between fast and slow cores freely. The
benchmark measures the actual clock each repetition, by timing a dependency
chain that retires at exactly one cycle per iteration, and converts.

Across runs the fiber switch landed between **17 and 25 cycles**. That range is
the honest one — the clock probe is itself imperfect under virtualisation (one
run reported a 6.7 GHz peak, which this CPU cannot reach, so that run's cycle
counts came out correspondingly high). Seventeen or so cycles is at least
plausible for the work involved: the switch is 21 instructions — twelve register
pushes and pops, four floating-point control-word transfers, two pointer moves,
two stack adjustments and a `return`. Treat any cycle figure here as ±20%, and
the *ratios* as the more reliable output, since a clock error affects both sides
of a ratio and largely cancels.

**A second, independently written benchmark agreed** — sharing only the
scheduler source, with its own timing and its own accounting. It measured a
median of 16–19 cycles for the fiber switch, ~1,450 for the kernel switch, and
a ratio of 82–88x. The ratio is what reproduced tightly across both harnesses
and across several CPU pairs; it's the number to quote.

Two caveats that pull in opposite directions. Running in a VM inflates the
*kernel* figures more than the fiber one, which flatters the ratio. But the
kernel baseline is also the cheapest kind of switch there is — both threads
belong to the same process, so there's no address-space change and no TLB
flush, where switching between processes would cost more. Expect the same order
of magnitude on bare metal, not the same decimal.

## How it works, briefly

Switching tasks comes down to three steps:

1. Push the handful of registers the calling convention says must be preserved.
2. Swap the stack pointer (`rsp`) to the other fiber's stack.
3. `return`.

The trick is in step 3. A `return` jumps to whatever address sits on top of the
current stack — and since we just swapped stacks, it lands in the *other*
fiber, right where that fiber last paused. Changing stacks and changing which
code is running turn out to be the same action.

A fiber that has never run gets a fake stack frame built for it, with its
starting function placed where `return` will look. The first switch into it
"returns" to a function that was never called.

## Quick start

**Linux on x86-64.** On Windows, use WSL2 or the Docker setup below. macOS
isn't supported.

Not for the reason you'd expect, though: macOS on Intel uses the same System V
calling convention as Linux, so the switch logic itself would be correct there.
What actually breaks is peripheral — the assembly uses ELF-only directives and
Linux symbol naming, and the benchmark needs `sched_setaffinity` to pin threads
to a CPU and `/proc/self/maps` to inspect the guard page. None of those exist
on macOS.

Docker isn't a way around that on an Apple Silicon Mac either: it runs ARM64
Linux by default, so x86-64 assembly won't run at all, and forcing
`--platform linux/amd64` emulates the CPU — so any timing you get back
describes the emulator rather than the hardware.

```bash
make bench      # run the benchmark
make test       # verify stack overflow protection
```

```bash
docker compose run --rm --build fiber-bench
```

The container runs the guard-page tests and then the benchmark. Every
correctness check passes there, but the *timings* are noticeably worse and
noisier — on Docker Desktop you're nested inside another VM, and the clock probe
stops working: it reported peaks of 6–7 GHz on a 4.7 GHz chip, so the cycle
column is meaningless under Docker. The ratios still came out at 81x / 128x /
220x against the 85x / 123x / 213x measured natively, which is the useful part.
**Run `make bench` directly on Linux for figures worth quoting.**

The benchmark takes two CPU ids — one shared by the paired thread tests, one
for a second core — and defaults to `2` and `4`. On a machine with fewer cores,
or to pick quieter ones, pass your own: `./fiber_bench 1 3`. It aborts rather
than reporting misleading numbers if it can't pin to what you asked for.

The whole API is `spawn`, `yield` and `live`:

```cpp
#include "fiber_system.hpp"
#include <cstdio>

auto& sched = Scheduler::get();

sched.spawn([] {
    for (int i = 0; i < 3; ++i) {
        printf("task A step %d\n", i);
        Scheduler::get().yield();   // hand off to another fiber
    }
});

sched.spawn([] { printf("task B\n"); });

// Run until everything is done. yield() hands control back to main as soon as
// nothing is runnable, so drain it in a loop rather than calling it once.
while (sched.live()) sched.yield();
```

## What's been verified

`make bench` asserts these before it reports any timing, and exits without
printing numbers if any of them fail:

- Fiber stacks follow the platform's alignment rules, so ordinary code
  (including anything using floating point, or `printf`) works inside a fiber.
- Floating-point settings — rounding mode, exception masks — don't leak from
  one fiber into another.
- Finished fibers release their memory, including in the two orderings that a
  naive check misses: a fiber finishing immediately before a brand-new one
  starts, and a fiber that yields when nothing else is runnable.

`make test` separately verifies the stack guard page: that each fiber stack has
an unreadable page below it, and that overflowing a stack faults *inside* that
page rather than corrupting whatever is underneath.

Beyond the automated checks, running 3,200 short-lived fibers in rounds leaves
resident memory flat at ~3.1 MB, confirming stacks are really returned to the
OS and not just dropped.

## Current limitations

- **Cooperative only.** A fiber that never yields blocks every other fiber.
  There's no timer to take control back.
- **One CPU core.** All fibers share a single OS thread, so spawning 10,000
  fibers still uses one core.
- **Blocking I/O stops everything.** If a fiber calls something like `recv()`,
  the OS puts the whole underlying thread to sleep, freezing all the other
  fibers with it.
- **Linux on x86-64 only.** Windows genuinely needs different assembly — its
  x64 convention passes arguments elsewhere and treats `rdi`, `rsi` and
  `xmm6`–`xmm15` as callee-saved, so a switch there has to save considerably
  more. macOS on Intel shares Linux's convention and would mostly just need
  the ELF directives and symbol naming changed, plus a replacement for the
  thread-pinning the benchmark relies on.
- **Single-threaded by design.** The scheduler isn't safe to use from more than
  one thread.

## Next steps

Roughly in the order they'd make the most difference:

1. **Non-blocking I/O (`epoll` or `io_uring`).** This is the big one. Right now
   a single blocking read freezes every fiber in the process. Hooking the
   scheduler into an event loop would let it park a fiber until its socket is
   ready and run something else meanwhile — which is what makes fibers
   genuinely useful for servers rather than a benchmark curiosity.

2. **Run on multiple cores (M:N scheduling).** Spread fibers across a pool of
   OS threads instead of one, with idle threads stealing work from busy ones.
   The switching code doesn't change; the hard part is that the ready queue
   becomes shared state, and a fiber moving between threads breaks anything
   that assumed it stays put.

3. **Make the scheduler thread-safe.** A prerequisite for the above, and not
   just a matter of adding a lock: the scheduler's idea of "the fiber running
   right now" and "the stack to return to when nothing is runnable" are
   currently single, process-wide values. They have to become per-thread, or
   two threads would resume each other's fibers.

4. **Stronger stack-overflow protection.** The single protected page below each
   stack can be stepped over by a function with an unusually large stack frame.
   A larger guard region would close the gap.

5. **Grow stacks on demand.** Every fiber maps 64 KB of stack plus a guard
   page. Physical memory is only committed as the stack is actually touched, so
   the cost isn't RAM — it's that each fiber needs *two* kernel memory mappings,
   and the kernel caps how many a process may have (`vm.max_map_count`, often
   65530 by default, which works out to around 32,000 fibers). Smaller stacks
   that grow on demand would raise that ceiling.

6. **Compare against C++20 coroutines.** Coroutines let the compiler do this
   transformation instead, with much smaller per-task memory — but they can't
   suspend from deep inside a call stack the way these fibers can. Worth
   measuring the real trade-off.

---

Everything above is reproducible from this repo: `make bench` prints the
correctness checks, every figure, the derived comparisons and the kernel's own
switch counts, and exits non-zero if any check or count doesn't hold. It also
reports one figure not shown above — the same condition-variable handoff across
two cores, which costs ~20–26 µs here but is dominated by hypervisor wake
latency rather than anything Linux does, so it isn't a useful comparison point.
