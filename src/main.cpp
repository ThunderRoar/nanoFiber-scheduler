#include "fiber_system.hpp"
#include <iostream>
#include <thread>
#include <chrono>
#include <mutex>
#include <condition_variable>

std::mutex mtx;
std::condition_variable cond_var;
const int MAX_ITERATIONS = 1000000;
bool turn = false;

void fibe_task() {
    for (auto i = 0; i < MAX_ITERATIONS; ++i) {
        Scheduler::get().yield();
    }
}

void run_fiber_benchmark() {
    auto& scheduler = Scheduler::get();
    scheduler.spawn(fibe_task);
    scheduler.spawn(fibe_task);

    auto start = std::chrono::high_resolution_clock::now();
    scheduler.yield(); // Starting the scheduler
    auto end = std::chrono::high_resolution_clock::now();

    auto duration = std::chrono::duration_cast<std::chrono::nanoseconds>(end - start);
    std::cout << "[FIBERS] Context switch took: " << (duration.count() / (MAX_ITERATIONS * 2.0)) << " ns\n\n";
}

void thread_task(bool my_turn) {
    for (auto i = 0; i < MAX_ITERATIONS; ++i) {
        std::unique_lock<std::mutex> lock(mtx);
        cond_var.wait(lock, [my_turn] { return turn == my_turn; });
        turn = !turn;
        cond_var.notify_one();
    }
}

void run_thread_benchmark() {
    auto start = std::chrono::high_resolution_clock::now();
    std::thread t1(thread_task, false);
    std::thread t2(thread_task, true);
    t1.join();
    t2.join();
    auto end = std::chrono::high_resolution_clock::now();

    auto duration = std::chrono::duration_cast<std::chrono::nanoseconds>(end - start);
    std::cout << "[OS THREADS] Context switch took: " << (duration.count() / (MAX_ITERATIONS * 2.0)) << " ns\n\n";
}

int main() {
    std::cout << "Starting benchmarks...\n\n";

    // Run the benchmarks
    std::cout << "Starting Thread Benchmark (" << MAX_ITERATIONS * 2 << " context switches each)...\n";
    run_thread_benchmark();
    std::cout << "Starting Fiber Benchmark (" << MAX_ITERATIONS * 2 << " context switches each)...\n";
    run_fiber_benchmark();
    std::cout << "Benchmark testing concluded!\n";


    return 0;
}