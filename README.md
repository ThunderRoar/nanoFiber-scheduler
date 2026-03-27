# High-Performance C++ User Space Fiber Scheduler

## 1. Summary of the Project & Motivation
This project is a lightweight, cooperative user space thread scheduler (Fibers) implemented in modern C++20 and x86-64 assembly. It was built to quantify and eliminate the "Kernel Tax" associated with standard operating system context switching. Inspired by previous work developing 32-bit kernel level schedulers for the Pintos OS project, this project modernizes those low level concepts for a high performance 64-bit environment. By bypassing kernel level system calls (Ring 0) and managing the CPU stack pointer (`rsp`) directly in user space (Ring 3), this library completely avoids the overhead of hardware interrupts. Memory safety is strictly enforced using C++ RAII (`std::vector` for isolated 64KB stack allocations) and smart pointers (`std::unique_ptr`).


## 2. Results Achieved
By eliminating OS overhead, user space context switches proved to be orders of magnitude faster than standard kernel threads, achieving a roughly **3,300x performance increase**. 

*(Tested via `std::chrono` over 2,000,000 context switches on a single core)*
* **Standard `std::thread`:** ~26,689 ns per switch
* **Custom Fiber Library:** ~3 ns per switch


## 3. Advantages
* **Zero Kernel Overhead:** Fibers run entirely in user space. Yielding does not trigger a `syscall`, privilege escalation or hardware interrupt.
* **Minimal State Preservation:** Instead of saving the entire CPU state (floating point registers, etc.), the assembly core exploits the System V AMD64 ABI by only saving and restoring the 6 strictly required callee-saved registers (48 bytes).
* **Hot CPU Caches:** Because the OS kernel is never invoked, the Translation Lookaside Buffer (TLB) is not flushed. Cache locality remains highly intact between context switches.
* **Memory Safety:** Unlike C based kernel schedulers, fiber stacks are managed safely via standard C++ containers. When a fiber completes, its memory is automatically and deterministically freed by the destructor.

## 4. Potential Downsides
* **Cooperative, Not Preemptive:** Unlike OS threads, fibers must explicitly call `Scheduler::get().yield()`. If a single fiber enters an infinite loop, it starves the scheduler and blocks all other fibers.
* **Single-Core Utilization:** All fibers in this library run on top of a single OS thread. Therefore, even if you spawn 10,000 fibers, they will only execute on a single physical CPU core. 
* **OS-Level Blocking:** If a fiber makes a blocking I/O call (e.g. `recv()` on a socket or reading a file synchronously), the OS kernel puts the underlying `std::thread` to sleep, effectively freezing every fiber in the scheduler simultaneously.


## 5. Project Structure
```text
fiber-project/
├── src/
│   ├── fiber_system.hpp    # Defines the RAII Fiber class and Singleton Scheduler
│   ├── switch.S            # x86-64 System V ABI compliant assembly context switch
│   └── main.cpp            # Benchmarks comparing Fibers vs std::thread
├── Dockerfile              # Guarantees a Linux System V ABI compilation environment
├── docker-compose.yml      # Automated build and run configuration
└── Makefile                # C++ build instructions with optimations enabled
```

## 6. How to Run
The core context switch relies strictly on the x86-64 system V API calling convention, it must be complied and run in a Linux environment. A `Dockerfile` and `docker-compose` setup are provided for seamless, isolated executions on Windows or macOS.

```bash
# Build the C++ code and run the benchmarks in an isolated container
docker compose run --rm --build fiber-bench
```


## Future work
1. **M:N Scheduling**: Evolve the 1:N model (many fibers to one OS thread) into an M:N model (many fibers mapped across a pool of multiple OS threads) to fully utilize multi-core processors.
2. **Non-Blocking I/O Integration**: Hook the scheduler into a highly efficient event loop (like `epoll` on Linux or `io_uring`) so that if a fiber needs to wait for network data, the scheduler automatically yields and runs another fiber instead of blocking the main thread.
3. **C++20 Coroutines**: Refactor the raw assembly context switch to utilize the native C++20 `<coroutine>` library, providing compiler-level support for suspend/resume mechanics.
