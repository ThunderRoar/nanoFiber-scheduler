#pragma once
#include <vector>
#include <functional>
#include <cstdint>
#include <deque>
#include <memory>

extern "C" void switch_context(void **old_sp, void *new_sp);

struct Context {
    void *rsp;
};

class Fiber;

class Scheduler {
private:
    std::vector<std::unique_ptr<Fiber>> fibers_;
    std::deque<Fiber *> ready_queue_;
    Fiber *curr_fiber_ = nullptr;
    Context main_context_;

    Scheduler() = default;

public:
    static Scheduler& get() {
        static Scheduler inst;
        return inst;
    }

    Fiber *current() {
        return curr_fiber_;
    }

    void spawn(std::function<void()> task);
    void yield();
};

class Fiber {
private:
    std::vector<uint8_t> stack_;
    std::function<void()> task_;

    static void fiber_entry_point() {
        Scheduler::get().current()->run();
        Scheduler::get().yield();    
    }

public:
    bool is_fin_ = false;
    Context context_;

    Fiber(std::function<void()> task) : stack_(64 * 1024), task_(std::move(task)) {
        uint8_t *sp = stack_.data() + stack_.size();
        sp = reinterpret_cast<uint8_t *>(reinterpret_cast<uintptr_t>(sp) & -16L);  // Align to 16 bytes

        sp -= 8;
        *reinterpret_cast<void **>(sp) = reinterpret_cast<void *>(fiber_entry_point);

        sp -= 48; // Space for the 6 push registers (6 * 8 bytes)
        context_.rsp = sp;
    }

    void run() {
        task_();
        is_fin_ = true;
    }
};

inline void Scheduler::spawn(std::function<void()> task) {
    fibers_.push_back(std::make_unique<Fiber>(std::move(task)));
    ready_queue_.push_back(fibers_.back().get());
}

inline void Scheduler::yield() {
    if (ready_queue_.empty()) {
        if (curr_fiber_) {
            Fiber *old  = curr_fiber_;
            curr_fiber_ = nullptr;
            switch_context(&old->context_.rsp, main_context_.rsp);
        }
        return;
    }

    Fiber *old_fiber = curr_fiber_;
    Fiber *next_fiber = ready_queue_.front();
    ready_queue_.pop_front();
    curr_fiber_ = next_fiber;

    if (old_fiber && !old_fiber->is_fin_) {
        ready_queue_.push_back(old_fiber);
    }

    void **old_sp = old_fiber ? &old_fiber->context_.rsp : &main_context_.rsp;
    switch_context(old_sp, curr_fiber_->context_.rsp);
}