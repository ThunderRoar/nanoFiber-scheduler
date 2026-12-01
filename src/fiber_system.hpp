#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <memory>
#include <new>
#include <vector>
#include <sys/mman.h>
#include <unistd.h>

#ifndef NF_SAVE_FPCSR
#define NF_SAVE_FPCSR 1
#endif

extern "C" void switch_context(void **old_sp, void *new_sp);

struct Context {
    void *rsp = nullptr;
};

// Same layout switch.S pushes, lowest address first. Change one, change both.
struct SwitchFrame {
#if NF_SAVE_FPCSR
    uint32_t mxcsr;
    uint16_t fcw;
    uint16_t pad;
#endif
    uint64_t r15, r14, r13, r12, rbp, rbx;
    uint64_t rip;
};

#if NF_SAVE_FPCSR
static_assert(sizeof(SwitchFrame) == 64 && offsetof(SwitchFrame, rip) == 56);
#else
static_assert(sizeof(SwitchFrame) == 56 && offsetof(SwitchFrame, rip) == 48);
#endif

// Stack with a dead page at the bottom. Run off the end and you hit PROT_NONE
// and die immediately, instead of quietly eating whatever is next to you.
class FiberStack {
public:
    explicit FiberStack(std::size_t want_bytes) {
        const std::size_t page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
        usable_ = ((want_bytes + page - 1) / page) * page;
        total_ = usable_ + page;

        region_ = ::mmap(nullptr, total_, PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (region_ == MAP_FAILED) {
            region_ = nullptr;
            throw std::bad_alloc();
        }
        if (::mprotect(static_cast<uint8_t *>(region_) + page, usable_,
                       PROT_READ | PROT_WRITE) != 0) {
            ::munmap(region_, total_);
            region_ = nullptr;
            throw std::bad_alloc();
        }
    }

    ~FiberStack() {
        if (region_) ::munmap(region_, total_);
    }

    FiberStack(const FiberStack &) = delete;
    FiberStack &operator=(const FiberStack &) = delete;

    uint8_t *top() const { return static_cast<uint8_t *>(region_) + total_; }
    std::size_t usable() const { return usable_; }
    uint8_t *guard_begin() const { return static_cast<uint8_t *>(region_); }
    uint8_t *guard_end() const { return guard_begin() + (total_ - usable_); }

private:
    void *region_ = nullptr;
    std::size_t total_ = 0;
    std::size_t usable_ = 0;
};

class Fiber;

class Scheduler {
private:
    std::vector<std::unique_ptr<Fiber>> fibers_;
    std::deque<Fiber *> ready_queue_;
    Fiber *curr_fiber_ = nullptr;
    Fiber *dying_ = nullptr;
    Context main_context_;

    Scheduler() = default;

    void reap();
    friend class Fiber;  // fiber_entry_point needs reap()

public:
    static Scheduler &get() {
        static Scheduler inst;
        return inst;
    }

    Fiber *current() { return curr_fiber_; }
    std::size_t live() const { return fibers_.size(); }

    void spawn(std::function<void()> task);
    void yield();
};

class Fiber {
private:
    FiberStack stack_;
    std::function<void()> task_;

    static void fiber_entry_point() {
        Scheduler &s = Scheduler::get();
        // A brand new fiber lands here, not back inside yield(), so this is the
        // only place it can reap. Skip it and dying_ gets clobbered by the next
        // death and we leak the previous fiber forever.
        s.reap();
        s.current()->run();
        s.yield();
        // Shouldn't get here, a finished fiber never goes back on the queue
        std::fprintf(stderr, "fiber: resumed after completion\n");
        std::abort();
    }

public:
    bool is_fin_ = false;
    Context context_;

    explicit Fiber(std::function<void()> task, std::size_t stack_bytes = 64 * 1024)
        : stack_(stack_bytes), task_(std::move(task)) {
        uint8_t *sp = stack_.top();
        sp -= reinterpret_cast<uintptr_t>(sp) % 16;  // Align to 16 bytes

        // System V wants rsp % 16 == 8 at function entry, and the `ret` in
        // switch.S leaves rsp one slot above the saved rip, so the rip slot
        // itself is what has to be 16-aligned. Get this wrong by 8 bytes and
        // any movaps spill in the fiber segfaults.
        sp -= 16;
        auto *frame = reinterpret_cast<SwitchFrame *>(sp - offsetof(SwitchFrame, rip));
        *frame = SwitchFrame{};
        frame->rip = reinterpret_cast<uint64_t>(&fiber_entry_point);
#if NF_SAVE_FPCSR
        // Copy the live values, don't just leave these zeroed. ldmxcsr faults
        // outright if a reserved bit is set, and an all-zero mxcsr unmasks
        // every FP exception, so the fiber's first divide dies with SIGFPE.
        asm volatile("stmxcsr %0" : "=m"(frame->mxcsr));
#if NF_SAVE_FPCSR == 1
        asm volatile("fnstcw %0" : "=m"(frame->fcw));
#endif
#endif
        context_.rsp = frame;
    }

    void run() {
        // Flag it finished even if the task throws, otherwise we'd requeue a
        // dead fiber instead of reaping it
        struct Mark {
            bool &f;
            ~Mark() { f = true; }
        } mark{is_fin_};
        task_();
    }

    const FiberStack &stack() const { return stack_; }
};

inline void Scheduler::spawn(std::function<void()> task) {
    fibers_.push_back(std::make_unique<Fiber>(std::move(task)));
    ready_queue_.push_back(fibers_.back().get());
}

// Always called after a switch, so we're never standing on the stack we free
inline void Scheduler::reap() {
    if (!dying_) return;
    Fiber *d = dying_;
    dying_ = nullptr;
    auto it = std::find_if(fibers_.begin(), fibers_.end(),
                           [d](const std::unique_ptr<Fiber> &p) { return p.get() == d; });
    if (it != fibers_.end()) fibers_.erase(it);
}

inline void Scheduler::yield() {
    if (ready_queue_.empty()) {
        if (curr_fiber_) {
            Fiber *old = curr_fiber_;
            curr_fiber_ = nullptr;
            if (old->is_fin_)
                dying_ = old;
            else
                ready_queue_.push_back(old);  // else nothing can ever wake it
            switch_context(&old->context_.rsp, main_context_.rsp);
            reap();
        }
        return;
    }

    Fiber *old_fiber = curr_fiber_;
    Fiber *next_fiber = ready_queue_.front();
    ready_queue_.pop_front();
    curr_fiber_ = next_fiber;

    if (old_fiber) {
        if (old_fiber->is_fin_)
            dying_ = old_fiber;
        else
            ready_queue_.push_back(old_fiber);
    }

    void **old_sp = old_fiber ? &old_fiber->context_.rsp : &main_context_.rsp;
    switch_context(old_sp, curr_fiber_->context_.rsp);
    reap();
}
